// Personal notification policy. No network, process, or widget dependencies.
#pragma once
#include "engine.h"
#include <QJsonObject>
#include <QRegularExpression>
namespace alh {
struct NotificationDestination {
  QString id, name, kind = "email", program, sender, url, urlEnvironment, bearerEnvironment;
  QStringList arguments = {"-i", "-t"}, recipients;
};
struct NotificationStage {
  QString id;
  int delaySeconds = 60;
  QStringList destinations;
};
struct NotificationSubscription {
  QString id, name, configuration, scope, wildcard = "*";
  int minimumSeverity = 2, cooldownSeconds = 1800;
  bool enabled = true, resolution = false;
  QVector<NotificationStage> stages;
};
struct NotificationSettings {
  QVector<NotificationDestination> destinations;
  QVector<NotificationSubscription> subscriptions;
};
QString notificationId();
QString notificationConfiguration(const QString&);
QJsonObject notificationJson(const NotificationSettings&);
NotificationSettings parseNotifications(const QByteArray&);
void validateNotifications(const NotificationSettings&);
// Configuration files may define notifications with $NOTIFY_EMAIL and
// $NOTIFY_WEBHOOK destinations and $NOTIFY subscriptions on a group or channel.
// checkNotificationDirective() throws ParseError for a malformed value.
bool isNotificationDirective(const QString& name);
// Why a webhook URL cannot be used, or empty: it needs a host, no credentials
// or fragment, and HTTPS unless the host is loopback.
QString webhookUrlProblem(const QString& url);
void checkNotificationDirective(const QString& name, const QString& value);
// Destination names referenced by a $NOTIFY value, in first-use order.
// Uses the same syntax validation as checkNotificationDirective().
QStringList notificationDestinationIds(const QString& value);
// The settings a document defines, bound to its canonical configuration. IDs
// start with "file:", so they never collide with personal settings. Email
// destinations without from= or program= use the given defaults. Throws
// ParseError for an undefined or repeated destination.
NotificationSettings configurationNotifications(const Document&, const QString& configuration,
                                                const QString& sender, const QString& program);
inline bool fromConfigurationFile(const QString& id) { return id.startsWith(QLatin1String("file:")); }
struct NotificationAlarm {
  QString episode;
  ChannelUpdate state;
};
struct NotificationEnvelope {
  QString id, subscription, subscriptionName, configuration, stage, destination, kind = "alarm";
  QVector<NotificationAlarm> alarms;
  int attempts = 0;
  qint64 ready = 0;
  bool test = false;
};
QByteArray notificationPayload(const NotificationEnvelope&);
QString notificationText(const NotificationEnvelope&);
class NotificationPolicy {
public:
  std::function<void(const QString&)> activity;
  void configure(const NotificationSettings&, const QString& configuration);
  void enable(bool);
  bool enabled() const { return enabled_; }
  void observe(const ChannelUpdate&, qint64 monotonicNow);
  void reconcile(const QVector<ChannelUpdate>&); // Successful reload, await fresh observations.
  void tick(qint64 monotonicNow, int queueLimit = 1000);
  bool take(NotificationEnvelope&, qint64 monotonicNow, int queueLimit = 1000);
  bool revalidate(NotificationEnvelope&);
  void attempted(const NotificationEnvelope&, qint64 monotonicNow);
  void completed(const NotificationEnvelope&, bool accepted);
  void retry(NotificationEnvelope);
  QSet<QString> activeChannels() const;
  int pending() const { return queue.size(); }
  int retainedDeadlines() const {
    int n = destinationNext.size();
    for (const auto& deadlines : cooldown) n += deadlines.size();
    return n;
  }
  bool throttled() const { return throttled_; }
  bool destinationReady(const QString& id, qint64 now) const {
    return destinationNext.value(id, 0) <= now;
  }
  const NotificationSettings& settings() const { return settings_; }
  int matchCount(const NotificationSubscription&, const QVector<ChannelUpdate>&) const;

private:
  struct Episode {
    QString id, subscription;
    ChannelUpdate state;
    qint64 started = 0;
    bool active = true, resolved = false, waiting = false;
    QSet<QString> queued, done, accepted, resolutionDone, resolutionQueued;
  };
  NotificationSettings settings_;
  QString configuration_;
  bool enabled_ = false, throttled_ = false;
  QHash<QString, ChannelUpdate> channels;
  QHash<QString, Episode> episodes;
  QHash<QString, QString> current;
  QHash<QString, QSet<QString>> resolvedEnded; // Identity to ended episodes that may resolve.
  QHash<QString, QHash<QPair<QString, QString>, qint64>> cooldown; // Subscription, then channel/stage+destination.
  QHash<QString, qint64> batchDeadline, destinationNext;
  qint64 nextExpiry = 0;
  QVector<NotificationEnvelope> queue;
  QHash<QString, QVector<QString>> matches;
  QVector<QRegularExpression> wildcards; // Compiled once per subscription, in settings_ order.
  const NotificationSubscription* subscription(const QString&) const;
  bool match(const NotificationSubscription&, const QRegularExpression&, const ChannelUpdate&) const;
  void end(Episode&, bool resolved);
  void forget(const Episode&);
  void collect();
  void pruneDeadlines(qint64);
};
} // namespace alh
