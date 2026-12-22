// Qt pvAccess adapter for "pva://" channels. See ../../LICENSE.
#pragma once
#include "core/engine.h"
#include <QObject>
#include <QTimer>
#include <deque>
#include <memory>
namespace epics { namespace pvAccess { class ChannelProvider; } }
namespace alh {
// Channels named "pva://NAME" use pvAccess; every other name uses Channel Access.
inline bool isPvaName(const QString& name) {
  return name.startsWith(QLatin1String("pva://"), Qt::CaseInsensitive);
}
// PVA alarms carry no ACKS/ACKT, and QSRV rejects writes to those record
// fields. PvAccess keeps acknowledgement state for each "pva://" name in this
// runtime instead, applying the IOC's ACKS/ACKT rules to the monitored alarm.
class PvAccess final : public QObject, public PvService {
public:
  explicit PvAccess(EngineOptions options = {}, QObject* parent = nullptr);
  ~PvAccess() override;
  std::function<void(const QString&)> error;
  std::function<qint64()> monotonicNow = [] {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
  };
  void monitor(const QString&, std::function<void(Event)>, const void* owner = nullptr) override;
  void text(const QString&, std::function<void(QString)>) override;
  void number(const QString&, std::function<void(double)>, const void* owner = nullptr) override;
  void cancelNumbers(const void*) override;
  bool hasNumber(const QString&, const void* owner = nullptr) const override;
  void prepare(const QString&) override;
  void prepareAck(const QString&) override;
  bool canWrite(const QString&) const override;
  bool put(const QString&, double, WriteKind = WriteKind::Value) override;
  bool updatePending(const QString&, const void* owner = nullptr) const override;
  void cancel(const QString&, const void* owner = nullptr) override;
  void clear() override;
  // One-shot string reads, as ChannelAccess::readStrings.
  void readStrings(const QStringList& names, std::function<void(QHash<QString, QString>)> done,
                   int timeoutMs = 1500);
  // Seed each record's runtime ACKT from the configuration's transient masks.
  void setInitialAckT(const QString&, bool);
  void configureInitialAckT(const Document&);
  static constexpr size_t MaximumPendingUpdates = 16384;
  static constexpr size_t MaximumPendingUpdateBytes = 16 * 1024 * 1024;
  // Longer value text, alarm messages and diagnostics are truncated.
  static constexpr int MaximumUpdateTextLength = 4096;
  static constexpr size_t MaximumPendingWrites = 128;
  int writeTimeoutMs = 30000;
  size_t pendingUpdateCount() const;
  size_t pendingUpdateBytes() const;
  size_t pendingWriteCount(const QString&) const;

  // Values extracted on pvAccess threads; delivered on the Qt thread.
  struct Sample {
    int severity = 0, status = 0, alarmStatus = 0;
    QString text, alarmMessage;
    double number = 0;
    bool numeric = false, valueChanged = true;
  };
  struct Inbox;

private:
  struct Operations;
  struct AlarmObserver {
    std::function<void(Event)> callback;
    quint64 revision = 0;
    bool cancelled = false, delivered = false;
  };
  struct Channel {
    struct Write { double value; WriteKind kind; };
    quint64 id = 0;
    QString name;
    std::function<void(Event)> alarm;
    QHash<const void*, AlarmObserver> observers;
    // Force PV and CALC inputs share the channel, as in ChannelAccess.
    struct Number {
      const void* tag;
      std::function<void(double)> callback;
      quint64 id; // Unique per input, as owners may be null.
    };
    std::vector<Number> numbers;
    double number = 0;
    bool haveNumber = false;
    std::function<void(QString)> text;
    bool cancelled = false, prepared = false, wantsPut = false, connected = false;
    qint64 connectionDeadline = 0;
    QString numericError;
    Event last;
    bool haveLast = false, haveObservation = false;
    bool awaitingUpdate = true; // As in ChannelAccess.
    bool monitorBroken = false;
    qint64 monitorRetryDeadline = 0;
    std::shared_ptr<Operations> ops;
    bool putBusy = false;
    Write sending{0, WriteKind::Value}; // The in-flight write while putBusy.
    qint64 putDeadline = 0;
    bool putOverflow = false;
    QString writeError; // Last rejection reported; cleared by success or disconnect.
    std::deque<Write> puts;
  };
  struct Record {
    int status = 0, severity = 0, acks = 0, ackt = 1, alarmStatus = 0;
    QString alarmMessage;
  };
  struct Read {
    quint64 id = 0;
    QHash<QString, QString> values;
    std::vector<std::shared_ptr<Operations>> items;
    std::function<void(QHash<QString, QString>)> done;
    int pending = 0;
  };
  EngineOptions options;
  std::shared_ptr<Inbox> inbox;
  std::shared_ptr<epics::pvAccess::ChannelProvider> provider;
  std::vector<std::unique_ptr<Channel>> channels;
  QHash<quint64, Channel*> channelsById;
  QHash<QString, QVector<Channel*>> channelsByName;
  QHash<QString, Record> records; // Keyed by the full "pva://" name.
  // Latest value per output, including successful writes lost on IOC restart.
  QHash<QString, double> desiredSeverity, pendingSeverity;
  QSet<QString> writeUnavailable; // Reported once until connected or a write completes.
  QSet<QString> changedRecords;
  std::vector<std::unique_ptr<Read>> reads;
  QHash<quint64, Read*> readsByItem;
  quint64 nextId = 0;
  qint64 nextDeadline = 0;
  qint64 connectionQuietUntil = 0; // As in ChannelAccess.
  QTimer deadlineTimer;
  std::deque<quint64> restarting;
  bool restartScheduled = false;
  bool connectProvider();
  Channel* add(const QString&);
  void createChannel(Channel*);
  void subscribe(Channel*);
  void ensurePut(Channel*);
  void sendPut(Channel*);
  void destroy(Channel*);
  void report(const QString&);
  void writeFailed(Channel*, const QString&);
  void numericUnavailable(Channel*, const QString&);
  void deliverNumber(Channel*, double);
  void noteDeadline(const Channel*);
  void checkDeadlines();
  void changeRecord(const QString&);
  void publishRecords();
  void deliverAlarm(quint64 id, Event);
  void finishRead(quint64 id);
  void drain();
  void recoverInbox();
  void resumeChannels();
  void connected(Channel*);
  void disconnected(Channel*);
  void monitorFailed(Channel*, const QString&);
  void sample(Channel*, const Sample&);
};
} // namespace alh
