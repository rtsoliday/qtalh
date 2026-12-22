#include "analytics.h"
#include <QFileInfo>
#include <QRunnable>
#include <QThreadPool>
namespace alh {
AnalyticsService::AnalyticsService(QObject* parent) : QObject(parent) {
  clock.start();
  monotonicNow = [this] { return clock.elapsed(); };
  utcNow = [] { return QDateTime::currentMSecsSinceEpoch(); };
  lastMono = monotonicNow();
  lastUtc = utcNow();
  analytics.reset(lastMono, lastUtc);
  // Retention and clock checks need only a slow cadence; a pending dashboard
  // report is collected quickly (see request()).
  timer.setInterval(IdlePoll);
  connect(&timer, &QTimer::timeout, this, [this] { poll(); });
  timer.start();
}
AnalyticsService::~AnalyticsService() { detach(); }
void AnalyticsService::detach() {
  if (engine)
    analytics.gap(monotonicNow(), utcNow());
  observer.reset();
  engine = nullptr;
}
void AnalyticsService::attach(Engine* e, const QString& file) {
  detach();
  engine = e;
  QFileInfo info(file);
  auto canonical = file.isEmpty()                       ? QString()
                   : info.canonicalFilePath().isEmpty() ? info.absoluteFilePath()
                                                        : info.canonicalFilePath();
  if (canonical != configuration) {
    configuration = canonical;
    analytics.reset(monotonicNow(), utcNow());
  }
  analytics.configuration = configuration;
  // Channels the configuration file itself disables or cancels are left out
  // entirely; runtime mask changes remain observed and labeled as suppression.
  excluded.clear();
  for (auto n : e->document.channels())
    if (n->mask[Disable] || n->mask[Cancel]) excluded.insert(Engine::nodeIdentity(n));
  analytics.reconcile(included(), monotonicNow(), utcNow());
  observer = e->observe([this](const AlarmObservation& o) {
    if (excluded.contains(o.after.identity)) return;
    checkClock();
    analytics.observe(o, monotonicNow(), utcNow());
  });
  lastMono = monotonicNow();
  lastUtc = utcNow();
}
QVector<ChannelUpdate> AnalyticsService::included() const {
  QVector<ChannelUpdate> all;
  for (auto n : engine->document.channels())
    if (!excluded.contains(Engine::nodeIdentity(n))) all << engine->channelUpdate(n);
  return all;
}
void AnalyticsService::reset() {
  analytics.reset(monotonicNow(), utcNow());
  if (!engine)
    return;
  const auto all = included();
  analytics.reconcile(all, monotonicNow(), utcNow());
  for (const auto& s : all)
    analytics.observe({{}, s, ObservationCause::Suppression}, monotonicNow(), utcNow());
  lastRequest = -1000;
  lastMono = monotonicNow();
  lastUtc = utcNow();
}
void AnalyticsService::checkClock() {
  auto mono = monotonicNow(), utc = utcNow();
  if (mono - lastMono > 5000 || qAbs((utc - lastUtc) - (mono - lastMono)) > 2500) {
    analytics.gap(lastMono, lastUtc);
    // Re-baseline connected channels at the new clock so quiet DBE_ALARM
    // channels do not stay unavailable and drop their next activation.
    if (engine)
      for (const auto& s : included())
        analytics.observe({{}, s, ObservationCause::Suppression}, mono, utc);
  }
  lastMono = mono;
  lastUtc = utc;
}
void AnalyticsService::poll() {
  checkClock();
  analytics.trim(monotonicNow());
  std::optional<AnalyticsReport> result;
  {
    std::lock_guard<std::mutex> lock(work->mutex);
    if (work->result) {
      result = std::move(work->result);
      work->result.reset();
    }
  }
  if (!work->busy && timer.interval() != IdlePoll) timer.setInterval(IdlePoll);
  if (result && result->generation == analytics.generation() && reportReady)
    reportReady(std::move(*result));
}
void AnalyticsService::request(const AnalyticsQuery& q) {
  auto now = monotonicNow();
  if (now - lastRequest < 1000 || work->busy.exchange(true))
    return;
  lastRequest = now;
  if (timer.interval() != ReportPoll) timer.start(ReportPoll);
  auto snapshot = analytics.snapshot(now, utcNow());
  auto state = work;
  QThreadPool::globalInstance()->start(
      QRunnable::create([state, snapshot = std::move(snapshot), q] {
        auto result = AlarmAnalytics::query(snapshot, q);
        {
          std::lock_guard<std::mutex> lock(state->mutex);
          state->result = std::move(result);
        }
        state->busy = false;
      }));
}
} // namespace alh
