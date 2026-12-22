#include "core/diagnostics.h"
// Non-preemptive CA adapter replacing ALH's Xt input/timer callbacks.
#include "channel_access.h"
#include <alarm.h>
#include <db_access.h>
#include <QCoreApplication>
#include <QPointer>
#include <QScopedValueRollback>
#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
namespace alh {
namespace {
QVector<ChannelAccess*> contexts;
QSet<int> caDescriptors;
bool dispatching = false;
// ALH's alCaException reports at most this many exceptions per CA context.
constexpr int maxExceptions = 25;
quintptr contextGeneration = 0;
int exceptions = 0;
// CA calls this on its own threads for asynchronous errors, such as an IOC
// rejecting a put. Without a handler CA prints them and aborts the process on
// error severities. Report them on the Qt thread instead, as ALH does.
void caException(exception_handler_args args) {
  const char* message = ca_message(args.stat);
  auto text = QString("Channel Access Exception: %1  Context: %2")
                  .arg(message ? message : "Unavailable",
                       args.ctx ? QString::fromLocal8Bit(args.ctx) : QString("Unavailable"));
  if (args.chid)
    text += "  PV: " + QString::fromLocal8Bit(ca_name(args.chid));
  const auto generation = reinterpret_cast<quintptr>(args.usr);
  auto app = QCoreApplication::instance();
  if (!app) {
    qWarning("QtALH: %s", qPrintable(text));
    return;
  }
  QMetaObject::invokeMethod(app, [text, generation] {
    // Exceptions of a destroyed context, or beyond the limit, are only printed.
    bool delivered = false;
    if (generation == contextGeneration && exceptions <= maxExceptions) {
      const auto report = ++exceptions > maxExceptions
          ? QString("Channel Access Exception: Too many exceptions [%1]").arg(maxExceptions)
          : text;
      for (auto self : QVector<ChannelAccess*>(contexts))
        if (contexts.contains(self) && self->error) {
          self->error(report);
          delivered = report == text;
        }
    }
    if (!delivered)
      qWarning("QtALH: %s", qPrintable(text));
  }, Qt::QueuedConnection);
}
} // namespace

ChannelAccess::ChannelAccess(EngineOptions o, QObject* parent) : QObject(parent), options(o) {
  if (contexts.isEmpty()) {
    int status = ca_context_create(ca_disable_preemptive_callback);
    if (status != ECA_NORMAL)
      throw std::runtime_error(ca_message(status));
    exceptions = 0;
    ca_add_exception_event(caException, reinterpret_cast<void*>(++contextGeneration));
  }
  contexts.push_back(this);
  active = true;
  // One CA context has one wakeup socket. Qt permits only one notifier per
  // socket/type, so the first adapter owns it for every sharing adapter.
  if (contexts.front() == this) {
    ca_add_fd_registration(fd, nullptr);
    for (int descriptor : caDescriptors) {
      if (sockets.contains(descriptor))
        continue;
      auto notifier = new QSocketNotifier(descriptor, QSocketNotifier::Read, this);
      sockets[descriptor] = notifier;
      connect(notifier, &QSocketNotifier::activated, this, [this] { poll(); });
    }
  }
  timer.setInterval(100);
  connect(&timer, &QTimer::timeout, this, [this] { poll(); });
  timer.start();
  flushTimer.setSingleShot(true);
  connect(&flushTimer, &QTimer::timeout, this, [this] { flush(); });
}
ChannelAccess::~ChannelAccess() {
  timer.stop();
  flushTimer.stop();
  flushPending = false;
  clear();
  contexts.removeAll(this);
  if (!contexts.isEmpty()) {
    auto successor = contexts.front();
    for (auto it = sockets.cbegin(); it != sockets.cend(); ++it) {
      auto notifier = it.value();
      // Keep the registered notifier alive across the handoff. Deleting and
      // recreating it could lose a pending wakeup from the shared CA context.
      QObject::disconnect(notifier, nullptr, this, nullptr);
      notifier->setParent(successor);
      connect(notifier, &QSocketNotifier::activated, successor, [successor] { successor->poll(); });
      successor->sockets.insert(it.key(), notifier);
    }
    sockets.clear();
  }
  qDeleteAll(sockets);
  sockets.clear();
  if (active && contexts.isEmpty()) {
    ca_add_fd_registration(nullptr, nullptr);
    ca_context_destroy();
    caDescriptors.clear();
  }
  active = false;
}
void ChannelAccess::scheduleFlush() {
  if (!active || flushPending)
    return;
  flushPending = true;
  flushTimer.start(0);
}
void ChannelAccess::flush() {
  flushPending = false;
  flushTimer.stop();
  if (active)
    ca_flush_io();
}
void ChannelAccess::report(int status, const QString& context) {
  if (status != ECA_NORMAL)
    if (const auto callback = error)
      callback(context + ": " + ca_message(status));
}
void ChannelAccess::numericUnavailable(Channel* c, const QString& reason) {
  if (c->numbers.empty())
    return;
  c->haveNumber = false;
  const auto serial = c->serial;
  QPointer<ChannelAccess> self(this);
  // One diagnostic per PV, however many inputs read it.
  if (c->numericError != reason) {
    c->numericError = reason;
    if (const auto callback = error)
      callback(reason + ": " + c->name);
    if (!self)
      return;
  }
  // A diagnostic can remove this input; revalidate it, as PvAccess does.
  // CALC inputs must become unavailable, while scalar force masks retain the
  // last valid value until the connection recovers.
  if ((c = channelsBySerial.value(serial)))
    deliverNumber(c, std::numeric_limits<double>::quiet_NaN());
}
void ChannelAccess::deliverNumber(Channel* c, double value) {
  // A callback may cancel inputs, remove the channel or destroy this adapter:
  // visit the inputs present now, revalidating each, and call copies.
  const auto serial = c->serial;
  QVector<quint64> inputs;
  for (const auto& number : c->numbers)
    inputs << number.id;
  QPointer<ChannelAccess> self(this);
  for (auto id : inputs) {
    if (!self || !(c = channelsBySerial.value(serial)))
      return;
    auto found = std::find_if(c->numbers.begin(), c->numbers.end(),
                              [&](const auto& n) { return n.id == id; });
    if (found == c->numbers.end())
      continue;
    const auto callback = found->callback;
    if (callback)
      callback(value);
  }
}
void ChannelAccess::replayNumber(Channel* c, quint64 input) {
  if (c->cancelled || !c->haveNumber)
    return;
  auto found = std::find_if(c->numbers.begin(), c->numbers.end(),
                            [&](const auto& n) { return n.id == input; });
  if (found == c->numbers.end())
    return;
  const auto callback = found->callback;
  if (callback)
    callback(c->number);
}
ChannelAccess::Channel* ChannelAccess::add(const QString& name) {
  debugLog(options.debug, "CA", "create " + name);
  auto p = std::make_unique<Channel>();
  p->owner = this;
  p->serial = ++nextSerial;
  p->name = name;
  p->connectionDeadline = monotonicNow() + 1000;
  auto c = p.get();
  channels.push_back(std::move(p));
  channelsByName[name].push_back(c);
  channelsBySerial.insert(c->serial, c);
  noteDeadline(c);
  const auto serial = c->serial;
  QPointer<ChannelAccess> self(this);
  report(
      ca_create_channel(name.toLocal8Bit().constData(), connection, c, CA_PRIORITY_DEFAULT, &c->id),
      "Create " + name);
  if (!self || !(c = channelsBySerial.value(serial)))
    return nullptr;
  if (c->id)
    report(ca_replace_access_rights_event(c->id, access), "Access callback " + name);
  return self ? channelsBySerial.value(serial) : nullptr;
}
void ChannelAccess::monitor(const QString& n, std::function<void(Event)> callback,
                            const void* tag) {
  Channel* c = nullptr;
  // A startup force can add monitoring before Engine::start reaches this row.
  // Reuse active as well as cancelled monitors for the same owner/PV pair;
  // other owners of the same PV must keep their independent subscriptions.
  // The name index preserves creation order, avoiding a scan of every channel.
  const auto named = channelsByName.constFind(n);
  if (named != channelsByName.cend())
    for (auto channel : *named)
      if (channel->tag == tag && channel->alarm) {
        c = channel;
        break;
      }
  if (!c)
    c = add(n);
  if (!c)
    return;
  // Access callbacks are ignored during Cancel and CA need not repeat them on
  // Add. Defer the check until poll(): an inline alarm here would re-enter
  // Engine::applyMask before it has updated the parent group counts.
  if (c->cancelled)
    c->recheckAccess = recheckPending = true;
  c->cancelled = false;
  c->tag = tag;
  c->alarm = std::move(callback);
  // A disconnect while cancelled was deliberately ignored. Re-arm the startup
  // check when reusing that channel, even if it connected successfully earlier.
  if (!c->id || ca_state(c->id) != cs_conn)
    c->connectionDeadline = monotonicNow() + 1000;
  noteDeadline(c);
  subscribe(c);
  scheduleFlush();
}
void ChannelAccess::text(const QString& name, std::function<void(QString)> callback) {
  auto c = add(name);
  if (!c)
    return;
  c->text = std::move(callback);
  subscribe(c);
  scheduleFlush();
}
void ChannelAccess::number(const QString& n, std::function<void(double)> callback,
                           const void* tag) {
  // Inputs reading the same PV share its channel: ALH opened one for every
  // $FORCEPV line, and srps names each of its Force PVs on several lines.
  const auto named = channelsByName.constFind(n);
  if (named != channelsByName.cend())
    for (auto c : *named)
      if (!c->numbers.empty() && !c->cancelled) {
        auto found = tag ? std::find_if(c->numbers.begin(), c->numbers.end(),
                                        [&](const auto& number) { return number.tag == tag; })
                         : c->numbers.end();
        const auto input = found == c->numbers.end() ? ++nextSerial : found->id;
        if (found != c->numbers.end())
          found->callback = std::move(callback);
        else
          c->numbers.push_back({tag, std::move(callback), input});
        // This input missed the monitor's first event; give it the latest
        // value later, as a new monitor would, not during this call.
        if (c->haveNumber) {
          Callback replay;
          replay.kind = Callback::NumberReplay;
          replay.channel = c->serial;
          replay.input = input;
          defer(std::move(replay));
        }
        return;
      }
  auto c = add(n);
  if (!c)
    return;
  c->numbers.push_back({tag, std::move(callback), ++nextSerial});
  c->numericError.clear();
  if (!c->id || ca_state(c->id) != cs_conn)
    c->connectionDeadline = monotonicNow() + 1000;
  noteDeadline(c);
  subscribe(c);
  scheduleFlush();
}
void ChannelAccess::prepare(const QString& n) {
  for (auto c : channelsByName.value(n))
    if (!c->cancelled) {
      c->prepared = true;
      return;
    }
  auto c = add(n);
  if (!c)
    return;
  c->prepared = true;
  scheduleFlush();
}
void ChannelAccess::setInitialAckT(const QString& n, bool v) {
  initialAckTargets.insert(n);
  // ACKT belongs to the record, even when CA addresses .VAL or another field.
  // Unrelated server-side aliases cannot be resolved from the client PV name.
  // A name without a field is its record; keep sharing it rather than copying.
  initialAckT[n.contains('.') ? n.section('.', 0, 0) : n] = v;
}
void ChannelAccess::configureInitialAckT(const Document& document) {
  initialAckT.clear();
  initialAckTargets.clear();
  // alPutGblAckT visits subgroups before direct channels. Retain the final
  // setting for each record, independent of declaration/connection order or
  // serialization, including rows addressing different fields of that record.
  std::function<void(Node*)> visit = [&](Node* group) {
    if (!group) return;
    for (const auto& child : group->children)
      if (child->group) visit(child.get());
    for (const auto& child : group->children)
      if (!child->group) setInitialAckT(child->name, !child->mask[AckT]);
  };
  visit(document.root.get());
}
void ChannelAccess::subscribe(Channel* c) {
  if (!c->id || c->cancelled || c->subscription || ca_state(c->id) != cs_conn ||
      (!c->alarm && c->numbers.empty() && !c->text))
    return;
  chtype type = !c->numbers.empty() ? DBR_DOUBLE : c->text ? DBR_STRING : DBR_STSACK_STRING;
  // Force inputs follow numeric value changes, as in ALH. Alarm-only events
  // must not advance stateful CALCs; connection/access callbacks still mark
  // inputs unavailable and subscription recovery supplies a fresh value.
  // Alarms subscribe to alarm changes only, also as in ALH: a large facility
  // would otherwise make its IOCs and gateways send every value change of
  // thousands of channels. The value shown is the one at the last alarm change.
  const long events = !c->numbers.empty() ? DBE_VALUE
      : c->text ? DBE_VALUE | DBE_ALARM : DBE_ALARM;
  report(ca_create_subscription(type, 1, c->id, events, update, c, &c->subscription),
         "Subscribe " + c->name);
  scheduleFlush();
}
void ChannelAccess::defer(Callback callback) {
  std::lock_guard<std::mutex> guard(callbackLock);
  callbacks.push_back(std::move(callback));
}
void ChannelAccess::dispatch() {
  std::vector<Callback> batch;
  {
    std::lock_guard<std::mutex> guard(callbackLock);
    batch.swap(callbacks);
  }
  // A callback can clear channels or destroy this adapter (for example by
  // replacing the configuration); later entries must then be discarded.
  QPointer<ChannelAccess> self(this);
  for (const auto& callback : batch) {
    if (!self)
      return;
    if (callback.kind == Callback::ReadConnection || callback.kind == Callback::ReadValue) {
      auto read = std::find_if(reads.begin(), reads.end(),
                               [&](const auto& r) { return r->id == callback.read; });
      if (read == reads.end() ||
          std::none_of((*read)->items.begin(), (*read)->items.end(),
                       [&](const auto& item) { return item.get() == callback.item; }))
        continue;
      if (callback.kind == Callback::ReadConnection)
        readConnected(callback.item, callback.op);
      else
        readCompleted(callback.item, callback);
      continue;
    }
    auto c = channelsBySerial.value(callback.channel);
    if (!c)
      continue;
    if (callback.kind == Callback::NumberReplay)
      replayNumber(c, callback.input);
    else if (callback.kind == Callback::Connection)
      connected(c, callback.op);
    else if (callback.kind == Callback::Access)
      rightsChanged(c);
    else if (c->epoch == callback.epoch)
      updated(c, callback);
  }
}
void ChannelAccess::connection(connection_handler_args a) {
  auto c = static_cast<Channel*>(ca_puser(a.chid));
  if (!c)
    return;
  Callback callback;
  callback.kind = Callback::Connection;
  callback.channel = c->serial;
  callback.op = a.op;
  c->owner->defer(std::move(callback));
}
void ChannelAccess::access(access_rights_handler_args a) {
  auto c = static_cast<Channel*>(ca_puser(a.chid));
  if (!c)
    return;
  Callback callback;
  callback.kind = Callback::Access;
  callback.channel = c->serial;
  c->owner->defer(std::move(callback));
}
void ChannelAccess::update(event_handler_args a) {
  auto c = static_cast<Channel*>(a.usr);
  if (!c)
    return;
  Callback callback;
  callback.kind = Callback::Update;
  callback.channel = c->serial;
  callback.epoch = c->epoch;
  callback.status = a.status;
  callback.type = a.type;
  // The DBR buffer belongs to CA and is valid only during this callback.
  if (a.status == ECA_NORMAL && a.dbr && a.count > 0) {
    callback.data = true;
    if (a.type == DBR_STRING) {
      auto value = static_cast<const char*>(a.dbr);
      callback.text = QString::fromLocal8Bit(value, int(strnlen(value, MAX_STRING_SIZE)));
    } else if (a.type == DBR_DOUBLE) {
      callback.number = *static_cast<const double*>(a.dbr);
    } else if (a.type == DBR_STSACK_STRING) {
      auto d = static_cast<const dbr_stsack_string*>(a.dbr);
      callback.event = {qBound(0, int(d->status), ALARM_NSTATUS - 1), qBound(0, int(d->severity), 3),
                        qBound(0, int(d->acks), 3), int(d->ackt),
                        QString::fromLocal8Bit(d->value, int(strnlen(d->value, MAX_STRING_SIZE)))};
    } else {
      return;
    }
  }
  c->owner->defer(std::move(callback));
}
void ChannelAccess::connected(Channel* c, long op) {
  if (clearing)
    return;
  c->awaitingUpdate = true;
  // Only a first connection is progress. Repeated reconnections of one PV must
  // not keep postponing the report of others that are missing.
  if (op == CA_OP_CONN_UP && c->connectionDeadline) {
    c->connectionDeadline = 0;
    connectionQuietUntil = monotonicNow() + 1000;
  }
  if (c->cancelled)
    return;
  if (options.debug)
    debugLog(true, "CA", c->name + (op == CA_OP_CONN_UP ? " connected" : " disconnected"));
  if (op == CA_OP_CONN_UP) {
    subscribe(c);
    rightsChanged(c);
  } else if (op == CA_OP_CONN_DOWN) {
    c->haveLast = false; // Recovery must wait for a fresh subscription event.
    const auto serial = c->serial;
    QPointer<ChannelAccess> self(this);
    // Call a copy: the alarm callback may cancel or remove this channel.
    if (const auto callback = c->alarm)
      callback({ALARM_NSTATUS, 4, 0, -1, "0"});
    if (!self)
      return;
    if ((c = channelsBySerial.value(serial)))
      numericUnavailable(c, "PV not connected");
  }
}
void ChannelAccess::rightsChanged(Channel* c) {
  if (clearing || c->cancelled || !c->id || ca_state(c->id) != cs_conn)
    return;
  const auto a = c->id;
  const auto serial = c->serial;
  QPointer<ChannelAccess> self(this);
  c->recheckAccess = false;
  if (options.debug)
    debugLog(true, "CA", QString("%1 access read=%2 write=%3").arg(c->name)
        .arg(ca_read_access(a)).arg(ca_write_access(a)));
  if (!ca_read_access(a)) {
    // A cached alarm predates the access gap. Replaying it on recovery can
    // dispatch false commands/outputs before the IOC's current event arrives.
    c->haveLast = false;
    c->awaitingUpdate = true;
    numericUnavailable(c, "No read access for PV");
    if (!self)
      return;
    if (!(c = channelsBySerial.value(serial)))
      return;
  }
  // Call a copy: the alarm callback may cancel or remove this channel.
  if (const auto callback = c->alarm) {
    if (!ca_read_access(a))
      callback({ALARM_NSTATUS + 1, 4, 0, -1, "0"});
    else if (c->owner->options.global && !c->owner->options.passive && !ca_write_access(a))
      callback({ALARM_NSTATUS + 2, 4, 0, -1, "0"});
    else if (c->haveLast)
      callback(c->last);
    if (!self)
      return;
    if (!(c = channelsBySerial.value(serial)))
      return;
  }
  // Write access ends an outage; a later unavailable write is reported again.
  if (ca_write_access(a))
    c->owner->writeUnavailable.remove(c->name);
  // Retry a startup setting when write access arrives after connection. Once
  // applied through any configured field, mark the whole record complete so
  // later field connections cannot overwrite operator/IOC changes. Keep using
  // a configured target's own connection and write rights; auxiliary .DESC or
  // output connections must not submit the startup setting on its behalf.
  auto& o = c->owner->options;
  const auto record = c->name.section('.', 0, 0);
  if (o.caputAckT && o.global && !o.passive && !c->owner->initialAckWritten.contains(record) &&
      c->owner->initialAckTargets.contains(c->name) && ca_write_access(c->id)) {
    if (c->owner->put(c->name, c->owner->initialAckT[record], WriteKind::AckTransient))
      c->owner->initialAckWritten.insert(record);
  }
  if (!self || !(c = channelsBySerial.value(serial)))
    return;
  // Connection-up also dispatches this path. Coalesce failed severity writes
  // by PV name, and replay only when connection and write access are available.
  // Possible inherited ALH bug, deferred: successful severity writes are no
  // longer pending, so an output IOC restart can leave SEVRPV at its startup
  // value while the monitored alarm stays unchanged. Address republishing the
  // current desired severity on reconnect in a later change; retain behavior now.
  if (ca_write_access(a) && c->owner->pendingSeverity.contains(c->name))
    c->owner->put(c->name, c->owner->pendingSeverity.value(c->name), WriteKind::Severity);
  else if (!ca_write_access(a) && c->owner->pendingSeverity.contains(c->name) &&
           !c->owner->writeUnavailable.contains(c->name)) {
    // put() did not report a severity written while this output was still
    // connecting. It connected without write access: report the outage now.
    c->owner->writeUnavailable.insert(c->name);
    if (const auto callback = c->owner->error)
      callback("PV not connected or not writable: " + c->name);
  }
}
void ChannelAccess::updated(Channel* c, const Callback& a) {
  if (clearing || c->cancelled)
    return;
  const bool connected = c->id && ca_state(c->id) == cs_conn;
  // An event sent because reading is denied leaves the current alarm unknown;
  // the server sends another when access returns.
  if (connected && ca_read_access(c->id))
    c->awaitingUpdate = false;
  if (!a.data) {
    if (!c->numbers.empty())
      numericUnavailable(c, "Monitor failed: " + QString::fromLocal8Bit(ca_message(a.status)));
    else if (c->alarm) {
      // A monitor failure ends the observation just like a read-access gap.
      // Access-rights callbacks must not replay the preceding healthy sample;
      // only a fresh successful subscription event may make it available again.
      c->haveLast = false;
      const auto serial = c->serial, epoch = c->epoch;
      QPointer<ChannelAccess> self(this);
      report(a.status == ECA_NORMAL ? ECA_GETFAIL : a.status, "Monitor " + c->name);
      // A diagnostic may cancel the channel, replace its monitor, or destroy
      // this adapter. Do not deliver the failed event to a replacement owner.
      if (!self || !(c = channelsBySerial.value(serial)) || c->epoch != epoch ||
          c->cancelled || clearing)
        return;
      if (const auto callback = c->alarm) {
        // Keep a known connection/access diagnosis more specific than the
        // failed subscription. In particular, a denied initial subscription
        // after Add must continue to report NO_READ_ACCESS.
        const int status = ca_state(c->id) != cs_conn ? ALARM_NSTATUS
            : !ca_read_access(c->id) ? ALARM_NSTATUS + 1
            : options.global && !options.passive && !ca_write_access(c->id) ? ALARM_NSTATUS + 2
            : READ_ALARM;
        callback({status, 4, 0, -1, "0"});
      }
    } else
      report(a.status, "Monitor " + c->name);
    return;
  }
  if (c->text) {
    // Descriptions require read access only. Preserve the last valid text while
    // disconnected or unreadable instead of replacing it with an alarm value.
    // Call copies: a callback may cancel this channel or destroy the adapter.
    if (a.type == DBR_STRING && connected && ca_read_access(c->id))
      if (const auto callback = c->text)
        callback(a.text);
    return;
  }
  if (!c->numbers.empty()) {
    if (a.type != DBR_DOUBLE || !connected)
      return;
    if (!ca_read_access(c->id)) {
      numericUnavailable(c, "No read access for PV");
      return;
    }
    c->numericError.clear();
    c->number = a.number;
    c->haveNumber = true;
    deliverNumber(c, a.number);
    return;
  }
  if (a.type != DBR_STSACK_STRING || !connected)
    return;
  c->recheckAccess = false; // This fresh event also checks the current rights below.
  Event e = a.event;
  if (!ca_read_access(c->id)) {
    // Do not repopulate the cache from events queued before access was lost.
    c->haveLast = false;
    e = {ALARM_NSTATUS + 1, 4, 0, -1, "0"};
  } else {
    c->last = e;
    c->haveLast = true;
    // Write-only access loss still permits fresh read observations; retain
    // that cache so write access recovery works even without a value change.
    if (options.global && !options.passive && !ca_write_access(c->id))
      e = {ALARM_NSTATUS + 2, 4, 0, -1, "0"};
  }
  if (const auto callback = c->alarm)
    callback(e);
}
bool ChannelAccess::canWrite(const QString& name) const {
  if (options.passive)
    return false;
  for (auto c : channelsByName.value(name))
    if (!c->cancelled && c->id && ca_state(c->id) == cs_conn && ca_write_access(c->id))
      return true;
  return false;
}
bool ChannelAccess::hasNumber(const QString& name, const void* tag) const {
  for (auto c : channelsByName.value(name))
    if (!c->cancelled && c->haveNumber &&
        std::any_of(c->numbers.begin(), c->numbers.end(), [&](const auto& n) { return n.tag == tag; }))
      return true;
  return false;
}
bool ChannelAccess::updatePending(const QString& name, const void* tag) const {
  const auto named = channelsByName.constFind(name);
  if (named != channelsByName.cend())
    for (auto c : *named)
      if (c->alarm && !c->cancelled && c->tag == tag)
        return c->connectionDeadline ||
               (c->awaitingUpdate && c->subscription && ca_state(c->id) == cs_conn &&
                ca_read_access(c->id));
  return false;
}
bool ChannelAccess::put(const QString& n, double v, WriteKind kind) {
  if (options.debug)
    debugLog(true, "CA", QString("put %1 value=%2 kind=%3%4").arg(n).arg(v, 0, 'g', 17)
        .arg(int(kind)).arg(options.passive ? " blocked (passive)" : ""));
  if (options.passive)
    return false;
  if (kind == WriteKind::Severity)
    pendingSeverity[n] = v;
  for (auto c : channelsByName.value(n))
    if (!c->cancelled && c->id && ca_state(c->id) == cs_conn && ca_write_access(c->id)) {
      int status;
      if (kind == WriteKind::Value)
        status = ca_put(DBR_DOUBLE, c->id, &v);
      else if (kind == WriteKind::Severity || kind == WriteKind::Heartbeat) {
        if (!std::isfinite(v) || v < std::numeric_limits<short>::min() ||
            v > std::numeric_limits<short>::max()) {
          report(ECA_BADTYPE, "Write " + n);
          return false;
        }
        short value = static_cast<short>(v);
        status = ca_put(DBR_SHORT, c->id, &value);
      } else {
        // ACKPV retains ALH's enum conversion, including signed-short values.
        if (!std::isfinite(v) || v < std::numeric_limits<short>::min() ||
            v > std::numeric_limits<short>::max()) {
          report(ECA_BADTYPE, "Write " + n);
          return false;
        }
        unsigned short s = static_cast<unsigned short>(static_cast<short>(v));
        const auto type = kind == WriteKind::AckValue ? DBR_ENUM
                          : kind == WriteKind::Acknowledge ? DBR_PUT_ACKS : DBR_PUT_ACKT;
        status = ca_put(type, c->id, &s);
      }
      debugLog(options.debug, "CA", "write " + n + ": " + ca_message(status));
      report(status, "Write " + n);
      if (status == ECA_NORMAL)
        writeUnavailable.remove(n);
      if (kind == WriteKind::Severity && status == ECA_NORMAL)
        pendingSeverity.remove(n);
      flush();
      return status == ECA_NORMAL;
    }
  debugLog(options.debug, "CA", "write unavailable: " + n);
  // Each report adds an operation-log record and popup text. Automatic SEVRPV
  // writes repeat on every alarm transition, so report each outage once; it
  // ends when the PV becomes writable or a write to it succeeds. A severity
  // written before the output's first connection attempt resolves (startup,
  // reload, File > Open) is replayed on connection, as ALH skips it silently;
  // poll() reports it at the connection deadline if the PV does not connect.
  const auto named = channelsByName.value(n);
  const bool connecting = kind == WriteKind::Severity &&
      std::any_of(named.cbegin(), named.cend(),
                  [](const Channel* c) { return !c->cancelled && c->connectionDeadline; });
  if (error && !connecting && !writeUnavailable.contains(n)) {
    writeUnavailable.insert(n);
    error("PV not connected or not writable: " + n);
  }
  return false;
}
void ChannelAccess::cancel(const QString& n, const void* tag) {
  for (auto c : channelsByName.value(n))
    if (c->alarm && (!tag || c->tag == tag)) {
      c->cancelled = true;
      c->recheckAccess = false;
      c->haveLast = false; // A later Add must not replay data from before Cancel.
      c->awaitingUpdate = true;
      if (c->subscription) {
        ca_clear_subscription(c->subscription);
        c->subscription = nullptr;
        ++c->epoch;
        scheduleFlush();
      }
    }
}
void ChannelAccess::cancelNumbers(const void* tag) {
  for (auto it = channels.begin(); it != channels.end();) {
    auto c = it->get();
    const auto before = c->numbers.size();
    c->numbers.erase(std::remove_if(c->numbers.begin(), c->numbers.end(),
                                    [&](const auto& number) { return number.tag == tag; }),
                     c->numbers.end());
    // A shared monitor stays while another input still reads the PV.
    if (c->numbers.size() == before || !c->numbers.empty()) {
      ++it;
      continue;
    }
    c->cancelled = true;
    if (c->subscription) {
      ca_clear_subscription(c->subscription);
      c->subscription = nullptr;
      ++c->epoch;
    }
    c->haveNumber = false;
    c->numericError.clear();
    if (c->prepared) {
      // prepare() may have reused this input for a severity/heartbeat/ACK PV.
      // Retain that write connection, but release the obsolete input callbacks.
      c->cancelled = false;
      noteDeadline(c);
      ++it;
    } else {
      if (c->id)
        ca_clear_channel(c->id);
      channelsBySerial.remove(c->serial);
      auto names = channelsByName.find(c->name);
      if (names != channelsByName.end()) {
        names->removeAll(c);
        if (names->isEmpty()) channelsByName.erase(names);
      }
      it = channels.erase(it);
    }
  }
  ca_flush_io();
}
void ChannelAccess::clear() {
  if (!active)
    return;
  clearing = true;
  for (auto& read : reads)
    for (auto& item : read->items)
      if (item->id && item->owned)
        ca_clear_channel(item->id);
  reads.clear();
  for (auto& c : channels) {
    if (c->subscription)
      ca_clear_subscription(c->subscription);
    if (c->id)
      ca_clear_channel(c->id);
  }
  flush();
  channels.clear();
  channelsByName.clear();
  channelsBySerial.clear();
  {
    std::lock_guard<std::mutex> guard(callbackLock);
    callbacks.clear();
  }
  recheckPending = false;
  nextDeadline = connectionQuietUntil = 0;
  pendingSeverity.clear();
  writeUnavailable.clear();
  initialAckWritten.clear();
  clearing = false;
}
void ChannelAccess::poll() {
  if (!active || dispatching || clearing)
    return;
  QScopedValueRollback<bool> guard(dispatching, true);
  if (flushPending)
    flush();
  ca_poll();
  // Adapters share one CA context, so ca_poll() may have queued work for any of them.
  QVector<QPointer<ChannelAccess>> adapters;
  for (auto adapter : contexts)
    adapters << adapter;
  QPointer<ChannelAccess> self(this);
  for (const auto& adapter : adapters)
    if (adapter)
      adapter->dispatch();
  if (!self)
    return;
  auto now = monotonicNow();
  // Scan the channels only when an access recheck or connection deadline is
  // pending; the periodic poll otherwise costs nothing per channel.
  // Engine callbacks below may add, cancel or remove channels. Visit a
  // snapshot in channel order and revalidate each entry before using it.
  auto snapshot = [this] {
    QVector<quint64> serials;
    serials.reserve(int(channels.size()));
    for (const auto& c : channels)
      serials << c->serial;
    return serials;
  };
  if (recheckPending) {
    recheckPending = false;
    for (auto serial : snapshot()) {
      auto c = channelsBySerial.value(serial);
      if (!c || !c->recheckAccess || c->cancelled)
        continue;
      c->recheckAccess = false;
      if (c->id && ca_state(c->id) == cs_conn) {
        // Cancel invalidates haveLast; healthy recovery must use fresh IOC data.
        // Keeping this work on the channel also makes cancel/clear discard it.
        rightsChanged(c);
        if (!self)
          return;
      }
    }
  }
  // CA does not send an initial disconnect callback for a PV that never existed.
  if (nextDeadline && now >= qMax(nextDeadline, connectionQuietUntil)) {
    nextDeadline = 0;
    for (auto serial : snapshot()) {
      auto c = channelsBySerial.value(serial);
      if (!c || c->cancelled || !c->connectionDeadline || now < c->connectionDeadline)
        continue;
      c->connectionDeadline = 0;
      if (c->id && ca_state(c->id) == cs_conn)
        continue;
      if (const auto callback = c->alarm) // A copy: the callback may remove this channel.
        callback({ALARM_NSTATUS, 4, 0, -1, "0"});
      if (!self)
        return;
      if ((c = channelsBySerial.value(serial)))
        numericUnavailable(c, "PV not connected");
      if (!self)
        return;
      // A severity output still waiting for its first connection (see put()).
      if ((c = channelsBySerial.value(serial)) && pendingSeverity.contains(c->name) &&
          !writeUnavailable.contains(c->name)) {
        writeUnavailable.insert(c->name);
        if (const auto callback = error)
          callback("PV not connected or not writable: " + c->name);
        if (!self)
          return;
      }
    }
    for (auto& c : channels)
      noteDeadline(c.get());
  }
  if (self && flushPending)
    flush();
}
void ChannelAccess::readStrings(const QStringList& names,
                                std::function<void(QHash<QString, QString>)> done, int timeoutMs) {
  auto read = std::make_unique<Read>();
  read->done = std::move(done);
  read->id = ++nextRead;
  read->pending = names.size();
  for (const auto& name : names) {
    auto item = std::make_unique<ReadItem>();
    item->owner = this;
    item->read = read.get();
    item->name = name;
    // Reuse an existing connected alarm channel (never cleared except by clear())
    // so periodic Alarm Details value reads avoid opening/closing a CA channel every 2 s.
    Channel* existing = nullptr;
    for (auto* c : channelsByName.value(name))
      if (c->alarm && !c->cancelled && c->id && ca_state(c->id) == cs_conn) {
        existing = c;
        break;
      }
    if (existing) {
      item->id = existing->id;
      item->owned = false;
      item->requested = true;
      if (!ca_read_access(existing->id) ||
          ca_array_get_callback(DBR_STRING, 1, existing->id, readValue, item.get()) != ECA_NORMAL) {
        --read->pending;
        item->id = nullptr;
      }
    } else if (ca_create_channel(name.toLocal8Bit().constData(), readConnection, item.get(),
                                 CA_PRIORITY_DEFAULT, &item->id) != ECA_NORMAL) {
      --read->pending;
      item->id = nullptr;
    }
    read->items.push_back(std::move(item));
  }
  ca_flush_io();
  const auto id = read->id;
  const bool empty = !read->pending;
  reads.push_back(std::move(read));
  QTimer::singleShot(empty ? 0 : timeoutMs, this, [this, id] { finishRead(id); });
}
void ChannelAccess::finishRead(quint64 id) {
  // Completion and timeout both arrive here; only the first finishes the read.
  auto found = std::find_if(reads.begin(), reads.end(), [id](const auto& r) { return r->id == id; });
  if (found == reads.end())
    return;
  auto owned = std::move(*found);
  reads.erase(found);
  for (auto& item : owned->items)
    if (item->id && item->owned)
      ca_clear_channel(item->id);
  ca_flush_io();
  if (owned->done)
    owned->done(owned->values);
}
void ChannelAccess::readConnection(connection_handler_args a) {
  auto item = static_cast<ReadItem*>(ca_puser(a.chid));
  if (!item)
    return;
  Callback callback;
  callback.kind = Callback::ReadConnection;
  callback.item = item;
  callback.read = item->read->id;
  callback.op = a.op;
  item->owner->defer(std::move(callback));
}
void ChannelAccess::readConnected(ReadItem* item, long op) {
  if (clearing || item->requested || op != CA_OP_CONN_UP || !item->id ||
      ca_state(item->id) != cs_conn)
    return;
  // One get per item: a reconnect must not complete this field twice and
  // consume another field's pending slot. Unreadable or rejected fields
  // complete immediately instead of stalling until the read timeout.
  item->requested = true;
  if (!ca_read_access(item->id) ||
      ca_array_get_callback(DBR_STRING, 1, item->id, readValue, item) != ECA_NORMAL) {
    if (--item->read->pending == 0)
      QTimer::singleShot(0, this, [this, id = item->read->id] { finishRead(id); });
    return;
  }
  ca_flush_io();
}
void ChannelAccess::readValue(event_handler_args a) {
  auto item = static_cast<ReadItem*>(a.usr);
  if (!item)
    return;
  Callback callback;
  callback.kind = Callback::ReadValue;
  callback.item = item;
  callback.read = item->read->id;
  callback.status = a.status;
  if (a.status == ECA_NORMAL && a.dbr && a.count > 0) {
    auto value = static_cast<const char*>(a.dbr);
    callback.data = true;
    callback.text = QString::fromLocal8Bit(value, int(strnlen(value, MAX_STRING_SIZE)));
  }
  item->owner->defer(std::move(callback));
}
void ChannelAccess::readCompleted(ReadItem* item, const Callback& a) {
  if (clearing)
    return;
  auto read = item->read;
  if (a.data)
    read->values[item->name] = a.text.trimmed();
  // Channels are cleared outside their own callback.
  if (--read->pending == 0)
    QTimer::singleShot(0, this, [this, id = read->id] { finishRead(id); });
}
void ChannelAccess::noteDeadline(const Channel* c) {
  // Deadlines cleared by a connection leave this stale; poll() then rescans once.
  if (!c->cancelled && c->connectionDeadline &&
      (!nextDeadline || c->connectionDeadline < nextDeadline))
    nextDeadline = c->connectionDeadline;
}
void ChannelAccess::fd(void* data, int descriptor, int opened) {
  Q_UNUSED(data);
  if (opened)
    caDescriptors.insert(descriptor);
  else
    caDescriptors.remove(descriptor);
  for (auto self : contexts) {
    if (opened) {
      if (self != contexts.front())
        continue;
      if (self->sockets.contains(descriptor))
        continue;
      auto notifier = new QSocketNotifier(descriptor, QSocketNotifier::Read, self);
      self->sockets[descriptor] = notifier;
      connect(notifier, &QSocketNotifier::activated, self, [self] { self->poll(); });
    } else {
      auto n = self->sockets.take(descriptor);
      if (n) {
        n->setEnabled(false);
        n->deleteLater();
      }
    }
  }
}
} // namespace alh
