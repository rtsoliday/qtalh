#include "test_compat.h"
#include "core/engine.h"
#include "core/bounded_file.h"
#include "core/model.h"
#include "core/notifications.h"
#include "core/phoebus.h"
#include "services/ipc.h"
#include "services/options.h"
#include <QElapsedTimer>
#include <QFile>
#include <QRegularExpression>
#include <QSet>
#include <QTemporaryDir>
#include <QXmlStreamReader>
#include <alarm.h>
#include <cstdio>
#include <cstring>
#include <limits>
#ifndef Q_OS_WIN
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <future>
#include <sys/msg.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#endif
#if defined(Q_OS_LINUX) && !defined(_FORTIFY_SOURCE)
#define QTALH_SHORT_READ 1
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <sys/syscall.h>
#include <unistd.h>
// Simulates an NFS-style failure in this binary: while shortReadPath is set,
// the first read of that file returns a prefix and later reads fail with EIO.
static std::atomic<const char*> shortReadPath{nullptr};
static std::atomic<int> shortReadCalls{0};
extern "C" ssize_t read(int fd, void* buf, size_t n) {
  if (const char* path = shortReadPath.load()) {
    char link[64], target[4096];
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    const ssize_t size = readlink(link, target, sizeof target - 1);
    if (size > 0 && (target[size] = 0, strcmp(target, path) == 0)) {
      if (shortReadCalls++ > 0) {
        errno = EIO;
        return -1;
      }
      n = std::min<size_t>(n, 16);
    }
  }
  return syscall(SYS_read, fd, buf, n);
}
#endif
using namespace alh;
struct FakePv : PvService {
  struct Write {
    QString name;
    double value;
    WriteKind kind;
  };
  QVector<Write> writes;
  bool writable = true;
  QSet<QString> unwritable;
  QSet<QString> pending; // Reconnected PVs whose current alarm has not arrived.
  QStringList cancelled;
  QHash<QString, std::function<void(Event)>> alarms;
  QHash<QString, std::function<void(double)>> numbers;
  QSet<QString> connected; // PVs that last sent a value, for real NaN values.
  bool hasNumber(const QString& n, const void* = nullptr) const override { return connected.contains(n); }
  void monitor(const QString& n, std::function<void(Event)> f, const void* = nullptr) override {
    alarms[n] = f;
  }
  void text(const QString& n, std::function<void(QString)> f) override {
    alarms[n] = [f](Event event) { f(event.value); };
  }
  void number(const QString& n, std::function<void(double)> f, const void* = nullptr) override {
    numbers[n] = f;
  }
  void cancelNumbers(const void*) override {}
  void prepare(const QString&) override {}
  bool canWrite(const QString& n) const override {
    return writable && !unwritable.contains(n);
  }
  bool put(const QString& n, double v, WriteKind k = WriteKind::Value) override {
    writes.push_back({n, v, k});
    return writable && !unwritable.contains(n);
  }
  bool updatePending(const QString& n, const void* = nullptr) const override {
    return pending.contains(n);
  }
  void cancel(const QString& n, const void* = nullptr) override {
    cancelled << n;
    alarms.remove(n);
  }
  void clear() override {
    alarms.clear();
    numbers.clear();
  }
};
struct TrackedForcePv : FakePv {
  struct Input { QString name; const void* owner; std::function<void(double)> callback; };
  QVector<Input> inputs;
  int added = 0, removed = 0;
  void number(const QString& name, std::function<void(double)> callback, const void* owner) override {
    inputs.push_back({name, owner, std::move(callback)}); ++added;
  }
  void cancelNumbers(const void* owner) override {
    for (int i = inputs.size() - 1; i >= 0; --i)
      if (inputs[i].owner == owner) { inputs.removeAt(i); ++removed; }
  }
  void send(const QString& name, double value) {
    const auto callbacks = inputs;
    for (const auto& input : callbacks) if (input.name == name) input.callback(value);
  }
  void clear() override { inputs.clear(); FakePv::clear(); }
};
class CoreTests : public QObject {
  Q_OBJECT
private slots:

  void snapshotMetadataTracksDocumentChanges() {
    auto d = parseConfig("GROUP NULL root\nGROUP root first\nCHANNEL first pv\n"
                         "GROUP root second\nCHANNEL second pv\n");
    Engine e(d);
    auto n = d.channels()[0], other = d.channels()[1];
    auto first = n->parent, second = other->parent;
    auto verify = [&](Node* node) {
      const auto update = e.channelUpdate(node);
      QCOMPARE(update.identity, Engine::nodeIdentity(node));
      QCOMPARE(update.path, Engine::channelPath(node));
      QCOMPARE(update.pv, node->name);
      QStringList ancestors;
      for (auto p = node; p; p = p->parent) ancestors << Engine::nodeIdentity(p);
      QCOMPARE(update.ancestors, ancestors);
    };
    verify(n); verify(other);
    auto retained = e.channelUpdate(n);
    QVERIFY(retained.identity != e.channelUpdate(other).identity);
    // Escaping and lengths must remain correct when any ancestor is renamed.
    d.root->name = QString::fromUtf8("root/\\é");
    verify(n); verify(other);
    first->name = "renamed/group";
    verify(n);
    n->name = "new\\pv/value";
    verify(n);
    // Same Node address, new parent: metadata must follow the new ancestry.
    auto moved = first->children.front();
    first->children.clear(); second->children.push_back(moved); n->parent = second;
    verify(n);
    second->name = "destination";
    verify(n); verify(other);
    // Changing the node kind also changes the identity encoding.
    n->group = true; verify(n); n->group = false; verify(n);
    QCOMPARE(retained.path, QString("/root/first/pv"));
    QCOMPARE(retained.identity, QString("G4:rootG5:firstC2:pv"));
    QCOMPARE(retained.ancestors, QStringList({"G4:rootG5:firstC2:pv", "G4:rootG5:first", "G4:root"}));
    // Returned implicitly shared values are independent of future snapshots.
    auto changedCopy = e.channelUpdate(n); changedCopy.ancestors.clear(); changedCopy.path = "changed";
    verify(n);
  }
  void snapshotMetadataPreservesEventState() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n");
    Engine e(d); auto n = d.channels()[0]; qint64 wall = 10000;
    e.now = [&] { return wall; };
    e.event(n, {0, 0, 0, 1, "initial"});
    QVector<AlarmObservation> observations;
    QVector<ChannelUpdate> compatibility;
    e.channelUpdated = [&](const ChannelUpdate& u) { compatibility << u; };
    auto observer = e.observe([&](const AlarmObservation& o) { observations << o; });
    for (int i = 0; i < 100; ++i) {
      ++wall;
      const int severity = i % 2 ? 0 : 2;
      e.event(n, {severity ? 3 : 0, severity, severity, 1, QString::number(i)});
      QCOMPARE(observations.size(), i + 1);
      QCOMPARE(compatibility.size(), i + 1);
      const auto& o = observations.last();
      QCOMPARE(o.cause, ObservationCause::Processed);
      QCOMPARE(o.before.severity, i ? (i % 2 ? 2 : 0) : 0);
      QCOMPARE(o.before.value, i ? QString::number(i - 1) : QString("initial"));
      QCOMPARE(o.after.severity, severity);
      QCOMPARE(o.after.status, severity ? 3 : 0);
      QCOMPARE(o.after.value, QString::number(i));
      QCOMPARE(o.after.observedAt, wall);
      QCOMPARE(o.before.observedAt, wall);
      QCOMPARE(compatibility.last().value, o.after.value);
      QVERIFY(o.after.initialized && o.after.available);
      QVERIFY(!o.after.suppressed);
    }
    e.acknowledge(n);
    QCOMPARE(observations.last().after.unack, 0);
    e.shelve(n, 1, "maintenance", "tester");
    QVERIFY(observations.last().after.shelved && observations.last().after.suppressed);
    e.unshelve(n);
    QVERIFY(!observations.last().after.shelved);
    e.setMask(n, Mask::parse("D"));
    QVERIFY(observations.last().after.disabled && observations.last().after.suppressed);
    e.setMask(n, Mask::parse("-"));
    QVERIFY(!observations.last().after.disabled);
    // Previously retained observations must not acquire the latest dynamic state.
    QCOMPARE(observations.first().after.value, QString("0"));
    QCOMPARE(observations.first().after.severity, 2);
    QVERIFY(!observations.first().after.shelved);
  }

  void duplicatePvManualRequestSupersedesForce_data() {
    QTest::addColumn<QString>("request");
    QTest::addColumn<QString>("first"); QTest::addColumn<QString>("second");
    for (const auto action : {"success", "failure", "no-op"})
      for (const auto first : {"shared", "shared.VAL"})
        for (const auto second : {"shared", "shared.VAL", "shared.DESC"})
          QTest::newRow(qPrintable(QString("%1-%2-%3").arg(action, first, second)))
              << QString(action) << QString(first) << QString(second);
  }
  void duplicatePvManualRequestSupersedesForce() {
    QFETCH(QString, request); QFETCH(QString, first); QFETCH(QString, second);
    auto d = parseConfig("GROUP NULL root\nCHANNEL root " + first + "\nCHANNEL root " + second + "\n");
    FakePv pv; Engine e(d, {true}, &pv);
    auto a = d.channels()[0], b = d.channels()[1];
    e.event(a, {}); e.event(b, {});
    pv.writable = false;
    e.setMask(a, Mask::parse("T"), true);
    if (request == "success") {
      pv.writable = true;
      e.setMask(b, Mask::parse("T"));
      e.setMask(b, Mask::parse("-"));
      QCOMPARE(pv.writes.last().value, 1.0);
    } else {
      e.setMask(b, Mask::parse(request == "failure" ? "T" : "-"));
    }
    QVERIFY(!e.state(b).mask[AckT]);
    pv.writes.clear(); pv.writable = true; e.tick();
    QVERIFY(pv.writes.isEmpty()); // The other row's old force must never reappear.
    QVERIFY(!e.state(a).mask[AckT]);
    if (request == "failure") {
      e.setMask(b, Mask::parse("T")); // A failed manual request still needs explicit retry.
      QCOMPARE(pv.writes.size(), 1); QCOMPARE(pv.writes[0].value, 0.0);
    }
  }
  void recordFieldForceOwnership() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root shared\nCHANNEL root shared.VAL\nCHANNEL root other.VAL\n");
    FakePv pv; pv.writable = false; Engine e(d, {true}, &pv);
    auto a = d.channels()[0], b = d.channels()[1], other = d.channels()[2];
    e.setMask(a, Mask::parse("-"), true);
    e.setMask(b, Mask::parse("T"), true);
    e.setMask(other, Mask::parse("-"), true);
    e.setForceDisabled(a, true); // The superseded source no longer owns the shared request.
    pv.writes.clear(); pv.writable = true; e.tick();
    QCOMPARE(pv.writes.size(), 2);
    QCOMPARE(pv.writes[0].name, b->name); QCOMPARE(pv.writes[0].value, 0.0);
    QCOMPARE(pv.writes[1].name, other->name); QCOMPARE(pv.writes[1].value, 1.0);
    QVERIFY(e.state(b).mask[AckT]); QVERIFY(!e.state(a).mask[AckT]);
  }
  void pvaNamesWithDotsHaveIndependentAckT_data() {
    QTest::addColumn<bool>("manual");
    QTest::newRow("automatic") << false;
    QTest::newRow("unrelated-manual-request") << true;
  }
  void pvaNamesWithDotsHaveIndependentAckT() {
    QFETCH(bool, manual);
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pva://device.temperature\n"
                         "CHANNEL root pva://device.pressure\n");
    FakePv pv; pv.writable = false; Engine e(d, {true}, &pv);
    auto a = d.channels()[0], b = d.channels()[1];
    e.event(a, {}); e.event(b, {});
    e.setMask(a, Mask::parse("T"), true);
    e.setMask(b, Mask::parse(manual ? "-" : "T"), !manual);
    pv.writes.clear(); pv.writable = true; e.tick();
    QCOMPARE(pv.writes.size(), manual ? 1 : 2);
    QCOMPARE(pv.writes[0].name, a->name);
    QVERIFY(e.state(a).mask[AckT]);
    if (!manual) {
      QCOMPARE(pv.writes[1].name, b->name);
      QVERIFY(e.state(b).mask[AckT]);
    }
  }
  void duplicatePvForceOwnership() {
    for (bool edit : {false, true}) {
      auto d = parseConfig("GROUP NULL root\nCHANNEL root shared\nCHANNEL root shared\n");
      FakePv pv; pv.writable = false; Engine e(d, {true}, &pv);
      auto a = d.channels()[0], b = d.channels()[1];
      e.setMask(a, Mask::parse("-"), true);
      e.setMask(b, Mask::parse("T"), true);
      if (edit) e.configureForce(a, {{"FORCEPV", "replacement D 1 0"}}, false);
      else e.setForceDisabled(a, true);
      pv.writes.clear(); pv.writable = true; e.tick();
      QCOMPARE(pv.writes.size(), 1); QCOMPARE(pv.writes[0].value, 0.0);
      QVERIFY(e.state(b).mask[AckT]);
      // Let the IOC confirm both rows, then change it externally. No replay.
      e.event(a, {0, 0, 0, 0, "0"}); e.event(b, {0, 0, 0, 0, "0"});
      e.event(a, {}); e.event(b, {}); e.tick();
      QCOMPARE(pv.writes.size(), 1);
      QVERIFY(!e.state(a).mask[AckT]); QVERIFY(!e.state(b).mask[AckT]);
    }
  }
  void duplicatePvDeferredGroupReset() {
    for (bool saved : {false, true}) for (bool cancelled : {false, true}) {
      const QString cancel = cancelled ? "C" : "";
      auto d = parseConfig("GROUP NULL root\nGROUP root branch\nCHANNEL branch shared " + cancel +
          "T\nCHANNEL root shared " + cancel + "\nCHANNEL root separate " + cancel + "T\n");
      if (saved) d = parseConfig(writeConfig(d));
      FakePv pv; pv.writable = false; Engine e(d, {true}, &pv);
      e.resetMask(d.root.get(), true);
      pv.writes.clear(); pv.writable = true; e.tick();
      // Direct channels precede the subgroup, which supplies shared's final bit.
      QCOMPARE(pv.writes.size(), 2);
      QCOMPARE(pv.writes[0].name, QString("separate"));
      QCOMPARE(pv.writes[1].name, QString("shared"));
      QCOMPARE(pv.writes[0].value, 0.0); QCOMPARE(pv.writes[1].value, 0.0);
    }
  }
  void deferredAckTRetryHonorsNewRequestsDuringCallbacks() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root first\nCHANNEL root second\n");
    FakePv pv; pv.writable = false; Engine e(d, {true}, &pv);
    auto a = d.channels()[0], b = d.channels()[1];
    e.event(a, {}); e.event(b, {});
    e.setMask(d.root.get(), Mask::parse("T"), true);
    bool replaced = false;
    e.operation = [&](Node* n, const QString& message, OperationKind) {
      if (n == a && message == "Applied deferred force ACKT setting") {
        replaced = true;
        e.setMask(b, Mask::parse("-")); // Supersede the next snapshotted request.
      }
    };
    pv.writes.clear(); pv.writable = true; e.tick();
    QVERIFY(replaced); QCOMPARE(pv.writes.size(), 1);
    QCOMPARE(pv.writes[0].name, QString("first"));
    QVERIFY(!e.state(b).mask[AckT]);
  }

  void calculationAssignmentsKeepObservedInputsSeparate() {
    for (bool group : {false, true}) for (bool global : {false, true}) {
      const QString force = "$FORCEPV CALC D 1 0\n$FORCEPV_CALC A:=A+1;B:=B+1;B%2\n"
                            "$FORCEPV_CALC_A source\n$FORCEPV_CALC_C other\n$FORCEPV_CALC_D 10\n";
      auto d = parseConfig("GROUP NULL root\n" + (group ? force : QString()) +
          "CHANNEL root pv\n" + (group ? QString() : force));
      FakePv pv; Engine e(d, {global}, &pv); e.start();
      auto n = d.channels()[0], target = group ? d.root.get() : n;
      pv.numbers["source"](5); QCOMPARE(e.state(target).forceCurrent, -999.0);
      pv.numbers["other"](8); QVERIFY(e.state(n).mask[Disable]); // A=6, B=1.
      pv.numbers["source"](5); QVERIFY(e.state(n).mask[Disable]); // Duplicate, not A=6.
      e.configureForce(target, target->directives, false);
      pv.numbers["source"](6); QVERIFY(!e.state(n).mask[Disable]); // Real change, B=2.
      pv.numbers["source"](6); QVERIFY(!e.state(n).mask[Disable]);
      pv.numbers["other"](9); QVERIFY(e.state(n).mask[Disable]); // B=3, retain/increment A=8.
      auto edited = target->directives;
      for (auto& directive : edited)
        if (directive.key == "FORCEPV_CALC") directive.value = "A+D";
      e.configureForce(target, edited, false);
      QCOMPARE(e.state(target).forceCurrent, 18.0); // Do not reload A=6 on expression edits.
      pv.numbers["source"](6); QCOMPARE(e.state(target).forceCurrent, 18.0);
      pv.numbers["source"](std::numeric_limits<double>::quiet_NaN());
      pv.numbers["source"](6); QCOMPARE(e.state(target).forceCurrent, 16.0); // Recovery is fresh.
      pv.numbers["source"](6); QCOMPARE(e.state(target).forceCurrent, 16.0);
    }
  }

  void calculationRecoversNonfiniteWorkspace_data() {
    QTest::addColumn<QString>("nonfinite");
    QTest::newRow("nan") << "SQRT(-1)";
    QTest::newRow("infinity") << "EXP(1000)";
  }
  void calculationRecoversNonfiniteWorkspace() {
    QFETCH(QString, nonfinite);
    for (bool group : {false, true}) for (bool global : {false, true})
      for (bool nonfiniteResult : {false, true}) {
        const QString force = "$FORCEPV CALC D 1 0\n$FORCEPV_CALC B:=A?" + nonfinite +
            ":0;" + (nonfiniteResult ? "B" : "A") + "\n$FORCEPV_CALC_A source\n"
            "$FORCEPV_CALC_C other\n";
        auto d = parseConfig("GROUP NULL root\n" + (group ? force : QString()) +
            "CHANNEL root pv\n" + (group ? QString() : force));
        FakePv pv; Engine e(d, {global}, &pv); e.start();
        auto n = d.channels()[0], target = group ? d.root.get() : n;
        pv.numbers["source"](1);
        QCOMPARE(e.state(target).forceCurrent, -999.0); // Await all named inputs.
        pv.numbers["other"](7);
        if (nonfiniteResult) {
          QVERIFY(!std::isfinite(e.state(target).forceCurrent));
          QVERIFY(!e.state(n).mask[Disable]); // Never force from a NaN/Inf result.
          e.setMask(n, Mask::parse("D"));
        } else {
          QCOMPARE(e.state(target).forceCurrent, 1.0);
          QVERIFY(e.state(n).mask[Disable]);
        }
        // External input outages must still block evaluation and cached replay.
        pv.numbers["other"](std::numeric_limits<double>::quiet_NaN());
        pv.numbers["source"](0);
        QVERIFY(e.state(n).mask[Disable]);
        pv.numbers["other"](7);
        QCOMPARE(e.state(target).forceCurrent, 0.0);
        QVERIFY(!e.state(n).mask[Disable]); // Re-evaluation repairs B and resets.
      }
  }

  void nanForceValueReleasesMask_data() {
    QTest::addColumn<bool>("calc"); QTest::addColumn<QString>("reset");
    QTest::newRow("scalar-ne") << false << "NE";
    QTest::newRow("scalar-number") << false << "0";
    QTest::newRow("calc-ne") << true << "NE";
  }
  void nanForceValueReleasesMask() {
    // ALH compares a NaN from the PV like any other value: it differs from the
    // force value, which releases an NE mask. A disconnected PV has no value.
    QFETCH(bool, calc); QFETCH(QString, reset);
    const auto nan = std::numeric_limits<double>::quiet_NaN();
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$FORCEPV " + QString(calc ? "CALC" : "source") +
                         " D 1 " + reset + '\n' +
                         (calc ? "$FORCEPV_CALC A\n$FORCEPV_CALC_A source\n" : ""));
    FakePv pv; Engine e(d, {}, &pv); e.start(); auto n = d.channels()[0];
    pv.connected << "source";
    pv.numbers["source"](1); QVERIFY(e.state(n).mask[Disable]);
    pv.connected.clear();
    pv.numbers["source"](nan); QVERIFY(e.state(n).mask[Disable]);
    pv.connected << "source";
    pv.numbers["source"](1); QVERIFY(e.state(n).mask[Disable]);
    pv.numbers["source"](nan); QCOMPARE(e.state(n).mask[Disable], reset != "NE");
    pv.numbers["source"](1); QVERIFY(e.state(n).mask[Disable]);
  }
  void countFilterUsesWholeSeconds_data() {
    QTest::addColumn<int>("phase"); QTest::addColumn<int>("span"); QTest::addColumn<bool>("reported");
    QTest::newRow("5.3 s within 5 whole seconds") << 0 << 5300 << true;
    QTest::newRow("5.3 s across 6 whole seconds") << 800 << 5300 << false;
    QTest::newRow("5.9 s within 5 whole seconds") << 50 << 5900 << true;
    QTest::newRow("6 s") << 0 << 6000 << false;
    QTest::newRow("5 s") << 999 << 5000 << true;
  }
  void countFilterUsesWholeSeconds() {
    QFETCH(int, phase); QFETCH(int, span); QFETCH(bool, reported);
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$ALARMCOUNTFILTER 1 5\n");
    Engine e(d); auto n = d.channels()[0];
    // The monotonic clock is not aligned with wall-clock seconds.
    const qint64 start = 1000000 + phase; qint64 time = start;
    e.now = [&] { return time; }; e.monotonicNow = [&] { return time - 777123; };
    e.event(n, {});
    // Two edges fill a "1 5" filter; the third is compared with the first.
    e.event(n, {3, 2, 2, 1, "pulse"});
    time = start + 200; e.event(n, {0, 0, 2, 1, "clear"});
    QCOMPARE(e.state(n).unack, 0);
    time = start + span; e.event(n, {3, 2, 2, 1, "pulse"});
    QCOMPARE(e.state(n).unack, reported ? 2 : 0);
  }
  void emptyAliasIsIgnored() {
    const QString text = "GROUP NULL root\n$ALIAS\nCHANNEL root pv\n$ALIAS \n$COMMAND run\nCHANNEL root named\n$ALIAS Name\n";
    auto d = parseConfig(text);
    QCOMPARE(d.root->label(), QString("root"));
    QCOMPARE(d.channels()[0]->label(), QString("pv"));
    QCOMPARE(d.channels()[0]->option("COMMAND"), QString("run"));
    QCOMPARE(d.channels()[1]->label(), QString("Name"));
    QCOMPARE(d.warnings.size(), 2);
    QVERIFY2(d.warnings[1].startsWith("Line 4: $ALIAS has no text"), qPrintable(d.warnings[1]));
    // Saving keeps the lines, and the result still loads.
    const auto saved = parseConfig(writeCheckedConfig(d, ConfigText::Edit));
    QCOMPARE(saved.channels()[0]->label(), QString("pv"));
    QCOMPARE(saved.channels()[0]->option("COMMAND"), QString("run"));
  }

  void forceApplyPreservesStatefulCalculation() {
    for (bool group : {false, true}) for (bool global : {false, true}) {
      const QString force = "$FORCEPV CALC D 1 0\n$FORCEPV_CALC B:=B+1;B<2\n"
                            "$FORCEPV_CALC_A source\n";
      auto d = parseConfig("GROUP NULL root\n" + (group ? force : QString()) +
          "CHANNEL root pv\n$SEVRPV output\n$SEVRCOMMAND UP_ANY up\n"
          "$SEVRCOMMAND DOWN_ANY down\n" + (group ? QString() : force));
      auto n = d.channels()[0], target = group ? d.root.get() : n;
      TrackedForcePv pv; Engine e(d, {global}, &pv); e.start();
      e.event(n, {3, 2, 2, 1, "alarm"});
      pv.send("source", 1); QVERIFY(e.state(n).mask[Disable]);
      pv.send("source", 2); QVERIFY(!e.state(n).mask[Disable]);
      int logs = 0, commands = 0, operations = 0;
      e.alarmLog = [&](Node*, const State&, qint64) { ++logs; };
      e.command = [&](const QString&) { ++commands; };
      e.operation = [&](Node*, const QString&, OperationKind) { ++operations; };
      pv.writes.clear(); const auto history = e.history;
      // Passing the node's own vector must also be safe.
      e.configureForce(target, target->directives, false);
      auto reordered = target->directives;
      std::reverse(reordered.begin(), reordered.end());
      e.configureForce(target, reordered, false); // Editor order need not match the file.
      pv.send("source", 2);
      QVERIFY(!e.state(n).mask[Disable]); QCOMPARE(pv.added, 1); QCOMPARE(pv.removed, 0);
      QCOMPARE(logs, 0); QCOMPARE(commands, 0); QCOMPARE(operations, 0);
      QVERIFY(pv.writes.isEmpty()); QCOMPARE(e.history, history);
      // Settings-only edits use the cached result, with no extra B increment.
      e.setForceDisabled(target, true); e.setForceDisabled(target, false);
      auto changed = target->directives;
      for (auto& directive : changed) if (directive.key == "FORCEPV_CALC") directive.value = "B";
      e.configureForce(target, changed, false);
      QCOMPARE(e.state(target).forceCurrent, 2.0);
      QCOMPARE(pv.added, 1); QCOMPARE(pv.removed, 0);
    }
  }
  void forceEditsRetainInputsAndRejectStaleCallbacks() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$FORCEPV CALC D 2 NE\n"
        "$FORCEPV_CALC B:=B+1;B\n$FORCEPV_CALC_A source\n$FORCEPV_CALC_C other\n");
    auto n = d.channels()[0]; TrackedForcePv pv; Engine e(d, {}, &pv); e.start();
    auto oldCallback = pv.inputs[0].callback;
    pv.send("source", 1); QCOMPARE(e.state(n).forceCurrent, -999.0);
    pv.send("other", 9); QCOMPARE(e.state(n).forceCurrent, 1.0);
    pv.send("source", 2); QCOMPARE(e.state(n).forceCurrent, 2.0);
    QVERIFY(e.state(n).mask[Disable]);
    auto changed = n->directives;
    for (auto& directive : changed) if (directive.key == "FORCEPV") directive.value = "CALC A 2 NE";
    e.configureForce(n, changed, false);
    QCOMPARE(e.state(n).forceCurrent, 2.0); QVERIFY(e.state(n).mask[Ack]);
    QVERIFY(!e.state(n).mask[Disable]); QCOMPARE(pv.added, 2); QCOMPARE(pv.removed, 0);
    for (auto& directive : changed) if (directive.key == "FORCEPV_CALC_A") directive.value = "replacement";
    e.configureForce(n, changed, false);
    QCOMPARE(pv.added, 3); QCOMPARE(pv.removed, 1);
    oldCallback(88); QCOMPARE(e.state(n).forceCurrent, -999.0);
    pv.send("replacement", 4); QCOMPARE(e.state(n).forceCurrent, 3.0); // B and C survived.
    QVERIFY(!e.state(n).mask[Ack]);
    pv.send("other", 9); QCOMPARE(e.state(n).forceCurrent, 3.0);
    pv.send("other", std::numeric_limits<double>::quiet_NaN());
    for (auto& directive : changed) if (directive.key == "FORCEPV") directive.value = "CALC D 4 NE";
    e.configureForce(n, changed, false);
    QVERIFY(!e.state(n).mask[Disable]);
    pv.send("replacement", 5); QVERIFY(!e.state(n).mask[Disable]);
    pv.send("other", 9); QCOMPARE(e.state(n).forceCurrent, 4.0);
    QVERIFY(e.state(n).mask[Disable]);
    for (auto& directive : changed) if (directive.key == "FORCEPV_CALC") directive.value = "B:=B+10;B";
    e.configureForce(n, changed, false); QCOMPARE(e.state(n).forceCurrent, 14.0);
    QCOMPARE(pv.added, 3); QCOMPARE(pv.removed, 1);
    for (auto& directive : changed) if (directive.key == "FORCEPV_CALC_C") directive.value = "7";
    e.configureForce(n, changed, false); QCOMPARE(e.state(n).forceCurrent, 24.0);
    QCOMPARE(pv.added, 3); QCOMPARE(pv.removed, 2);
    auto lastCallback = pv.inputs[0].callback;
    e.stop(); lastCallback(100); QCOMPARE(e.state(n).forceCurrent, 24.0);
    QVERIFY(pv.inputs.isEmpty());
  }
  void forceInvalidExpressionRecovery() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n");
    auto n = d.channels()[0]; TrackedForcePv pv; Engine e(d, {}, &pv); e.start();
    int errors = 0; e.error = [&](const QString&) { ++errors; };
    QVector<Directive> changed{{"FORCEPV", "CALC D 2 NE"},
        {"FORCEPV_CALC", "("}, {"FORCEPV_CALC_A", "source"}};
    e.configureForce(n, changed, false); QCOMPARE(errors, 1);
    pv.send("source", 1); QCOMPARE(e.state(n).forceCurrent, -999.0);
    changed[1].value = "B:=B+1;B";
    e.configureForce(n, changed, false); QCOMPARE(e.state(n).forceCurrent, 1.0);
    changed[1].value = "(";
    e.configureForce(n, changed, false); QCOMPARE(errors, 2);
    pv.send("source", 2); QCOMPARE(e.state(n).forceCurrent, -999.0);
    changed[1].value = "B:=B+1;B";
    e.configureForce(n, changed, false); QCOMPARE(e.state(n).forceCurrent, 2.0);
    QVERIFY(e.state(n).mask[Disable]);
    QCOMPARE(pv.added, 1); QCOMPARE(pv.removed, 0);
  }
  void forceEnableWaitsForRecovery() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$FORCEPV gate D 1 NE\n");
    auto n = d.channels()[0]; TrackedForcePv pv; Engine e(d, {}, &pv); e.start();
    pv.send("gate", 1); QVERIFY(e.state(n).mask[Disable]);
    e.configureForce(n, n->directives, true);
    e.resetMask(n); QVERIFY(!e.state(n).mask[Disable]);
    pv.send("gate", std::numeric_limits<double>::quiet_NaN());
    e.configureForce(n, n->directives, false);
    QVERIFY(!e.state(n).mask[Disable]);
    pv.send("gate", 1); QVERIFY(e.state(n).mask[Disable]);
    QCOMPARE(pv.added, 1); QCOMPARE(pv.removed, 0);
  }
  void forceUnchangedApplyRetainsDeferredAckT() {
    auto d = parseConfig("GROUP NULL root\n$FORCEPV CALC T 1 NE\n$FORCEPV_CALC 1\nCHANNEL root pv\n");
    FakePv pv; pv.writable = false; Engine e(d, {true}, &pv); e.start();
    const int attempts = pv.writes.size(); QVERIFY(attempts > 0);
    e.configureForce(d.root.get(), d.root->directives, false);
    QCOMPARE(pv.writes.size(), attempts);
    pv.writable = true; e.tick(); QCOMPARE(pv.writes.size(), attempts + 1);
    QVERIFY(e.state(d.channels()[0]).mask[AckT]);
  }
  void filteredTransientRecovery() {
    for (bool global : {false, true}) for (int count : {-1, 0, 1})
      for (int status : {int(ALARM_NSTATUS), ALARM_NSTATUS + 1, ALARM_NSTATUS + 2}) {
        auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$ALARMCOUNTFILTER " +
            QString::number(count) + " 10\n$SEVRPV severity\n"
            "$SEVRCOMMAND UP_ANY up\n$SEVRCOMMAND DOWN_ANY down\n");
        FakePv pv; Engine e(d, {global}, &pv); auto n = d.channels()[0];
        qint64 time = 1000; e.now = e.monotonicNow = [&] { return time; };
        e.event(n, {3, 2, 2, 1, "alarm"});
        e.event(n, {0, 0, 2, 1, "clear"});
        time += 10000; e.tick();
        QCOMPARE(e.state(n).severity, 0); QCOMPARE(e.state(n).unack, 2);
        QVERIFY(e.channelUpdate(n).available);
        const auto history = e.history;
        int logs = 0, commands = 0, changes = 0;
        e.alarmLog = [&](Node*, const State&, qint64) { ++logs; };
        e.command = [&](QString) { ++commands; };
        e.changed = [&] { ++changes; };
        QVector<AlarmObservation> observations;
        auto observer = e.observe([&](const AlarmObservation& o) { observations << o; });
        pv.writes.clear();
        e.event(n, {status, 4, 0, -1, "error"});
        QVERIFY(!e.channelUpdate(n).available);
        time += 100;
        e.event(n, {0, 0, 2, 1, "recovered"});
        QVERIFY(e.channelUpdate(n).available);
        QCOMPARE(e.state(n).value, QString("recovered"));
        QCOMPARE(e.state(n).filterUntil, qint64(0));
        QCOMPARE(e.state(n).unack, 2);
        QCOMPARE(observations.size(), 2);
        QVERIFY(!observations.last().before.available);
        QVERIFY(observations.last().after.available);
        QCOMPARE(observations.last().cause, ObservationCause::Processed);
        QVERIFY(changes > 0);
        e.event(n, {0, 0, 2, 1, "updated"});
        QCOMPARE(e.state(n).value, QString("updated"));
        time += 20000; e.tick();
        QVERIFY(e.channelUpdate(n).available);
        QCOMPARE(e.state(n).severity, 0); QCOMPARE(e.state(n).unack, 2);
        QCOMPARE(e.history, history); QCOMPARE(logs, 0); QCOMPARE(commands, 0);
        QVERIFY(pv.writes.isEmpty());
      }
  }
  void filteredPulseStillSuppressesTransient() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$ALARMCOUNTFILTER 0 10\n");
    Engine e(d, {true}); auto n = d.channels()[0];
    qint64 time = 1000; e.now = e.monotonicNow = [&] { return time; };
    e.event(n, {});
    e.event(n, {3, 2, 2, 1, "short alarm"});
    time += 100; e.event(n, {0, 0, 2, 1, "clear"});
    QCOMPARE(e.state(n).value, QString("clear"));
    time += 20000; e.tick();
    QCOMPARE(e.state(n).severity, 0); QCOMPARE(e.state(n).unack, 0);
    QVERIFY(!e.audible());
  }
  void calculationIgnoresDuplicateInputs() {
    for (bool group : {false, true}) {
      const QString force = "$FORCEPV CALC D 1 0\n$FORCEPV_CALC B:=B+1;B%2\n"
                            "$FORCEPV_CALC_A source\n$FORCEPV_CALC_C other\n";
      auto d = parseConfig("GROUP NULL root\n" + (group ? force : QString()) +
          "CHANNEL root pv\n" + (group ? QString() : force));
      FakePv pv; Engine e(d, {}, &pv); auto n = d.channels()[0];
      e.start();
      pv.numbers["source"](5);
      QVERIFY(!e.state(n).mask[Disable]); // Wait for every named input.
      pv.numbers["other"](8);
      QVERIFY(e.state(n).mask[Disable]); // B=1.
      pv.numbers["source"](5);
      QVERIFY(e.state(n).mask[Disable]); // Duplicate callbacks must not advance B.
      pv.numbers["other"](8);
      QVERIFY(e.state(n).mask[Disable]);
      pv.numbers["source"](6);
      QVERIFY(!e.state(n).mask[Disable]); // B=2.
      const auto unavailable = std::numeric_limits<double>::quiet_NaN();
      pv.numbers["source"](unavailable); pv.numbers["other"](unavailable);
      pv.numbers["source"](6);
      QVERIFY(!e.state(n).mask[Disable]); // Still waiting for the other input.
      pv.numbers["other"](8);
      QVERIFY(e.state(n).mask[Disable]); // Same values after a gap must evaluate: B=3.
      pv.numbers["source"](6); pv.numbers["other"](8);
      QVERIFY(e.state(n).mask[Disable]);
    }
  }

  void globalCommunicationErrors() {
    for (int status : {int(ALARM_NSTATUS), ALARM_NSTATUS + 1, ALARM_NSTATUS + 2}) {
      auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$ACKPV ack 7\n");
      FakePv pv; Engine e(d, {true}, &pv); auto n = d.channels()[0];
      int accepted = 0; e.acknowledgement = [&](Node*) { ++accepted; };
      e.event(n, {3, 2, 2, 1, "major"});
      e.event(n, {status, 4, 0, -1, "0"});
      QCOMPARE(e.state(n).unack, 4); QCOMPARE(e.state(d.root.get()).unack, 4);
      QCOMPARE(e.state(n).observedAcks, 2); QVERIFY(e.audible());
      QVERIFY(!e.channelUpdate(n).available);
      e.acknowledge(d.root.get()); // A local error acknowledgement never writes ACKS=4.
      QCOMPARE(e.state(n).unack, 2); QCOMPARE(accepted, 0); QVERIFY(pv.writes.isEmpty());
      e.event(n, {status, 4, 0, -1, "0"});
      QCOMPARE(e.state(n).unack, 2); // Repeated callbacks do not relatch the same error.
      e.event(n, {3, 2, 2, 1, "major"});
      e.event(n, {status, 4, 0, -1, "0"});
      QCOMPARE(e.state(n).unack, 4); // A new outage does relatch it.
      e.event(n, {3, 2, 2, 1, "major"});
      QCOMPARE(e.state(n).unack, 4); // Preserve a transient error with ACKT enabled.
      e.acknowledge(n);
      QCOMPARE(e.presentation(n).unack, 2);
      QCOMPARE(accepted, 0);
      QVERIFY(pv.writes.isEmpty());
      e.acknowledge(n);
      QCOMPARE(pv.writes.size(), 2); QCOMPARE(pv.writes[0].value, 2.0);
      QCOMPARE(pv.writes[1].name, QString("ack")); QCOMPARE(accepted, 1);
      QCOMPARE(e.state(n).unack, 2); // IOC confirmation is still required.
      e.event(n, {3, 2, 0, 1, "major"});
      QCOMPARE(e.state(n).unack, 0); QVERIFY(!e.audible());
    }
  }
  void globalIndividualAckRequiresVisibleLatch() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root hidden --A--\n$ACKPV out 7\n"
                         "CHANNEL root visible\n$ACKPV out 8\n");
    FakePv pv;
    Engine e(d, {true}, &pv);
    for (auto n : d.channels()) {
      e.event(n, {3, 2, 2, 1, "major"});
      QCOMPARE(e.state(n).unack, 2);
      e.acknowledge(n);
    }
    QCOMPARE(pv.writes.size(), 2);
    QCOMPARE(pv.writes[0].name, QString("visible"));
    QCOMPARE(pv.writes[1].value, 8.0);
  }
  void globalCommunicationErrorMasksAndRecovery() {
    for (bool noAckT : {false, true}) for (bool passive : {false, true}) {
      auto d = parseConfig("GROUP NULL root\nCHANNEL root missing " + QString(noAckT ? "T" : "-") + "\n");
      FakePv pv; Engine e(d, {true, passive}, &pv); auto n = d.channels()[0];
      e.event(n, {ALARM_NSTATUS, 4, 0, -1, "0"});
      QCOMPARE(e.state(n).unack, 4); QVERIFY(e.audible());
      e.acknowledge(n); QCOMPARE(e.state(n).unack, passive ? 4 : 0);
      QVERIFY(pv.writes.isEmpty());
      e.event(n, {0, 0, 0, !noAckT, "0"});
      e.event(n, {ALARM_NSTATUS, 4, 0, -1, "0"});
      e.setMask(n, Mask::parse(noAckT ? "DT" : "D")); QVERIFY(!e.audible());
      e.resetMask(n); QVERIFY(e.audible());
      e.shelve(n, 1, "maintenance", "tester"); QVERIFY(!e.audible());
      e.unshelve(n); QVERIFY(e.audible());
      e.event(n, {0, 0, 0, !noAckT, "0"});
      QCOMPARE(e.state(n).unack, noAckT ? 0 : 4);
      e.setMask(n, Mask::parse("C"));
      QCOMPARE(e.state(n).unack, 0); QVERIFY(!e.state(n).communicationUnack);
      e.resetMask(n); e.event(n, {0, 0, 0, !noAckT, "0"});
      QCOMPARE(e.state(n).unack, 0);
    }
  }
  void failedGlobalAcknowledgementHasNoSuccessSideEffects() {
    for (bool group : {false, true}) {
      auto d = parseConfig("GROUP NULL root\nCHANNEL root failed\n$ACKPV failed-ack 1\n"
          "GROUP root branch\nCHANNEL branch success\n$ACKPV success-ack 2\n");
      FakePv pv; Engine e(d, {true}, &pv);
      auto failed = d.channels()[0], success = d.channels()[1];
      e.event(failed, {3, 2, 2, 1, "20"}); e.event(success, {3, 2, 2, 1, "20"});
      pv.unwritable.insert("failed"); QStringList accepted, failures;
      int summaries = 0;
      e.acknowledgement = [&](Node* n) { accepted << n->name; };
      e.operation = [&](Node*, const QString& text, OperationKind kind) {
        if (text.contains("ACKS request was not submitted")) failures << text;
        if (kind == OperationKind::AckGroup || kind == OperationKind::AckChannel) ++summaries;
      };
      e.acknowledge(group ? d.root.get() : failed);
      QCOMPARE(failures.size(), 1); QCOMPARE(summaries, group ? 1 : 0);
      QCOMPARE(accepted, group ? QStringList({"success"}) : QStringList());
      QCOMPARE(e.state(failed).unack, 2); QCOMPARE(e.state(success).unack, 2);
      QCOMPARE(pv.writes.size(), group ? 3 : 1);
      for (const auto& write : pv.writes) QVERIFY(write.name != "failed-ack");
      pv.unwritable.clear(); pv.writes.clear(); accepted.clear();
      e.acknowledge(failed);
      QCOMPARE(pv.writes.size(), 2); QCOMPARE(pv.writes.last().name, QString("failed-ack"));
      QCOMPARE(accepted, QStringList({"failed"})); QCOMPARE(e.state(failed).unack, 2);
    }
  }
  void partialAcknowledgementRetriesOnlyRejectedAckValue() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$ACKPV ack-action 7\n");
    FakePv pv; Engine e(d, {true}, &pv); auto n = d.channels()[0];
    QStringList errors, operations;
    e.error = [&](const QString& text) { errors << text; };
    e.operation = [&](Node*, const QString& text, OperationKind) { operations << text; };
    e.event(n, {3, 2, 2, 1, "alarm"}); pv.unwritable.insert("ack-action");
    e.acknowledge(n);
    QCOMPARE(pv.writes.size(), 2); QCOMPARE(pv.writes[0].kind, WriteKind::Acknowledge);
    QCOMPARE(pv.writes[1].kind, WriteKind::AckValue);
    QCOMPARE(e.pendingAckValues().size(), 1); QCOMPARE(e.pendingAckValues()[0].count, quint64(1));
    const auto id = e.pendingAckValues()[0].id;
    QVERIFY(errors.last().contains("ACKS request submitted"));
    QVERIFY(errors.last().contains("ACKPV ack-action was not submitted"));
    e.event(n, {3, 2, 0, 1, "alarm"}); pv.writes.clear();
    e.acknowledge(n); e.tick(); // An ordinary acknowledge/tick cannot replay the failed action.
    QVERIFY(pv.writes.isEmpty());
    QVERIFY(!e.retryAckValue(id)); QCOMPARE(e.pendingAckValues()[0].count, quint64(1));
    QCOMPARE(pv.writes.size(), 1); QCOMPARE(pv.writes[0].kind, WriteKind::AckValue);
    pv.unwritable.clear(); pv.writes.clear(); e.tick(); QVERIFY(pv.writes.isEmpty());
    QVERIFY(e.retryAckValue(id)); QCOMPARE(pv.writes.size(), 1);
    QCOMPARE(pv.writes[0].name, QString("ack-action")); QCOMPARE(pv.writes[0].value, 7.0);
    QCOMPARE(pv.writes[0].kind, WriteKind::AckValue); QVERIFY(e.pendingAckValues().isEmpty());
    QVERIFY(!e.retryAckValue(id)); QCOMPARE(pv.writes.size(), 1);
    QVERIFY(operations.last().contains("ACKS was not repeated"));
  }
  void pendingAckValueActionsAreBoundedAndRuntimeOnly() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$ACKPV ack-action 7\n");
    FakePv pv; Engine e(d, {true}, &pv); auto n = d.channels()[0];
    pv.unwritable.insert("ack-action");
    for (int i = 0; i < 100; ++i) {
      e.event(n, {3, 2, 2, 1, "alarm"}); e.acknowledge(n);
      e.event(n, {3, 2, 0, 1, "alarm"});
    }
    QCOMPARE(e.pendingAckValues().size(), 1); QCOMPARE(e.pendingAckValues()[0].count, quint64(100));
    const auto id = e.pendingAckValues()[0].id;
    pv.unwritable.clear();
    e.event(n, {3, 2, 2, 1, "another alarm"}); e.acknowledge(n);
    QCOMPARE(e.pendingAckValues()[0].count, quint64(100)); // A new successful action does not replay an older failure.
    e.event(n, {3, 2, 0, 1, "another alarm"});
    pv.writes.clear(); e.options.passive = true;
    QVERIFY(!e.retryAckValue(id)); QVERIFY(pv.writes.isEmpty());
    QCOMPARE(e.pendingAckValues()[0].count, quint64(100));
    e.options.passive = false;
    QVERIFY(e.retryAckValue(id)); QCOMPARE(e.pendingAckValues()[0].count, quint64(99));
    QCOMPARE(pv.writes.size(), 1); QCOMPARE(pv.writes[0].kind, WriteKind::AckValue);
    e.setMask(n, Mask::parse("C")); QVERIFY(e.pendingAckValues().isEmpty());
    const auto afterCancel = pv.writes.size(); QVERIFY(!e.retryAckValue(id));
    QCOMPARE(pv.writes.size(), afterCancel);
    e.resetMask(n); pv.unwritable.insert("ack-action");
    e.event(n, {3, 2, 2, 1, "alarm"}); e.acknowledge(n);
    const auto next = e.pendingAckValues()[0].id; QVERIFY(next != id);
    const auto saved = writeConfig(d); QVERIFY(!saved.contains("pending"));
    auto replacement = parseConfig(saved); Engine reload(replacement, {true}, &pv);
    QVERIFY(reload.pendingAckValues().isEmpty()); QVERIFY(!reload.retryAckValue(next));
    e.stop(); const auto afterStop = pv.writes.size();
    QVERIFY(!e.retryAckValue(next)); QCOMPARE(pv.writes.size(), afterStop);
  }
  void automaticAcknowledgementRetainsRejectedAckValue() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv D\n$ACKPV ack-action 7\n");
    FakePv pv; Engine e(d, {true}, &pv); auto n = d.channels()[0];
    e.event(n, {0, 0, 2, 1, "normal"}); pv.unwritable.insert("ack-action");
    e.setMask(n, Mask::parse("-"));
    QCOMPARE(e.pendingAckValues().size(), 1); QCOMPARE(e.state(n).unack, 0);
    QCOMPARE(pv.writes.size(), 2); QCOMPARE(pv.writes[0].kind, WriteKind::Acknowledge);
    pv.unwritable.clear(); pv.writes.clear(); e.tick(); QVERIFY(pv.writes.isEmpty());
    QVERIFY(e.retryAckValue(e.pendingAckValues()[0].id));
    QCOMPARE(pv.writes.size(), 1); QCOMPARE(pv.writes[0].kind, WriteKind::AckValue);
  }
  void pendingAckValueCannotFollowEditedConfiguration() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$ACKPV ack-action 7\n");
    FakePv pv; Engine e(d, {true}, &pv); auto n = d.channels()[0];
    e.event(n, {3, 2, 2, 1, "alarm"}); pv.unwritable.insert("ack-action"); e.acknowledge(n);
    const auto id = e.pendingAckValues()[0].id;
    n->setOption("ACKPV", "replacement 8"); pv.writes.clear(); pv.unwritable.clear();
    QVERIFY(!e.retryAckValue(id)); QVERIFY(pv.writes.isEmpty()); QVERIFY(e.pendingAckValues().isEmpty());
  }
  void duplicateRowAckTLatestAcceptedRequestWins_data() {
    QTest::addColumn<QString>("first"); QTest::addColumn<QString>("second");
    QTest::addColumn<bool>("confirmed");
    for (const auto first : {"shared", "shared.VAL"})
      for (const auto second : {"shared", "shared.VAL", "shared.DESC"})
        for (bool confirmed : {false, true})
          QTest::newRow(qPrintable(QString("%1-%2-%3").arg(first, second).arg(confirmed)))
              << QString(first) << QString(second) << confirmed;
  }
  void duplicateRowAckTLatestAcceptedRequestWins() {
    QFETCH(QString, first); QFETCH(QString, second); QFETCH(bool, confirmed);
    auto d = parseConfig("GROUP NULL root\nCHANNEL root " + first + "\nCHANNEL root " + second + "\n");
    FakePv pv; Engine e(d, {true}, &pv); auto a = d.channels()[0], b = d.channels()[1];
    e.event(a, {}); e.event(b, {});
    e.setMask(a, Mask::parse("T"));
    QVERIFY(e.state(a).mask[AckT]); QVERIFY(!e.state(b).mask[AckT]);
    if (confirmed) e.event(a, {0, 0, 0, 0, "normal"});
    e.setMask(b, Mask::parse("-")); // This matches b's stale display, but reverses the last request.
    QCOMPARE(pv.writes.size(), 2); QCOMPARE(pv.writes[0].value, 0.0);
    QCOMPARE(pv.writes[1].name, second); QCOMPARE(pv.writes[1].value, 1.0);
    QCOMPARE(pv.writes[1].kind, WriteKind::AckTransient);
    QVERIFY(!e.state(b).mask[AckT]);
    e.event(a, {}); e.event(b, {}); e.tick(); QCOMPARE(pv.writes.size(), 2);
    QVERIFY(!e.state(a).mask[AckT]); QVERIFY(!e.state(b).mask[AckT]);
  }
  void failedOppositeAckTRequestKeepsAcceptedIntent() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root shared\nCHANNEL root shared.VAL\n");
    FakePv pv; Engine e(d, {true}, &pv); auto a = d.channels()[0], b = d.channels()[1];
    e.event(a, {}); e.event(b, {}); e.setMask(a, Mask::parse("T"));
    pv.unwritable.insert(b->name); e.setMask(b, Mask::parse("-"));
    QCOMPARE(pv.writes.size(), 2); QCOMPARE(pv.writes.last().value, 1.0);
    pv.unwritable.clear(); e.tick(); QCOMPARE(pv.writes.size(), 2);
    e.setMask(b, Mask::parse("-")); QCOMPARE(pv.writes.size(), 3);
    QCOMPARE(pv.writes.last().value, 1.0); // Explicit retry still reverses the accepted request.
  }
  void delayedDuplicateAckTFeedbackCannotEraseAcceptedIntent() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root shared\nCHANNEL root shared.VAL\n");
    FakePv pv; Engine e(d, {true}, &pv); auto a = d.channels()[0], b = d.channels()[1];
    e.event(a, {}); e.event(b, {});
    e.setMask(a, Mask::parse("T"));
    e.event(a, {0, 0, 0, 0, "normal"}); // First row confirms the accepted request.
    e.event(b, {}); // An older second-row observation arrives afterward.
    e.setMask(b, Mask::parse("-"));
    QCOMPARE(pv.writes.size(), 2);
    QCOMPARE(pv.writes.last().value, 1.0);
    QCOMPARE(pv.writes.last().kind, WriteKind::AckTransient);
  }
  void externalAckTChangeCannotBeHiddenByAcceptedIntent() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n");
    FakePv pv; Engine e(d, {true}, &pv); auto n = d.channels()[0];
    e.event(n, {}); e.setMask(n, Mask::parse("T"));
    e.event(n, {0, 0, 0, 0, "normal"});
    e.event(n, {}); // Another client changes ACKT after our request was confirmed.
    e.setMask(n, Mask::parse("T"));
    QCOMPARE(pv.writes.size(), 2);
    QCOMPARE(pv.writes.last().value, 0.0);
    QCOMPARE(pv.writes.last().kind, WriteKind::AckTransient);
  }
  void unrelatedMaskChangeKeepsStaleDuplicateAckT_data() {
    QTest::addColumn<QString>("action");
    for (auto action : {"modify-disable-group", "noack-hour-group", "noack-expiry", "add-cancelled-row",
                        "nolog-cancelled-row", "reset-cancelled-row", "force-dialog-unchanged-t"})
      QTest::newRow(action) << QString(action);
  }
  void unrelatedMaskChangeKeepsStaleDuplicateAckT() {
    // A cancelled duplicate row ignores IOC events, so its T bit is stale after
    // NoAckT is set through the other row. Requests that do not name NoAckT
    // carry that bit; as in ALH alChangeChanMask they must not write ACKT.
    QFETCH(QString, action);
    auto d = parseConfig("GROUP NULL root\nCHANNEL root shared\nCHANNEL root shared.VAL\n");
    FakePv pv; Engine e(d, {true}, &pv); auto a = d.channels()[0], b = d.channels()[1];
    qint64 elapsed = 1000; e.monotonicNow = [&] { return elapsed; };
    QStringList operations;
    e.operation = [&](Node*, const QString& text, OperationKind) { operations << text; };
    e.event(a, {}); e.event(b, {});
    e.modifyMask(b, Cancel, 1);
    e.modifyMask(a, AckT, 1); e.event(a, {0, 0, 0, 0, "normal"});
    QCOMPARE(pv.writes.size(), 1); QCOMPARE(pv.writes[0].value, 0.0);
    QVERIFY(e.state(a).mask[AckT]); QVERIFY(!e.state(b).mask[AckT]);
    pv.writes.clear(); operations.clear();
    if (action == "modify-disable-group") e.modifyMask(d.root.get(), Disable, 1);
    else if (action == "noack-hour-group") e.noAck(d.root.get(), true);
    else if (action == "noack-expiry") {
      e.noAck(d.root.get(), true); elapsed += 3600001; e.tick();
    } else if (action == "add-cancelled-row") e.modifyMask(b, Cancel, 0);
    else if (action == "nolog-cancelled-row") e.modifyMask(b, Log, 1);
    else if (action == "reset-cancelled-row") e.resetMask(b);
    else e.setMask(b, Mask::parse("-----"), false, false); // Force Mask Apply, T untouched.
    for (const auto& write : pv.writes)
      QVERIFY2(write.kind != WriteKind::AckTransient,
               qPrintable(QString("unrequested ACKT write %1=%2").arg(write.name).arg(write.value)));
    QVERIFY(!operations.join('\n').contains("ACKT write failed"));
    QVERIFY(e.state(a).mask[AckT]);
    // An explicit NoAckT request through the stale row still reverses the record.
    e.modifyMask(b, AckT, 0);
    QCOMPARE(pv.writes.last().kind, WriteKind::AckTransient);
    QCOMPARE(pv.writes.last().value, 1.0);
  }
  void confirmedAckTIntentYieldsToLaterIocChange() {
    // After its own confirmation, a different value from the same monitor is a
    // newer setting (another client or an IOC reboot). An old accepted request
    // must not make unrelated changes submit ACKT or report a failed write.
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n");
    FakePv pv; Engine e(d, {true}, &pv); auto n = d.channels()[0];
    QStringList operations;
    e.operation = [&](Node*, const QString& text, OperationKind) { operations << text; };
    e.event(n, {}); e.modifyMask(n, AckT, 1); e.event(n, {0, 0, 0, 0, "normal"});
    e.event(n, {}); // ACKT returns to YES elsewhere.
    QVERIFY(!e.state(n).mask[AckT]);
    pv.writes.clear(); pv.unwritable.insert("pv");
    e.modifyMask(n, Disable, 1);
    QVERIFY(pv.writes.isEmpty());
    QVERIFY(!operations.join('\n').contains("ACKT write failed"));
  }
  void deferredForceAckTDoesNotOverrideLaterIocChange() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$FORCEPV force -D--- 1 0\n");
    FakePv pv; Engine e(d, {true}, &pv); e.start(); auto n = d.channels()[0];
    QStringList operations;
    e.operation = [&](Node*, const QString& text, OperationKind) { operations << text; };
    e.event(n, {}); e.modifyMask(n, AckT, 1); e.event(n, {0, 0, 0, 0, "normal"});
    e.event(n, {}); // Another client sets ACKT=YES (T off).
    pv.writes.clear(); pv.unwritable.insert("pv");
    pv.numbers["force"](1); // The force mask's T matches the IOC; nothing to write or defer.
    QVERIFY(e.state(n).mask[Disable]);
    QVERIFY(pv.writes.isEmpty());
    e.event(n, {0, 0, 0, 0, "normal"}); // A newer external ACKT=NO.
    pv.unwritable.clear(); e.tick();
    QVERIFY(pv.writes.isEmpty());
    QVERIFY(!operations.join('\n').contains("Applied deferred force ACKT setting"));
    QVERIFY(e.state(n).mask[AckT]);
  }
  void enablingLocalNoAckTPreservesExistingLatch() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n");
    Engine e(d); auto n = d.channels()[0];
    e.event(n, {}); e.event(n, {3, 2, 0, 1, "alarm"}); e.event(n, {});
    QCOMPARE(e.state(n).unack, 2); QVERIFY(e.audible());
    e.setMask(n, Mask::parse("T")); e.event(n, {});
    QCOMPARE(e.state(n).unack, 2); QCOMPARE(e.state(d.root.get()).unack, 2);
    QVERIFY(e.audible());
    e.acknowledge(n); QCOMPARE(e.state(n).unack, 0); QVERIFY(!e.audible());
    e.event(n, {3, 2, 0, 1, "new alarm"}); e.event(n, {});
    QCOMPARE(e.state(n).unack, 0); // Subsequent alarm transitions use NoAckT.
  }
  void listingShowsSourceAndIncludes() {
    QTemporaryDir dir;
    auto write = [&](const QString& name, const QByteArray& text) {
      QFile f(dir.filePath(name));
      return f.open(QIODevice::WriteOnly) && f.write(text) == text.size();
    };
    // The nested file lacks a final newline, the middle one uses CRLF, and a
    // NUL ends only its own line's text, as when ALH reads with fgets().
    QVERIFY(write("leaf", "CHANNEL leaf deep\n# last line"));
    QVERIFY(write("middle", "GROUP NULL leaf\r\n\r\nINCLUDE leaf leaf\r\n"));
    const char top[] = "# top\0hidden\nGROUP NULL root\nINCLUDE root middle\nCHANNEL root pv\n";
    QVERIFY(write("main", QByteArray(top, sizeof(top) - 1)));
    const auto listed = loadConfig(dir.filePath("main"));
    QCOMPARE(writeConfig(listed, ConfigText::Listing),
             QString("# top\nGROUP NULL root\nINCLUDE root middle\n"
                     "   GROUP NULL leaf\n\n   INCLUDE leaf leaf\n"
                     "      CHANNEL leaf deep\n      # last line\nCHANNEL root pv\n"));
    // Source text expands the INCLUDE files in place.
    QCOMPARE(writeConfig(listed, ConfigText::Source),
             QString("# top\nGROUP NULL root\nGROUP NULL leaf\n\nCHANNEL leaf deep\n# last line\n"
                     "CHANNEL root pv\n"));
    QCOMPARE(writeConfig(parseConfig(writeConfig(listed, ConfigText::Source))), writeConfig(listed));
  }
  void sourceTextKeepsCommentsAndChangesLinesInPlace() {
    const QString text =
        "# Facility alarms\n"
        "\n"
        "GROUP   NULL   root   # the root\n"
        "$GUIDANCE\nCall the operators.\n$END   # guidance\n"
        "$GUIDANCE\n$END\n"
        "\n"
        "# Vacuum\n"
        "GROUP root vac\n"
        "  CHANNEL vac gauge1 -D---   # flaky\n"
        "  $ALIAS  Gauge one\n"
        "  $FORCEPV gate D 1.0 0   # interlock\n"
        "  CHANNEL vac gauge2\n"
        "#%qtalh-text looks like a marker\n"
        "GROUP NULL sub\n"
        "CHANNEL sub pv3 -----\n"
        "# end\n";
    auto d = parseConfig(text);
    QCOMPARE(d.nodes()[2]->option("FORCEPV"), QString("gate -D--- 1 0"));
    QCOMPARE(d.nodes()[4]->parent, d.nodes()[1]); // GROUP NULL after a channel names its group.
    QCOMPARE(writeConfig(d, ConfigText::Source), text);
    QCOMPARE(writeConfig(d, ConfigText::Listing), text);
    // The editor's own text keeps everything, including a comment that looks
    // like one of its markers.
    const auto edit = writeConfig(d, ConfigText::Edit);
    QCOMPARE(writeConfig(parseConfig(edit), ConfigText::Source), text);
    QCOMPARE(writeConfig(parseConfig(edit)), writeConfig(d));
    // Legacy text has no comments.
    QVERIFY(!writeConfig(d).contains('#'));
    // A changed statement is written in place in the standard form, without
    // its trailing comment; the comments around it remain.
    auto gauge1 = d.nodes()[2], gauge2 = d.nodes()[3];
    gauge1->mask = Mask::parse("-----");
    gauge1->setOption("ALIAS", "First");
    gauge2->setOption("ALIAS", "Second");
    QString expected = text;
    expected.replace("  CHANNEL vac gauge1 -D---   # flaky\n", "CHANNEL vac gauge1 -----\n");
    expected.replace("  $ALIAS  Gauge one\n", "$ALIAS First\n");
    expected.replace("  CHANNEL vac gauge2\n", "  CHANNEL vac gauge2\n$ALIAS Second\n");
    QCOMPARE(writeConfig(d, ConfigText::Source), expected);
    // A NULL parent is written as a name once the line would read differently.
    auto inserted = std::make_shared<Node>();
    inserted->group = true;
    inserted->name = "inserted";
    inserted->parent = d.nodes()[1];
    d.nodes()[1]->children.insert(d.nodes()[1]->children.begin() + 2, inserted);
    expected.replace("  CHANNEL vac gauge2\n$ALIAS Second\n",
                     "  CHANNEL vac gauge2\n$ALIAS Second\nGROUP vac inserted\n");
    expected.replace("GROUP NULL sub\n", "GROUP vac sub\n");
    QCOMPARE(writeConfig(d, ConfigText::Source), expected);
    QCOMPARE(writeConfig(parseConfig(expected)), writeConfig(d));
    // Removing a channel removes the comments before it.
    d.nodes()[1]->children.erase(d.nodes()[1]->children.begin());
    expected.replace("CHANNEL vac gauge1 -----\n$ALIAS First\n  $FORCEPV gate D 1.0 0   # interlock\n", "");
    QCOMPARE(writeConfig(d, ConfigText::Source), expected);
  }
  void documentLinesKeepTheirPlace() {
    const QString text = "GROUP NULL TopUp\n$BEEPSEVERITY  MAJOR  # loud\n\nCHANNEL TopUp pv -D---\n"
                         "$COMMAND show\n$HEARTBEATPV hb 2 1   # beat\nCHANNEL TopUp other\n";
    auto d = parseConfig(text);
    QCOMPARE(d.beepSeverity, 2);
    QCOMPARE(d.root->option("HEARTBEATPV"), QString("hb 2 1"));
    QCOMPARE(writeConfig(d, ConfigText::Source), text);
    QCOMPARE(writeConfig(parseConfig(writeConfig(d, ConfigText::Edit)), ConfigText::Source), text);
    // The heartbeat followed a channel, so the legacy form moves it to the root.
    QVERIFY(writeConfig(d).startsWith("$BEEPSEVERITY MAJOR\nGROUP NULL TopUp\n$HEARTBEATPV hb 2 1\n"));
    // A changed value is written in place; removing the channel keeps both.
    d.beepSeverity = 3;
    d.root->setOption("HEARTBEATPV", "hb 5 1");
    d.root->children.erase(d.root->children.begin());
    QCOMPARE(writeConfig(d, ConfigText::Source),
             QString("GROUP NULL TopUp\n$BEEPSEVERITY INVALID\n$HEARTBEATPV hb 5 1\nCHANNEL TopUp other\n"));
    d.root->setOption("HEARTBEATPV", QString());
    QCOMPARE(writeConfig(d, ConfigText::Source),
             QString("GROUP NULL TopUp\n$BEEPSEVERITY INVALID\nCHANNEL TopUp other\n"));
    // Without a line of its own, a beep severity is written first, as legacy ALH does.
    auto plain = parseConfig("GROUP NULL root\n");
    plain.beepSeverity = 2;
    QCOMPARE(writeConfig(plain, ConfigText::Source), QString("$BEEPSEVERITY MAJOR\nGROUP NULL root\n"));
  }
  void beepSeverityAfterIncludeKeepsItsPlace() {
    QTemporaryDir dir;
    auto write = [&](const QString& name, const QByteArray& text) {
      QFile f(dir.filePath(name));
      return f.open(QIODevice::WriteOnly) && f.write(text) == text.size();
    };
    // The top-level line overrides the INCLUDE file's, which stays on disk.
    const QString main = "GROUP NULL root\nINCLUDE root part\n$BEEPSEVERITY MINOR\nCHANNEL root x\n";
    QVERIFY(write("part", "$BEEPSEVERITY MAJOR\nGROUP NULL sub\nCHANNEL sub pv\n"));
    QVERIFY(write("main", main.toUtf8()));
    const auto path = dir.filePath("main");
    auto d = loadConfig(path);
    QCOMPARE(d.beepSeverity, 1);
    QCOMPARE(writeConfigFiles(d, path).front().text, main);
    // As the editor saves: Edit text, then only the files whose text changed.
    QHash<QString, QString> saved;
    const auto before = writeConfigFiles(d, path, QString(), false);
    for (int i = 1; i < before.size(); ++i) saved.insert(before[i].path, before[i].text);
    auto edited = parseConfig(writeConfig(d, ConfigText::Edit));
    QCOMPARE(edited.beepSeverity, 1);
    edited.channels().back()->mask = Mask::parse("D");
    const auto files = writeConfigFiles(edited, path);
    QCOMPARE(files.front().text, QString(main).replace("CHANNEL root x\n", "CHANNEL root x -D---\n"));
    for (int i = 0; i < files.size(); ++i)
      if (!i || saved.value(files[i].path) != files[i].text)
        saveConfigText(edited, files[i].path, files[i].text);
    QCOMPARE(loadConfig(path).beepSeverity, 1);
  }
  void configFilesKeepIncludeFiles() {
    QTemporaryDir dir;
    auto write = [&](const QString& name, const QString& text) {
      QFile f(dir.filePath(name));
      return f.open(QIODevice::WriteOnly) && f.write(text.toUtf8()) == text.toUtf8().size();
    };
    const QString main = "# main\nGROUP NULL root\nINCLUDE root part.alhConfig   # parts\n"
                         "$COMMAND rootcmd\nCHANNEL root top\n\nINCLUDE root empty.alhConfig\n";
    const QString part = "# part\nGROUP NULL part\n\nCHANNEL part a   # A\nCHANNEL part b\n# end of part\n";
    const QString empty = "# nothing here yet\n";
    QVERIFY(write("main.alhConfig", main));
    QVERIFY(write("part.alhConfig", part));
    QVERIFY(write("empty.alhConfig", empty));
    const auto path = dir.filePath("main.alhConfig");
    auto d = loadConfig(path);
    QCOMPARE(d.root->option("COMMAND"), QString("rootcmd")); // After an INCLUDE, its parent group.
    auto texts = [&](const Document& doc) {
      QStringList result;
      for (const auto& f : writeConfigFiles(doc, path))
        result << QFileInfo(f.path).fileName() + ":\n" + f.text;
      return result;
    };
    const QStringList written{"main.alhConfig:\n" + main, "part.alhConfig:\n" + part,
                              "empty.alhConfig:\n" + empty};
    QCOMPARE(texts(d), written);
    auto edited = parseConfig(writeConfig(d, ConfigText::Edit));
    QCOMPARE(texts(edited), written);
    QCOMPARE(writeConfig(edited, ConfigText::Listing),
             QString("# main\nGROUP NULL root\nINCLUDE root part.alhConfig   # parts\n"
                     "   # part\n   GROUP NULL part\n\n   CHANNEL part a   # A\n   CHANNEL part b\n"
                     "   # end of part\n$COMMAND rootcmd\nCHANNEL root top\n\nINCLUDE root empty.alhConfig\n"
                     "   # nothing here yet\n"));
    // An edit inside an INCLUDE file changes only that file.
    edited.channels()[1]->mask = Mask::parse("D");
    auto changed = written;
    changed[1].replace("CHANNEL part b\n", "CHANNEL part b -D---\n");
    QCOMPARE(texts(edited), changed);
    // A node added to an included group belongs to that file; one added to
    // the root group belongs to the top-level file.
    auto addTo = [](Node* parent, const QString& name) {
      auto n = std::make_shared<Node>();
      n->name = name;
      n->parent = parent;
      parent->children.push_back(n);
    };
    addTo(edited.nodes()[1], "c");
    addTo(edited.root.get(), "bottom");
    edited = parseConfig(writeConfig(edited, ConfigText::Edit));
    changed[1].replace("CHANNEL part b -D---\n", "CHANNEL part b -D---\nCHANNEL part c -----\n");
    changed[0].replace("INCLUDE root empty.alhConfig\n",
                       "INCLUDE root empty.alhConfig\nCHANNEL root bottom -----\n");
    QCOMPARE(texts(edited), changed);
    // Removing everything a file declared removes its INCLUDE line.
    takeChild(*edited.root, 0);
    edited = parseConfig(writeConfig(edited, ConfigText::Edit));
    QCOMPARE(texts(edited),
             (QStringList{"main.alhConfig:\n# main\nGROUP NULL root\n$COMMAND rootcmd\nCHANNEL root top\n\n"
                          "INCLUDE root empty.alhConfig\nCHANNEL root bottom -----\n",
                          "empty.alhConfig:\n" + empty}));
    // From another directory, the relative INCLUDE lines would name other files.
    QTemporaryDir other;
    QVERIFY_THROWS_EXCEPTION(ParseError, writeConfigFiles(d, other.filePath("main.alhConfig")));
    QCOMPARE(writeConfigFiles(d, other.filePath("main.alhConfig"), dir.path()).size(), 3);
  }
  void renamedGroupsKeepIncludes() {
    QTemporaryDir dir;
    auto write = [&](const QString& name, const QByteArray& text) {
      QFile f(dir.filePath(name));
      return f.open(QIODevice::WriteOnly) && f.write(text) == text.size();
    };
    QVERIFY(write("part", "GROUP NULL section\nINCLUDE section nested\nINCLUDE section empty\n"));
    QVERIFY(write("nested", "CHANNEL section pv\n"));
    QVERIFY(write("empty", "# empty file\n"));
    auto d = parseConfig("GROUP NULL root\nINCLUDE root part # parts\n", dir.path());
    d.root->name = "renamed";
    d.root->children[0]->name = "newSection";
    // Properties and Undo roundtrip through Edit text before a disk save.
    auto edited = parseConfig(writeConfig(d, ConfigText::Edit));
    QCOMPARE(writeConfig(edited), writeConfig(d));
    const auto path = dir.filePath("main");
    const auto files = writeConfigFiles(edited, path);
    QCOMPARE(files.size(), 4);
    QHash<QString, QString> text;
    for (const auto& f : files) {
      text.insert(QFileInfo(f.path).fileName(), f.text);
      saveConfigText(edited, f.path, f.text);
    }
    QCOMPARE(text["main"], QString("GROUP NULL renamed\nINCLUDE renamed part\n"));
    QVERIFY(text["part"].contains("INCLUDE newSection nested\nINCLUDE newSection empty\n"));
    QCOMPARE(text["nested"], QString("CHANNEL newSection pv -----\n"));
    QCOMPARE(text["empty"], QString("# empty file\n"));
    QCOMPARE(writeConfig(loadConfig(path)), writeConfig(d));
  }
  void crlfGuidanceSavesAndKeepsMeaning() {
    QTemporaryDir dir;
    const QString text = "GROUP NULL root\r\n$GUIDANCE\r\nCall\r before restart.\r\n"
                         "Check vacuum.\r\n$END # instructions\r\nCHANNEL root pv\r\n";
    auto d = parseConfig(text);
    QCOMPARE(d.root->option("GUIDANCE_TEXT"), QString("Call\r before restart.\nCheck vacuum."));
    QString normalized = text;
    normalized.replace("\r\n", "\n");
    QCOMPARE(writeConfig(d, ConfigText::Source), normalized);
    QCOMPARE(writeConfig(parseConfig(writeConfig(d, ConfigText::Edit))), writeConfig(d));
    const auto path = dir.filePath("main");
    saveConfig(d, path);
    QCOMPARE(writeConfig(loadConfig(path)), writeConfig(d));
    // Editor saves use the same guidance source in their separate-file path.
    QCOMPARE(writeConfigFiles(d, path).front().text, normalized);
  }
  void includeAliasesMustAgree_data() {
    QTest::addColumn<QString>("alias");
    QTest::newRow("repeated path") << "shared";
    QTest::newRow("relative path alias") << "./shared";
#ifndef Q_OS_WIN
    QTest::newRow("symbolic link") << "alias";
#endif
  }
  void includeAliasesMustAgree() {
    QFETCH(QString, alias);
    QTemporaryDir dir;
    QFile shared(dir.filePath("shared"));
    QVERIFY(shared.open(QIODevice::WriteOnly));
    shared.write("GROUP NULL part\nCHANNEL part pv\n");
    shared.close();
#ifndef Q_OS_WIN
    if (alias == "alias")
      QVERIFY(QFile::link(shared.fileName(), dir.filePath(alias)));
#endif
    auto d = parseConfig("GROUP NULL root\nINCLUDE root " + alias + "\nINCLUDE root shared\n", dir.path());
    const auto path = dir.filePath("main");
    // Identical copies share one write, while both INCLUDE paths remain valid.
    QCOMPARE(writeConfigFiles(d, path).size(), 2);
    d.channels()[0]->mask = Mask::parse("D");
    QVERIFY_THROWS_EXCEPTION(ParseError, writeConfigFiles(d, path));
    QVERIFY_THROWS_EXCEPTION(ParseError, writeConfigFiles(d, path, QString(), false));
    // Editing both copies identically remains safe, including when the first
    // path is a symlink: saving it must update the common target on reload.
    d.channels()[1]->mask = Mask::parse("D");
    const auto files = writeConfigFiles(d, path);
    QCOMPARE(files.size(), 2);
    for (const auto& f : files) saveConfigText(d, f.path, f.text);
    QCOMPARE(writeConfig(loadConfig(path)), writeConfig(d));
  }
  void keepDirectiveSourcesFollowsEarlierDirectives() {
    const QVector<Directive> before{{"COMMAND", "a", "# run\n", "$COMMAND   a", "a"},
                                    {"ALIAS", "x"},
                                    {"SEVRCOMMAND", "UP_MAJOR one", "# first\n"},
                                    {"SEVRCOMMAND", "UP_MAJOR two", "# second\n", "$SEVRCOMMAND  UP_MAJOR two",
                                     "UP_MAJOR two"},
                                    {"STATCOMMAND", "HIHI gone", "# removed\n"}};
    const QVector<Directive> after{{"ALIAS", "x"}, {"COMMAND", "a"}, {"SEVRCOMMAND", "UP_MAJOR one"},
                                   {"SEVRCOMMAND", "UP_MAJOR changed"}, {"SEVRCOMMAND", "UP_MAJOR added"},
                                   {"GUIDANCE", "https://example.org"}};
    const auto result = keepDirectiveSources(before, after);
    QStringList shown;
    for (const auto& d : result)
      shown << d.before + d.key + "=" + d.value + (d.source.isEmpty() ? QString() : "|" + d.source);
    QCOMPARE(shown, (QStringList{"# run\nCOMMAND=a|$COMMAND   a", "ALIAS=x", "# first\nSEVRCOMMAND=UP_MAJOR one",
                                 "# second\nSEVRCOMMAND=UP_MAJOR changed|$SEVRCOMMAND  UP_MAJOR two",
                                 "SEVRCOMMAND=UP_MAJOR added",
                                 "GUIDANCE=https://example.org"}));
    // setOption() replaces the first value in place and removes later ones.
    Node n;
    n.directives = {{"ALIAS", "a", "# alias\n"}, {"COMMAND", "c"}, {"ALIAS", "b"}};
    n.setOption("ALIAS", "z");
    QCOMPARE(n.directives.size(), 2);
    QCOMPARE(n.directives[0].key + n.directives[0].value + n.directives[0].before, QString("ALIASz# alias\n"));
  }
  void notificationDirectivesParseAndRoundTrip() {
    const QString text =
        "GROUP NULL root\n"
        "$NOTIFY_EMAIL ops a@example.org,b@example.org from=alh@example.org # on-call list\n"
        "$NOTIFY_WEBHOOK pager env:PAGER_URL bearer=env:PAGER_TOKEN\n"
        "GROUP root section\n"
        "$NOTIFY MAJOR ops 600:pager pv=S1* cooldown=900 resolution\n"
        "CHANNEL section pv1\n"
        "$NOTIFY MINOR 60:ops name=Single\n";
    auto d = parseConfig(text);
    const auto written = writeConfig(d);
    QVERIFY(written.contains("$NOTIFY_EMAIL ops a@example.org,b@example.org from=alh@example.org\n"));
    QVERIFY(written.contains("$NOTIFY MAJOR ops 600:pager pv=S1* cooldown=900 resolution\n"));
    QCOMPARE(writeConfig(parseConfig(written)), written);
    const auto s = configurationNotifications(d, "/config", "qtalh@host", "/usr/sbin/sendmail");
    validateNotifications(s);
    QCOMPARE(s.destinations.size(), 2);
    QCOMPARE(s.destinations[0].id, QString("file:ops"));
    QCOMPARE(s.destinations[0].kind, QString("email"));
    QCOMPARE(s.destinations[0].recipients, (QStringList{"a@example.org", "b@example.org"}));
    QCOMPARE(s.destinations[0].sender, QString("alh@example.org"));
    QCOMPARE(s.destinations[0].program, QString("/usr/sbin/sendmail"));
    QCOMPARE(s.destinations[1].id, QString("file:pager"));
    QCOMPARE(s.destinations[1].urlEnvironment, QString("PAGER_URL"));
    QCOMPARE(s.destinations[1].bearerEnvironment, QString("PAGER_TOKEN"));
    QCOMPARE(s.subscriptions.size(), 2);
    const auto& group = s.subscriptions[0];
    QVERIFY(fromConfigurationFile(group.id));
    QCOMPARE(group.name, QString("section"));
    QCOMPARE(group.configuration, QString("/config"));
    QCOMPARE(group.scope, Engine::nodeIdentity(d.root->children[0].get()));
    QCOMPARE(group.minimumSeverity, 2);
    QCOMPARE(group.wildcard, QString("S1*"));
    QCOMPARE(group.cooldownSeconds, 900);
    QVERIFY(group.resolution);
    QCOMPARE(group.stages.size(), 2);
    QCOMPARE(group.stages[0].delaySeconds, 0);
    QCOMPARE(group.stages[0].destinations, QStringList{"file:ops"});
    QCOMPARE(group.stages[1].delaySeconds, 600);
    QCOMPARE(group.stages[1].destinations, QStringList{"file:pager"});
    const auto& channel = s.subscriptions[1];
    QCOMPARE(channel.name, QString("Single"));
    QCOMPARE(channel.minimumSeverity, 1);
    QCOMPARE(channel.stages[0].delaySeconds, 60);
    QCOMPARE(channel.scope, Engine::nodeIdentity(d.channels()[0]));
    // Reloading the same file gives the same IDs, so running episodes survive.
    QCOMPARE(configurationNotifications(parseConfig(written), "/config", "x@y", "z").subscriptions[0].id, group.id);
    // A default sender applies only where from= is absent.
    auto defaults = parseConfig("GROUP NULL root\n$NOTIFY_EMAIL ops a@example.org\n$NOTIFY MAJOR ops\n");
    QCOMPARE(configurationNotifications(defaults, "/c", "qtalh@host", "sendmail").destinations[0].sender,
             QString("qtalh@host"));
  }
  void notificationDirectiveErrors_data() {
    QTest::addColumn<QString>("text");
    QTest::addColumn<QString>("message");
    const QString head = "GROUP NULL root\n$NOTIFY_EMAIL ops a@example.org\n$NOTIFY_WEBHOOK pager https://example.org/h\n";
    QTest::newRow("severity") << head + "$NOTIFY HIGH ops\n" << "Line 4: $NOTIFY severity must be";
    QTest::newRow("no-destination") << head + "$NOTIFY MAJOR\n" << "Line 4: $NOTIFY needs";
    QTest::newRow("escalation-delay") << head + "$NOTIFY MAJOR ops pager\n" << "escalation stages need a delay";
    QTest::newRow("delay-order") << head + "$NOTIFY MAJOR 600:ops 60:pager\n" << "stage delays must increase";
    QTest::newRow("option") << head + "$NOTIFY MAJOR ops colour=red\n" << "Unknown $NOTIFY option colour=red";
    QTest::newRow("webhook-url") << head + "$NOTIFY_WEBHOOK hook ftp://example.org\n" << "http(s) URL or env:VARIABLE";
    QTest::newRow("email-recipients") << head + "$NOTIFY_EMAIL mail\n" << "Line 4: $NOTIFY_EMAIL needs a name and recipients";
    QTest::newRow("undefined") << head + "$NOTIFY MAJOR nobody\n" << "uses undefined destination nobody";
    QTest::newRow("repeated") << head + "$NOTIFY_EMAIL ops c@example.org\n" << "ops is defined twice";
    QTest::newRow("no-node") << "$NOTIFY_EMAIL ops a@example.org\nGROUP NULL root\n" << "requires a group/channel";
  }
  void notificationDirectiveErrors() {
    QFETCH(QString, text); QFETCH(QString, message);
    try {
      parseConfig(text);
      QFAIL("The configuration was accepted");
    } catch (const ParseError& e) {
      QVERIFY2(QString::fromUtf8(e.what()).contains(message), e.what());
    }
  }
  void topLevelNullParentsMatchIncludes() {
    const QString body = "GROUP NULL branch\n$BEEPSEVR MAJOR\n$FORCEPV gate D 1 0\n"
        "CHANNEL branch direct\nGROUP NULL leaf\nCHANNEL leaf nested\n";
    QTemporaryDir dir; QFile include(dir.filePath("part")); QVERIFY(include.open(QIODevice::WriteOnly));
    include.write(body.toUtf8()); include.close();
    auto direct = parseConfig("GROUP NULL root\n" + body + "CHANNEL root outside\n");
    auto included = parseConfig("GROUP NULL root\nINCLUDE root part\nCHANNEL root outside\n", dir.path());
    QCOMPARE(writeConfig(direct), writeConfig(included));
    QCOMPARE(writeConfig(parseConfig(writeConfig(direct))), writeConfig(direct));
    auto branch = direct.root->children[0].get();
    QCOMPARE(branch->children[1]->name, QString("leaf"));
    Engine e(direct); auto nested = branch->children[1]->children[0].get();
    e.event(nested, {4, 1, 1, 1, "minor"}); QVERIFY(!e.audible());
    e.event(nested, {3, 2, 2, 1, "major"}); QVERIFY(e.audible());
    e.forceValue(branch, 1);
    for (auto n : direct.channels()) QCOMPARE(e.state(n).mask[Disable], n->name != "outside");
  }

  void filterExpiryBeforeIncomingRecovery_data() {
    QTest::addColumn<bool>("global");
    QTest::addColumn<int>("count");
    QTest::addColumn<int>("duration");
    for (bool global : {false, true}) for (int count : {-1, 0, 1})
      for (int duration : {999, 1000, 1050})
        QTest::newRow(qPrintable(QString("global-%1-count-%2-duration-%3")
            .arg(global).arg(count).arg(duration))) << global << count << duration;
  }
  void filterExpiryBeforeIncomingRecovery() {
    QFETCH(bool, global); QFETCH(int, count); QFETCH(int, duration);
    auto d = parseConfig(QString("GROUP NULL root\n$SEVRPV group-output\n"
        "CHANNEL root pv\n$SEVRPV channel-output\n$ALARMCOUNTFILTER %1 1\n"
        "$SEVRCOMMAND UP_MAJOR alarm-command\n").arg(count));
    FakePv pv; Engine e(d, {global}, &pv); auto n = d.channels()[0];
    qint64 elapsed = 10000, wall = 100000;
    e.monotonicNow = [&] { return elapsed; }; e.now = [&] { return wall; };
    e.event(n, {}); pv.writes.clear();
    QStringList commands, values; QVector<int> severities; QVector<qint64> times;
    e.command = [&](QString command) { commands << command; };
    e.alarmLog = [&](Node*, const State& state, qint64 time) {
      severities << state.severity; values << state.value; times << time;
    };
    e.event(n, {3, 2, 2, 1, "major"});
    // No tick between the alarm and recovery. Keep a backward wall-clock jump
    // independent of the monotonic filter deadline and its saved log timestamp.
    elapsed += duration; wall = 50000;
    e.event(n, {0, 0, 2, 1, "recovered"});
    if (duration < 1000) {
      QCOMPARE(e.state(n).unack, 0); QVERIFY(commands.isEmpty());
      QVERIFY(severities.isEmpty()); QVERIFY(pv.writes.isEmpty());
    } else {
      QCOMPARE(e.state(n).unack, 2);
      QCOMPARE(commands, QStringList({"alarm-command"}));
      QCOMPARE(severities, count == -1 ? QVector<int>({2, 0}) : QVector<int>({2}));
      QCOMPARE(values.front(), QString("major")); QCOMPARE(times.front(), qint64(100000));
      QCOMPARE(pv.writes.size(), global ? (count == -1 ? 4 : 2) : 0);
      if (global) {
        QCOMPARE(pv.writes[0].name, QString("channel-output"));
        QCOMPARE(pv.writes[1].name, QString("group-output"));
        QCOMPARE(pv.writes[0].value, 2.0); QCOMPARE(pv.writes[1].value, 2.0);
      }
    }
    elapsed += 1000; wall += 1000; e.tick();
    QCOMPARE(e.state(n).severity, 0); QCOMPARE(e.state(d.root.get()).severity, 0);
    QCOMPARE(e.state(n).unack, duration < 1000 ? 0 : 2);
    QCOMPARE(severities, duration < 1000 ? QVector<int>() : QVector<int>({2, 0}));
    QCOMPARE(commands.size(), duration < 1000 ? 0 : 1);
    const int logged = severities.size(); e.tick(); QCOMPARE(severities.size(), logged);
  }

  void expiredRecoveryBeforeNextAlarm() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$ALARMCOUNTFILTER 0 1\n"
        "$SEVRCOMMAND DOWN_NO_ALARM clear-command\n$SEVRCOMMAND UP_MAJOR alarm-command\n");
    Engine e(d); auto n = d.channels()[0]; qint64 elapsed = 1000;
    e.now = e.monotonicNow = [&] { return elapsed; };
    e.event(n, {3, 2, 2, 1, "initial"});
    QStringList commands, values;
    e.command = [&](QString command) { commands << command; };
    e.alarmLog = [&](Node*, const State& state, qint64) { values << state.value; };
    e.event(n, {0, 0, 2, 1, "recovered"});
    elapsed = 2050; e.event(n, {3, 2, 2, 1, "next alarm"});
    QCOMPARE(e.state(n).severity, 0);
    QCOMPARE(values, QStringList({"recovered"}));
    QCOMPARE(commands, QStringList({"clear-command"}));
    QCOMPARE(e.state(n).filterUntil, qint64(3050));
    elapsed = 3050; e.tick();
    QCOMPARE(values, QStringList({"recovered", "next alarm"}));
    QCOMPARE(commands, QStringList({"clear-command", "alarm-command"}));
  }

  void incomingEventDispatchesEarlierDeadlines() {
    auto d = parseConfig("GROUP NULL root\n$SEVRCOMMAND UP_MINOR minor-command\n"
        "$SEVRCOMMAND UP_MAJOR major-command\nCHANNEL root later\n$ALARMCOUNTFILTER 0 1\n"
        "CHANNEL root earlier\n$ALARMCOUNTFILTER 0 1\n");
    Engine e(d); auto later = d.channels()[0], earlier = d.channels()[1];
    qint64 elapsed = 1000; e.now = e.monotonicNow = [&] { return elapsed; };
    e.event(later, {}); e.event(earlier, {});
    e.noAck(earlier, true); e.mutableState(earlier).noAckUntil = 1950;
    QStringList commands, records;
    e.command = [&](QString command) { commands << command; };
    e.alarmLog = [&](Node* n, const State& state, qint64) {
      records << n->name; QVERIFY(!state.mask[Ack]);
    };
    e.event(earlier, {4, 1, 1, 1, "minor"});
    elapsed = 1050; e.event(later, {3, 2, 2, 1, "major"});
    elapsed = 2100; e.event(later, {0, 0, 2, 1, "recovered"});
    QCOMPARE(records, QStringList({"earlier", "later"}));
    QCOMPARE(commands, QStringList({"minor-command", "major-command"}));
    QCOMPARE(e.state(earlier).unack, 1); QCOMPARE(e.state(later).unack, 2);
    e.tick(); QCOMPARE(records.size(), 2);
  }

  void earlierDeadlineCanCancelIncomingChannel() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root later\n$ALARMCOUNTFILTER 0 1\n"
        "CHANNEL root earlier\n$ALARMCOUNTFILTER 0 1\n$SEVRCOMMAND UP_MINOR cancel-later\n");
    Engine e(d); auto later = d.channels()[0], earlier = d.channels()[1];
    qint64 elapsed = 1000; e.now = e.monotonicNow = [&] { return elapsed; };
    e.event(later, {}); e.event(earlier, {});
    e.command = [&](QString command) {
      if (command == "cancel-later") e.setMask(later, Mask::parse("C"));
    };
    QStringList records;
    e.alarmLog = [&](Node* n, const State&, qint64) { records << n->name; };
    e.event(earlier, {4, 1, 1, 1, "minor"});
    elapsed = 1050; e.event(later, {3, 2, 2, 1, "major"});
    elapsed = 2100; e.event(later, {3, 2, 2, 1, "new value"});
    QCOMPARE(records, QStringList({"earlier"}));
    QVERIFY(e.state(later).mask[Cancel]); QCOMPARE(e.state(later).severity, 0);
    QCOMPARE(e.state(later).filterUntil, qint64(0));
    e.tick(); QCOMPARE(records.size(), 1);
  }

  void expiredFiltersFollowDeadlines() {
    auto d = parseConfig("GROUP NULL root\n$SEVRPV group-output\n"
        "$SEVRCOMMAND UP_MINOR minor-command\n$SEVRCOMMAND UP_MAJOR major-command\n"
        "CHANNEL root later\n$ALARMCOUNTFILTER 0 1\n"
        "CHANNEL root earlier\n$ALARMCOUNTFILTER 0 1\n");
    FakePv pv; Engine e(d, {true}, &pv);
    qint64 elapsed = 1000; e.now = e.monotonicNow = [&] { return elapsed; };
    auto later = d.channels()[0], earlier = d.channels()[1];
    e.event(later, {}); e.event(earlier, {}); pv.writes.clear();
    QStringList commands, records; QVector<qint64> timestamps;
    e.command = [&](QString command) { commands << command; };
    e.alarmLog = [&](Node* n, const State&, qint64 time) {
      records << n->name; timestamps << time;
    };
    e.event(earlier, {4, 1, 1, 1, "minor"});
    elapsed = 1050; e.event(later, {3, 2, 2, 1, "major"});
    elapsed = 2100; e.tick();
    QCOMPARE(commands, QStringList({"minor-command", "major-command"}));
    QCOMPARE(records, QStringList({"earlier", "later"}));
    QCOMPARE(timestamps, QVector<qint64>({1000, 1050}));
    QCOMPARE(pv.writes.size(), 2);
    QCOMPARE(pv.writes[0].value, 1.0); QCOMPARE(pv.writes[1].value, 2.0);
    QCOMPARE(e.state(d.root.get()).severity, 2);
  }

  void suppressionPreservesGroupSeverityOutput() {
    for (bool group : {false, true}) for (bool automatic : {false, true})
      for (auto mask : {"C", "D", "CD"}) {
        auto d = parseConfig("GROUP NULL root\n$SEVRPV root-output\n"
            "$SEVRCOMMAND DOWN_NO_ALARM root-clear\nGROUP root branch\n"
            "$SEVRPV branch-output\n$SEVRCOMMAND DOWN_NO_ALARM branch-clear\n"
            "CHANNEL branch pv\n$SEVRPV channel-output\n");
        FakePv pv; Engine e(d, {true}, &pv); e.start(); auto n = d.channels()[0];
        e.event(n, {3, 2, 2, 1, "major"}); pv.writes.clear();
        QStringList commands; e.command = [&](QString command) { commands << command; };
        e.setMask(group ? d.root.get() : n, Mask::parse(mask), automatic);
        QCOMPARE(commands, QStringList({"branch-clear", "root-clear"}));
        QCOMPARE(e.state(d.root.get()).severity, 0);
        QCOMPARE(e.state(n->parent).severity, 0);
        QCOMPARE(pv.writes.size(), QString(mask) == "D" ? 1 : 0);
        if (!pv.writes.isEmpty()) {
          QCOMPARE(pv.writes[0].name, QString("channel-output"));
          QCOMPARE(pv.writes[0].value, -1.0);
        }
        e.resetMask(group ? d.root.get() : n, automatic);
        // Enable exposes the cached alarm; Add receives a fresh monitor.
        if (QString(mask) != "D") e.event(n, {3, 2, 2, 1, "major"});
        // CD -> enabled first publishes channel NO_ALARM, then the fresh alarm.
        QCOMPARE(pv.writes.size(), QString(mask) == "C" ? 3 : 4);
        QCOMPARE(pv.writes[pv.writes.size() - 2].name, QString("branch-output"));
        QCOMPARE(pv.writes.last().name, QString("root-output"));
        QCOMPARE(pv.writes.last().value, 2.0);
      }
  }

  void expiredFilterCanBeCancelledByEarlierTimeout() {
    auto d = parseConfig("GROUP NULL root\n"
        "CHANNEL root later\n$ALARMCOUNTFILTER 0 1\n"
        "CHANNEL root earlier\n$ALARMCOUNTFILTER 0 1\n"
        "$SEVRCOMMAND UP_MINOR cancel-later\n");
    Engine e(d); qint64 elapsed = 1000; e.now = e.monotonicNow = [&] { return elapsed; };
    auto later = d.channels()[0], earlier = d.channels()[1];
    e.event(later, {}); e.event(earlier, {});
    e.command = [&](QString command) {
      if (command == "cancel-later") e.setMask(later, Mask::parse("C"));
    };
    QStringList records;
    e.alarmLog = [&](Node* n, const State&, qint64) { records << n->name; };
    e.event(earlier, {4, 1, 1, 1, "minor"});
    elapsed += 50; e.event(later, {3, 2, 2, 1, "major"});
    elapsed += 1100; e.tick();
    QCOMPARE(records, QStringList({"earlier"}));
    QCOMPARE(e.state(later).filterUntil, qint64(0));
    QCOMPARE(e.state(later).severity, 0);
    QCOMPARE(e.state(d.root.get()).severity, 1);
  }

  void noAckExpiresBeforeLaterFilter() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$ALARMCOUNTFILTER 0 1\n");
    Engine e(d); qint64 elapsed = 1000; e.now = e.monotonicNow = [&] { return elapsed; };
    auto n = d.channels()[0]; e.event(n, {}); e.noAck(n, true);
    // Both deadlines are overdue at tick, but NoAck ended before the alarm.
    elapsed = 3600050; e.event(n, {3, 2, 2, 1, "major"});
    QVector<bool> noAckAtAlarm;
    e.alarmLog = [&](Node*, const State& state, qint64) { noAckAtAlarm << state.mask[Ack]; };
    elapsed = 3601100; e.tick();
    QCOMPARE(noAckAtAlarm, QVector<bool>({false}));
    QCOMPARE(e.state(n).noAckUntil, qint64(0));
    QCOMPARE(e.state(n).unack, 2); QVERIFY(e.audible());
  }

  void includedNullGroupsKeepLegacyParents() {
    QTemporaryDir dir;
    QFile first(dir.filePath("first")), second(dir.filePath("second"));
    QVERIFY(first.open(QIODevice::WriteOnly));
    first.write("GROUP NULL branch\n$BEEPSEVR MAJOR\n$FORCEPV gate D 1 0\n"
                "CHANNEL branch direct\nGROUP NULL leaf\nCHANNEL leaf deep\n"
                "INCLUDE leaf second\nGROUP NULL afterInclude\nCHANNEL afterInclude last\n");
    first.close();
    QVERIFY(second.open(QIODevice::WriteOnly));
    second.write("GROUP NULL nested\nCHANNEL nested inner\n"); second.close();
    auto d = parseConfig("GROUP NULL root\nINCLUDE root first\nCHANNEL root outside\n", dir.path());
    QCOMPARE(d.root->children.size(), size_t(2));
    auto branch = d.root->children[0].get();
    QCOMPARE(branch->name, QString("branch"));
    QCOMPARE(branch->children.size(), size_t(2));
    auto leaf = branch->children[1].get();
    QCOMPARE(leaf->name, QString("leaf"));
    QCOMPARE(leaf->children.size(), size_t(3));
    QCOMPARE(leaf->children[1]->name, QString("nested"));
    QCOMPARE(leaf->children[2]->name, QString("afterInclude"));
    const auto saved = writeConfig(d);
    auto restored = parseConfig(saved);
    QCOMPARE(writeConfig(restored), saved);
    auto deep = leaf->children[0].get();
    Engine e(d);
    e.event(deep, {4, 1, 1, 1, "minor"}); QVERIFY(!e.audible());
    e.event(deep, {3, 2, 2, 1, "major"}); QVERIFY(e.audible());
    e.forceValue(branch, 1);
    for (auto channel : d.channels())
      QCOMPARE(e.state(channel).mask[Disable], channel->name != "outside");
  }

  void calcTrailingComments_data() {
    QTest::addColumn<QString>("expression");
    QTest::addColumn<QString>("normalized");
    QTest::addColumn<bool>("forced");
    QTest::newRow("legacy-comment") << "A>0 # beam inhibit" << "A>0" << true;
    QTest::newRow("spaced-expression") << "A > 0 # beam inhibit" << "A > 0" << true;
    QTest::newRow("extra-hash") << "A > 0 # beam # inhibit" << "A > 0" << true;
    QTest::newRow("hash-operator") << "A # B" << "A # B" << false;
    QTest::newRow("hash-operator-comment") << "A # B # beam inhibit" << "A # B" << false;
  }
  void calcTrailingComments() {
    QFETCH(QString, expression); QFETCH(QString, normalized); QFETCH(bool, forced);
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$FORCEPV CALC D 1 0\n"
                         "$FORCEPV_CALC " + expression + "\n$FORCEPV_CALC_A 1\n$FORCEPV_CALC_B 1\n");
    auto n = d.channels()[0];
    QCOMPARE(n->option("FORCEPV_CALC"), normalized);
    auto restored = parseConfig(writeConfig(d));
    QCOMPARE(restored.channels()[0]->option("FORCEPV_CALC"), normalized);
    FakePv pv; Engine e(restored, {}, &pv); e.start();
    QCOMPARE(e.state(restored.channels()[0]).mask[Disable], forced);
    QVERIFY_THROWS_EXCEPTION(ParseError,
        parseConfig("GROUP NULL root\n$FORCEPV_CALC A + # invalid expression\n"));
  }

  void forceOverlapResetPreservesActiveGroup() {
    for (bool groupFirst : {true, false}) {
      auto d = parseConfig("GROUP NULL root\n$FORCEPV groupGate D 1 0\nGROUP root branch\n"
                           "CHANNEL branch pv\n$FORCEPV gate D 1 0\n");
      QCOMPARE(d.warnings.size(), 1);
      QVERIFY(d.warnings.first().contains("Overlapping $FORCEPV on pv"));
      QVERIFY(d.warnings.first().contains("ancestor root"));
      QVERIFY(d.warnings.first().contains("combines active mask bits"));
      FakePv pv;
      Engine e(d, {}, &pv);
      e.start();
      if (groupFirst) pv.numbers["groupGate"](1);
      pv.numbers["gate"](0);
      if (!groupFirst) pv.numbers["groupGate"](1);
      auto n = d.channels()[0];
      e.event(n, {3, 2, 2, 1, "high"});
      QVERIFY(e.state(n).mask[Disable]);
      QCOMPARE(e.presentation(n).unack, 0);
      pv.numbers["gate"](1);
      pv.numbers["groupGate"](0); // Both forced D. The channel still needs it.
      QVERIFY(e.state(n).mask[Disable]);
      pv.numbers["gate"](0);
      QVERIFY(!e.state(n).mask[Disable]);
      QCOMPARE(e.presentation(n).unack, 2);
    }
  }
  void forceOverlapCombinesNestedMasks() {
    for (bool groupFirst : {true, false}) {
      auto d = parseConfig("GROUP NULL root\n$FORCEPV rootGate T 0 1\n"
                           "GROUP root branch\n$FORCEPV branchGate AL 1 0\n"
                           "CHANNEL branch pv\n$FORCEPV gate D 0 1\n"
                           "CHANNEL branch sibling D\nCHANNEL root other L\n");
      FakePv pv;
      Engine e(d, {}, &pv);
      e.start();
      auto n = d.channels()[0], sibling = d.channels()[1], other = d.channels()[2];
      if (groupFirst) pv.numbers["rootGate"](0);
      pv.numbers["gate"](0);
      if (!groupFirst) pv.numbers["rootGate"](0);
      QCOMPARE(e.state(n).mask.text(), QString("-D-T-"));
      pv.numbers["branchGate"](1);
      QCOMPARE(e.state(n).mask.text(), QString("-DATL"));
      QCOMPARE(e.state(sibling).mask.text(), QString("--ATL"));
      QCOMPARE(e.state(other).mask.text(), QString("---T-"));
      pv.numbers["gate"](2); // Intermediate value retains the earlier force.
      pv.numbers["gate"](std::numeric_limits<double>::quiet_NaN());
      pv.numbers["rootGate"](1);
      QCOMPARE(e.state(n).mask.text(), QString("-DA-L"));
      QCOMPARE(e.state(other).mask.text(), QString("----L"));
      pv.numbers["gate"](2);
      pv.numbers["branchGate"](0);
      QCOMPARE(e.state(n).mask.text(), QString("-D---"));
      QCOMPARE(e.state(sibling).mask.text(), QString("-D---"));
      pv.numbers["gate"](1);
      QCOMPARE(e.state(n).mask.text(), QString("-----"));
    }
  }
  void forceOverlapCalcAndEmptyMask() {
    for (bool groupFirst : {true, false}) {
      auto d = parseConfig("GROUP NULL root\n$FORCEPV system DT 0 1\n"
                           "CHANNEL root current\n$FORCEPV CALC D 1 0\n"
                           "$FORCEPV_CALC A<B\n$FORCEPV_CALC_A sample\n$FORCEPV_CALC_B 1\n"
                           "CHANNEL root enabled D\n$FORCEPV CALC ----- 0 1\n"
                           "$FORCEPV_CALC A+B\n$FORCEPV_CALC_A mode\n$FORCEPV_CALC_B 0\n");
      FakePv pv;
      Engine e(d, {}, &pv);
      e.start();
      auto current = d.channels()[0], enabled = d.channels()[1];
      if (groupFirst) pv.numbers["system"](0);
      pv.numbers["sample"](2);
      pv.numbers["mode"](0);
      if (!groupFirst) pv.numbers["system"](0);
      QCOMPARE(e.state(current).mask.text(), QString("-D-T-"));
      QCOMPARE(e.state(enabled).mask.text(), QString("-D-T-"));
      pv.numbers["sample"](0);
      pv.numbers["system"](1);
      QCOMPARE(e.state(current).mask.text(), QString("-D---"));
      QCOMPARE(e.state(enabled).mask.text(), QString("-----")); // Empty is an active mask.
      pv.numbers["sample"](1);
      pv.numbers["mode"](1);
      QCOMPARE(e.state(current).mask.text(), QString("-----"));
      QCOMPARE(e.state(enabled).mask.text(), QString("-D---"));
      QVERIFY(!pv.numbers.contains("0"));
    }
  }
  void forceOverlapManualOverrideAndRestart() {
    auto d = parseConfig("GROUP NULL root\n$FORCEPV groupGate T 1 0\n"
                         "CHANNEL root pv L\n$FORCEPV gate D 1 0\n");
    FakePv pv;
    Engine e(d, {}, &pv);
    auto n = d.channels()[0];
    e.start();
    pv.numbers["groupGate"](1);
    pv.numbers["gate"](1);
    e.resetMask(n);
    pv.numbers["groupGate"](1); // A repeat and an intermediate value do not act.
    pv.numbers["gate"](2);
    QCOMPARE(e.state(n).mask.text(), QString("----L"));
    pv.numbers["groupGate"](0);
    QCOMPARE(e.state(n).mask.text(), QString("-D---"));
    pv.numbers["groupGate"](1);
    QCOMPARE(e.state(n).mask.text(), QString("-D-T-"));
    e.stop();
    e.start();
    pv.numbers["groupGate"](1); // A new subscription starts with no active child.
    QCOMPARE(e.state(n).mask.text(), QString("---T-"));
    pv.numbers["gate"](1);
    QCOMPARE(e.state(n).mask.text(), QString("-D-T-"));
    pv.numbers["groupGate"](0);
    pv.numbers["gate"](0);
    QCOMPARE(e.state(n).mask.text(), QString("----L"));
  }
  void forceOverlapCancelAndTimedNoAck() {
    auto d = parseConfig("GROUP NULL root\n$FORCEPV maintenance C 1 NE\n"
                         "CHANNEL root pv\n$FORCEPV gate D 1 0\n");
    FakePv pv;
    Engine e(d, {}, &pv);
    e.start();
    auto n = d.channels()[0];
    e.noAck(n, true);
    pv.numbers["maintenance"](1);
    pv.numbers["gate"](1);
    QCOMPARE(e.state(n).mask.text(), QString("CDA--"));
    QVERIFY(!pv.alarms.contains("pv"));
    pv.numbers["maintenance"](2);
    QCOMPARE(e.state(n).mask.text(), QString("-DA--"));
    QVERIFY(pv.alarms.contains("pv"));
    pv.numbers["gate"](0);
    QCOMPARE(e.state(n).mask.text(), QString("--A--"));
    e.noAck(n, false);
    QCOMPARE(e.state(n).mask.text(), QString("-----"));
  }
  void forceOverlapEditWithImmediateReset() {
    auto d = parseConfig("GROUP NULL root\n$FORCEPV groupGate T 1 0\n"
                         "CHANNEL root pv\n$FORCEPV gate D 1 0\n");
    FakePv pv;
    Engine e(d, {true}, &pv);
    e.start();
    auto n = d.channels()[0];
    pv.numbers["groupGate"](1);
    pv.numbers["gate"](1);
    pv.writes.clear();
    // Before the first alarm monitor, each automatic action submits ACKT.
    // The cached value resets the edited rule immediately. Apply it just once.
    e.configureForce(n, {{"FORCEPV", "gate D 0 1"}}, false);
    QCOMPARE(e.state(n).mask.text(), QString("---T-"));
    QCOMPARE(pv.writes.size(), 1);
    QCOMPARE(pv.writes.first().value, 0.0);
    pv.numbers["gate"](0);
    QCOMPARE(e.state(n).mask.text(), QString("-D-T-"));
    e.configureForce(n, {{"FORCEPV", "replacement L 1 0"}}, false);
    QCOMPARE(e.state(n).mask.text(), QString("---T-"));
    pv.numbers["replacement"](1);
    QCOMPARE(e.state(n).mask.text(), QString("---TL"));
  }
  void forceOverlapEditsAndDeferredAckT() {
    auto d = parseConfig("GROUP NULL root\n$FORCEPV groupGate T 1 0\n"
                         "CHANNEL root pv\n$FORCEPV gate D 1 0\n");
    FakePv pv;
    Engine e(d, {true}, &pv);
    e.start();
    auto n = d.channels()[0], root = d.root.get();
    e.event(n, {});
    pv.writable = false;
    pv.numbers["groupGate"](1);
    pv.numbers["gate"](1);
    pv.numbers["gate"](0);
    e.setForceDisabled(n, true); // The group still owns the deferred T request.
    pv.writes.clear();
    pv.writable = true;
    e.tick();
    QCOMPARE(pv.writes.size(), 1);
    QCOMPARE(pv.writes.first().kind, WriteKind::AckTransient);
    QCOMPARE(pv.writes.first().value, 0.0);
    e.event(n, {0, 0, 0, 0, "0"});
    pv.numbers["gate"](1);
    e.setForceDisabled(n, false);
    QCOMPARE(e.state(n).mask.text(), QString("-D-T-"));
    e.setForceDisabled(root, true);
    QCOMPARE(e.state(n).mask.text(), QString("-D---"));
    e.setForceDisabled(root, false);
    QCOMPARE(e.state(n).mask.text(), QString("-D-T-"));
    e.configureForce(n, {{"FORCEPV", "gate L 1 0"}}, false);
    QCOMPARE(e.state(n).mask.text(), QString("---TL"));
    e.configureForce(n, {}, false);
    QCOMPARE(e.state(n).mask.text(), QString("---T-"));
    pv.numbers["groupGate"](0);
    QCOMPARE(e.state(n).mask.text(), QString("-----"));
  }
  void forceMigrationWarnings() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$FORCEPV gate 0 1 -D---\n"
                         "$FORCEPV duplicate D 1 0\nCHANNEL root second\n$FORCEPV other D NE 0\n"
                         "CHANNEL root calc D\n$FORCEPV CALC ----- 0 1\n$FORCEPV_CALC A||B\n"
                         "$FORCEPV_CALC_A input\n$FORCEPV_CALC_B 0\n");
    QCOMPARE(d.warnings.size(), 5);
    QVERIFY(d.warnings[0].contains("Line 3: $FORCEPV on pv"));
    QVERIFY(d.warnings[0].contains("'-D---' in the reset field"));
    QVERIFY(d.warnings[0].contains("mask '0' sets no bits"));
    QVERIFY(d.warnings[0].contains("Parsed as gate ----- 1 0"));
    QVERIFY(d.warnings[1].contains("is a duplicate"));
    QVERIFY(d.warnings[1].contains("Ignoring duplicate -D--- 1 0"));
    QVERIFY(d.warnings[1].contains("first directive wins (gate ----- 1 0)"));
    QVERIFY(d.warnings[2].contains("NE in the force field"));
    QVERIFY(d.warnings[2].contains("Parsed as other -D--- 1 0"));
    QVERIFY(d.warnings[2].contains("only 0 resets"));
    QVERIFY(d.warnings[3].contains("initial calculated zero"));
    QVERIFY(d.warnings[4].contains("constant zero"));
    QCOMPARE(d.channels()[0]->option("FORCEPV"), QString("gate ----- 1 0"));
    QCOMPARE(d.channels()[1]->option("FORCEPV"), QString("other -D--- 1 0"));
    FakePv pv;
    Engine e(d, {}, &pv);
    e.start();
    QVERIFY(!pv.numbers.contains("0"));
    auto n = d.channels()[2];
    QVERIFY(e.state(n).mask[Disable]);
    pv.numbers["input"](0);
    QVERIFY(!e.state(n).mask[Disable]);
  }
  void calcInputsThroughL() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$FORCEPV CALC D 1 0\n"
                         "$FORCEPV_CALC A+G+L>2\n$FORCEPV_CALC_A 1\n$FORCEPV_CALC_G input:g\n$FORCEPV_CALC_L 1\n");
    // Legacy ALH ignores G-L, leaving them undefined in its calculation; loading says so per line.
    QCOMPARE(d.warnings.size(), 2);
    QVERIFY2(d.warnings[0].startsWith("Line 6: $FORCEPV_CALC_G is a QtALH extension"), qPrintable(d.warnings[0]));
    QVERIFY(d.warnings[1].startsWith("Line 7: $FORCEPV_CALC_L"));
    QCOMPARE(parseConfig(writeConfig(d)).channels()[0]->option("FORCEPV_CALC_L"), QString("1"));
    FakePv pv; Engine e(d, {}, &pv); e.start();
    auto n = d.channels()[0];
    QVERIFY(pv.numbers.contains("input:g"));
    QVERIFY(!e.state(n).mask[Disable]); // Waits for input G.
    pv.numbers["input:g"](0);           // 1 + 0 + 1 > 2 is false.
    QVERIFY(!e.state(n).mask[Disable]);
    pv.numbers["input:g"](1);           // 1 + 1 + 1 > 2 forces Disable.
    QVERIFY(e.state(n).mask[Disable]);
    QVERIFY(parseConfig("GROUP NULL root\nCHANNEL root pv\n$FORCEPV CALC D 1 0\n$FORCEPV_CALC A\n"
                        "$FORCEPV_CALC_F 1\n").warnings.isEmpty());
    // EPICS calc stops at L.
    QVERIFY_THROWS_EXCEPTION(ParseError, parseConfig("GROUP NULL root\nCHANNEL root pv\n$FORCEPV_CALC_M 1\n"));
  }
  void addThenDisableCachedAlarm_data() {
    QTest::addColumn<bool>("global"); QTest::addColumn<bool>("passive");
    QTest::addColumn<bool>("group"); QTest::addColumn<bool>("automatic");
    for (bool global : {false, true}) for (bool passive : {false, true})
      for (bool group : {false, true}) for (bool automatic : {false, true})
        QTest::newRow(qPrintable(QString("global-%1-passive-%2-group-%3-force-%4")
            .arg(global).arg(passive).arg(group).arg(automatic))) << global << passive << group << automatic;
  }
  void addThenDisableCachedAlarm() {
    QFETCH(bool, global); QFETCH(bool, passive); QFETCH(bool, group); QFETCH(bool, automatic);
    for (bool noLog : {false, true}) {
      auto d = parseConfig("GROUP NULL root\n$SEVRPV group-output\n$SEVRCOMMAND UP_MAJOR group-up\n"
                           "$SEVRCOMMAND DOWN_NO_ALARM group-down\nCHANNEL root pv D\n"
                           "$SEVRCOMMAND UP_MAJOR channel-up\n$SEVRPV output\n");
      FakePv pv; Engine e(d, {global, passive}, &pv); e.start();
      auto n = d.channels()[0]; auto root = d.root.get();
      e.event(n, {3, 2, 2, 1, "alarm"});
      e.setMask(n, Mask::parse("CD"));
      e.setMask(n, Mask::parse(noLog ? "CL" : "C"));
      QCOMPARE(e.state(n).severity, 2);
      QStringList commands; QVector<State> logs;
      e.command = [&](QString command) { commands << command; };
      e.alarmLog = [&](Node*, const State& state, qint64) { logs << state; };
      QVector<ObservationCause> causes;
      auto observer = e.observe([&](const AlarmObservation& observation) { causes << observation.cause; });
      pv.writes.clear(); e.history.clear();
      e.setMask(group ? root : n, Mask::parse(noLog ? "D" : "DL"), automatic);
      QCOMPARE(commands, passive ? QStringList() : QStringList({"channel-up", "group-up", "group-down"}));
      QCOMPARE(logs.size(), noLog ? 0 : 1);
      if (!logs.isEmpty()) {
        QCOMPARE(logs[0].severity, 2);
        QVERIFY(!logs[0].mask[Cancel]); QVERIFY(!logs[0].mask[Disable]); QVERIFY(!logs[0].mask[Log]);
      }
      QCOMPARE(e.history.size(), 1);
      QCOMPARE(pv.writes.size(), global && !passive ? 3 : 0);
      if (!pv.writes.isEmpty()) {
        QCOMPARE(pv.writes[0].name, QString("output"));
        QCOMPARE(pv.writes[0].kind, WriteKind::Severity); QCOMPARE(pv.writes[0].value, 2.0);
        QCOMPARE(pv.writes[1].name, QString("group-output"));
        QCOMPARE(pv.writes[1].kind, WriteKind::Severity); QCOMPARE(pv.writes[1].value, 2.0);
        QCOMPARE(pv.writes[2].name, QString("output"));
        QCOMPARE(pv.writes[2].kind, WriteKind::Severity); QCOMPARE(pv.writes[2].value, -1.0);
      }
      QCOMPARE(e.state(n).mask.text(), QString(noLog ? "-D---" : "-D--L"));
      QVERIFY(e.state(n).awaitingObservation); // A cached exposure is not a fresh CA observation.
      for (auto cause : causes) QCOMPARE(cause, ObservationCause::Suppression);
      QCOMPARE(e.state(root).severity, 0); QCOMPARE(e.state(root).unack, 0);
      QCOMPARE(e.state(root).counts[0], 1); QCOMPARE(e.state(root).counts[2], 0);
      QCOMPARE(e.state(root).maskCounts[Cancel], 0); QCOMPARE(e.state(root).maskCounts[Disable], 1);
      QCOMPARE(e.presentation(root).severity, 0); QCOMPARE(e.presentation(root).unack, 0);
      QVERIFY(!e.audible());
    }
  }

  void combinedMaskSideEffects() {
    for (bool group : {false, true}) for (bool automatic : {false, true}) {
      auto d = parseConfig("GROUP NULL root\nCHANNEL root pv D\n"
                           "$ACKPV output 7\n$SEVRPV severity\n");
      FakePv pv; Engine e(d, {true}, &pv); e.start();
      auto n = d.channels()[0];
      e.event(n, {0, 0, 2, 1, "cleared"});
      pv.writes.clear();
      e.setMask(group ? d.root.get() : n, Mask::parse("AT"), automatic);
      QCOMPARE(pv.writes.size(), 4);
      QCOMPARE(pv.writes[0].kind, WriteKind::Acknowledge);
      QCOMPARE(pv.writes[0].value, 2.0);
      QCOMPARE(pv.writes[1].kind, WriteKind::AckValue);
      QCOMPARE(pv.writes[1].value, 7.0);
      QCOMPARE(pv.writes[2].kind, WriteKind::Severity);
      QCOMPARE(pv.writes[2].value, 0.0);
      QCOMPARE(pv.writes[3].kind, WriteKind::AckTransient);
      QCOMPARE(e.state(n).unack, 0);
      QCOMPARE(e.state(n).mask.text(), QString("--AT-"));
    }
  }

  void combinedMaskAcknowledgementRestrictions() {
    for (bool passive : {false, true}) {
      auto d = parseConfig("GROUP NULL root\nCHANNEL root pv D\n$ACKPV output 7\n");
      FakePv pv; Engine e(d, {true, passive}, &pv); e.start();
      auto n = d.channels()[0]; e.event(n, {0, 0, 2, 1, "cleared"});
      pv.unwritable.insert("pv"); pv.writes.clear();
      e.setMask(n, Mask::parse("A"));
      QCOMPARE(e.state(n).unack, 2);
      QCOMPARE(pv.writes.size(), passive ? 0 : 1);
      if (!passive) QCOMPARE(pv.writes[0].kind, WriteKind::Acknowledge);
      // A later explicit enable can acknowledge once the channel is writable.
      e.setMask(n, Mask::parse("D"));
      pv.unwritable.clear(); pv.writes.clear(); e.setMask(n, Mask::parse("A"));
      QCOMPARE(e.state(n).unack, passive ? 2 : 0);
      QCOMPARE(pv.writes.size(), passive ? 0 : 2);
    }
  }

  void combinedMaskLogging() {
    for (bool global : {false, true}) for (bool noLog : {false, true}) {
      auto d = parseConfig(QString("GROUP NULL root\nCHANNEL root pv %1\n")
                           .arg(noLog ? "DL" : "D"));
      FakePv pv; Engine e(d, {global}, &pv); e.start();
      auto n = d.channels()[0]; e.event(n, {3, 2, 2, 1, "alarm"});
      QVector<State> logged;
      e.alarmLog = [&](Node*, const State& s, qint64) { logged << s; };
      e.setMask(n, Mask::parse(noLog ? "T" : "TL"));
      QCOMPARE(logged.size(), noLog ? 0 : 1);
      if (!logged.isEmpty()) {
        QCOMPARE(logged[0].severity, 2);
        QVERIFY(!logged[0].mask[Log]);
        QVERIFY(!logged[0].mask[AckT]); // ACKT changes after Enable, too.
      }
      QCOMPARE(e.state(n).mask[Log], !noLog);
      QVERIFY(e.state(n).mask[AckT]);
    }
  }

  void timedNoAckTraversal() {
    const QString config = "GROUP NULL root\nGROUP root branch\n"
        "CHANNEL branch nested\n$ACKPV output 2\n"
        "CHANNEL root direct\n$ACKPV output 1\n";
    for (bool roundTrip : {false, true}) for (bool expire : {false, true}) {
      auto d = parseConfig(config);
      if (roundTrip) d = parseConfig(writeConfig(d));
      FakePv pv; Engine e(d, {true}, &pv); e.start();
      qint64 elapsed = 1000; e.monotonicNow = [&] { return elapsed; };
      for (auto n : d.channels()) e.event(n, {3, 2, 2, 1, "alarm"});
      e.noAck(d.root.get(), true);
      for (auto n : d.channels()) e.event(n, {0, 0, 2, 1, "cleared"});
      pv.writes.clear();
      if (expire) { elapsed += 3600000; e.tick(); }
      else e.noAck(d.root.get(), false);
      QCOMPARE(pv.writes.size(), 4);
      QCOMPARE(pv.writes[0].name, QString("direct"));
      QCOMPARE(pv.writes[1].kind, WriteKind::AckValue);
      QCOMPARE(pv.writes[1].value, 1.0);
      QCOMPARE(pv.writes[2].name, QString("nested"));
      QCOMPARE(pv.writes[3].kind, WriteKind::AckValue);
      QCOMPARE(pv.writes[3].value, 2.0);
    }
  }

  // Documented in the user guide ($ACKPV, $FORCEPV) and the masks Help page:
  // with nobody acknowledging, a global active Force PV writes its requested
  // ACKT bit before an IOC ACKT is observed (without -caputackt), and its reset
  // acknowledges a cleared transient through ACKS and ACKPV.
  void forcePvAutomaticWrites() {
    for (bool passive : {false, true}) for (QString force : {"--A--", "-D---"}) {
      auto d = parseConfig("GROUP NULL root\n$FORCEPV gate " + force + " 1 0\n"
                           "CHANNEL root pv\n$ACKPV output 7\n");
      FakePv pv; Engine e(d, {true, passive}, &pv); e.start();
      auto n = d.channels()[0];
      QVERIFY(pv.writes.isEmpty());
      QVERIFY(pv.numbers.contains("gate"));
      pv.numbers["gate"](0); // First sample is the reset (normal) value.
      QCOMPARE(pv.writes.size(), passive ? 0 : 1);
      if (!passive) {
        QCOMPARE(pv.writes[0].name, QString("pv"));
        QCOMPARE(pv.writes[0].kind, WriteKind::AckTransient);
        QCOMPARE(pv.writes[0].value, 1.0);
      }
      e.event(n, {0, 0, 0, 1, "0"});
      pv.numbers["gate"](1);
      e.event(n, {3, 2, 2, 1, "alarm"});
      e.event(n, {0, 0, 2, 1, "cleared"}); // IOC ACKS retains MAJOR.
      pv.writes.clear();
      pv.numbers["gate"](0);
      QCOMPARE(pv.writes.size(), passive ? 0 : 2);
      if (!passive) {
        QCOMPARE(pv.writes[0].name, QString("pv"));
        QCOMPARE(pv.writes[0].kind, WriteKind::Acknowledge);
        QCOMPARE(pv.writes[0].value, 2.0);
        QCOMPARE(pv.writes[1].name, QString("output"));
        QCOMPARE(pv.writes[1].kind, WriteKind::AckValue);
        QCOMPARE(pv.writes[1].value, 7.0);
        QCOMPARE(e.state(n).unack, 0);
      }
    }
  }

  void timedNoAckPreservesDescendantTimers() {
    auto d = parseConfig("GROUP NULL root\nGROUP root branch\nCHANNEL branch nested\n"
                         "CHANNEL root direct\nCHANNEL root independent\n");
    Engine e(d); qint64 elapsed = 1000; e.monotonicNow = [&] { return elapsed; };
    auto root = d.root.get(), branch = root->children[0].get();
    auto direct = root->children[1].get(), independent = root->children[2].get();
    e.noAck(root, true); elapsed += 1000;
    e.noAck(branch, true); e.noAck(independent, true);
    elapsed = 3601000; e.tick();
    QVERIFY(!e.state(direct).mask[Ack]);
    QVERIFY(e.state(branch->children[0].get()).mask[Ack]);
    QVERIFY(e.state(independent).mask[Ack]);
    elapsed += 1000; e.tick();
    for (auto n : d.channels()) QVERIFY(!e.state(n).mask[Ack]);
  }

  void groupAcknowledgementOrder() {
    const QString config = "GROUP NULL root\nGROUP root branch\n"
        "CHANNEL branch nested\n$ACKPV output 2\n"
        "CHANNEL root direct\n$ACKPV output 1\n";
    for (bool roundTrip : {false, true}) {
      auto d = parseConfig(config);
      if (roundTrip) d = parseConfig(writeConfig(d));
      FakePv pv; Engine e(d, {true}, &pv); e.start();
      for (auto n : d.channels()) e.event(n, {3, 2, 2, 1, "alarm"});
      pv.writes.clear();
      e.acknowledge(d.root.get());
      QCOMPARE(pv.writes.size(), 4);
      QCOMPARE(pv.writes[0].name, QString("direct"));
      QCOMPARE(pv.writes[0].kind, WriteKind::Acknowledge);
      QCOMPARE(pv.writes[1].name, QString("output"));
      QCOMPARE(pv.writes[1].kind, WriteKind::AckValue);
      QCOMPARE(pv.writes[1].value, 1.0);
      QCOMPARE(pv.writes[2].name, QString("nested"));
      QCOMPARE(pv.writes[2].kind, WriteKind::Acknowledge);
      QCOMPARE(pv.writes[3].name, QString("output"));
      QCOMPARE(pv.writes[3].kind, WriteKind::AckValue);
      QCOMPARE(pv.writes[3].value, 2.0);
    }
  }

  void groupMaskTraversal_data() {
    QTest::addColumn<int>("action");
    for (int action = 0; action < 5; ++action)
      QTest::newRow(qPrintable(QString::number(action))) << action;
  }
  void groupMaskTraversal() {
    QFETCH(int, action);
    const QString config =
        "GROUP NULL root\n$SEVRCOMMAND DOWN_MINOR unexpected-minor\n"
        "$SEVRCOMMAND DOWN_NO_ALARM clear\n"
        "GROUP root branch\nCHANNEL branch major D\nCHANNEL root minor D\n";
    for (bool roundTrip : {false, true}) {
      auto d = parseConfig(config);
      if (roundTrip) d = parseConfig(writeConfig(d));
      Engine e(d);
      e.setMask(d.root.get(), {});
      for (auto n : d.channels()) e.event(n, {});
      for (auto n : d.channels()) e.event(n, {3, n->name == "major" ? 2 : 1, 0, 1, "alarm"});
      QStringList commands, visited;
      e.command = [&](QString command) { commands << command; };
      e.channelUpdated = [&](const ChannelUpdate& update) { visited << update.pv; };
      if (action < 2) e.setMask(d.root.get(), Mask::parse("D"), action == 1);
      else if (action < 4) e.resetMask(d.root.get(), action == 3);
      else e.modifyMask(d.root.get(), Disable, 1);
      QCOMPARE(visited, QStringList({"minor", "major"}));
      QCOMPARE(commands, QStringList({"clear"}));
      QCOMPARE(e.state(d.root.get()).severity, 0);
    }
  }
  void guidanceTerminatorComments_data() {
    QTest::addColumn<QString>("ending");
    QTest::newRow("comment") << "$END # first channel";
    QTest::newRow("mixed-case") << "  $End\t# first channel";
    QTest::newRow("prefix") << "$END# first channel";
  }
  void guidanceTerminatorComments() {
    QFETCH(QString, ending);
    auto d = parseConfig("GROUP NULL root\nCHANNEL root first\n$GUIDANCE\nFirst help\n" +
        ending + "\nCHANNEL root second\n$GUIDANCE\nSecond help\n$END\n");
    for (int pass = 0; pass < 2; ++pass) {
      QCOMPARE(d.channels().size(), 2);
      QCOMPARE(d.channels()[0]->name, QString("first"));
      QCOMPARE(d.channels()[0]->option("GUIDANCE_TEXT"), QString("First help"));
      QCOMPARE(d.channels()[1]->name, QString("second"));
      QCOMPARE(d.channels()[1]->option("GUIDANCE_TEXT"), QString("Second help"));
      FakePv pv; Engine engine(d, {}, &pv); engine.start();
      QVERIFY(pv.alarms.contains("first")); QVERIFY(pv.alarms.contains("second"));
      engine.stop();
      d = parseConfig(writeConfig(d));
    }
    // Also accept a commented terminator at EOF, without a later block to hide the error.
    QCOMPARE(parseConfig("GROUP NULL root\n$GUIDANCE\nHelp\n" + ending)
                 .root->option("GUIDANCE_TEXT"), QString("Help"));
  }
  void guidanceEndsAtAnyDollarLine_data() {
    QTest::addColumn<QString>("stray");
    QTest::newRow("directive") << "$ALIAS Pump A";
    QTest::newRow("spaced-end") << "  $ END";
    QTest::newRow("unknown") << "\t$EOF";
    QTest::newRow("next-block") << "$GUIDANCE";
  }
  void guidanceEndsAtAnyDollarLine() {
    // ALH ends inline guidance at any line whose first non-blank character is
    // '$' ("Invalid End" unless it is $END) and then reads pv:b and pv:c as
    // channels. Reject the block rather than swallow them into guidance text.
    QFETCH(QString, stray);
    QVERIFY_THROWS_EXCEPTION(ParseError,
        parseConfig("GROUP NULL top\nCHANNEL top pv:a\n$GUIDANCE\nCheck pump A.\n" + stray +
                    "\nCHANNEL top pv:b\nCHANNEL top pv:c\n$GUIDANCE\nCheck pump C.\n$END\n"));
    // The editor's save check rejects guidance text that ALH would end early.
    auto d = parseConfig("GROUP NULL top\nCHANNEL top pv:a\n");
    d.channels()[0]->setOption("GUIDANCE_TEXT", "Check pump A.\n" + stray + "\nCHANNEL top injected");
    QVERIFY_THROWS_EXCEPTION(ParseError, parseConfig(writeConfig(d)));
    // ALH's blanks are spaces and tabs; other text before '$' stays guidance.
    const auto text = QString(QChar(0xA0)) + "$5 fee";
    QCOMPARE(parseConfig("GROUP NULL top\n$GUIDANCE\n" + text + "\n$END\n").root->option("GUIDANCE_TEXT"),
             text);
  }
  void phoebusGuidanceDollarLinesEscaped() {
    QStringList notes;
    auto d = parsePhoebusXml(
        "<config name=\"root\"><pv name=\"pv\"><guidance><title>T</title><details>"
        "Check pump.\n$ALIAS Pump one\n  $END\nCHANNEL root injected</details></guidance></pv></config>",
        {}, &notes);
    QCOMPARE(d.channels().size(), 1);
    QCOMPARE(d.channels()[0]->option("GUIDANCE_TEXT"),
             QString("Check pump.\n\\$ALIAS Pump one\n  \\$END\nCHANNEL root injected"));
    QVERIFY(!notes.isEmpty());
    // Read the saved file with ALH's rule: the first '$' line ends a block.
    bool inGuidance = false;
    for (const auto& line : writeConfig(d).split('\n')) {
      const auto trimmed = line.trimmed();
      if (!inGuidance)
        inGuidance = trimmed == "$GUIDANCE";
      else if (trimmed.startsWith('$')) {
        QCOMPARE(trimmed, QString("$END"));
        inGuidance = false;
      }
    }
  }
  void countFilterIntegerBases_data() {
    QTest::addColumn<QString>("arguments");
    QTest::addColumn<int>("count"); QTest::addColumn<int>("seconds");
    QTest::newRow("octal") << "010 010" << 8 << 8;
    QTest::newRow("hexadecimal") << "0x2 0xA" << 2 << 10;
    QTest::newRow("decimal") << "10 10" << 10 << 10;
    QTest::newRow("signed") << "-01 +010" << -1 << 8;
    QTest::newRow("defaults") << "" << 1 << 1;
  }
  void countFilterIntegerBases() {
    QFETCH(QString, arguments); QFETCH(int, count); QFETCH(int, seconds);
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$ALARMCOUNTFILTER " + arguments + '\n');
    for (int pass = 0; pass < 2; ++pass) {
      QCOMPARE(d.channels()[0]->option("ALARMCOUNTFILTER"), QString("%1 %2").arg(count).arg(seconds));
      Engine engine(d); auto n = d.channels()[0];
      QCOMPARE(engine.state(n).filterCount, count);
      qint64 elapsed = 1000; engine.monotonicNow = [&] { return elapsed; };
      engine.event(n, {}); engine.event(n, {3, 2, 0, 1, "alarm"});
      elapsed += seconds * 1000 - 1; engine.tick();
      QCOMPARE(engine.state(n).severity, 0);
      ++elapsed; engine.tick(); QCOMPARE(engine.state(n).severity, 2);
      d = parseConfig(writeConfig(d));
    }
    for (const auto& bad : {"0xF4241 1", "-0x2 1", "1 -01", "1 0x80000000", "0x 1"}) {
      QVERIFY_THROWS_EXCEPTION(ParseError,
                               parseConfig("GROUP NULL root\nCHANNEL root pv\n$ALARMCOUNTFILTER " +
                                           QString(bad) + '\n'));
    }
  }

  void fixedArgumentDirectiveComments() {
    auto d = parseConfig(
        "$BEEPSEVERITY MAJOR # facility threshold\nGROUP NULL root\n"
        "$HEARTBEATPV beat 1 7 # watchdog\nCHANNEL root pv\n"
        "$SEVRPV out#put # severity mirror\n$BEEPSEVR INVALID # audio threshold\n"
        "$ACKPV ack 1 # acknowledge\n$ALARMCOUNTFILTER 2 5 # debounce\n"
        "$FORCEPV CALC D 1 NE # gate\n$FORCEPV_CALC A+B\n"
        "$FORCEPV_CALC_A input#pv # input\n$FORCEPV_CALC_B 1 # constant\n"
        "$COMMAND echo '# keep' # shell comment\n$ALIAS Label # keep\n"
        "$SEVRCOMMAND UP_MAJOR echo '# keep'\n$STATCOMMAND HIHI echo '# keep'\n"
        "$GUIDANCE https://example.invalid/help#section # keep\n"
        "$GUIDANCE\n# Keep this guidance line\n$END\n");
    for (int pass = 0; pass < 2; ++pass) {
      auto n = d.channels()[0];
      QCOMPARE(d.beepSeverity, 2);
      QCOMPARE(d.root->option("HEARTBEATPV"), QString("beat 1 7"));
      QCOMPARE(n->option("SEVRPV"), QString("out#put"));
      QCOMPARE(n->option("BEEPSEVR"), QString("INVALID"));
      QCOMPARE(n->option("ACKPV"), QString("ack 1"));
      QCOMPARE(n->option("ALARMCOUNTFILTER"), QString("2 5"));
      QCOMPARE(n->option("FORCEPV"), QString("CALC -D--- 1 NE"));
      QCOMPARE(n->option("FORCEPV_CALC_A"), QString("input#pv"));
      QCOMPARE(n->option("FORCEPV_CALC_B"), QString("1"));
      QCOMPARE(n->option("COMMAND"), QString("echo '# keep' # shell comment"));
      QCOMPARE(n->option("ALIAS"), QString("Label # keep"));
      QCOMPARE(n->option("SEVRCOMMAND"), QString("UP_MAJOR echo '# keep'"));
      QCOMPARE(n->option("STATCOMMAND"), QString("HIHI echo '# keep'"));
      QCOMPARE(n->option("GUIDANCE"), QString("https://example.invalid/help#section # keep"));
      QCOMPARE(n->option("GUIDANCE_TEXT"), QString("# Keep this guidance line"));
      d = parseConfig(writeConfig(d));
    }
    auto defaults = parseConfig("GROUP NULL root\n$HEARTBEATPV #beat # default interval/value\n"
        "CHANNEL root pv\n$FORCEPV #gate # default mask/values\n"
        "$ALARMCOUNTFILTER # default count/seconds\n");
    QCOMPARE(defaults.root->option("HEARTBEATPV"), QString("#beat"));
    QCOMPARE(defaults.channels()[0]->option("FORCEPV"), QString("#gate ----- 1 0"));
    QCOMPARE(defaults.channels()[0]->option("ALARMCOUNTFILTER"), QString("1 1"));
  }
  void singleTokenPvDirectives() {
    for (bool group : {false, true}) {
      const QString directives =
          "$SEVRPV - ignored placeholder\n$SEVRPV output extra tokens\n"
          "$SEVRPV ignored-output extra\n$FORCEPV CALC D 1 0\n"
          "$FORCEPV_CALC A+B+C+D+E+F\n"
          "$FORCEPV_CALC_A input\textra # comment\n"
          "$FORCEPV_CALC_A ignored-input extra\n"
          "$FORCEPV_CALC_B 1 extra\n$FORCEPV_CALC_C 0 extra\n"
          "$FORCEPV_CALC_D -2 extra\n$FORCEPV_CALC_E 2e0 extra\n"
          "$FORCEPV_CALC_F #input extra\n";
      auto d = parseConfig("GROUP NULL root\n" + (group ? directives : QString()) +
          "CHANNEL root pv\n" + (group ? QString() : directives));
      for (int pass = 0; pass < 2; ++pass) {
        auto n = d.channels()[0], target = group ? d.root.get() : n;
        QCOMPARE(target->option("SEVRPV"), QString("output"));
        const QStringList inputs = {"input", "1", "0", "-2", "2e0", "#input"};
        for (int i = 0; i < inputs.size(); ++i)
          QCOMPARE(target->option("FORCEPV_CALC_" + QString(QChar('A' + i))), inputs[i]);
        QVERIFY(!writeConfig(d).contains("extra"));
        FakePv pv; Engine e(d, {true}, &pv); e.start();
        QCOMPARE(pv.numbers.size(), 2);
        QVERIFY(pv.numbers.contains("input")); QVERIFY(pv.numbers.contains("#input"));
        e.event(n, {3, 2, 2, 1, "alarm"});
        QCOMPARE(pv.writes.size(), 1);
        QCOMPARE(pv.writes[0].name, QString("output"));
        QCOMPARE(pv.writes[0].kind, WriteKind::Severity);
        QCOMPARE(pv.writes[0].value, 2.0);
        pv.numbers["input"](0); pv.numbers["#input"](0);
        QCOMPARE(e.state(target).forceCurrent, 1.0);
        QVERIFY(e.state(n).mask[Disable]);
        pv.numbers["input"](-1);
        QCOMPARE(e.state(target).forceCurrent, 0.0);
        QVERIFY(!e.state(n).mask[Disable]);
        d = parseConfig(writeConfig(d));
      }
    }
  }

  void severityPvPlaceholder() {
    auto d = parseConfig("GROUP NULL root\n$SEVRPV -\n$SEVRPV - # placeholder\n"
        "$SEVRPV group-output\n$SEVRPV ignored-group-output\n$SEVRPV -\n"
        "CHANNEL root pv\n$SEVRPV -\n$SEVRPV output\n$SEVRPV ignored-output\n$SEVRPV -\n");
    for (int pass = 0; pass < 2; ++pass) {
      QCOMPARE(d.root->option("SEVRPV"), QString("group-output"));
      auto n = d.channels()[0];
      QCOMPARE(n->option("SEVRPV"), QString("output"));
      FakePv pv; Engine e(d, {true}, &pv); e.start();
      e.event(n, {3, 2, 2, 1, "alarm"});
      QCOMPARE(pv.writes.size(), 2);
      QCOMPARE(pv.writes[0].name, QString("output"));
      QCOMPARE(pv.writes[1].name, QString("group-output"));
      for (const auto& write : pv.writes) {
        QCOMPARE(write.kind, WriteKind::Severity); QCOMPARE(write.value, 2.0);
      }
      d = parseConfig(writeConfig(d));
    }
  }

  void forceResetRoundTrip_data() {
    QTest::addColumn<QString>("reset");
    for (auto value : {"0.000001", "1.2345e-6", "-1.23e-9", "0.12345678912345678", "1e100", "1.23456789e-100"})
      QTest::newRow(value) << QString(value);
  }
  void forceResetRoundTrip() {
    QFETCH(QString, reset);
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$FORCEPV gate D 2 " + reset + "\n");
    QTemporaryDir dir;
    for (int pass = 0; pass < 3; ++pass) {
      auto n = d.channels()[0];
      QCOMPARE(n->option("FORCEPV").section(' ', 3, 3).toDouble(), reset.toDouble());
      {
        Engine e(d);
        e.forceValue(n, 2); QVERIFY(e.state(n).mask[Disable]);
        e.forceValue(n, reset.toDouble()); QVERIFY(!e.state(n).mask[Disable]);
      }
      const auto text = writeConfig(d);
      QCOMPARE(writeConfig(parseConfig(text)), text);
      saveConfig(d, dir.filePath("saved"));
      d = loadConfig(dir.filePath("saved"));
    }
  }
  void forceValuesFitLegacyResetField_data() {
    QTest::addColumn<QString>("value");
    QTest::addColumn<QString>("saved");
    QTest::newRow("0.3") << "0.3" << "0.3";
    QTest::newRow("0.7") << "0.7" << "0.7";
    QTest::newRow("2.3") << "2.3" << "2.3";
    QTest::newRow("1e-5") << "1e-5" << "1e-05";
    QTest::newRow("-12.25") << "-12.25" << "-12.25";
  }
  void forceValuesFitLegacyResetField() {
    // Legacy ALH reads the reset token with "%9s" (alConfig.c) and resets the
    // mask only on exact equality (force.c); saved values must stay readable.
    QFETCH(QString, value); QFETCH(QString, saved);
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$FORCEPV gate D " + value + " " + value + "\n");
    const auto line = writeConfig(d).split('\n').filter("$FORCEPV").value(0);
    QCOMPARE(line, "$FORCEPV gate -D--- " + saved + " " + saved);
    const auto bytes = line.toLatin1();
    char command[21], name[65], mask[7], token[10];
    double force = 0, reset = 0;
    QCOMPARE(std::sscanf(bytes.constData(), "%20s%64s%6s%lf%9s", command, name, mask, &force, token), 5);
    QCOMPARE(std::sscanf(token, "%lf", &reset), 1);
    QVERIFY(force == value.toDouble());
    QVERIFY(reset == value.toDouble());
    // QtALH reads the saved text back to the same doubles.
    const auto reloaded = parseConfig(writeConfig(d)).channels()[0]->option("FORCEPV");
    QCOMPARE(reloaded, "gate -D--- " + saved + " " + saved);
    QVERIFY(reloaded.section(' ', 2, 2).toDouble() == value.toDouble());
    QVERIFY(reloaded.section(' ', 3, 3).toDouble() == value.toDouble());
  }
  void forceValuesRequireFiniteNumbers_data() {
    QTest::addColumn<QString>("number");
    QTest::addColumn<bool>("reset");
    for (const auto number : {"nan", "NaN", "+nan", "-nan", "inf", "-inf", "+infinity",
                              "1e309", "-1e309"})
      for (bool reset : {false, true})
        QTest::newRow(qPrintable(QString("%1-%2").arg(reset ? "reset" : "force", number)))
            << QString(number) << reset;
  }
  void forceValuesRequireFiniteNumbers() {
    QFETCH(QString, number); QFETCH(bool, reset);
    const QString expected = reset ? "FORCEPV reset value must be finite or NE"
                                   : "FORCEPV force value must be finite";
    for (bool group : {false, true}) for (const auto pv : {"gate", "CALC"}) {
      const QString declaration = "GROUP NULL root\n" +
          (group ? QString() : QString("CHANNEL root pv\n"));
      const QString directive = QString(pv) + " D " + (reset ? "1 " + number : number + " 0");
      const QString text = declaration + "$FORCEPV " + directive +
          (QString(pv) == "CALC" ? "\n$FORCEPV_CALC 1\n" : "\n");
      try {
        parseConfig(text);
        QFAIL("Nonfinite FORCEPV value was accepted");
      } catch (const ParseError& error) {
        const QString diagnostic = QString::fromLocal8Bit(error.what());
        QVERIFY2(diagnostic.contains(expected), qPrintable(diagnostic));
        QVERIFY2(diagnostic.contains(group ? "Line 2:" : "Line 3:"), qPrintable(diagnostic));
        QVERIFY2(diagnostic.contains(number), qPrintable(diagnostic));
      }
      // Editor candidates are serialized and reparsed before replacing the
      // current document; that path must reject the same invalid values.
      auto candidate = parseConfig(declaration);
      (group ? candidate.root.get() : candidate.channels()[0])->setOption("FORCEPV", directive);
      QVERIFY_THROWS_EXCEPTION(ParseError, parseConfig(writeConfig(candidate)));
    }
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QFile file(dir.filePath("nonfinite.alhConfig"));
    QVERIFY(file.open(QIODevice::WriteOnly));
    const QByteArray bytes = ("GROUP NULL root\n$FORCEPV gate D " +
        (reset ? "1 " + number : number + " NE") + "\n").toUtf8();
    QCOMPARE(file.write(bytes), qint64(bytes.size()));
    file.close();
    QVERIFY_THROWS_EXCEPTION(ParseError, loadConfig(file.fileName()));
  }
  void firstSuppressedMonitorUsesFilter_data() {
    QTest::addColumn<QString>("mask"); QTest::addColumn<bool>("global");
    QTest::addColumn<int>("count");
    for (auto mask : {"C", "D"}) for (bool global : {false, true}) for (int count : {-1, 0, 1})
      QTest::newRow(qPrintable(QString("%1-global%2-count%3").arg(mask).arg(global).arg(count)))
          << QString(mask) << global << count;
  }
  void firstSuppressedMonitorUsesFilter() {
    QFETCH(QString, mask); QFETCH(bool, global); QFETCH(int, count);
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv " + mask +
        "\n$ALARMCOUNTFILTER " + QString::number(count) + " 10\n$SEVRCOMMAND UP_MAJOR alarm\n");
    FakePv pv; Engine e(d, {global}, &pv); auto n = d.channels()[0];
    qint64 time = 1000; e.now = e.monotonicNow = [&] { return time; };
    QStringList commands; e.command = [&](QString command) { commands << command; };
    e.start(); e.setMask(n, {});
    e.event(n, {3, 2, 2, 1, "first"});
    QCOMPARE(e.state(n).severity, 0); QCOMPARE(e.state(n).unack, 0);
    QVERIFY(!e.audible()); QVERIFY(commands.isEmpty());
    time += 9999; e.tick(); QCOMPARE(e.state(n).severity, 0);
    ++time; e.tick(); QCOMPARE(e.state(n).severity, 2);
    QCOMPARE(e.state(n).unack, 2); QCOMPARE(commands, QStringList({"alarm"}));
  }
  void initialFilterInputDoesNotInventEdge() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv C\n$ALARMCOUNTFILTER 1 10\n");
    Engine e(d); auto n = d.channels()[0]; qint64 time = 1000;
    e.now = e.monotonicNow = [&] { return time; }; e.setMask(n, {});
    e.event(n, {3, 2, 0, 1, "short pulse"});
    ++time; e.event(n, {}); // First real in/out edge; initial input was ERROR.
    ++time; e.event(n, {3, 2, 0, 1, "second pulse"});
    QCOMPARE(e.state(n).severity, 0);
    time += 10000; e.tick(); QCOMPARE(e.state(n).severity, 2);
  }
  void intervalClocks_data() {
    QTest::addColumn<qint64>("correction");
    QTest::newRow("backwards") << qint64(-60000);
    QTest::newRow("forwards") << qint64(60000);
  }
  void intervalClocks() {
    QFETCH(qint64, correction);
    auto d = parseConfig("GROUP NULL root\n$HEARTBEATPV beat 1 7\n"
        "CHANNEL root filtered\n$ALARMCOUNTFILTER 0 1\nCHANNEL root timed\nCHANNEL root speaker\n");
    FakePv pv; Engine e(d, {true}, &pv);
    qint64 wall = 1700000000000LL, elapsed = 1000;
    e.now = [&] { return wall; }; e.monotonicNow = [&] { return elapsed; };
    const auto eventTime = wall;
    qint64 logged = -1; e.alarmLog = [&](Node*, const State&, qint64 stamp) { logged = stamp; };
    auto filtered = d.channels()[0], timed = d.channels()[1];
    e.start(); e.event(filtered, {}); e.event(timed, {});
    e.noAck(timed, true); e.silenceUntil = elapsed + 1000;
    e.event(d.channels()[2], {3, 2, 2, 1, "audible alarm"});
    e.event(filtered, {3, 2, 2, 1, "alarm"});
    wall += correction; e.tick();
    QVERIFY(!e.audible());
    QCOMPARE(e.heartbeatDelay(), 1000); QVERIFY(pv.writes.isEmpty());
    QCOMPARE(e.state(filtered).severity, 0); QVERIFY(e.state(timed).mask[Ack]);
    elapsed += 999; e.tick(); QCOMPARE(e.state(filtered).severity, 0);
    ++elapsed; e.tick();
    QCOMPARE(e.state(filtered).severity, 2); QCOMPARE(logged, eventTime);
    QCOMPARE(pv.writes.size(), 1); QCOMPARE(pv.writes[0].name, QString("beat"));
    QVERIFY(e.audible()); QVERIFY(e.state(timed).mask[Ack]);
    elapsed = 3601000; e.tick(); QVERIFY(!e.state(timed).mask[Ack]);
    QCOMPARE(pv.writes.size(), 2); // Delayed heartbeat skips catch-up bursts.
    QCOMPARE(e.channelUpdate(filtered).observedAt, wall);
  }
  void filterCountsEdgeAtClockOrigin() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$ALARMCOUNTFILTER 1 1\n");
    Engine e(d);
    auto n = d.channels()[0];
    qint64 elapsed = 0;
    e.monotonicNow = [&] { return elapsed; };
    e.event(n, {});
    e.event(n, {3, 2, 0, 1, "first"});
    QCOMPARE(e.state(n).severity, 0);
    elapsed = 100;
    e.event(n, {});
    elapsed = 200;
    e.event(n, {3, 2, 0, 1, "second"});
    QCOMPARE(e.state(n).severity, 2);
  }
  void filterEdgesUseMonotonicTime() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$ALARMCOUNTFILTER 1 1\n");
    Engine e(d); auto n = d.channels()[0]; qint64 wall = 1700000000000LL, elapsed = 1000;
    e.now = [&] { return wall; }; e.monotonicNow = [&] { return elapsed; };
    e.event(n, {}); e.event(n, {3, 2, 0, 1, "pulse"});
    elapsed += 100; e.event(n, {});
    elapsed += 2000; wall -= 60000;
    e.event(n, {3, 2, 0, 1, "new pulse"});
    QCOMPARE(e.state(n).severity, 0); // Old edges are outside the one-second window.
    elapsed += 1000; e.tick(); QCOMPARE(e.state(n).severity, 2);
  }

  void enableInitiallyDisabledBeforeObservation_data() {
    QTest::addColumn<bool>("global"); QTest::addColumn<bool>("automatic");
    for (bool global : {false, true}) for (bool automatic : {false, true})
      QTest::newRow(qPrintable(QString("global-%1-force-%2").arg(global).arg(automatic))) << global << automatic;
  }
  void enableInitiallyDisabledBeforeObservation() {
    QFETCH(bool, global); QFETCH(bool, automatic);
    auto d = parseConfig("GROUP NULL root\n$SEVRCOMMAND UP_ERROR group-error\n"
                         "CHANNEL root pv D\n$SEVRCOMMAND UP_ERROR channel-error\n$SEVRPV output\n");
    FakePv pv; Engine e(d, {global}, &pv); auto n = d.channels()[0];
    QStringList commands; e.command = [&](QString command) { commands << command; };
    e.start(); pv.writes.clear();
    QCOMPARE(e.state(n).severity, 0);
    e.setMask(d.root.get(), {}, automatic);
    QCOMPARE(e.state(n).unack, 0);
    QCOMPARE(e.state(d.root.get()).severity, 0);
    QVERIFY(!e.audible()); QVERIFY(commands.isEmpty());
    for (const auto& write : pv.writes)
      if (write.kind == WriteKind::Severity) QCOMPARE(write.value, 0.0);
    // A real monitoring failure must still raise ERROR after the channel is enabled.
    e.event(n, {ALARM_NSTATUS, 4, 0, -1, "0"});
    QCOMPARE(commands, QStringList({"channel-error", "group-error"}));
    QCOMPARE(e.state(n).severity, 4);
  }
  void cancelledDisableChangesDoNotWriteSeverity_data() {
    QTest::addColumn<bool>("group"); QTest::addColumn<bool>("automatic");
    for (bool group : {false, true}) for (bool automatic : {false, true})
      QTest::newRow(qPrintable(QString("group-%1-force-%2").arg(group).arg(automatic))) << group << automatic;
  }
  void cancelledDisableChangesDoNotWriteSeverity() {
    QFETCH(bool, group); QFETCH(bool, automatic);
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$SEVRPV output\n");
    FakePv pv; Engine e(d, {true}, &pv); e.start(); auto n = d.channels()[0];
    auto target = group ? d.root.get() : n;
    e.event(n, {3, 2, 2, 1, "20"});
    e.setMask(target, Mask::parse("D"), automatic);
    QCOMPARE(pv.writes.last().value, -1.0);
    e.setMask(target, Mask::parse("CD"), automatic); pv.writes.clear();
    for (auto mask : {"C", "CD", "C"}) e.setMask(target, Mask::parse(mask), automatic);
    QVERIFY(pv.writes.isEmpty());
    QCOMPARE(e.presentation(n).severity, 0);
    e.setMask(target, {}, automatic);
    QCOMPARE(pv.writes.size(), 1);
    QCOMPARE(pv.writes[0].name, QString("output"));
    QCOMPARE(pv.writes[0].value, 2.0);
  }
  void firstAlarmLoggingAfterSuppression_data() {
    QTest::addColumn<bool>("global"); QTest::addColumn<QString>("mask");
    for (bool global : {false, true}) for (auto mask : {"-----", "C", "D", "CL", "DL"})
      QTest::newRow(qPrintable(QString("global-%1-mask-%2").arg(global).arg(mask))) << global << QString(mask);
  }
  void firstAlarmLoggingAfterSuppression() {
    QFETCH(bool, global); QFETCH(QString, mask);
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv " + mask + "\n");
    Engine e(d, {global}); auto n = d.channels()[0];
    int records = 0; qint64 time = 1000; e.now = e.monotonicNow = [&] { return time; };
    e.alarmLog = [&](Node* channel, const State& state, qint64 stamp) {
      QCOMPARE(channel, n); QCOMPARE(state.severity, 2); QCOMPARE(stamp, time); ++records;
    };
    auto added = n->mask; added[Cancel] = false;
    if (n->mask[Cancel]) e.setMask(n, added);
    e.event(n, {3, 2, 2, 1, "20"});
    const int expected = (n->mask[Cancel] || n->mask[Disable]) && !n->mask[Log] ? 1 : 0;
    QCOMPARE(records, expected);
    e.event(n, {3, 2, 2, 1, "21"}); // Value-only callback must not duplicate the record.
    QCOMPARE(records, expected);
  }
  void reenableRecordsCachedAlarm_data() {
    QTest::addColumn<bool>("global"); QTest::addColumn<bool>("passive");
    QTest::addColumn<bool>("noLog"); QTest::addColumn<bool>("cancelled");
    for (int mode = 0; mode < 3; ++mode) for (bool noLog : {false, true}) for (bool cancelled : {false, true})
      QTest::newRow(qPrintable(QString("mode-%1-nolog-%2-cancel-%3").arg(mode).arg(noLog).arg(cancelled)))
          << (mode != 0) << (mode == 2) << noLog << cancelled;
  }
  void reenableRecordsCachedAlarm() {
    QFETCH(bool, global); QFETCH(bool, passive); QFETCH(bool, noLog); QFETCH(bool, cancelled);
    auto d = parseConfig("GROUP NULL root\n$SEVRCOMMAND UP_MAJOR group-alarm\n"
                         "CHANNEL root pv\n$SEVRCOMMAND UP_MAJOR channel-alarm\n"
                         "$STATCOMMAND HIHI status-alarm\n$SEVRPV output\n");
    FakePv pv; Engine e(d, {global, passive}, &pv); auto n = d.channels()[0];
    qint64 time = 1000; e.now = e.monotonicNow = [&] { return time; };
    e.event(n, {}); e.setMask(n, Mask::parse("D")); e.event(n, {3, 2, 2, 1, "20"});
    if (cancelled) { e.setMask(n, Mask::parse("CD")); e.setMask(n, Mask::parse("C")); }
    e.history.clear(); pv.writes.clear();
    int records = 0; QStringList commands;
    e.alarmLog = [&](Node* channel, const State& state, qint64 stamp) {
      QCOMPARE(channel, n); QCOMPARE(state.status, 3); QCOMPARE(state.severity, 2);
      QCOMPARE(state.value, QString("20")); QCOMPARE(stamp, time); ++records;
    };
    e.command = [&](QString command) { commands << command; };
    // Enable logs before this request changes NoLog; later alarms use the new bit.
    time = 2000; e.setMask(d.root.get(), Mask::parse(noLog ? "L" : "-----"));
    QCOMPARE(records, 1);
    QCOMPARE(e.history.size(), 1);
    QVERIFY(e.history[0].endsWith(" pv HIHI MAJOR 20"));
    QVERIFY(e.history[0].startsWith(QDateTime::fromMSecsSinceEpoch(time).toString("dd-MMM-yyyy HH:mm:ss")));
    QCOMPARE(commands, passive ? QStringList() : QStringList({"channel-alarm", "group-alarm"}));
    QCOMPARE(e.state(d.root.get()).counts[2], 1);
    QCOMPARE(e.state(d.root.get()).unack, 2);
    QCOMPARE(pv.writes.size(), global && !passive ? 1 : 0);
    e.setMask(n, Mask::parse(noLog ? "L" : "-----"));
    e.event(n, {3, 2, 2, 1, "21"});
    QCOMPARE(records, 1); QCOMPARE(e.history.size(), 1); QCOMPARE(commands.size(), passive ? 0 : 2);
    QCOMPARE(pv.writes.size(), global && !passive ? 1 : 0);
    e.alarmLog = [&](Node*, const State&, qint64) { ++records; };
    e.event(n, {4, 1, 2, 1, "10"});
    QCOMPARE(records, noLog ? 1 : 2);
  }

  void globalGroupAcknowledgesSuppressedChildren() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root active\nCHANNEL root disabled -D---\n"
                         "CHANNEL root noack --A--\nCHANNEL root shelf\n"
                         "GROUP root suppressed\nCHANNEL suppressed hidden -D---\n");
    FakePv pv; Engine e(d, {true}, &pv);
    for (auto n : d.channels()) e.event(n, {3, 2, 2, 1, "2"});
    e.shelve(d.channels()[3], 10, "maintenance", "tester");
    e.acknowledge(d.root.get());
    QStringList names;
    for (const auto& write : pv.writes)
      if (write.kind == WriteKind::Acknowledge) names << write.name;
    QCOMPARE(names, QStringList({"active", "disabled", "noack"}));
    // Wait for IOC confirmation; suppressed latches must not be cleared optimistically.
    QCOMPARE(e.state(d.channels()[1]).unack, 2);
    for (int i = 0; i < 3; ++i) e.event(d.channels()[i], {3, 2, 0, 1, "2"});
    e.setMask(d.channels()[1], {}); e.setMask(d.channels()[2], {});
    QCOMPARE(e.presentation(d.channels()[1]).unack, 0);
    QCOMPARE(e.presentation(d.channels()[2]).unack, 0);
    QCOMPARE(e.state(d.channels()[3]).unack, 2);
    QCOMPARE(e.state(d.channels()[4]).unack, 2);
  }
  void globalGroupAcknowledgesSuppressedChannelsInVisitedSubgroups() {
    // ALH's ackGroup visits every subgroup with an unmasked unacknowledged
    // alarm and writes ACKS/ACKPV to its Disabled and NoAck channels as well.
    auto d = parseConfig("GROUP NULL root\nCHANNEL root a\nGROUP root sub\nCHANNEL sub b\n"
                         "CHANNEL sub d -D---\n$ACKPV out 1\nCHANNEL sub n --A--\n"
                         "CHANNEL sub s\nGROUP sub hidden\nCHANNEL hidden h -D---\n");
    FakePv pv; Engine e(d, {true}, &pv);
    for (auto c : d.channels()) e.event(c, {3, 2, 2, 1, "2"});
    QCOMPARE(d.channels()[4]->name, QString("s"));
    e.shelve(d.channels()[4], 10, "maintenance", "tester");
    e.acknowledge(d.root.get());
    QStringList acknowledged, actions;
    for (const auto& write : pv.writes)
      (write.kind == WriteKind::Acknowledge ? acknowledged : actions) << write.name;
    QCOMPARE(acknowledged, QStringList({"a", "b", "d", "n"}));
    QCOMPARE(actions, QStringList({"out"}));
  }
  void silenceCurrentDownwardTransitions_data() {
    QTest::addColumn<bool>("global"); QTest::addColumn<bool>("shelved");
    QTest::newRow("local") << false << false;
    QTest::newRow("global") << true << false;
    QTest::newRow("shelved") << false << true;
  }
  void silenceCurrentDownwardTransitions() {
    QFETCH(bool, global); QFETCH(bool, shelved);
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv ---T-\n");
    Engine e(d, {global}); auto n = d.channels()[0];
    e.event(n, {0, 0, 0, 0, "0"}); e.event(n, {3, 2, 2, 0, "2"});
    if (shelved) e.shelve(n, 10, "maintenance", "tester");
    e.silenceCurrent = true;
    e.event(n, {4, 1, 1, 0, "1"});
    QCOMPARE(e.state(n).unack, 1);
    QCOMPARE(e.silenceCurrent, shelved);
    QCOMPARE(e.audible(), !shelved);
    // Value-only changes and clears below the threshold do not end silence.
    e.silenceCurrent = true;
    e.event(n, {4, 1, 1, 0, "1.1"}); QVERIFY(e.silenceCurrent);
    e.event(n, {0, 0, 0, 0, "0"}); QVERIFY(e.silenceCurrent);
  }

  void shelvingLifecycle() {
    auto d = parseConfig("GROUP NULL root\nGROUP root branch\nCHANNEL branch pv\nCHANNEL root other\n");
    Engine e(d);
    qint64 time = 1000; e.now = e.monotonicNow = [&] { return time; };
    auto n = d.channels()[0]; auto other = d.channels()[1]; auto root = d.root.get();
    QStringList operations; int records = 0;
    e.operation = [&](Node*, const QString& text, OperationKind) { operations << text; };
    e.alarmLog = [&](Node*, const State&, qint64) { ++records; };
    for (auto c : d.channels()) e.event(c, {});
    e.event(n, {3, 1, 0, 1, {}});
    QVERIFY(e.audible());
    QCOMPARE(e.shelve(n, 1, "  Testing hardware  ", "tester"), 1);
    const auto deadline = e.state(n).shelf.until;
    QCOMPARE(e.state(n).shelf.reason, QString("Testing hardware"));
    QCOMPARE(e.state(n).unack, 1);
    QCOMPARE(e.presentation(root).shelved, 1);
    QCOMPARE(e.presentation(root).severity, 0);
    QCOMPARE(e.presentation(root).counts[0], 1); // Shelved is not counted as healthy.
    QVERIFY(!e.audible());
    e.silenceCurrent = true;
    e.event(n, {3, 2, 0, 1, {}});
    QVERIFY(e.silenceCurrent); // A hidden escalation cannot reset current-alarm silence.
    e.event(n, {});
    QCOMPARE(e.state(n).unack, 2);
    QCOMPARE(records, 3);
    e.event(other, {3, 1, 0, 1, {}});
    e.acknowledge(root);
    QCOMPARE(e.state(other).unack, 0);
    QCOMPARE(e.state(n).unack, 2);
    e.acknowledge(n); // Direct acknowledgement also requires unshelving first.
    QCOMPARE(e.state(n).unack, 2);
    time = deadline - 1; e.tick(); QVERIFY(e.state(n).shelf.until);
    time = deadline; e.tick();
    QCOMPARE(e.presentation(root).shelved, 0);
    QCOMPARE(e.presentation(root).unack, 2);
    QCOMPARE(e.state(n).severity, 0);
    QVERIFY(e.audible());
    QVERIFY(operations.last().startsWith("Shelf expired /root/branch/pv"));
    const int logs = operations.size(); e.tick(); QCOMPARE(operations.size(), logs);
    e.acknowledge(n); QCOMPARE(e.state(n).unack, 0);
  }
  void localAcknowledgementOfShelvedAlarmsIsNotLogged() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\nCHANNEL root other\n");
    Engine e(d); auto n = d.channels()[0], other = d.channels()[1], root = d.root.get();
    QStringList sequence;
    e.operation = [&](Node*, const QString& text, OperationKind kind) {
      if (kind == OperationKind::AckGroup || kind == OperationKind::AckChannel) sequence << text.trimmed();
    };
    e.acknowledgement = [&](Node* c) { sequence << "ack " + c->name; };
    for (auto c : d.channels()) e.event(c, {});
    e.event(n, {3, 2, 0, 1, "2"});
    e.shelve(n, 10, "maintenance", "tester");
    // Shelved alarms are skipped, so no acknowledgement may be recorded.
    e.acknowledge(n); e.acknowledge(root);
    QCOMPARE(sequence.join(" | "), QString()); QCOMPARE(e.state(n).unack, 2);
    // An acknowledgement that clears an unshelved alarm still logs the summary first.
    e.event(other, {3, 1, 0, 1, "1"});
    e.acknowledge(root);
    QCOMPARE(sequence.size(), 2); QVERIFY(sequence[0].startsWith("Local Ack Group ("));
    QCOMPARE(sequence[1], QString("ack other"));
    QCOMPARE(e.state(n).unack, 2); QCOMPARE(e.state(other).unack, 0);
  }
  void shelfReturnEndsSilenceCurrent_data() {
    QTest::addColumn<bool>("expire"); QTest::addColumn<bool>("acknowledged");
    QTest::newRow("expiry") << true << false;
    QTest::newRow("unshelve") << false << false;
    QTest::newRow("acknowledged-expiry") << true << true;
  }
  void shelfReturnEndsSilenceCurrent() {
    // Documented: an audible unacknowledged alarm returning from a shelf ends
    // Silence Current, like a new alarm; Silence Forever and timed silence remain.
    QFETCH(bool, expire); QFETCH(bool, acknowledged);
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n");
    Engine e(d);
    qint64 time = 1000; e.now = e.monotonicNow = [&] { return time; };
    auto n = d.channels()[0];
    e.event(n, {});
    e.event(n, {3, 2, 0, 1, {}});
    if (acknowledged) e.acknowledge(n);
    e.setSilenceCurrent(true);
    QCOMPARE(e.shelve(n, 1, "maintenance", "tester"), 1);
    if (expire) { time = e.state(n).shelf.until; e.tick(); }
    else e.unshelve(n);
    QVERIFY(!e.state(n).shelf.until);
    QCOMPARE(e.silenceCurrent, acknowledged);
  }
  void shelvingUsernameAttribution() {
    auto doc = parseConfig("GROUP NULL root\nCHANNEL root pv\n");
    Engine engine(doc); qint64 now = 1000; engine.now = engine.monotonicNow = [&] { return now; };
    auto channel = doc.channels()[0];
    QStringList logs;
    engine.operation = [&](Node*, const QString& text, OperationKind) { logs << text; };
    for (const auto& user : QStringList{"", "   ", "two names", "bad\nuser", "bad\tuser",
                                        QString(121, 'x'), QString("bad") + QChar(0)}) {
      QVERIFY_THROWS_EXCEPTION(ParseError, engine.shelve(channel, 1, "reason", user));
      QCOMPARE(engine.state(channel).shelf.until, qint64(0));
    }
    QCOMPARE(engine.shelve(channel, 1, "reason", "  operator_one  "), 1);
    QCOMPARE(engine.state(channel).shelf.username, QString("operator_one"));
    QVERIFY(logs.last().contains(" username=operator_one "));
    engine.shelve(doc.root.get(), 2, "group", "operator_two");
    QCOMPARE(engine.state(channel).shelf.username, QString("operator_one"));
    QCOMPARE(engine.shelve(channel, 3, "extended", "operator_two", true), 1);
    QVERIFY(logs.last().contains("username=operator_two previous_username=operator_one"));
    QCOMPARE(engine.shelves().first().shelf.username, QString("operator_two"));
    auto copy = parseConfig(writeConfig(doc)); Engine restored(copy); restored.now = restored.monotonicNow = [&] { return now; };
    restored.restoreShelves(engine.shelves());
    QCOMPARE(restored.state(copy.channels()[0]).shelf.username, QString("operator_two"));
    now = engine.state(channel).shelf.until; engine.tick();
    QVERIFY(logs.last().contains("shelved_by=operator_two"));
    QVERIFY(engine.state(channel).shelf.username.isEmpty());
  }

  void shelvingValidationAndGroups() {
    auto d = parseConfig("GROUP NULL root\nGROUP root branch\nCHANNEL branch one\nCHANNEL branch two\nCHANNEL root three\n");
    Engine e(d); qint64 time = 1000; e.now = e.monotonicNow = [&] { return time; };
    auto channels = d.channels(); auto root = d.root.get();
    for (auto c : channels) e.event(c, {3, 2, 0, 1, {}});
    QVERIFY_THROWS_EXCEPTION(ParseError, e.shelve(root, 0, "reason", "tester"));
    QVERIFY_THROWS_EXCEPTION(ParseError, e.shelve(root, Engine::MaximumShelfMinutes + 1, "reason", "tester"));
    QVERIFY_THROWS_EXCEPTION(ParseError, e.shelve(root, 60, "  ", "tester"));
    QVERIFY_THROWS_EXCEPTION(ParseError, e.shelve(root, 60, "line\nline", "tester"));
    QVERIFY_THROWS_EXCEPTION(ParseError, e.shelve(root, 60, QString(241, 'a'), "tester"));
    QCOMPARE(e.presentation(root).shelved, 0);
    QCOMPARE(e.shelve(channels[0], 15, "individual", "tester"), 1);
    auto first = e.state(channels[0]).shelf.until;
    time += 1000;
    QCOMPARE(e.shelve(root, 60, "group", "tester"), 2);
    QCOMPARE(e.state(channels[0]).shelf.until, first);
    QCOMPARE(e.state(channels[0]).shelf.reason, QString("individual"));
    QCOMPARE(e.presentation(root).shelved, 3);
    QCOMPARE(e.presentation(channels[0]->parent).shelved, 2);
    QCOMPARE(e.shelve(root, 60, "no change", "tester"), 0);
    QCOMPARE(e.shelve(channels[0], 1440, "extended", "tester", true), 1);
    QVERIFY(e.state(channels[0]).shelf.until > first);
    QCOMPARE(e.shelve(channels[0], Engine::MaximumShelfMinutes, "maximum", "tester", true), 1);
    QCOMPARE(e.state(channels[0]).shelf.until, time + qint64(365) * 24 * 60 * 60000);
    e.unshelve(channels[0]->parent);
    QCOMPARE(e.presentation(root).shelved, 1);
    QCOMPARE(e.presentation(root).unack, 2);
    QCOMPARE(e.presentation(root).counts[2], 2);
    e.unshelve(root); QCOMPARE(e.presentation(root).shelved, 0);
    QCOMPARE(e.presentation(root).counts[2], 3);
    // Clock moves back; absolute expiry is retained. A forward jump expires it.
    e.shelve(root, 1, "clock", "tester"); const auto deadline = e.state(channels[0]).shelf.until;
    time -= 100000; e.tick(); QCOMPARE(e.presentation(root).shelved, 3);
    time = deadline + 86400000; e.tick(); QCOMPARE(e.presentation(root).shelved, 0);
  }
  void shelvingDurationUsesOneClockReading() {
    // A shelf of N minutes lasts N minutes from the moment it is applied, even
    // when the wall clock ticks between readings. A second reading once made
    // a one-minute shelf fall just short of its minimum and be refused.
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\nCHANNEL root other\n");
    Engine e(d);
    qint64 time = 1000;
    e.now = [&] { return time++; };
    const auto channels = d.channels();
    const auto start = time;
    QCOMPARE(e.shelve(channels[0], 1, "brief", "tester"), 1);
    QCOMPARE(e.state(channels[0]).shelf.until, start + 60000);
    QCOMPARE(e.shelve(channels[1], Engine::MaximumShelfMinutes, "longest", "tester"), 1);
    // An absolute deadline still needs a full minute from the time it is applied.
    QVERIFY_THROWS_EXCEPTION(ParseError, e.shelveUntil(channels[0], time + 59999, "late", "tester", true));
    QCOMPARE(e.shelveUntil(channels[0], time + 60001, "until", "tester", true), 1);
  }
  void shelvingDeadlineBoundaries() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n");
    Engine e(d);
    auto channel = d.channels()[0];
    const auto minimum = std::numeric_limits<qint64>::min();
    const auto maximum = std::numeric_limits<qint64>::max();
    qint64 time = maximum - 60000;
    e.now = [&] { return time; };
    QCOMPARE(e.shelveUntil(channel, maximum, "last minute", "tester"), 1);
    QCOMPARE(e.state(channel).shelf.until, maximum);
    e.unshelve(channel);
    QCOMPARE(e.shelve(channel, 1, "last minute", "tester"), 1);
    QCOMPARE(e.state(channel).shelf.until, maximum);
    ++time;
    QVERIFY_THROWS_EXCEPTION(ParseError, e.shelve(channel, 1, "overflow", "tester", true));
    QCOMPARE(e.state(channel).shelf.until, maximum);
    e.unshelve(channel);
    time = minimum;
    // Ordered endpoints need not have a representable signed difference.
    // Under UBSan this used to overflow before rejecting the invalid interval.
    QVERIFY_THROWS_EXCEPTION(ParseError, e.shelveUntil(channel, maximum, "too long", "tester"));
    QVERIFY(!e.state(channel).shelf.until);
    QCOMPARE(e.shelveUntil(channel, minimum + 60000, "first minute", "tester"), 1);
    QCOMPARE(e.state(channel).shelf.until, minimum + 60000);
    time = maximum;
    QVERIFY_THROWS_EXCEPTION(ParseError, e.shelveUntil(channel, minimum, "past", "tester", true));
    QCOMPARE(e.state(channel).shelf.until, minimum + 60000);
  }
  void shelvingPreservesExternalEffects_data() {
    QTest::addColumn<bool>("global"); QTest::addColumn<bool>("passive");
    QTest::newRow("local") << false << false;
    QTest::newRow("global") << true << false;
    QTest::newRow("passive-local") << false << true;
    QTest::newRow("passive-global") << true << true;
  }
  void shelvingPreservesExternalEffects() {
    QFETCH(bool, global); QFETCH(bool, passive);
    const QString config = "GROUP NULL root\n$SEVRPV groupSevr\n$SEVRCOMMAND UP_ANY groupUp\n"
        "$SEVRCOMMAND DOWN_ANY groupDown\nCHANNEL root pv\n$SEVRPV pvSevr\n$ACKPV ack 1\n"
        "$SEVRCOMMAND UP_ANY up\n$SEVRCOMMAND DOWN_ANY down\n$STATCOMMAND HIHI status\n";
    auto a = parseConfig(config), b = parseConfig(config);
    FakePv pa, pb; EngineOptions o; o.global = global; o.passive = passive;
    Engine ea(a, o, &pa), eb(b, o, &pb);
    QStringList ca, cb, la, lb; qint64 time = 1000;
    ea.now = ea.monotonicNow = eb.now = eb.monotonicNow = [&] { return time; };
    ea.command = [&](const QString& text) { ca << text; };
    eb.command = [&](const QString& text) { cb << text; };
    ea.alarmLog = [&](Node*, const State& st, qint64) { la << QString::number(st.severity); };
    eb.alarmLog = [&](Node*, const State& st, qint64) { lb << QString::number(st.severity); };
    ea.start(); eb.start();
    auto na = a.channels()[0], nb = b.channels()[0];
    ea.event(na, {}); eb.event(nb, {});
    ea.shelve(na, 1, "maintenance", "tester");
    for (const Event& ev : {Event{3, 1, 1, 1, {}}, Event{3, 2, 2, 1, {}}, Event{0, 0, 2, 1, {}}, Event{0, 0, 0, 1, {}}, Event{0, 4, 4, 1, {}}, Event{0, 0, 4, 1, {}}}) {
      ea.event(na, ev); eb.event(nb, ev);
      QVERIFY(!ea.audible());
      QCOMPARE(ea.state(na).unack, eb.state(nb).unack);
    }
    time += 60000; ea.tick(); eb.tick();
    QCOMPARE(ca, cb); QCOMPARE(la, lb); QCOMPARE(pa.writes.size(), pb.writes.size());
    for (int i = 0; i < pa.writes.size(); ++i) {
      QCOMPARE(pa.writes[i].name, pb.writes[i].name);
      QCOMPARE(pa.writes[i].value, pb.writes[i].value);
      QCOMPARE(pa.writes[i].kind, pb.writes[i].kind);
    }
    QCOMPARE(ea.state(a.root.get()).severity, eb.state(b.root.get()).severity);
    QCOMPARE(ea.presentation(a.root.get()).unack, eb.presentation(b.root.get()).unack);
    const int count = pa.writes.size(); const int commands = ca.size();
    ea.shelve(na, 1, "again", "tester"); ea.shelve(na, 2, "extend", "tester", true); ea.unshelve(na);
    QCOMPARE(pa.writes.size(), count); QCOMPARE(ca.size(), commands);
  }
  void shelvingMaskAndFilterInteractions() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$ALARMCOUNTFILTER -1 2\n"
                         "$FORCEPV gate -D--- 1 0\n");
    Engine e(d); qint64 time = 1000; e.now = e.monotonicNow = [&] { return time; };
    auto n = d.channels()[0]; auto root = d.root.get();
    e.event(n, {}); e.shelve(n, 1, "filter", "tester");
    const auto until = e.state(n).shelf.until;
    e.event(n, {3, 2, 0, 1, {}}); time += 2000; e.tick();
    QCOMPARE(e.state(n).severity, 2); QCOMPARE(e.presentation(root).severity, 0);
    e.noAck(n, true); QCOMPARE(e.state(n).shelf.until, until);
    e.noAck(n, false); QCOMPARE(e.state(n).shelf.until, until);
    e.forceValue(n, 1); QVERIFY(e.state(n).mask[Disable]);
    time = until; e.tick(); QVERIFY(!e.state(n).shelf.until);
    QCOMPARE(e.presentation(root).severity, 0);
    e.forceValue(n, 0); QCOMPARE(e.presentation(root).severity, 2);
    e.shelve(n, 1, "cancel", "tester"); e.setMask(n, Mask::parse("C"));
    time += 60000; e.tick(); QCOMPARE(e.presentation(root).severity, 0);
    e.resetMask(n); e.event(n, {3, 2, 0, 1, {}}); time += 2000; e.tick();
    e.shelve(n, 1, "beep", "tester"); e.setBeep(root, 3); e.unshelve(n);
    QVERIFY(!e.audible()); e.setBeep(root, 1); QVERIFY(e.audible());
    e.shelve(n, 1, "silence", "tester"); e.silenceForever = true;
    time += 60000; e.tick(); QVERIFY(!e.audible());
    e.silenceForever = false; e.silenceUntil = time + 1000; QVERIFY(!e.audible());
    time += 1000; QVERIFY(e.audible());
  }
  void shelvingReloadIdentityAndLatches() {
    const QString original = "GROUP NULL root\nGROUP root a\nCHANNEL a same\nCHANNEL a removed\n"
                             "GROUP root b\nCHANNEL b same\n";
    auto d = parseConfig(original); Engine e(d); qint64 time = 1000; e.now = e.monotonicNow = [&] { return time; };
    for (auto n : d.channels()) { e.event(n, {3, 2, 0, 1, {}}); e.event(n, {}); }
    e.shelve(d.root.get(), 10, "work", "tester"); auto saved = e.shelves();
    auto replacement = parseConfig("GROUP NULL root\nGROUP root b\nCHANNEL b same\n"
        "GROUP root a\nCHANNEL a added\nCHANNEL a same\n");
    Engine next(replacement); next.now = next.monotonicNow = [&] { return time; };
    QStringList operations; next.operation = [&](Node*, const QString& text, OperationKind) { operations << text; };
    next.restoreShelves(saved);
    QCOMPARE(next.presentation(replacement.root.get()).shelved, 2);
    QCOMPARE(operations.size(), 1); QVERIFY(operations[0].contains("/root/a/removed"));
    for (auto n : replacement.channels()) next.event(n, {});
    auto channels = replacement.channels();
    QCOMPARE(next.state(channels[0]).unack, 2); QCOMPARE(next.state(channels[2]).unack, 2);
    QCOMPARE(next.state(channels[1]).shelf.until, qint64(0));
    QCOMPARE(next.state(replacement.root.get()).unackCounts[2], 2);
    time += 600000; next.tick();
    QCOMPARE(next.presentation(replacement.root.get()).unackCounts[2], 2);
    next.acknowledge(replacement.root.get());
    QCOMPARE(next.presentation(replacement.root.get()).unack, 0);
    // Expired during reload, latches still return; a new runtime inherits nothing.
    Engine expired(d); expired.now = expired.monotonicNow = [&] { return time; }; expired.restoreShelves(saved);
    for (auto n : d.channels()) expired.event(n, {});
    QCOMPARE(expired.presentation(d.root.get()).shelved, 0);
    QCOMPARE(expired.presentation(d.root.get()).unack, 2);
    Engine fresh(d); QCOMPARE(fresh.presentation(d.root.get()).shelved, 0);
    Engine global(d, {true}); global.now = global.monotonicNow = [&] { return qint64(1000); }; global.restoreShelves(saved);
    for (auto n : d.channels()) global.event(n, {0, 0, 0, 1, {}});
    global.unshelve(d.root.get()); QCOMPARE(global.presentation(d.root.get()).unack, 0);
  }
  void shelvingAmbiguousReload() {
    const QString config = "GROUP NULL root\nCHANNEL root same\nCHANNEL root same\n";
    auto d = parseConfig(config); Engine e(d);
    e.shelve(d.channels()[0], 60, "duplicate", "tester"); auto saved = e.shelves();
    QVERIFY(!saved[0].unique);
    auto single = parseConfig("GROUP NULL root\nCHANNEL root same\n"); Engine next(single);
    next.restoreShelves(saved); QCOMPARE(next.presentation(single.root.get()).shelved, 0);
    next.shelve(single.root.get(), 60, "unique", "tester");
    Engine duplicate(d); duplicate.restoreShelves(next.shelves());
    QCOMPARE(duplicate.presentation(d.root.get()).shelved, 0);
  }
  void shelvingTenThousandChannels() {
    QString config = "GROUP NULL root\n";
    for (int i = 0; i < 10000; ++i) config += QString("CHANNEL root pv%1\n").arg(i);
    auto d = parseConfig(config); Engine e(d); qint64 time = 1000; e.now = e.monotonicNow = [&] { return time; };
    QElapsedTimer elapsed; elapsed.start();
    e.shelve(d.root.get(), 1, "large group", "tester");
    for (auto n : d.channels()) e.event(n, {3, 2, 0, 1, {}});
    QCOMPARE(e.presentation(d.root.get()).shelved, 10000);
    QCOMPARE(e.presentation(d.root.get()).severity, 0);
    time += 60000; e.tick();
    QCOMPARE(e.presentation(d.root.get()).counts[2], 10000);
    QCOMPARE(e.presentation(d.root.get()).unackCounts[2], 10000);
    e.acknowledge(d.root.get()); QCOMPARE(e.presentation(d.root.get()).unack, 0);
    qInfo() << "10000-channel shelf, events, expiry and acknowledgement (ms):" << elapsed.elapsed();
  }

  void sampleRoundTrip() {
    auto d = loadConfig("../alh/test.alhConfig");
    QCOMPARE(d.channels().size(), 10);
    auto s = writeConfig(d);
    QCOMPARE(writeConfig(parseConfig(s)), s);
  }
  void directives() {
    auto d = parseConfig(R"($BEEPSEVERITY MAJOR
GROUP NULL root
$HEARTBEATPV beat 0.1 7
$SEVRPV severity
$FORCEPV CALC -D--- 1 NE
$FORCEPV_CALC A+B
$FORCEPV_CALC_A one
$FORCEPV_CALC_B two
$FORCEPV_CALC_C three
$FORCEPV_CALC_D four
$FORCEPV_CALC_E five
$FORCEPV_CALC_F six
$SEVRCOMMAND UP_ALARM echo alarm
$SEVRCOMMAND DOWN_ANY echo clear
$BEEPSEVR INVALID
$GUIDANCE
A line of operator guidance
$END
CHANNEL root test CDATL
$ACKPV ack 5
$ALARMCOUNTFILTER -1 2
$ALIAS friendly
$COMMAND xload
$STATCOMMAND HIHI echo high
$GUIDANCE https://example.invalid/guide
)");
    QCOMPARE(d.beepSeverity, 2);
    QCOMPARE(d.channels()[0]->mask.text(), QString("CDATL"));
    auto s = writeConfig(d);
    QCOMPARE(writeConfig(parseConfig(s)), s);
  }
  void startupSeverityCommands_data() {
    QTest::addColumn<bool>("global");
    QTest::addColumn<int>("severity");
    for (bool global : {false, true})
      for (int severity : {0, 2, 4})
        QTest::newRow(qPrintable(QString("%1-%2").arg(global ? "global" : "local").arg(severity)))
            << global << severity;
  }
  void startupSeverityCommands() {
    QFETCH(bool, global);
    QFETCH(int, severity);
    const QString config = "GROUP NULL root\nCHANNEL root pv\n"
        "$SEVRCOMMAND UP_ANY up-any\n$SEVRCOMMAND UP_ALARM up-alarm\n"
        "$SEVRCOMMAND UP_MAJOR up-major\n$SEVRCOMMAND UP_ERROR up-error\n"
        "$SEVRCOMMAND DOWN_ANY down-any\n$SEVRCOMMAND DOWN_MAJOR down-major\n"
        "$SEVRCOMMAND DOWN_NO_ALARM down-normal\n";
    auto d = parseConfig(config);
    for (int load = 0; load < 2; ++load) {
      Engine e(d, {global});
      QStringList commands;
      e.command = [&](const QString& command) { commands << command; };
      auto n = d.channels()[0];
      e.event(n, {severity == 4 ? ALARM_NSTATUS : severity == 2 ? 3 : 0, severity, severity, 1, "0"});
      const QStringList expected = severity == 4 ? QStringList()
          : QStringList({"down-any", severity == 2 ? "down-major" : "down-normal"});
      QCOMPARE(commands, expected);
      commands.clear();
      e.event(n, {severity == 4 ? ALARM_NSTATUS : severity == 2 ? 3 : 0, severity, severity, 1, "1"});
      QVERIFY(commands.isEmpty());
      e.event(n, {});
      commands.clear();
      e.event(n, {3, 2, 2, 1, "12"});
      QCOMPARE(commands, QStringList({"up-any", "up-alarm", "up-major"}));
    }
  }
  void repeatedBeepSeverity() {
    auto d = parseConfig("GROUP NULL root\n$BEEPSEVR INVALID\n$BEEPSEVR MINOR\n"
        "CHANNEL root pv\n$BEEPSEVR MAJOR\n$BEEPSEVR MINOR\n"
        "$ALIAS first alias\n$ALIAS second alias\n");
    for (int load = 0; load < 2; ++load) {
      QCOMPARE(d.root->option("BEEPSEVR"), QString("MINOR"));
      auto n = d.channels()[0];
      QCOMPARE(n->option("BEEPSEVR"), QString("MINOR"));
      QCOMPARE(n->label(), QString("first alias"));
      Engine e(d);
      e.event(n, {}); e.event(n, {4, 1, 1, 1, "7"});
      QVERIFY(e.audible());
      d = parseConfig(writeConfig(d));
    }
  }
  void repeatedOutputAndCalculationDirectives() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n"
        "$ACKPV old-output 1\n$ACKPV new-output 2\n"
        "$FORCEPV CALC D 1 0\n$FORCEPV_CALC 0\n$FORCEPV_CALC 1\n"
        "$COMMAND first\n$COMMAND second\n");
    for (int load = 0; load < 2; ++load) {
      auto n = d.channels()[0];
      FakePv pv;
      Engine e(d, {true}, &pv);
      e.start();
      QVERIFY(e.state(n).mask[Disable]); // The final CALC expression forces the mask.
      e.setMask(n, {});
      e.event(n, {3, 2, 2, 1, "20"});
      pv.writes.clear();
      e.acknowledge(n);
      QCOMPARE(pv.writes.size(), 2);
      QCOMPARE(pv.writes[1].name, QString("new-output"));
      QCOMPARE(pv.writes[1].value, 2.0);
      QCOMPARE(n->option("COMMAND"), QString("first"));
      d = parseConfig(writeConfig(d));
    }
  }
  void declarationComments() {
    QTemporaryDir dir;
    QFile included(dir.filePath("child.alhConfig"));
    QVERIFY(included.open(QIODevice::WriteOnly));
    included.write("GROUP NULL child # included group\nCHANNEL child nested D # disabled\n");
    included.close();
    auto d = parseConfig("GROUP NULL root # facility\n"
        "CHANNEL root pv ----- # description\n"
        "$COMMAND echo '# keep command text' # and shell comment\n"
        "$GUIDANCE https://example.invalid/help#fragment\n"
        "$GUIDANCE\n# keep guidance text\n$END\n"
        "CHANNEL root unmasked # description without mask\n"
        "CHANNEL root pv#part D # hash within PV name\n"
        "INCLUDE root child.alhConfig # include comment\n", dir.path());
    for (int load = 0; load < 2; ++load) {
      QCOMPARE(d.channels().size(), 4);
      QCOMPARE(d.channels()[0]->mask.text(), QString("-----"));
      QCOMPARE(d.channels()[0]->option("COMMAND"),
               QString("echo '# keep command text' # and shell comment"));
      QCOMPARE(d.channels()[0]->option("GUIDANCE"), QString("https://example.invalid/help#fragment"));
      QCOMPARE(d.channels()[0]->option("GUIDANCE_TEXT"), QString("# keep guidance text"));
      QCOMPARE(d.channels()[1]->mask.text(), QString("-----"));
      QCOMPARE(d.channels()[2]->name, QString("pv#part"));
      QVERIFY(d.channels()[2]->mask[Disable]);
      QVERIFY(d.channels()[3]->mask[Disable]);
      d = parseConfig(writeConfig(d));
    }
  }
  void legacyIgnoredTokens() {
    // ALH scans a fixed number of tokens on these lines and ignores the rest,
    // as in production files with a mask copied onto a GROUP or a count filter.
    QTemporaryDir dir;
    QFile included(dir.filePath("child.alhConfig"));
    QVERIFY(included.open(QIODevice::WriteOnly));
    included.write("GROUP NULL child\nCHANNEL child nested\n");
    included.close();
    auto d = parseConfig("GROUP NULL root ---T-\n"
                         "$HEARTBEATPV beat 2 1 extra\n"
                         "CHANNEL root pv ---- - # mask then a stray token\n"
                         "$ALARMCOUNTFILTER -1 3 -----\n"
                         "INCLUDE root child.alhConfig extra\n", dir.path());
    for (int load = 0; load < 2; ++load) {
      QCOMPARE(d.root->name, QString("root"));
      QCOMPARE(d.channels().size(), 2);
      QCOMPARE(d.channels()[0]->mask.text(), QString("-----"));
      QCOMPARE(d.channels()[0]->option("ALARMCOUNTFILTER"), QString("-1 3"));
      QCOMPARE(d.root->option("HEARTBEATPV"), QString("beat 2 1"));
      QCOMPARE(d.channels()[1]->name, QString("nested"));
      d = parseConfig(writeConfig(d));
    }
  }
  void repeatedAncestorNames() {
    // ALH resolves a parent name to the nearest matching ancestor, so a group
    // may repeat an ancestor's name (Shutdown1.alhConfig: Vacuum/.../Vacuum).
    auto d = parseConfig("GROUP NULL Vacuum\nGROUP Vacuum Sector\nGROUP Sector Vacuum\n"
                         "CHANNEL Vacuum inner\n");
    auto inner = d.channels()[0];
    QCOMPARE(inner->parent->name, QString("Vacuum"));
    QCOMPARE(inner->parent->parent->name, QString("Sector"));
    QVERIFY(hierarchyChange(d, writeConfig(d)).isEmpty());
    // A group added beside Sector would follow the inner Vacuum when saved and
    // reload under it. Saving and checked edits refuse instead of moving it.
    auto beside = std::make_shared<Node>();
    beside->group = true;
    beside->name = "Beside";
    beside->parent = d.root.get();
    d.root->children.push_back(beside);
    const auto text = writeConfig(d);
    QVERIFY(hierarchyChange(d, text).contains("Group Beside would move under another group named Vacuum"));
    QCOMPARE(parseConfig(text).nodes().back()->parent->parent->name, QString("Sector"));
    QVERIFY_THROWS_EXCEPTION(ParseError, writeCheckedConfig(d));
    QTemporaryDir dir;
    const auto path = dir.filePath("saved.alhConfig");
    QVERIFY_THROWS_EXCEPTION(ParseError, saveConfig(d, path));
    QVERIFY(!QFileInfo::exists(path));
  }
  void countFilterDefaults_data() {
    QTest::addColumn<QString>("arguments");
    QTest::addColumn<int>("count");
    QTest::addColumn<int>("seconds");
    QTest::newRow("no-arguments") << "" << 1 << 1;
    QTest::newRow("count-only") << "2" << 2 << 1;
    QTest::newRow("explicit") << "-1 3" << -1 << 3;
    QTest::newRow("trailing-tokens") << "-1 3 -----" << -1 << 3;
  }
  void countFilterDefaults() {
    QFETCH(QString, arguments);
    QFETCH(int, count);
    QFETCH(int, seconds);
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$ALARMCOUNTFILTER " + arguments + "\n");
    const auto canonical = QString("%1 %2").arg(count).arg(seconds);
    QCOMPARE(d.channels()[0]->option("ALARMCOUNTFILTER"), canonical);
    d = parseConfig(writeConfig(d));
    QCOMPARE(d.channels()[0]->option("ALARMCOUNTFILTER"), canonical);
    Engine e(d); qint64 time = 1000; e.now = e.monotonicNow = [&] { return time; };
    auto n = d.channels()[0];
    QCOMPARE(e.state(n).filterCount, count); QCOMPARE(e.state(n).filterSeconds, seconds);
    e.event(n, {}); e.event(n, {3, 2, 2, 1, "12"});
    QCOMPARE(e.state(n).severity, 0);
    time += seconds * 1000 - 1; e.tick(); QCOMPARE(e.state(n).severity, 0);
    ++time; e.tick(); QCOMPARE(e.state(n).severity, 2);
  }
  void countFilterInvalidArguments() {
    for (const auto arguments : {"bad", "2 bad", "-2", "1 -1", "1000001"})
      QVERIFY_THROWS_EXCEPTION(ParseError, parseConfig(QString("GROUP NULL root\nCHANNEL root pv\n"
          "$ALARMCOUNTFILTER ") + arguments + "\n"));
  }
  void combinedGuidance() {
    auto d = parseConfig("GROUP NULL root\n$GUIDANCE\nGroup first\n$END\n"
        "$GUIDANCE\nGroup second\n$END\nCHANNEL root pv\n"
        "$GUIDANCE\nFirst instruction\n\n$END\n$GUIDANCE\n$END\n"
        "$GUIDANCE\nSecond instruction\n$END\n");
    for (int load = 0; load < 2; ++load) {
      QCOMPARE(d.root->option("GUIDANCE_TEXT"), QString("Group first\nGroup second"));
      QCOMPARE(d.channels()[0]->option("GUIDANCE_TEXT"), QString("First instruction\n\nSecond instruction"));
      int blocks = 0;
      for (const auto& directive : d.channels()[0]->directives)
        if (directive.key == "GUIDANCE_TEXT") ++blocks;
      QCOMPARE(blocks, 1);
      d = parseConfig(writeConfig(d));
    }
  }

  void legacyMasks() {
    const QHash<QString, QString> masks = {{"D", "-D---"},     {"DA", "-DA--"}, {"---D-", "-D---"},
                                           {"LATDC", "CDATL"}, {"DD", "-D---"}, {"-", "-----"},
                                           {"0", "-----"}, {"DX", "-D---"}, {"cdatl", "-----"},
                                           {"DISABLED", "-DA-L"}, {"cd", "-----"}};
    for (auto i = masks.cbegin(); i != masks.cend(); ++i) {
      auto d = parseConfig("GROUP NULL root\nCHANNEL root pv " + i.key() + "\n$FORCEPV gate " +
                           i.key() + " 1 0\n");
      QCOMPARE(d.channels()[0]->mask.text(), i.value());
      Engine e(d);
      e.setMask(d.channels()[0], Mask{});
      e.forceValue(d.channels()[0], 1);
      QCOMPARE(e.state(d.channels()[0]).mask.text(), i.value());
      QCOMPARE(parseConfig(writeConfig(d)).channels()[0]->mask.text(), i.value());
    }
  }
  void legacyForceDirectiveActions() {
    // ALH 1.2.35 file loading: mask is the second argument, NE belongs in
    // the reset field, and only the first Force PV on a node is subscribed.
    auto d = parseConfig("GROUP NULL root\nGROUP root branch\n$FORCEPV switch 0 1 -D---\n"
                         "CHANNEL branch mask D\nCHANNEL root ne\n$FORCEPV drive D NE 0\n"
                         "CHANNEL root duplicate\n$FORCEPV first D 0 1\n$FORCEPV second T 0 1\n");
    FakePv pv;
    Engine e(d, {}, &pv);
    e.start();
    auto mask = d.channels()[0], ne = d.channels()[1], duplicate = d.channels()[2];
    QVERIFY(!pv.numbers.contains("second"));
    pv.numbers["first"](0);
    QCOMPARE(e.state(duplicate).mask.text(), QString("-D---"));
    pv.numbers["first"](1);
    QCOMPARE(e.state(duplicate).mask.text(), QString("-----"));
    for (int v : {0, 1, 2, 0}) {
      pv.numbers["switch"](v);
      pv.numbers["drive"](v);
      QCOMPARE(e.state(mask).mask[Disable], v == 0);
      QCOMPARE(e.state(ne).mask[Disable], v != 0);
    }
  }
  void legacyForceWarningsAndRoundTrip() {
    const QString text = "GROUP NULL root\nGROUP root branch\n$FORCEPV switch 0 1 -D--- # switch polarity\n"
                         "CHANNEL root pv\n$FORCEPV drive -D--- ne 2 # legacy tail\n"
                         "$FORCEPV ignored ---T- 1 0\n"
                         "CHANNEL root valid\n$FORCEPV active D 1 NE\n"
                         "CHANNEL root other\n$FORCEPV normal D 1 bad\n";
    auto d = parseConfig(text);
    QCOMPARE(writeCheckedConfig(d, ConfigText::Source), text);
    auto copy = parseConfig(writeCheckedConfig(d, ConfigText::Edit));
    QCOMPARE(copy.warnings, d.warnings);
    QCOMPARE(copy.warnings.size(), 4);
    QVERIFY(copy.warnings[0].contains("mask '0' sets no bits"));
    QVERIFY(copy.warnings[1].contains("only 0 resets"));
    QVERIFY(copy.warnings[2].contains("Ignoring ignored ---T- 1 0"));
    QVERIFY(copy.warnings[3].contains("unexpected mask or numeric field"));
    // A failed force conversion also ignores a nonzero trailing reset.
    QCOMPARE(copy.channels()[0]->option("FORCEPV"), QString("drive -D--- 1 0"));
    auto normalized = parseConfig(writeConfig(copy));
    QCOMPARE(normalized.warnings.size(), 1); // Only the duplicate remains.
    QCOMPARE(normalized.root->children.back()->option("FORCEPV"), QString("switch ----- 1 0"));
    FakePv pv;
    Engine e(normalized, {}, &pv);
    e.start();
    QVERIFY(!pv.numbers.contains("ignored"));
    for (int v : {1, 2}) {
      pv.numbers["drive"](v);
      pv.numbers["active"](v);
    }
    QVERIFY(e.state(normalized.channels()[0]).mask[Disable]);
    QVERIFY(!e.state(normalized.channels()[1]).mask[Disable]);
  }
  void legacyForceValues_data() {
    QTest::addColumn<QString>("input");
    QTest::addColumn<QString>("effective");
    QTest::newRow("NE in force position") << "gate D NE 0" << "gate -D--- 1 0";
    QTest::newRow("linac order") << "gate 0 1 -D---" << "gate ----- 1 0";
    QTest::newRow("invalid force") << "gate D bad 2" << "gate -D--- 1 0";
    QTest::newRow("invalid reset") << "gate D 1 bad" << "gate -D--- 1 0";
    QTest::newRow("numeric prefix") << "gate D 1 0junk" << "gate -D--- 1 0";
    QTest::newRow("force suffix") << "gate D 1junk 2" << "gate -D--- 1 0";
    QTest::newRow("defaults") << "gate D" << "gate -D--- 1 0";
    QTest::newRow("pv only") << "gate" << "gate ----- 1 0";
    QTest::newRow("lowercase ne") << "gate D 1 ne" << "gate -D--- 1 NE";
    QTest::newRow("extra tokens") << "gate D 1 0 ignored" << "gate -D--- 1 0";
  }
  void legacyForceValues() {
    QFETCH(QString, input);
    QFETCH(QString, effective);
    auto d = parseConfig("GROUP NULL root\n$FORCEPV " + input +
                         "\nCHANNEL root pv ---T-\n");
    QCOMPARE(d.root->option("FORCEPV"), effective);
    Engine e(d);
    auto n = d.channels()[0];
    e.forceValue(d.root.get(), 1);
    QCOMPARE(e.state(n).mask.text(), effective.split(' ')[1]);
    e.forceValue(d.root.get(), 0);
    QCOMPARE(e.state(n).mask.text(), QString("---T-"));
    QCOMPARE(writeConfig(parseConfig(writeConfig(d))), writeConfig(d));
  }
  void siblingGroupNames() {
    auto d = parseConfig("GROUP NULL root\nGROUP root child\nCHANNEL child pv1\n"
                         "GROUP root child\nCHANNEL child pv2\n");
    auto saved = parseConfig(writeConfig(d));
    QCOMPARE(saved.root->children.size(), size_t(2));
    QCOMPARE(saved.root->children[0]->children[0]->name, QString("pv1"));
    QCOMPARE(saved.root->children[1]->children[0]->name, QString("pv2"));
  }
  void malformed_data() {
    QTest::addColumn<QString>("text");
    QTest::newRow("reserved group name") << "GROUP NULL root\nGROUP root NULL";
    QTest::newRow("missing root") << "CHANNEL root pv";
    QTest::newRow("bad parent") << "GROUP NULL root\nCHANNEL missing pv";
    QTest::newRow("guidance") << "GROUP NULL a\n$GUIDANCE\nunclosed";
    QTest::newRow("unknown") << "GROUP NULL a\n$UNKNOWN abc";
    QTest::newRow("bad count") << "GROUP NULL a\nCHANNEL a pv\n$ALARMCOUNTFILTER -2 4";
    QTest::newRow("bad calc") << "GROUP NULL a\n$FORCEPV_CALC !@#";
    QTest::newRow("missing calc") << "GROUP NULL a\n$FORCEPV CALC -D--- 1 NE";
    QTest::newRow("nonfinite heartbeat") << "GROUP NULL a\n$HEARTBEATPV beat nan 1";
    QTest::newRow("overflow heartbeat") << "GROUP NULL a\n$HEARTBEATPV beat 1e100 1";
    QTest::newRow("bad heartbeat") << "GROUP NULL a\n$HEARTBEATPV beat 0 1";
    // Lines legacy ALH skips with an input error, or silently tolerates, reject
    // the whole file here. Keep in sync with "Configuration errors and migration"
    // in docs/qtalh-compatibility.md.
    QTest::newRow("unknown statement") << "GROUP NULL a\nCHANNEL a pv\nFOO bar";
    QTest::newRow("group missing parent") << "GROUP NULL a\nGROUP missing b";
    QTest::newRow("stray end") << "GROUP NULL a\nCHANNEL a pv\n$END";
    QTest::newRow("group statcommand") << "GROUP NULL a\n$STATCOMMAND HIHI true";
    QTest::newRow("group count filter") << "GROUP NULL a\n$ALARMCOUNTFILTER 2 5";
    QTest::newRow("group ackpv") << "GROUP NULL a\n$ACKPV ack 1";
    QTest::newRow("heartbeat text interval") << "GROUP NULL a\n$HEARTBEATPV beat fast";
    QTest::newRow("unknown facility beep") << "$BEEPSEVERITY HIGH\nGROUP NULL a";
    QTest::newRow("unknown beep") << "GROUP NULL a\n$BEEPSEVR HIGH";
    QTest::newRow("suffixed beep") << "GROUP NULL a\n$BEEPSEVR MAJOR_ALARM";
    QTest::newRow("unprefixed sevrcommand") << "GROUP NULL a\n$SEVRCOMMAND MAJOR true";
    QTest::newRow("unknown sevrcommand") << "GROUP NULL a\n$SEVRCOMMAND UP_FOO true";
    QTest::newRow("suffixed sevrcommand") << "GROUP NULL a\n$SEVRCOMMAND UP_MAJOR_ALARM true";
    QTest::newRow("unknown statcommand") << "GROUP NULL a\nCHANNEL a pv\n$STATCOMMAND NOSUCH true";
  }
  void malformed() {
    QFETCH(QString, text);
    QVERIFY_THROWS_EXCEPTION(ParseError, parseConfig(text));
  }
  void parseErrorsReportLocation() {
    auto message = [](const std::function<void()>& parse) {
      try {
        parse();
      } catch (const ParseError& e) {
        return QString::fromStdString(e.what());
      }
      return QString("no error");
    };
    // Unterminated guidance names its $GUIDANCE line, not one past the end.
    for (const QString end : {"", "\n"})
      QCOMPARE(message([&] { parseConfig("GROUP NULL a\n$GUIDANCE\nunclosed" + end); }),
               QString("Line 2: Unterminated guidance [$GUIDANCE]"));
    // Severity errors carry the line like every other directive error.
    QCOMPARE(message([] { parseConfig("$BEEPSEVERITY MAJR\nGROUP NULL r\n"); }),
             QString("Line 1: Unknown severity: MAJR [$BEEPSEVERITY MAJR]"));
    QCOMPARE(message([] { parseConfig("GROUP NULL r\n$BEEPSEVR MAJR\n"); }),
             QString("Line 2: Unknown severity: MAJR [$BEEPSEVR MAJR]"));
    QCOMPARE(message([] { parseConfig("GROUP NULL r\nCHANNEL r pv\n$SEVRCOMMAND UP_MAJR echo\n"); }),
             QString("Line 3: Unknown severity: MAJR [$SEVRCOMMAND UP_MAJR echo]"));
    // Errors inside an include name that file, so its line is unambiguous.
    QTemporaryDir dir;
    auto write = [&](const QString& name, const QByteArray& text) {
      QFile file(dir.filePath(name));
      return file.open(QIODevice::WriteOnly) && file.write(text) == text.size();
    };
    QVERIFY(write("child", "GROUP NULL c\n$FOO x\n"));
    QVERIFY(write("main", "GROUP NULL r\nINCLUDE r child\n"));
    QVERIFY(write("bad", "GROUP NULL r\nCHANNEL r pv\nINVALID\n"));
    const QString child = QFileInfo(dir.filePath("child")).absoluteFilePath();
    const QString included = child + ": Line 2: Unsupported directive $FOO [$FOO x]";
    QCOMPARE(message([&] { parseConfig("GROUP NULL r\nINCLUDE r child\n", dir.path()); }), included);
    QCOMPARE(message([&] { loadConfig(dir.filePath("main")); }), included);
    // Top-level messages keep their existing form.
    QCOMPARE(message([&] { loadConfig(dir.filePath("bad")); }),
             QString("Line 3: Unknown statement [INVALID]"));
    // After an include returns, errors refer to the including text again.
    QVERIFY(write("child", "GROUP NULL c\n"));
    QCOMPARE(message([&] { parseConfig("GROUP NULL r\nINCLUDE r child\n$FOO x\n", dir.path()); }),
             QString("Line 3: Unsupported directive $FOO [$FOO x]"));
  }
  void calcRequiresExpression() {
    QTemporaryDir dir;
    const QString invalid = "GROUP NULL root\nCHANNEL root pv\n$FORCEPV CALC -D--- 1 NE\n";
    QFile child(dir.filePath("child"));
    QVERIFY(child.open(QIODevice::WriteOnly));
    child.write(invalid.toUtf8());
    child.close();
    QVERIFY_THROWS_EXCEPTION(ParseError, loadConfig(child.fileName()));
    QVERIFY_THROWS_EXCEPTION(ParseError,
                             parseConfig("GROUP NULL parent\nINCLUDE parent child\n", dir.path()));
    // The expression may precede the FORCEPV directive or follow an include.
    auto d = parseConfig("GROUP NULL root\n$FORCEPV_CALC 1\n$FORCEPV CALC -D--- 1 NE\n");
    QCOMPARE(d.root->option("FORCEPV_CALC"), QString("1"));
    QFile expression(dir.filePath("expression"));
    QVERIFY(expression.open(QIODevice::WriteOnly));
    expression.write("GROUP NULL expression\nCHANNEL expression pv\n");
    expression.close();
    d = parseConfig("GROUP NULL parent\n$FORCEPV CALC -D--- 1 NE\n"
                    "INCLUDE parent expression\n$FORCEPV_CALC 1\n",
                    dir.path());
    QCOMPARE(d.root->option("FORCEPV_CALC"), QString("1"));
  }
  void includes() {
    QTemporaryDir temp;
    QFile f(temp.filePath("child"));
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("GROUP NULL child\nCHANNEL child pv\n");
    f.close();
    auto d = parseConfig("GROUP NULL root\nINCLUDE root child", temp.path());
    QCOMPARE(d.channels().size(), 1);
    QCOMPARE(d.root->children[0]->parent, d.root.get());
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    f.write("GROUP NULL child\nINCLUDE child child\n");
    f.close();
    QVERIFY_THROWS_EXCEPTION(ParseError,
                             parseConfig("GROUP NULL root\nINCLUDE root child", temp.path()));
  }
  void configurationReadBudget() {
    QTemporaryDir dir;
    QFile top(dir.filePath("main"));
    QVERIFY(top.open(QIODevice::WriteOnly));
    QVERIFY(top.resize(MaximumConfigurationBytes + 1));
    top.close();
    try {
      loadConfig(top.fileName());
      QFAIL("Oversized configuration was accepted");
    } catch (const ParseError& e) {
      QVERIFY2(QString::fromStdString(e.what()).contains("exceeds 32 MiB"), e.what());
    }

    QFile child(dir.filePath("child"));
    QVERIFY(child.open(QIODevice::WriteOnly));
    QVERIFY(child.resize(MaximumConfigurationBytes / 2 + 1));
    child.close();
    QVERIFY(top.open(QIODevice::WriteOnly | QIODevice::Truncate));
    const QByteArray contents = "GROUP NULL root\nINCLUDE root child\nINCLUDE root child\n";
    QCOMPARE(top.write(contents), qint64(contents.size()));
    top.close();
    try {
      loadConfig(top.fileName());
      QFAIL("Repeated includes exceeded the total budget");
    } catch (const ParseError& e) {
      QVERIFY2(QString::fromStdString(e.what()).contains("exceeds 32 MiB"), e.what());
    }
#ifndef Q_OS_WIN
    // The top-level input can be a pipe. A device with no reported size must
    // still stop after the byte budget rather than read forever.
    QFile stream("/dev/zero");
    QVERIFY(stream.open(QIODevice::ReadOnly));
    QByteArray bounded;
    qint64 remaining = 16;
    QCOMPARE(readBoundedFile(stream, bounded, remaining), BoundedReadResult::TooLarge);
#endif
  }
  void configurationSaveBudgetUsesEncodedBytes() {
    QTemporaryDir dir;
    QFile top(dir.filePath("main"));
    QVERIFY(top.open(QIODevice::WriteOnly));
    const QByteArray main = "GROUP NULL root\nINCLUDE root child\nINCLUDE root child\n";
    QCOMPARE(top.write(main), qint64(main.size()));
    top.close();
    QFile child(dir.filePath("child"));
    QVERIFY(child.open(QIODevice::WriteOnly));
    QCOMPARE(child.write("#"), qint64(1));
    const QByteArray comment(8400000, char(0xe9));
    QCOMPARE(child.write(comment), qint64(comment.size()));
    QCOMPARE(child.write("\n"), qint64(1));
    child.close();

    // Each include is about 8.4 MiB on disk but twice that in UTF-8.
    // Readback validation must use the encoding that Save would write.
    const auto doc = loadConfig(top.fileName());
    const auto files = writeConfigFiles(doc, top.fileName());
    QCOMPARE(files.size(), 2);
    const auto expanded = dir.filePath("expanded");
    saveConfig(doc, expanded);
    QCOMPARE(loadConfig(expanded).root->name, QString("root"));

    auto oversized = parseConfig("GROUP NULL root\n");
    oversized.root->before = "#" + QString(int(MaximumConfigurationBytes), 'x') + '\n';
    QFile destination(dir.filePath("saved"));
    QVERIFY(destination.open(QIODevice::WriteOnly));
    QCOMPARE(destination.write("original"), qint64(8));
    destination.close();
    QVERIFY_THROWS_EXCEPTION(ParseError, writeConfigFiles(oversized, destination.fileName()));
    QVERIFY_THROWS_EXCEPTION(ParseError, saveConfig(oversized, destination.fileName()));
    QVERIFY(destination.open(QIODevice::ReadOnly));
    QCOMPARE(destination.readAll(), QByteArray("original"));
  }
  // INCLUDE accepts regular files and symbolic links to them. Reading a device
  // such as /dev/zero never ends and opening a FIFO waits for a writer, so
  // other file types are rejected before they are opened.
  void includeTargetTypes_data() {
    QTest::addColumn<QString>("target");
    QTest::addColumn<bool>("accepted");
    QTest::newRow("regular file") << "child" << true;
    QTest::newRow("link to regular file") << "link" << true;
    QTest::newRow("directory") << "directory" << false;
    QTest::newRow("fifo") << "fifo" << false;
    QTest::newRow("/dev/zero") << "/dev/zero" << false;
  }
  void includeTargetTypes() {
#ifdef Q_OS_WIN
    QSKIP("Uses POSIX FIFOs and /dev/zero");
#else
    QFETCH(QString, target); QFETCH(bool, accepted);
    QTemporaryDir dir;
    QFile child(dir.filePath("child"));
    QVERIFY(child.open(QIODevice::WriteOnly));
    child.write("GROUP NULL child\nCHANNEL child pv\n");
    child.close();
    QVERIFY(QFile::link(child.fileName(), dir.filePath("link")));
    QVERIFY(QDir(dir.path()).mkdir("directory"));
    const auto fifo = QFile::encodeName(dir.filePath("fifo"));
    QCOMPARE(::mkfifo(fifo.constData(), 0600), 0);
    const QString include = "INCLUDE root " + target;
    const QString text = "GROUP NULL root\n" + include + "\nCHANNEL root after\n";
    // A regression must not hang or exhaust memory. Parse on a worker with a
    // deadline, and cap the address space so endless reads fail with bad_alloc.
    auto parse = [&] {
      try {
        return QString("accepted %1 channels").arg(parseConfig(text, dir.path()).channels().size());
      } catch (const ParseError& e) {
        return QString::fromStdString(e.what());
      } catch (const std::bad_alloc&) {
        return QString("std::bad_alloc");
      }
    };
    struct rlimit original{};
    QCOMPARE(getrlimit(RLIMIT_AS, &original), 0);
    auto restore = qScopeGuard([&] { setrlimit(RLIMIT_AS, &original); });
#ifdef Q_OS_LINUX
    QFile statm("/proc/self/statm");
    QVERIFY(statm.open(QIODevice::ReadOnly));
    const auto mapped = statm.readAll().split(' ').value(0).toULongLong() * sysconf(_SC_PAGESIZE);
    QVERIFY(mapped > 0);
    struct rlimit capped = original;
    capped.rlim_cur = std::min<rlim_t>(original.rlim_cur, mapped + (rlim_t(1) << 30));
    QCOMPARE(setrlimit(RLIMIT_AS, &capped), 0);
#endif
    auto result = std::async(std::launch::async, parse);
    const bool finished = result.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
    if (!finished) {
      // Release a reader blocked in open(2) so the worker can return.
      const int writer = ::open(fifo.constData(), O_WRONLY | O_NONBLOCK);
      if (writer >= 0) ::close(writer);
    }
    const auto outcome = result.get();
    restore.dismiss();
    QCOMPARE(setrlimit(RLIMIT_AS, &original), 0);
    QVERIFY2(finished, "INCLUDE blocked");
    const auto path = target.startsWith('/') ? target : dir.filePath(target);
    QCOMPARE(outcome, accepted ? QString("accepted 2 channels")
                               : "Line 2: Include is not a regular file: " + path + " [" + include + "]");
#endif
  }
  // Only INCLUDE targets must be regular files: the top-level configuration
  // may still be a pipe, as with process substitution (qtalh <(generator)).
  void fifoTopLevelConfiguration() {
#ifdef Q_OS_WIN
    QSKIP("Uses a POSIX FIFO");
#else
    QTemporaryDir dir;
    QFile child(dir.filePath("child"));
    QVERIFY(child.open(QIODevice::WriteOnly));
    child.write("GROUP NULL child\nCHANNEL child pv\n");
    child.close();
    const auto fifo = QFile::encodeName(dir.filePath("generated"));
    QCOMPARE(::mkfifo(fifo.constData(), 0600), 0);
    const QByteArray text = "GROUP NULL root\nINCLUDE root child\nCHANNEL root after\n";
    // Write once the parser has opened the FIFO for reading. A nonblocking
    // open fails with ENXIO until then; give up rather than block forever.
    auto writer = std::async(std::launch::async, [&] {
      for (int attempt = 0; attempt < 2000; ++attempt) {
        const int fd = ::open(fifo.constData(), O_WRONLY | O_NONBLOCK);
        if (fd >= 0) {
          const bool written = ::write(fd, text.constData(), size_t(text.size())) == text.size();
          ::close(fd);
          return written;
        }
        if (errno != ENXIO) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
      return false;
    });
    QString error;
    Document d;
    try {
      d = loadConfig(dir.filePath("generated"), dir.path());
    } catch (const ParseError& e) {
      error = e.what();
    }
    QVERIFY(writer.get());
    QCOMPARE(error, QString());
    QCOMPARE(d.channels().size(), 2);
#endif
  }
  void nulByteEndsOnlyItsLine() {
    // As ALH's fgets()/C-string reading: a NUL ends its own line, not the file.
    QTemporaryDir dir;
    QFile include(dir.filePath("more.alh"));
    QVERIFY(include.open(QIODevice::WriteOnly));
    include.write(QByteArray("GROUP NULL more\nCHANNEL more inc1:pv") + '\0' +
                  QByteArray(" ignored\nCHANNEL more inc2:pv\n"));
    include.close();
    QFile top(dir.filePath("top.alh"));
    QVERIFY(top.open(QIODevice::WriteOnly));
    const QByteArray text = QByteArray("GROUP NULL root\nCHANNEL root a:pv -----\n# NUL ") + '\0' +
        QByteArray(" in a comment\nCHANNEL root b:pv") + '\0' +
        QByteArray("tail -D---\nCHANNEL root c:pv -----\nINCLUDE root more.alh\n");
    QCOMPARE(top.write(text), qint64(text.size()));
    top.close();
    const auto d = loadConfig(top.fileName());
    QStringList names;
    for (auto n : d.channels()) names << n->name;
    QCOMPARE(names, QStringList({"a:pv", "b:pv", "c:pv", "inc1:pv", "inc2:pv"}));
    QCOMPARE(d.channels()[1]->mask.text(), QString("-----"));
  }
  void readErrorsRejectConfiguration() {
#ifndef Q_OS_LINUX
    QSKIP("Needs a file that opens but fails to read");
#else
    // /proc/self/mem opens, but reading offset 0 fails with EIO. A read error
    // must not be accepted as an empty include or a shorter configuration.
    const QString unreadable = "/proc/self/mem";
    QFile probe(unreadable);
    if (!probe.open(QIODevice::ReadOnly))
      QSKIP("/proc/self/mem is not readable here");
    probe.readAll();
    if (probe.error() == QFileDevice::NoError)
      QSKIP("/proc/self/mem read did not fail");
    QTemporaryDir dir;
    QFile f(dir.filePath("main"));
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("GROUP NULL root\nINCLUDE root " + unreadable.toUtf8() + "\nCHANNEL root pv\n");
    f.close();
    QVERIFY_THROWS_EXCEPTION(ParseError, loadConfig(f.fileName()));
    QVERIFY_THROWS_EXCEPTION(
        ParseError, parseConfig("GROUP NULL root\nINCLUDE root " + unreadable + "\n", dir.path()));
    try {
      loadConfig(unreadable);
      QFAIL("Unreadable configuration was accepted");
    } catch (const ParseError& e) {
      QVERIFY2(QString(e.what()).startsWith("Cannot read " + unreadable), e.what());
    }
#endif
  }
  void shortReadErrorsRejectConfiguration() {
#ifndef QTALH_SHORT_READ
    QSKIP("Needs read() interposition on Linux");
#else
    QTemporaryDir dir;
    QFile f(dir.filePath("part"));
    QVERIFY(f.open(QIODevice::WriteOnly));
    // The first 16 bytes, "GROUP NULL root\n", are themselves a valid file.
    f.write("GROUP NULL root\nCHANNEL root a\nCHANNEL root b\n");
    f.close();
    const QByteArray path = QFileInfo(f.fileName()).canonicalFilePath().toLocal8Bit();
    const QString top = "GROUP NULL top\nINCLUDE top part\nCHANNEL top after\n";
    QCOMPARE(loadConfig(f.fileName()).channels().size(), 2);
    QCOMPARE(parseConfig(top, dir.path()).channels().size(), 3);
    auto restore = qScopeGuard([] { shortReadPath = nullptr; });
    shortReadPath = path.constData();
    QVERIFY(f.open(QIODevice::ReadOnly));
    QCOMPARE(f.readAll().size(), 16); // The simulated failure is active.
    f.close();
    shortReadCalls = 0;
    QVERIFY_THROWS_EXCEPTION(ParseError, loadConfig(f.fileName()));
    shortReadCalls = 0;
    QVERIFY_THROWS_EXCEPTION(ParseError, parseConfig(top, dir.path()));
#endif
  }
  void shortReadErrorsRejectPhoebusXml() {
#ifndef QTALH_SHORT_READ
    QSKIP("Needs read() interposition on Linux");
#else
    QTemporaryDir dir;
    for (const bool include : {false, true}) {
      QFile file(dir.filePath(include ? "part.xml" : "root.xml"));
      QVERIFY(file.open(QIODevice::WriteOnly));
      // Each first 16-byte read is a complete XML element. The unread tail
      // makes the full document invalid; a subsequent EIO must not accept
      // that prefix as a successful top-level load or XInclude.
      const QByteArray prefix = include ? QByteArray("<pv name=\"ok\"/> ")
                                        : QByteArray("<config/>       ");
      QCOMPARE(prefix.size(), 16);
      QCOMPARE(file.write(prefix), qint64(prefix.size()));
      file.close();
      auto parse = [&] {
        return include
            ? parsePhoebusXml("<config name=\"root\" xmlns:xi=\"http://www.w3.org/2001/XInclude\">"
                              "<xi:include href=\"part.xml\"/></config>", dir.path())
            : loadPhoebusXml(file.fileName());
      };
      QCOMPARE(parse().channels().size(), include ? 1 : 0);
      QVERIFY(file.open(QIODevice::Append));
      const QByteArray tail = "<trailing-invalid";
      QCOMPARE(file.write(tail), qint64(tail.size()));
      file.close();
      QVERIFY_THROWS_EXCEPTION(ParseError, parse()); // The full XML is invalid.
      const QByteArray path = QFileInfo(file.fileName()).canonicalFilePath().toLocal8Bit();
      auto restore = qScopeGuard([] { shortReadPath = nullptr; });
      shortReadCalls = 0;
      shortReadPath = path.constData();
      try {
        parse();
        QFAIL("XML read error was accepted as a complete configuration");
      } catch (const ParseError& e) {
        QVERIFY2(QString::fromStdString(e.what()).startsWith("Cannot read " +
            QFileInfo(file.fileName()).canonicalFilePath() + ": "), e.what());
      }
    }
#endif
  }
  void includePreambleDirectives_data() {
    QTest::addColumn<QString>("preamble");
    QTest::newRow("SEVRPV") << "$SEVRPV out:sevr\n";
    QTest::newRow("FORCEPV") << "$FORCEPV gate D 1 0\n";
    QTest::newRow("FORCEPV_CALC") << "$FORCEPV_CALC 1\n";
    QTest::newRow("BEEPSEVR") << "$BEEPSEVR MAJOR\n";
    QTest::newRow("SEVRCOMMAND") << "$SEVRCOMMAND UP_ANY echo up\n";
    QTest::newRow("ALIAS") << "$ALIAS label\n";
    QTest::newRow("GUIDANCE") << "$GUIDANCE\ntext\n$END\n";
  }
  void includePreambleDirectives() {
    // ALH reads every file, including INCLUDE files, with no current
    // group/channel: node directives before the file's first declaration are
    // rejected, never applied to the INCLUDE's parent group.
    QFETCH(QString, preamble);
    QTemporaryDir dir;
    QFile inc(dir.filePath("inc"));
    QVERIFY(inc.open(QIODevice::WriteOnly));
    inc.write((preamble + "GROUP NULL child\nCHANNEL child pv1\n").toUtf8());
    inc.close();
    const QString main = "GROUP NULL root\nCHANNEL root other\nINCLUDE root inc\n";
    QVERIFY_THROWS_EXCEPTION(ParseError, loadConfig(inc.fileName()));
    QVERIFY_THROWS_EXCEPTION(ParseError, parseConfig(main, dir.path()));
    // Facility directives may still precede an included file's first group.
    QVERIFY(inc.open(QIODevice::WriteOnly | QIODevice::Truncate));
    inc.write(("$BEEPSEVERITY MAJOR\n$HEARTBEATPV beat 1 7\nGROUP NULL child\n" + preamble +
               "CHANNEL child pv1\n").toUtf8());
    inc.close();
    auto d = parseConfig(main, dir.path());
    QCOMPARE(d.beepSeverity, 2);
    QCOMPARE(d.root->option("HEARTBEATPV"), QString("beat 1 7"));
    QCOMPARE(d.root->directives.size(), 1);
    QCOMPARE(d.root->children.size(), size_t(2));
    QCOMPARE(d.root->children[1]->name, QString("child"));
    QCOMPARE(d.root->children[1]->directives.size(), 1);
  }
  void nestedIncludesUseConfiguredDirectory() {
    QTemporaryDir dir;
    QVERIFY(QDir(dir.path()).mkpath("sub"));
    QVERIFY(QDir(dir.path()).mkpath("entry"));
    auto write = [&](const QString& path, const QByteArray& text) {
      QFile file(dir.filePath(path));
      return file.open(QIODevice::WriteOnly) && file.write(text) == text.size();
    };
    QVERIFY(write("entry/main", "GROUP NULL root\nINCLUDE root sub/child\n"));
    QVERIFY(write("sub/child", "GROUP NULL child\nINCLUDE child shared\n"));
    QVERIFY(write("shared", "GROUP NULL shared\nCHANNEL shared expected\n"));
    // A same-named file beside the included file must not shadow the configured one.
    QVERIFY(write("sub/shared", "GROUP NULL wrong\nCHANNEL wrong unexpected\n"));
    auto d = loadConfig(dir.filePath("entry/main"), dir.path());
    QCOMPARE(d.channels().size(), 1);
    QCOMPARE(d.channels()[0]->name, QString("expected"));
    QCOMPARE(d.channels()[0]->parent->parent->name, QString("child"));
    QCOMPARE(writeConfig(parseConfig(writeConfig(d))), writeConfig(d));
    auto parsed = parseConfig("GROUP NULL root\nINCLUDE root sub/child\n", dir.path());
    QCOMPARE(parsed.channels()[0]->name, QString("expected"));
    QVERIFY(write("shared", "GROUP NULL shared\nINCLUDE shared sub/child\n"));
    QVERIFY_THROWS_EXCEPTION(ParseError, loadConfig(dir.filePath("entry/main"), dir.path()));
  }
  void latin1ConfigurationRoundTrips() {
    // ALH copies configuration bytes verbatim. ISO-8859-1 text that is not
    // valid in a UTF-8 locale must load as text and save byte for byte.
    QTemporaryDir dir;
    auto write = [&](const QString& path, const QByteArray& text) {
      QFile file(dir.filePath(path));
      return file.open(QIODevice::WriteOnly) && file.write(text) == text.size();
    };
    auto read = [&](const QString& path) {
      QFile file(dir.filePath(path));
      return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    };
    const QByteArray latin1 = "GROUP NULL root\nCHANNEL root pv -----\n$ALIAS K\xfc" "hler\n"
                              "$GUIDANCE\nStra\xdf" "e \xe4ndern\n$END\n";
    QVERIFY(write("latin1", latin1));
    auto d = loadConfig(dir.filePath("latin1"));
    QCOMPARE(d.channels()[0]->option("ALIAS"), QString::fromLatin1("K\xfc" "hler"));
    QCOMPARE(d.channels()[0]->option("GUIDANCE_TEXT"), QString::fromLatin1("Stra\xdf" "e \xe4ndern"));
    saveConfig(d, dir.filePath("saved"));
    QCOMPARE(read("saved"), latin1);
    // Included ISO-8859-1 names survive the expanded save, written as read.
    QVERIFY(write("child", "GROUP NULL K\xfc" "hlung\nCHANNEL K\xfc" "hlung pv2\n"));
    QVERIFY(write("main", "GROUP NULL root\nINCLUDE root child\n"));
    d = loadConfig(dir.filePath("main"));
    QCOMPARE(d.channels()[0]->parent->name, QString::fromLatin1("K\xfc" "hlung"));
    saveConfig(d, dir.filePath("saved"));
    QCOMPARE(read("saved"), QByteArray("GROUP NULL root\nGROUP NULL K\xfc" "hlung\n"
                                       "CHANNEL K\xfc" "hlung pv2\n"));
#ifdef Q_OS_WIN
    // windows-utf8.manifest makes UTF-8 the locale encoding of each program.
    QCOMPARE(QString::fromLocal8Bit("K\xc3\xbchler"), QString::fromUtf8("K\xc3\xbchler"));
#endif
    // Valid locale text, including a literal U+FFFD, keeps its encoding.
    const QByteArray utf8 = "GROUP NULL root\nCHANNEL root pv -----\n$ALIAS K\xc3\xbchler \xef\xbf\xbd\n";
    QVERIFY(write("utf8", utf8));
    d = loadConfig(dir.filePath("utf8"));
    QCOMPARE(d.channels()[0]->option("ALIAS"), QString::fromLocal8Bit("K\xc3\xbchler \xef\xbf\xbd"));
    saveConfig(d, dir.filePath("saved"));
    QCOMPARE(read("saved"), utf8);
    // Text outside ISO-8859-1 added to such a document is saved without '?'
    // substitution, using the locale encoding instead.
    const QString euro = QString::fromUtf8("\xe2\x82\xac");
    if (QString::fromLocal8Bit(euro.toLocal8Bit()) == euro) {
      d = loadConfig(dir.filePath("latin1"));
      d.channels()[0]->setOption("ALIAS", euro);
      saveConfig(d, dir.filePath("saved"));
      d = loadConfig(dir.filePath("saved"));
      QCOMPARE(d.channels()[0]->option("ALIAS"), euro);
      QCOMPARE(d.channels()[0]->option("GUIDANCE_TEXT"), QString::fromLatin1("Stra\xdf" "e \xe4ndern"));
    }
  }
  void valueUpdatesDoNotLogAlarms() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv");
    Engine e(d, {true});
    auto n = d.channels()[0];
    int logs = 0;
    e.alarmLog = [&](Node*, const State&, qint64) { ++logs; };
    e.event(n, {0, 0, 0, 1, "0"});
    for (int value = 1; value <= 10; ++value)
      e.event(n, {0, 0, 0, 1, QString::number(value)});
    QCOMPARE(logs, 0);
    QCOMPARE(e.state(n).value, QString("10"));
    e.event(n, {3, 2, 2, 1, "20"});
    QCOMPARE(logs, 1);
    e.event(n, {3, 2, 2, 1, "21"});
    QCOMPARE(logs, 1);
    e.event(n, {3, 2, 0, 1, "21"}); // ACKS-only change
    QCOMPARE(logs, 2);
    e.event(n, {3, 2, 0, 0, "21"}); // ACKT-only change
    QCOMPARE(logs, 3);
    e.event(n, {3, 2, 0, 0, "21"}); // duplicate callback
    QCOMPARE(logs, 3);
    e.resetMask(n); // The operator mask changes ahead of the IOC callback.
    e.event(n, {3, 2, 0, 1, "21"});
    QCOMPARE(logs, 4);
    e.setMask(n, Mask::parse("----L"));
    e.event(n, {0, 0, 0, 1, "0"});
    QCOMPARE(logs, 4);
  }
  void enableRunsSeverityCommands_data() {
    QTest::addColumn<bool>("global");
    QTest::newRow("local") << false;
    QTest::newRow("global") << true;
  }
  void enableRunsSeverityCommands() {
    QFETCH(bool, global);
    auto d = parseConfig("GROUP NULL root\n$SEVRCOMMAND UP_ALARM group-notify\n"
                         "CHANNEL root pv\n$SEVRCOMMAND UP_MAJOR channel-major\n"
                         "$SEVRCOMMAND UP_ALARM channel-alarm\n");
    Engine e(d, {global});
    auto n = d.channels()[0];
    QStringList commands;
    e.command = [&](const QString& command) { commands << command; };
    e.event(n, {0, 0, 0, 1, "0"});
    e.setMask(n, Mask::parse("-D---"));
    e.event(n, {3, 2, 2, 1, "20"});
    QVERIFY(commands.isEmpty());
    e.resetMask(d.root.get());
    QCOMPARE(commands.count("channel-major"), 1);
    QCOMPARE(commands.count("channel-alarm"), 1);
    QCOMPARE(commands.count("group-notify"), 1);
    QCOMPARE(e.state(d.root.get()).unack, 2);
    e.resetMask(n); // An unchanged mask must not repeat the command.
    QCOMPARE(commands.size(), 3);
    commands.clear();
    e.setMask(n, Mask::parse("CD---"));
    e.setMask(n, Mask::parse("C----"));
    QVERIFY(commands.isEmpty()); // Still cancelled.
  }
  void forceCalcRoundedNeReset_data() {
    QTest::addColumn<bool>("group"); QTest::addColumn<QString>("reset");
    for (bool group : {false, true})
      for (const auto& reset : {QString("NE"), QString("16777216")})
        QTest::newRow(qPrintable(QString(group ? "group-" : "channel-") + reset)) << group << reset;
  }
  void forceCalcRoundedNeReset() {
    QFETCH(bool, group); QFETCH(QString, reset);
    const QString force = "$FORCEPV CALC D 16777216 " + reset +
        "\n$FORCEPV_CALC A\n$FORCEPV_CALC_A input\n";
    auto d = parseConfig("GROUP NULL root\n" + (group ? force : QString()) +
        "CHANNEL root pv\n" + (group ? QString() : force));
    d = parseConfig(writeConfig(d));
    FakePv pv; Engine e(d, {}, &pv); e.start();
    auto n = d.channels()[0]; e.event(n, {});
    QVERIFY(pv.numbers.contains("input"));
    auto update = pv.numbers.value("input");
    // 16777217 rounds to the force value as a float, but differs as a double.
    // ALH applies D here and then fails to reset it; Qt intentionally corrects this.
    update(16777217); QVERIFY(e.state(n).mask[Disable]);
    update(16777220); QVERIFY(!e.state(n).mask[Disable]);
    // Moving within the rounded forced value must keep the mask applied.
    update(16777216); QVERIFY(e.state(n).mask[Disable]);
    update(16777217); QVERIFY(e.state(n).mask[Disable]);
    update(16777220); QVERIFY(!e.state(n).mask[Disable]);
  }
  void forceScalarPrecision() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n"
                         "$FORCEPV gate -D--- 16777216 16777220\n");
    Engine e(d);
    auto n = d.channels()[0];
    e.forceValue(n, 16777217);
    QVERIFY(!e.state(n).mask[Disable]);
    e.forceValue(n, 16777216);
    QVERIFY(e.state(n).mask[Disable]);
    e.forceValue(n, 16777221);
    QVERIFY(e.state(n).mask[Disable]);
    e.forceValue(n, 16777220);
    QVERIFY(!e.state(n).mask[Disable]);
    e.configureForce(n, {{"FORCEPV", "gate -D--- 16777216 NE"}}, false);
    e.forceValue(n, 16777216);
    QVERIFY(e.state(n).mask[Disable]);
    e.forceValue(n, 16777217);
    QVERIFY(!e.state(n).mask[Disable]);
    // Preserve the legacy rounding rule for CALC results.
    e.configureForce(n, {{"FORCEPV", "CALC -D--- 16777216 NE"}}, false);
    e.forceValue(n, 16777217);
    QVERIFY(e.state(n).mask[Disable]);
  }
  void suppressedGlobalTransients_data() {
    QTest::addColumn<bool>("disable");
    QTest::addColumn<bool>("passive");
    QTest::addColumn<bool>("writable");
    QTest::newRow("NoAck") << false << false << true;
    QTest::newRow("Disable") << true << false << true;
    QTest::newRow("passive-NoAck") << false << true << true;
    QTest::newRow("passive-Disable") << true << true << true;
    QTest::newRow("failed-ack") << false << false << false;
  }
  void suppressedGlobalTransients() {
    QFETCH(bool, disable);
    QFETCH(bool, passive);
    QFETCH(bool, writable);
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$ACKPV ack 7\n");
    FakePv pv;
    pv.writable = writable;
    Engine e(d, {true, passive}, &pv);
    qint64 time = 1000;
    e.now = e.monotonicNow = [&] { return time; };
    auto n = d.channels()[0];
    e.event(n, {0, 0, 0, 1, "0"});
    if (disable)
      e.setMask(n, Mask::parse("-D---"));
    else
      e.noAck(d.root.get(), true);
    e.event(n, {3, 2, 2, 1, "20"});
    e.event(n, {0, 0, 2, 1, "0"});
    QVERIFY(!e.audible());
    if (disable)
      e.resetMask(n);
    else {
      time += 3600000;
      e.tick();
    }
    QCOMPARE(e.state(n).severity, 0);
    if (passive) {
      QVERIFY(pv.writes.isEmpty());
      QCOMPARE(e.state(n).unack, 2);
    } else if (!writable) {
      QCOMPARE(pv.writes.size(), 1);
      QCOMPARE(e.state(n).unack, 2);
    } else {
      QCOMPARE(pv.writes.size(), 2);
      QCOMPARE(pv.writes[0].name, QString("pv"));
      QCOMPARE(pv.writes[0].kind, WriteKind::Acknowledge);
      QCOMPARE(pv.writes[0].value, 2.0);
      QCOMPARE(pv.writes[1].name, QString("ack"));
      QCOMPARE(pv.writes[1].value, 7.0);
      QCOMPARE(e.state(n).unack, 0);
      QCOMPARE(e.state(d.root.get()).unack, 0);
      QVERIFY(!e.audible());
    }
    pv.writes.clear();
    e.setMask(n, Mask::parse("--A--"));
    e.event(n, {3, 2, 2, 1, "20"});
    e.resetMask(n); // Active alarms still require an operator acknowledgement.
    QCOMPARE(e.state(n).unack, 2);
    QVERIFY(pv.writes.isEmpty());
  }
  void disabledStartupGroupCommands_data() {
    QTest::addColumn<bool>("global");
    QTest::addColumn<bool>("passive");
    QTest::addColumn<int>("severity");
    for (int severity : {0, 2, 4}) {
      QTest::newRow(qPrintable(QString("local-%1").arg(severity))) << false << false << severity;
      QTest::newRow(qPrintable(QString("global-%1").arg(severity))) << true << false << severity;
      QTest::newRow(qPrintable(QString("passive-%1").arg(severity))) << true << true << severity;
    }
  }
  void disabledStartupGroupCommands() {
    QFETCH(bool, global); QFETCH(bool, passive); QFETCH(int, severity);
    auto d = parseConfig("GROUP NULL root\n$SEVRPV root-output\n"
                         "$SEVRCOMMAND UP_ANY root-up\n$SEVRCOMMAND DOWN_ANY root-down\n"
                         "GROUP root branch\n$SEVRPV branch-output\n"
                         "$SEVRCOMMAND UP_ANY branch-up\n$SEVRCOMMAND DOWN_ANY branch-down\n"
                         "CHANNEL branch disabled D\nCHANNEL branch enabled\n");
    FakePv pv; Engine e(d, {global, passive}, &pv);
    QStringList commands;
    e.command = [&](const QString& command) { commands << command; };
    e.start();
    auto disabled = d.channels()[0], enabled = d.channels()[1];
    e.event(disabled, {});
    e.event(disabled, {3, 2, 2, 1, "2"});
    e.event(disabled, {});
    QVERIFY(commands.isEmpty());
    QVERIFY(pv.writes.isEmpty());
    QCOMPARE(e.state(d.root.get()).severity, 4); // The sibling still awaits observation.
    e.event(enabled, {severity ? 3 : 0, severity, severity, 1, "first"});
    QCOMPARE(commands, severity && !passive ? QStringList({"branch-up", "root-up"}) : QStringList());
    QCOMPARE(e.state(d.root.get()).severity, severity);
    QCOMPARE(pv.writes.size(), global && !passive ? 2 : 0);
    for (const auto& write : pv.writes) {
      QCOMPARE(write.kind, WriteKind::Severity);
      QCOMPARE(write.value, double(severity));
    }
    commands.clear(); pv.writes.clear();
    e.event(disabled, {3, 2, 2, 1, "again"});
    e.event(enabled, {severity ? 3 : 0, severity, 0, 1, "value-only-or-ack"});
    QVERIFY(commands.isEmpty());
    QVERIFY(pv.writes.isEmpty());
    e.event(enabled, {});
    QCOMPARE(commands, severity && !passive ? QStringList({"branch-down", "root-down"}) : QStringList());
  }
  void combinedCancelDisable_data() {
    QTest::addColumn<bool>("group"); QTest::addColumn<bool>("automatic");
    QTest::newRow("channel-manual") << false << false;
    QTest::newRow("group-manual") << true << false;
    QTest::newRow("channel-force") << false << true;
    QTest::newRow("group-force") << true << true;
  }
  void combinedCancelDisable() {
    QFETCH(bool, group); QFETCH(bool, automatic);
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n");
    FakePv pv; Engine e(d, {}, &pv); e.start();
    auto n = d.channels()[0], target = group ? d.root.get() : n;
    e.event(n, {}); e.event(n, {3, 2, 2, 1, "2"}); e.acknowledge(n);
    e.setMask(target, Mask::parse("CD"), automatic);
    QCOMPARE(e.state(n).severity, 0);
    QCOMPARE(e.state(n).unack, 0);
    QVERIFY(!pv.alarms.contains(n->name));
    e.setMask(target, Mask::parse("C"), automatic);
    QCOMPARE(e.state(n).unack, 0);
    e.setMask(target, {}, automatic);
    QVERIFY(pv.alarms.contains(n->name));
    pv.alarms[n->name]({});
    QCOMPARE(e.state(n).severity, 0);
    QCOMPARE(e.state(n).unack, 0);
    QCOMPARE(e.state(d.root.get()).unack, 0);
    QVERIFY(!e.audible());
    // A real alarm following resubscription must still latch normally.
    pv.alarms[n->name]({3, 2, 2, 1, "2"});
    QCOMPARE(e.state(n).unack, 2);
    QVERIFY(e.audible());
  }
  void releasedMaskAfterOutage_data() {
    QTest::addColumn<bool>("global"); QTest::addColumn<bool>("group");
    QTest::addColumn<QString>("mask"); QTest::addColumn<QString>("state");
    for (bool global : {false, true}) for (bool group : {false, true})
      for (auto mask : {"D", "DA", "CD", "A"}) for (auto state : {"normal", "alarm", "disconnected"})
        QTest::newRow(qPrintable(QString("%1-%2-%3-%4").arg(global ? "global" : "local",
            group ? "group" : "channel", mask, state))) << global << group << QString(mask) << QString(state);
  }
  void releasedMaskAfterOutage() {
    // An IOC reboot can deliver a released Force PV before the current alarms of
    // the channels it had masked. Their cached ERROR describes the finished
    // outage and must not be logged, sounded, latched or sent to commands.
    QFETCH(bool, global); QFETCH(bool, group); QFETCH(QString, mask); QFETCH(QString, state);
    auto d = parseConfig("GROUP NULL root\n$SEVRCOMMAND UP_ANY group-up\nCHANNEL root pv\n"
                         "$SEVRCOMMAND UP_ANY channel-up\n$SEVRPV output\n");
    FakePv pv; Engine e(d, {global}, &pv); e.start();
    auto n = d.channels()[0], target = group ? d.root.get() : n;
    // The record still has an unacknowledged alarm from before the outage.
    e.event(n, {0, 0, 2, 1, "0"});
    e.setMask(target, Mask::parse(mask == "CD" ? "D" : mask), true);
    e.event(n, {ALARM_NSTATUS, 4, 0, -1, "0"});
    if (mask == "CD") e.setMask(target, Mask::parse(mask), true);
    QStringList commands; QVector<int> logged;
    e.command = [&](QString command) { commands << command; };
    e.alarmLog = [&](Node*, const State& s, qint64) { logged << s.severity; };
    if (state != "disconnected") pv.pending.insert("pv");
    pv.writes.clear();
    e.resetMask(target, true);
    if (state == "disconnected") {
      // A real, continuing outage is still announced.
      QCOMPARE(e.state(n).severity, 4); QCOMPARE(e.state(n).unack, 4); QVERIFY(e.audible());
      QCOMPARE(logged, mask == "A" ? QVector<int>() : QVector<int>({4}));
      QCOMPARE(commands, mask == "A" ? QStringList() : QStringList({"channel-up", "group-up"}));
      return;
    }
    QCOMPARE(commands, QStringList()); QCOMPARE(logged, QVector<int>());
    for (const auto& write : pv.writes) {
      QVERIFY(write.kind != WriteKind::Acknowledge); // Never acknowledge with a stale ACKS.
      if (write.kind == WriteKind::Severity) QCOMPARE(write.value, 0.0);
    }
    if (mask != "A") {
      QCOMPARE(e.state(n).severity, 0); QCOMPARE(e.state(n).unack, 0);
      QVERIFY(!e.audible());
      QVERIFY(e.state(n).awaitingObservation);
      QVERIFY(!e.channelUpdate(n).available); // Not evidence of a healthy PV.
    }
    QVERIFY(e.state(n).unack < 4);
    pv.pending.clear();
    e.event(n, state == "alarm" ? Event{3, 2, 2, 1, "95"} : Event{0, 0, 0, 1, "1"});
    QVERIFY(!logged.contains(4));
    QCOMPARE(e.state(n).severity, state == "alarm" ? 2 : 0);
    QCOMPARE(e.state(n).unack, state == "alarm" ? 2 : 0);
    QCOMPARE(e.audible(), state == "alarm");
    if (mask != "A")
      QCOMPARE(commands, state == "alarm" ? QStringList({"channel-up", "group-up"}) : QStringList());
    // The log already holds the outage, so it must also show how it ended, once.
    QCOMPARE(logged, QVector<int>({state == "alarm" ? 2 : 0}));
    e.event(n, state == "alarm" ? Event{3, 2, 2, 1, "96"} : Event{0, 0, 0, 1, "2"});
    QCOMPARE(logged.size(), 1);
    // Aggregates stay balanced through the deferred transition.
    QCOMPARE(e.state(d.root.get()).counts[4], 0);
    QCOMPARE(e.state(d.root.get()).counts[state == "alarm" ? 2 : 0], 1);
    QCOMPARE(e.presentation(d.root.get()).unack, state == "alarm" ? 2 : 0);
  }
  void recoveryAfterReleasedMaskIsLogged() {
    // Filtered channels take other paths to their first event after an outage.
    // Cancelling ends the outage without a record, as in ALH. An outage that was
    // not logged, because the mask included NoLog, has no recovery to log either.
    for (const QString end : {"normal", "transient", "brief alarm", "alarm", "no log", "cancel",
                              "unlogged outage"}) {
      auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$ALARMCOUNTFILTER 1 5\n");
      FakePv pv; Engine e(d, {true}, &pv);
      qint64 clock = 1000;
      e.now = e.monotonicNow = [&] { return clock; };
      QVector<int> logged;
      e.alarmLog = [&](Node*, const State& s, qint64) { logged << s.severity; };
      e.start(); auto n = d.channels()[0];
      e.event(n, {0, 0, 0, 1, "0"});
      e.setMask(n, Mask::parse(end == "unlogged outage" ? "DL" : "D"), true);
      e.event(n, {ALARM_NSTATUS, 4, 0, -1, "0"});
      clock += 6000; e.tick();
      QCOMPARE(e.state(n).severity, 4);
      QCOMPARE(logged, end == "unlogged outage" ? QVector<int>() : QVector<int>({4}));
      pv.pending.insert("pv"); logged.clear();
      e.resetMask(n, true);
      QCOMPARE(logged, QVector<int>());
      if (end == "no log") e.setMask(n, Mask::parse("L"));
      if (end == "cancel") { e.setMask(n, Mask::parse("C")); e.setMask(n, {}); }
      if (end == "brief alarm" || end == "alarm") e.event(n, {3, 2, 0, 1, "95"});
      QCOMPARE(logged, QVector<int>());
      if (end == "alarm") { clock += 6000; e.tick(); }
      else e.event(n, {0, 0, end == "transient" ? 2 : 0, 1, "1"});
      QCOMPARE(logged, end == "alarm" ? QVector<int>({2}) :
                       end == "normal" || end == "transient" || end == "brief alarm" ? QVector<int>({0}) :
                                        QVector<int>());
      if (end == "transient") QCOMPARE(e.state(n).unack, 0); // Still suppressed.
    }
  }
  void maskReleasedDuringRecoveryFilter() {
    // A filtered channel still shows ERROR for a while after its PV returns to
    // normal. Releasing its mask then must not announce the finished outage.
    for (bool global : {false, true}) for (const QString mask : {"D", "DA", "A", "DL"}) {
      auto d = parseConfig("GROUP NULL root\n$SEVRCOMMAND UP_ANY group-up\nCHANNEL root pv\n"
                           "$ALARMCOUNTFILTER 1 5\n$SEVRCOMMAND UP_ANY channel-up\n");
      FakePv pv; Engine e(d, {global}, &pv);
      qint64 clock = 1000;
      e.now = e.monotonicNow = [&] { return clock; };
      e.start(); auto n = d.channels()[0];
      e.event(n, {0, 0, 0, 1, "0"});
      e.setMask(d.root.get(), Mask::parse(mask), true);
      e.event(n, {ALARM_NSTATUS, 4, 0, -1, "0"});
      clock += 6000; e.tick();
      e.event(n, {0, 0, 0, 1, "1"});
      QCOMPARE(e.state(n).severity, 4); QCOMPARE(e.state(n).observedSeverity, 0);
      QStringList commands, logged;
      e.command = [&](QString command) { commands << command; };
      e.alarmLog = [&](Node*, const State& s, qint64) {
        logged << QString("%1 %2").arg(s.severity).arg(s.value);
      };
      e.resetMask(d.root.get(), true);
      QCOMPARE(e.state(n).unack, 0); QVERIFY(!e.audible());
      // NoAck alone never hid the ERROR, so the filter still decides when it ends.
      QCOMPARE(e.state(n).severity, mask == "A" ? 4 : 0);
      const QStringList recovery = mask == "DL" ? QStringList() : QStringList({"0 1"});
      QCOMPARE(logged, mask == "A" ? QStringList() : recovery);
      clock += 6000; e.tick();
      QCOMPARE(e.state(n).severity, 0); QCOMPARE(e.state(n).unack, 0);
      QCOMPARE(logged, recovery); QCOMPARE(commands, QStringList());
      QCOMPARE(e.state(d.root.get()).counts[4], 0);
      // A new alarm waits for the whole filter time.
      e.event(n, {3, 2, 2, 1, "95"});
      clock += 4999; e.tick(); QCOMPARE(e.state(n).severity, 0);
      clock += 1; e.tick(); QCOMPARE(e.state(n).severity, 2); QCOMPARE(e.state(n).unack, 2);
      QCOMPARE(logged, recovery + QStringList({"2 95"}));
    }
  }
  void maskReleasedBeforeFirstEvent() {
    // Startup forces can mask and release a channel before it connects. Its
    // initial ERROR is a placeholder until data or the connection timeout.
    for (bool connects : {true, false}) {
      auto d = parseConfig("GROUP NULL root\n$SEVRCOMMAND UP_ANY group-up\nCHANNEL root pv\n"
                           "$SEVRCOMMAND UP_ANY channel-up\n");
      FakePv pv; Engine e(d, {}, &pv);
      QStringList commands; QVector<int> logged;
      e.command = [&](QString command) { commands << command; };
      e.alarmLog = [&](Node*, const State& s, qint64) { logged << s.severity; };
      e.start(); auto n = d.channels()[0];
      e.setMask(d.root.get(), Mask::parse("D"), true);
      e.resetMask(d.root.get(), true);
      QCOMPARE(commands, QStringList()); QCOMPARE(logged, QVector<int>()); QVERIFY(!e.audible());
      e.event(n, connects ? Event{0, 0, 0, 1, "1"} : Event{ALARM_NSTATUS, 4, 0, -1, "0"});
      QCOMPARE(logged, connects ? QVector<int>() : QVector<int>({4}));
      QCOMPARE(commands, connects ? QStringList() : QStringList({"channel-up", "group-up"}));
      QCOMPARE(e.audible(), !connects);
    }
  }
  void enableWhileCancelled() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n");
    Engine e(d); auto n = d.channels()[0];
    e.event(n, {}); e.event(n, {3, 2, 2, 1, "2"});
    e.setMask(n, Mask::parse("D"));
    e.setMask(n, Mask::parse("CD"));
    // A previously disabled channel keeps its cached severity when cancelled.
    QCOMPARE(e.state(n).severity, 2);
    e.setMask(n, Mask::parse("C"));
    QCOMPARE(e.state(n).unack, 0);
    QVERIFY(!e.audible());
    e.setMask(n, {});
    QCOMPARE(e.state(n).unack, 2); // Restore the cached alarm on Add, as ALH does.
    e.event(n, {3, 2, 2, 1, "2"});
    QCOMPARE(e.state(d.root.get()).unack, 2);
  }
  void startupForceStillPublishesGroupSeverity() {
    for (const auto* mask : {"C", "D"}) for (bool hasSibling : {false, true}) {
      auto d = parseConfig(QString("GROUP NULL root\n$SEVRPV root-output\n"
          "GROUP root branch\n$SEVRPV branch-output\n"
          "CHANNEL branch masked\n$FORCEPV CALC %1 1 0\n$FORCEPV_CALC 1\n").arg(mask) +
          (hasSibling ? "CHANNEL branch missing\n" : ""));
      FakePv pv; Engine engine(d, {true}, &pv); engine.start();
      auto outputs = [&] {
        QMap<QString, double> result;
        for (const auto& write : pv.writes)
          if (write.kind == WriteKind::Severity) result[write.name] = write.value;
        return result;
      };
      if (hasSibling) {
        QVERIFY(outputs().isEmpty());
        engine.event(d.channels().last(), {ALARM_NSTATUS, 4, 0, -1, "0"});
      }
      const auto writes = outputs();
      QCOMPARE(writes.size(), 2);
      for (const auto value : writes) QCOMPARE(value, hasSibling ? 4.0 : 0.0);
      pv.writes.clear();
      if (hasSibling) engine.event(d.channels().last(), {ALARM_NSTATUS, 4, 0, -1, "0"});
      engine.start(); QVERIFY(outputs().isEmpty());
    }
  }
  void ignoredDownAlarmIsDiagnosed() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n"
                         "$SEVRCOMMAND DOWN_ALARM pretend-clear\n"
                         "$SEVRCOMMAND DOWN_NO_ALARM clear\n");
    QCOMPARE(d.warnings.size(), 1); QVERIFY(d.warnings.first().contains("DOWN_NO_ALARM"));
    Engine engine(d); QStringList commands;
    engine.command = [&](QString s) { commands << s; };
    engine.event(d.channels().first(), {});
    QCOMPARE(commands, QStringList{"clear"});
  }
  void initialGroupError_data() {
    QTest::addColumn<bool>("global");
    QTest::addColumn<bool>("passive");
    QTest::newRow("global") << true << false;
    QTest::newRow("local") << false << false;
    QTest::newRow("passive") << true << true;
  }
  void initialGroupError() {
    QFETCH(bool, global);
    QFETCH(bool, passive);
    auto d = parseConfig("GROUP NULL root\n$SEVRPV root-output\n"
                         "$SEVRCOMMAND UP_ERROR root-error\nGROUP root child\n"
                         "$SEVRPV child-output\n$SEVRCOMMAND UP_ERROR child-error\n"
                         "CHANNEL child missing\n");
    FakePv pv;
    Engine e(d, {global, passive}, &pv);
    QStringList commands;
    e.command = [&](QString s) { commands << s; };
    auto n = d.channels()[0];
    e.start();
    QCOMPARE(e.state(d.root.get()).severity, 4);
    e.event(n, {ALARM_NSTATUS, 4, 0, -1, "0"});
    // Passive mode runs no automatic commands and writes no severity PVs.
    QCOMPARE(commands, passive ? QStringList() : QStringList({"child-error", "root-error"}));
    QCOMPARE(pv.writes.size(), global && !passive ? 2 : 0);
    for (const auto& write : pv.writes) {
      QCOMPARE(write.kind, WriteKind::Severity);
      QCOMPARE(write.value, 4.0);
    }
    commands.clear();
    pv.writes.clear();
    e.event(n, {ALARM_NSTATUS, 4, 0, -1, "0"});
    QVERIFY(commands.isEmpty());
    QVERIFY(pv.writes.isEmpty());
    e.event(n, {0, 0, 0, 1, "0"});
    QCOMPARE(e.state(d.root.get()).severity, 0);
    QCOMPARE(pv.writes.size(), global && !passive ? 2 : 0);
    for (const auto& write : pv.writes)
      QCOMPARE(write.value, 0.0);
  }
  void initialChannelError_data() {
    QTest::addColumn<bool>("global");
    QTest::addColumn<bool>("passive");
    QTest::newRow("local") << false << false;
    QTest::newRow("global") << true << false;
    QTest::newRow("passive") << true << true;
  }
  void initialChannelError() {
    QFETCH(bool, global);
    QFETCH(bool, passive);
    auto d = parseConfig("GROUP NULL root\nCHANNEL root missing\n$SEVRPV output\n"
                         "$SEVRCOMMAND UP_ERROR notify\n");
    FakePv pv;
    Engine e(d, {global, passive}, &pv);
    QStringList commands;
    e.command = [&](QString command) { commands << command; };
    auto n = d.channels()[0];
    e.start();
    QVERIFY(pv.writes.isEmpty()); // Await the real startup result.
    e.event(n, {ALARM_NSTATUS, 4, 0, -1, "0"});
    QVERIFY(commands.isEmpty()); // ERROR -> ERROR is not a severity transition in ALH.
    QCOMPARE(e.state(d.root.get()).severity, 4);
    QCOMPARE(pv.writes.size(), global && !passive ? 1 : 0);
    if (!pv.writes.isEmpty()) {
      QCOMPARE(pv.writes[0].name, QString("output"));
      QCOMPARE(pv.writes[0].value, 4.0);
      QCOMPARE(pv.writes[0].kind, WriteKind::Severity);
    }
    pv.writes.clear();
    commands.clear();
    e.event(n, {ALARM_NSTATUS, 4, 0, -1, "0"});
    QVERIFY(pv.writes.isEmpty());
    QVERIFY(commands.isEmpty());
  }
  void initiallyDisabledOutput_data() {
    QTest::addColumn<bool>("global");
    QTest::addColumn<bool>("passive");
    QTest::addColumn<QString>("mask");
    QTest::newRow("disabled") << true << false << "-D---";
    QTest::newRow("cancelled-disabled") << true << false << "CD---";
    QTest::newRow("local") << false << false << "-D---";
    QTest::newRow("passive") << true << true << "-D---";
  }
  void initiallyDisabledOutput() {
    QFETCH(bool, global);
    QFETCH(bool, passive);
    QFETCH(QString, mask);
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv " + mask + "\n$SEVRPV output\n");
    FakePv pv;
    Engine e(d, {global, passive}, &pv);
    e.start();
    QCOMPARE(pv.writes.size(), global && !passive ? 1 : 0);
    if (!pv.writes.isEmpty()) {
      QCOMPARE(pv.writes[0].name, QString("output"));
      QCOMPARE(pv.writes[0].value, -1.0);
      QCOMPARE(pv.writes[0].kind, WriteKind::Severity);
    }
    pv.writes.clear();
    e.start();
    e.event(d.channels()[0], {3, 2, 2, 1, "20"});
    QVERIFY(pv.writes.isEmpty());
    QCOMPARE(e.state(d.root.get()).severity, 0);
  }
  void groupsWithoutMonitors_data() {
    QTest::addColumn<QString>("channels");
    QTest::addColumn<bool>("global");
    QTest::addColumn<bool>("passive");
    QTest::newRow("empty") << "" << true << false;
    QTest::newRow("cancelled") << "CHANNEL branch pv C----\n" << true << false;
    QTest::newRow("cancelled-disabled") << "CHANNEL branch pv CD---\n" << true << false;
    QTest::newRow("disabled") << "CHANNEL branch pv -D---\n" << true << false;
    QTest::newRow("local") << "CHANNEL branch pv C----\n" << false << false;
    QTest::newRow("passive") << "CHANNEL branch pv C----\n" << true << true;
  }
  void groupsWithoutMonitors() {
    QFETCH(QString, channels);
    QFETCH(bool, global);
    QFETCH(bool, passive);
    auto d = parseConfig("GROUP NULL root\n$SEVRPV root-output\nGROUP root branch\n"
                         "$SEVRPV branch-output\n" +
                         channels);
    FakePv pv;
    Engine e(d, {global, passive}, &pv);
    e.start();
    QCOMPARE(pv.writes.size(), global && !passive ? 2 : 0);
    for (const auto& write : pv.writes) {
      QCOMPARE(write.value, 0.0);
      QCOMPARE(write.kind, WriteKind::Severity);
    }
    pv.writes.clear();
    e.start();
    for (auto n : d.channels()) e.event(n, {3, 2, 2, 1, "2"});
    QVERIFY(pv.writes.isEmpty());
  }
  void emptyBranchBesideMonitoredChannel() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root active\nGROUP root empty\n"
                         "$SEVRPV empty-output\n");
    FakePv pv;
    Engine e(d, {true}, &pv);
    e.start();
    QCOMPARE(pv.writes.size(), 1);
    QCOMPARE(pv.writes[0].name, QString("empty-output"));
    QCOMPARE(pv.writes[0].value, 0.0);
  }
  void explicitRelativePaths_data() {
    QTest::addColumn<QString>("path");
    QTest::addColumn<bool>("useEnvironment");
    for (bool environment : {false, true})
      for (const auto& path : {"file", "nested/file", "./file", "../file", "/tmp/qtalh-absolute"})
        QTest::newRow(qPrintable(QString(environment ? "environment-" : "flags-") + path))
            << QString(path) << environment;
  }
  void explicitRelativePaths() {
    QFETCH(QString, path); QFETCH(bool, useEnvironment);
    struct Restore {
      QByteArray previous = qgetenv("ALARMHANDLER");
      ~Restore() { if (previous.isNull()) qunsetenv("ALARMHANDLER"); else qputenv("ALARMHANDLER", previous); }
    } restore;
    QTemporaryDir dir;
    const auto config = dir.filePath("configs"), logs = dir.filePath("logs");
    qputenv("ALARMHANDLER", config.toLocal8Bit());
    QStringList args{"qtalh", "-a", path, "-o", path};
    if (!useEnvironment) args << "-f" << config << "-l" << logs;
    args << path;
    const auto o = parseOptions(args);
    const bool explicitPath = path.startsWith('.') || QDir::isAbsolutePath(path);
    QCOMPARE(o.config, QFileInfo(explicitPath ? path : QDir(config).filePath(path)).absoluteFilePath());
    const auto expectedLog = QFileInfo(explicitPath ? path :
        QDir(useEnvironment ? config : logs).filePath(path)).absoluteFilePath();
    QCOMPARE(o.alarmFile, expectedLog); QCOMPARE(o.opmodFile, expectedLog);
  }
  void shelvingNeedsEnvironmentSwitch() {
    // Shelving is shown only when USE_SHELVING is exactly 1.
    const auto previous = qgetenv("USE_SHELVING");
    const bool wasSet = qEnvironmentVariableIsSet("USE_SHELVING");
    qunsetenv("USE_SHELVING");
    QVERIFY(!parseOptions({"qtalh", "linac.alhConfig"}).shelving);
    for (const auto& value : {QByteArray(""), QByteArray("0"), QByteArray("yes"), QByteArray("true"), QByteArray(" 1")}) {
      qputenv("USE_SHELVING", value);
      QVERIFY2(!parseOptions({"qtalh", "linac.alhConfig"}).shelving, value.constData());
    }
    qputenv("USE_SHELVING", "1");
    QVERIFY(parseOptions({"qtalh", "linac.alhConfig"}).shelving);
    if (wasSet) qputenv("USE_SHELVING", previous);
    else qunsetenv("USE_SHELVING");
  }
  void attachedPathValues() {
    // A workspace script wrote "-p/usr/share/...": ALH prints its usage and
    // exits. QtALH splits the attached path for -a, -o, -f, -l and -p.
    auto o = parseOptions({"qtalh", "-maskcolor", "-m", "2000", "-p/usr/share/sounds/bell.oga",
                           "-l/tmp/qtalh-logs", "-f./configs", "-a./alarms", "linac.alhConfig"});
    QCOMPARE(o.sound, QString("/usr/share/sounds/bell.oga"));
    QCOMPARE(o.logDir, QString("/tmp/qtalh-logs"));
    QCOMPARE(o.configDir, QString("./configs"));
    QCOMPARE(o.alarmFile, QFileInfo("./alarms").absoluteFilePath());
    QCOMPARE(o.config, QFileInfo(QDir("./configs").filePath("linac.alhConfig")).absoluteFilePath());
    QVERIFY(o.maskColor);
    QVERIFY(!o.notifications); // Runtimes start with notifications paused.
    QVERIFY(parseOptions({"qtalh", "-notifications", "linac.alhConfig"}).notifications);
    QCOMPARE(o.maxRecords, 2000);
    // After "--" the argument is a configuration name, not an option.
    o = parseOptions({"qtalh", "--", "-p/x"});
    QVERIFY(o.sound.isEmpty());
    QVERIFY(o.config.endsWith("-p/x"));
    // Other unknown switches name the reason or point to the help.
    const QList<QPair<QString, QString>> unsupported = {
        {"-pbell.oga", "see qtalh -help"}, {"-xrm", "Xt resource options"}, {"-aCM", "CMLOG"}};
    for (const auto& item : unsupported) {
      try {
        parseOptions({"qtalh", item.first});
        QFAIL(qPrintable(item.first));
      } catch (const ParseError& e) {
        QVERIFY2(QString(e.what()).contains("Unsupported option: " + item.first) &&
                     QString(e.what()).contains(item.second), e.what());
      }
    }
  }
  void logDirectoryInheritance() {
    struct RestoreEnvironment {
      QByteArray previous = qgetenv("ALARMHANDLER");
      ~RestoreEnvironment() {
        if (previous.isNull())
          qunsetenv("ALARMHANDLER");
        else
          qputenv("ALARMHANDLER", previous);
      }
    } restore;
    QTemporaryDir dir;
    qputenv("ALARMHANDLER", dir.filePath("environment").toLocal8Bit());
    auto inherited = parseOptions({"qtalh", "test.alhConfig"});
    QCOMPARE(inherited.alarmFile, dir.filePath("environment/ALH-default.alhAlarm"));
    QCOMPARE(inherited.opmodFile, dir.filePath("environment/ALH-default.alhOpmod"));
    auto flag = parseOptions({"qtalh", "-f", dir.filePath("config"), "-a", "custom.alarm"});
    QCOMPARE(flag.alarmFile, dir.filePath("config/custom.alarm"));
    QCOMPARE(flag.opmodFile, dir.filePath("config/ALH-default.alhOpmod"));
    auto explicitDir =
        parseOptions({"qtalh", "-l", dir.filePath("logs"), "-f", dir.filePath("config")});
    QCOMPARE(explicitDir.alarmFile, dir.filePath("logs/ALH-default.alhAlarm"));
    auto explicitCurrent = parseOptions({"qtalh", "-l", "."});
    QCOMPARE(explicitCurrent.alarmFile, QDir::current().absoluteFilePath("ALH-default.alhAlarm"));
    auto absoluteFile = parseOptions({"qtalh", "-a", dir.filePath("absolute.alarm")});
    QCOMPARE(absoluteFile.alarmFile, dir.filePath("absolute.alarm"));
    qunsetenv("ALARMHANDLER");
    QCOMPARE(parseOptions({"qtalh"}).opmodFile,
             QDir::current().absoluteFilePath("ALH-default.alhOpmod"));
  }
  void loggingLockOptionsFollowConfiguration() {
    auto o = parseOptions({"qtalh", "-L", "first.alhConfig"});
    QVERIFY(o.lockFile.isEmpty()); // Resolve the default when the logging service opens.
    o = parseOptions({"qtalh", "-L", "-Lfile", "first.alhConfig", "first.alhConfig"});
    o.config = "second.alhConfig";
    QCOMPARE(o.lockFile, QString("first.alhConfig"));
  }
  void loggingRetentionDefaults() {
    QCOMPARE(parseOptions({"qtalh"}).maxRecords, 2000);
    QCOMPARE(parseOptions({"qtalh", "-L"}).maxRecords, 0);
    QCOMPARE(parseOptions({"qtalh", "-L", "-T"}).maxRecords, 0);
    QCOMPARE(parseOptions({"qtalh", "-L", "-m", "7"}).maxRecords, 7);
    QCOMPARE(parseOptions({"qtalh", "-m", "7", "-L"}).maxRecords, 7);
    QCOMPARE(parseOptions({"qtalh", "-L", "-m", "0"}).maxRecords, 0);
  }
  void severityOutputsUseRecoveryWrites() {
    auto d = parseConfig("GROUP NULL root\n$SEVRPV group-sev\n"
                         "CHANNEL root pv\n$SEVRPV channel-sev\n");
    FakePv pv;
    Engine e(d, {true}, &pv);
    auto n = d.channels()[0];
    e.event(n, {0, 0, 0, 1, "0"});
    pv.writes.clear();
    e.event(n, {3, 2, 2, 1, "20"});
    QCOMPARE(pv.writes.size(), 2);
    for (const auto& write : pv.writes) {
      QCOMPARE(write.kind, WriteKind::Severity);
      QCOMPARE(write.value, 2.0);
    }
    pv.writes.clear();
    e.setMask(n, Mask::parse("-D---"));
    // ALH updates group state on Disable without publishing group SEVRPVs.
    QCOMPARE(pv.writes.size(), 1);
    QCOMPARE(pv.writes[0].name, QString("channel-sev"));
    QCOMPARE(pv.writes[0].value, -1.0);
    QCOMPARE(e.state(d.root.get()).severity, 0);
    for (const auto& write : pv.writes)
      QCOMPARE(write.kind, WriteKind::Severity);
  }
  void normalizedSeverityCommands_data() {
    QTest::addColumn<QString>("trigger");
    QTest::addColumn<QString>("canonical");
    QTest::addColumn<int>("initial");
    QTest::addColumn<int>("finalSeverity");
    QTest::newRow("numeric") << "UP_2" << "UP_MAJOR" << 0 << 2;
    QTest::newRow("lowercase") << "UP_major" << "UP_MAJOR" << 0 << 2;
    QTest::newRow("mixed-case") << "DOWN_mInOr" << "DOWN_MINOR" << 2 << 1;
    QTest::newRow("normal-alias") << "DOWN_NO_ALARMS" << "DOWN_NO_ALARM" << 2 << 0;
  }
  void normalizedSeverityCommands() {
    QFETCH(QString, trigger);
    QFETCH(QString, canonical);
    QFETCH(int, initial);
    QFETCH(int, finalSeverity);
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$SEVRCOMMAND " + trigger +
                         "  echo 'Case Sensitive'\n");
    auto n = d.channels()[0];
    QCOMPARE(n->option("SEVRCOMMAND"), canonical + "  echo 'Case Sensitive'");
    QCOMPARE(writeConfig(parseConfig(writeConfig(d))), writeConfig(d));
    Engine e(d);
    e.event(n, {0, initial, initial, 1, "0"});
    QStringList commands;
    e.command = [&](const QString& command) { commands << command; };
    e.event(n, {0, finalSeverity, finalSeverity, 1, "1"});
    QCOMPARE(commands, QStringList({"echo 'Case Sensitive'"}));
  }
  void localLatch() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv");
    FakePv pv;
    Engine e(d, {}, &pv);
    auto n = d.channels()[0];
    e.event(n, {0, 0, 0, 1, "0"});
    e.event(n, {3, 2, 2, 1, "99"});
    QCOMPARE(e.state(n).unack, 2);
    QCOMPARE(e.state(d.root.get()).severity, 2);
    e.event(n, {0, 0, 2, 1, "0"});
    QCOMPARE(e.state(n).unack, 2);
    e.acknowledge(n);
    QCOMPARE(e.state(n).unack, 0);
    QVERIFY(pv.writes.isEmpty());
  }
  void transientMask() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv ---T-");
    Engine e(d);
    auto n = d.channels()[0];
    e.event(n, {3, 2, 2, 0, "99"});
    e.event(n, {0, 0, 0, 0, "0"});
    QCOMPARE(e.state(n).unack, 0);
  }
  void masks() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv");
    FakePv pv;
    Engine e(d, {}, &pv);
    auto n = d.channels()[0];
    e.start();
    e.event(n, {3, 2, 2, 1, "99"});
    e.setMask(n, Mask::parse("-D---"));
    QCOMPARE(e.state(d.root.get()).severity, 0);
    e.event(n, {4, 1, 1, 1, "11"});
    QCOMPARE(e.state(n).severity, 1);
    QCOMPARE(e.state(d.root.get()).severity, 0);
    e.resetMask(n);
    QCOMPARE(e.state(d.root.get()).severity, 1);
    e.setMask(n, Mask::parse("--A--"));
    QCOMPARE(e.state(d.root.get()).unack, 0);
    e.resetMask(n);
    QCOMPARE(e.state(d.root.get()).unack, 1);
    e.setMask(n, Mask::parse("C----"));
    QCOMPARE(e.state(n).severity, 0);
    QVERIFY(pv.cancelled.contains("pv"));
  }
  void logMask() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv");
    Engine e(d);
    auto n = d.channels()[0];
    int logs = 0;
    e.alarmLog = [&](Node*, const State&, qint64) { ++logs; };
    e.event(n, {0, 0, 0, 1, "0"});
    QCOMPARE(logs, 0);
    e.event(n, {3, 2, 2, 1, "99"});
    QCOMPARE(logs, 1);
    e.setMask(n, Mask::parse("----L"));
    e.event(n, {0, 0, 0, 1, "0"});
    QCOMPARE(logs, 1);
  }
  void globalAcknowledgement() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$ACKPV ack 7");
    FakePv pv;
    Engine e(d, {true, false, false, false}, &pv);
    auto n = d.channels()[0];
    e.event(n, {3, 2, 2, 1, "99"});
    e.acknowledge(n);
    QCOMPARE(pv.writes.size(), 2);
    QCOMPARE(pv.writes[0].kind, WriteKind::Acknowledge);
    QCOMPARE(pv.writes[0].value, 2.0);
    QCOMPARE(pv.writes[1].name, QString("ack"));
    QCOMPARE(e.state(n).unack, 2);
    e.event(n, {3, 2, 0, 1, "99"});
    QCOMPARE(e.state(n).unack, 0);
  }
  void failedAckTWrite_data() {
    QTest::addColumn<bool>("noAckT");
    QTest::newRow("enable-transient-ack") << true;
    QTest::newRow("disable-transient-ack") << false;
  }
  void failedAckTWrite() {
    QFETCH(bool, noAckT);
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv");
    FakePv pv;
    Engine e(d, {true, false}, &pv);
    auto n = d.channels()[0];
    e.event(n, {0, 0, 0, !noAckT, "0"});
    auto requested = e.state(n).mask;
    requested[AckT] = !noAckT;
    requested[Log] = true;
    pv.writable = false;
    e.setMask(n, requested);
    QCOMPARE(e.state(n).mask[AckT], noAckT);
    QVERIFY(e.state(n).mask[Log]); // Other mask bits still apply.
    QCOMPARE(e.state(d.root.get()).maskCounts[AckT], int(noAckT));
    QCOMPARE(pv.writes.size(), 1);
    pv.writable = true;
    e.setMask(n, requested);
    QCOMPARE(pv.writes.size(), 2); // Reapplying must retry the failed setting.
    QCOMPARE(pv.writes.last().kind, WriteKind::AckTransient);
    QCOMPARE(pv.writes.last().value, double(noAckT));
    QCOMPARE(e.state(n).mask[AckT], !noAckT);
    QCOMPARE(e.state(d.root.get()).maskCounts[AckT], int(!noAckT));
  }
  void groupAckTPartialFailure() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root readonly\nCHANNEL root writable");
    FakePv pv;
    pv.unwritable.insert("readonly");
    Engine e(d, {true, false}, &pv);
    for (auto n : d.channels())
      e.event(n, {0, 0, 0, 1, "0"});
    e.setMask(d.root.get(), Mask::parse("---T-"));
    QCOMPARE(pv.writes.size(), 2);
    QVERIFY(!e.state(d.channels()[0]).mask[AckT]);
    QVERIFY(e.state(d.channels()[1]).mask[AckT]);
    QCOMPARE(e.state(d.root.get()).maskCounts[AckT], 1);
  }
  void ackTWithCancellation() {
    struct SubscribedPv : FakePv {
      bool put(const QString& name, double v, WriteKind k) override {
        return FakePv::put(name, v, k) && alarms.contains(name);
      }
    } pv;
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv");
    Engine e(d, {true, false}, &pv);
    e.start();
    auto n = d.channels()[0];
    e.event(n, {0, 0, 0, 1, "0"});
    e.setMask(n, Mask::parse("C--T-"));
    QVERIFY(e.state(n).mask[AckT]);
    QVERIFY(!pv.alarms.contains(n->name));
    e.setMask(n, Mask{});
    QVERIFY(!e.state(n).mask[AckT]);
    QVERIFY(pv.alarms.contains(n->name));
    QCOMPARE(pv.writes.size(), 2);
  }
  void passiveSuppressesAutomaticCommands() {
    for (bool passive : {false, true}) {
      auto d = parseConfig("GROUP NULL root\n$SEVRCOMMAND UP_MAJOR group\n"
                           "CHANNEL root pv\n$STATCOMMAND HIHI status\n$SEVRCOMMAND UP_MAJOR channel\n");
      Engine e(d, {false, passive});
      QStringList commands;
      e.command = [&](QString command) { commands << command; };
      const auto n = d.channels()[0];
      e.event(n, {});
      e.event(n, {3, 2, 2, 1, "alarm"});
      QCOMPARE(e.state(n).unack, 2);
      QCOMPARE(commands, passive ? QStringList() : QStringList({"channel", "status", "group"}));
    }
  }
  void passive() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$ACKPV ack 7\n$SEVRPV sev");
    FakePv pv;
    Engine e(d, {true, true, true, false}, &pv);
    auto n = d.channels()[0];
    e.event(n, {3, 2, 2, 1, "99"});
    e.acknowledge(n);
    e.setMask(n, Mask::parse("CDATL"));
    QVERIFY(pv.writes.isEmpty());
    QCOMPARE(e.state(n).mask.text(), QString("CDA-L"));
  }
  void timeouts() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$ALARMCOUNTFILTER -1 2");
    Engine e(d);
    qint64 time = 1000;
    e.now = e.monotonicNow = [&] { return time; };
    auto n = d.channels()[0];
    e.event(n, {0, 0, 0, 1, "0"});
    e.event(n, {3, 2, 2, 1, "99"});
    QCOMPARE(e.state(n).severity, 0);
    time += 1999;
    e.tick();
    QCOMPARE(e.state(n).severity, 0);
    ++time;
    e.tick();
    QCOMPARE(e.state(n).severity, 2);
    e.noAck(n, true);
    QVERIFY(e.state(n).mask[Ack]);
    time += 3600001;
    e.tick();
    QVERIFY(!e.state(n).mask[Ack]);
  }
  void deadlineRescheduling() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root slow\n$ALARMCOUNTFILTER -1 5\n"
                         "CHANNEL root fast\n$ALARMCOUNTFILTER -1 2\n");
    Engine e(d);
    qint64 time = 1000;
    e.now = e.monotonicNow = [&] { return time; };
    auto slow = d.channels()[0], fast = d.channels()[1];
    for (auto n : d.channels()) e.event(n, {0, 0, 0, 1, "0"});
    e.event(slow, {3, 2, 2, 1, "10"});
    time = 2000;
    e.event(fast, {3, 2, 2, 1, "20"});
    time = 4000;
    e.tick();
    QCOMPARE(e.state(fast).severity, 2);
    QCOMPARE(e.state(slow).severity, 0);
    // Cancellation must not discard another channel's later deadline.
    e.setMask(fast, Mask::parse("C----"));
    time = 6000;
    e.tick();
    QCOMPARE(e.state(slow).severity, 2);
    // A nested timer survives expiration of its parent's earlier timer.
    e.noAck(d.root.get(), true);
    time += 1000;
    e.noAck(slow, true);
    time = 3606000;
    e.tick();
    QVERIFY(e.state(slow).mask[Ack]);
    QVERIFY(!e.state(fast).mask[Ack]);
    time += 1000;
    e.tick();
    QVERIFY(!e.state(slow).mask[Ack]);
    // A retained mutable state reference remains supported across idle ticks.
    auto& state = e.mutableState(slow);
    e.tick();
    e.setMask(slow, Mask::parse("--A--"));
    state.noAckUntil = time + 100;
    time += 100;
    e.tick();
    QCOMPARE(state.noAckUntil, qint64(0));
    QVERIFY(!state.mask[Ack]);
  }
  void historyTimestampBoundaries() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n");
    Engine e(d);
    qint64 time = 0;
    e.now = e.monotonicNow = [&] { return time; };
    int severity = 0;
    for (qint64 timestamp : {1000LL, 1999LL, 2000LL, 1500LL, -1LL, -1000LL, -1001LL}) {
      time = timestamp;
      severity = severity ? 0 : 2;
      e.event(d.channels()[0], {severity ? 3 : 0, severity, severity, 1, "value"});
      QVERIFY(e.history.first().startsWith(
          QDateTime::fromMSecsSinceEpoch(time).toString("dd-MMM-yyyy HH:mm:ss") + " "));
    }
    QCOMPARE(e.history.size(), 7);
  }
  void forceRecoveryAfterDisconnect() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$FORCEPV force -D--- 1 NE");
    Engine e(d);
    auto n = d.channels()[0];
    e.forceValue(n, 1);
    QVERIFY(e.state(n).mask[Disable]);
    e.forceValue(n, std::numeric_limits<double>::quiet_NaN());
    QVERIFY(e.state(n).mask[Disable]);
    e.forceValue(n, 0);
    QVERIFY(!e.state(n).mask[Disable]);
    e.forceValue(n, 1);
    e.forceValue(n, std::numeric_limits<double>::quiet_NaN());
    e.forceValue(n, 1);
    QVERIFY(e.state(n).mask[Disable]);
    e.forceValue(n, 2);
    QVERIFY(!e.state(n).mask[Disable]);
  }
  void cancelPendingFilter() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$ALARMCOUNTFILTER 1 2\n"
                         "$SEVRCOMMAND UP_MAJOR command\n$SEVRPV severity");
    FakePv pv;
    Engine e(d, {true, false, false, false}, &pv);
    qint64 time = 1000;
    e.now = e.monotonicNow = [&] { return time; };
    auto n = d.channels()[0];
    int logs = 0, commands = 0;
    e.alarmLog = [&](Node*, const State&, qint64) { ++logs; };
    e.command = [&](QString) { ++commands; };
    e.event(n, {0, 0, 0, 1, "0"});
    pv.writes.clear();
    e.event(n, {3, 2, 2, 1, "99"});
    e.setMask(n, Mask::parse("C----"));
    time += 3000;
    e.tick();
    QCOMPARE(e.state(n).severity, 0);
    QCOMPARE(logs, 0);
    QCOMPARE(commands, 0);
    QVERIFY(pv.writes.isEmpty());
    e.resetMask(n);
    e.event(n, {3, 2, 2, 1, "99"});
    QCOMPARE(e.state(n).severity, 0);
    time += 2000;
    e.tick();
    QCOMPARE(e.state(n).severity, 2);
    QCOMPARE(commands, 1);
    QCOMPARE(logs, 1);
  }
  void heartbeatPlacement() {
    for (const auto& text : {"$HEARTBEATPV beat 1 7\nGROUP NULL root\nCHANNEL root pv\n",
                             "GROUP NULL root\nCHANNEL root pv\n$HEARTBEATPV beat 1 7\n",
                             "GROUP NULL root\nGROUP root child\n$HEARTBEATPV beat 1 7\n"}) {
      auto d = parseConfig(text);
      QCOMPARE(d.root->option("HEARTBEATPV"), QString("beat 1 7"));
      QCOMPARE(parseConfig(writeConfig(d)).root->option("HEARTBEATPV"), QString("beat 1 7"));
    }
    QTemporaryDir dir;
    QFile child(dir.filePath("child"));
    QVERIFY(child.open(QIODevice::WriteOnly));
    child.write("GROUP NULL child\n$HEARTBEATPV included 2 3\nCHANNEL child pv\n");
    child.close();
    auto d = parseConfig("GROUP NULL root\nINCLUDE root child\n", dir.path());
    QCOMPARE(d.root->option("HEARTBEATPV"), QString("included 2 3"));
    QVERIFY(d.root->children.front()->option("HEARTBEATPV").isEmpty());
    d = parseConfig("GROUP NULL root\n$HEARTBEATPV first 1 7\nINCLUDE root child\n", dir.path());
    QCOMPARE(d.root->option("HEARTBEATPV"), QString("first 1 7"));
    FakePv pv;
    Engine e(d, {true, false, false, false}, &pv);
    qint64 time = 1000;
    e.now = e.monotonicNow = [&] { return time; };
    e.start();
    time += 1000;
    e.tick();
    QCOMPARE(pv.writes.last().name, QString("first"));
    QCOMPARE(pv.writes.last().value, 7.0);
  }
  void heartbeatUnavailableAndRecovery() {
    auto d = parseConfig("GROUP NULL root\n$HEARTBEATPV beat 0.001 7\n");
    FakePv pv; pv.writable = false;
    Engine e(d, {true}, &pv);
    qint64 time = 1000; e.monotonicNow = [&] { return time; };
    QStringList errors; e.error = [&](const QString& text) { errors << text; };
    e.start(); QCOMPARE(e.heartbeatDelay(), -1);
    for (int i = 0; i < 1000; ++i) { ++time; e.tickHeartbeat(); }
    QVERIFY(pv.writes.isEmpty()); QCOMPARE(errors.size(), 1);
    QVERIFY(errors[0].contains("beat"));
    pv.writable = true; QCOMPARE(e.heartbeatDelay(), 1);
    time += 50; e.tickHeartbeat();
    QCOMPARE(pv.writes.size(), 1); QCOMPARE(pv.writes[0].kind, WriteKind::Heartbeat);
    QCOMPARE(pv.writes[0].value, 7.0); QCOMPARE(e.heartbeatDelay(), 1);
    pv.writable = false;
    for (int i = 0; i < 1000; ++i) { ++time; e.tickHeartbeat(); }
    QCOMPARE(pv.writes.size(), 1); QCOMPARE(errors.size(), 2);
    e.stop(); pv.writable = true; ++time; e.tickHeartbeat();
    QCOMPARE(pv.writes.size(), 1); QCOMPARE(e.heartbeatDelay(), -1);
  }
  void heartbeatCadence() {
    auto d = parseConfig("GROUP NULL root\n$HEARTBEATPV beat 0.1 7\n");
    FakePv pv;
    Engine e(d, {true}, &pv);
    qint64 time = 1000;
    e.now = e.monotonicNow = [&] { return time; };
    e.start();
    QCOMPARE(e.heartbeatDelay(), 100);
    time = 1099;
    e.tickHeartbeat();
    QVERIFY(pv.writes.isEmpty());
    time = 1125;
    e.tickHeartbeat();
    QCOMPARE(pv.writes.size(), 1);
    QCOMPARE(e.heartbeatDelay(), 75);
    time = 1200;
    e.tickHeartbeat();
    QCOMPARE(pv.writes.size(), 2);
    time = 1650; // Skip missed beats without a burst or shifting the phase.
    e.tickHeartbeat();
    QCOMPARE(pv.writes.size(), 3);
    QCOMPARE(e.heartbeatDelay(), 50);
    e.stop();
    QCOMPARE(e.heartbeatDelay(), -1);
    time = 2000;
    e.tickHeartbeat();
    QCOMPARE(pv.writes.size(), 3);
    e.start();
    QCOMPARE(e.heartbeatDelay(), 100);
    e.options.passive = true;
    QCOMPARE(e.heartbeatDelay(), -1);
    time = 2100;
    e.tickHeartbeat();
    QCOMPARE(pv.writes.size(), 3);
  }
  void automaticAckTBeforeFirstMonitor_data() {
    QTest::addColumn<bool>("configuredT");
    QTest::addColumn<bool>("startupError");
    QTest::newRow("ack-transients") << false << false;
    QTest::newRow("no-ack-transients") << true << false;
    QTest::newRow("ack-transients-after-error") << false << true;
    QTest::newRow("no-ack-transients-after-error") << true << true;
  }
  void automaticAckTBeforeFirstMonitor() {
    QFETCH(bool, configuredT);
    QFETCH(bool, startupError);
    QString mask = configuredT ? "---T-" : "-----";
    auto d = parseConfig("GROUP NULL root\n$FORCEPV CALC " + mask +
                         " 1 NE\n$FORCEPV_CALC 1\nCHANNEL root pv " + mask + "\n");
    FakePv pv;
    pv.writable = false;
    Engine e(d, {true}, &pv);
    auto n = d.channels()[0];
    if (startupError)
      e.event(n, {ALARM_NSTATUS, 4, 0, -1, "0"});
    e.start();
    QCOMPARE(pv.writes.size(), 1);
    QCOMPARE(e.state(n).mask[AckT], configuredT);
    e.tick();
    QCOMPARE(pv.writes.size(), 1);
    // The first real IOC value contradicts the configured/forced mask.
    e.event(n, {0, 0, 0, int(configuredT), "0"});
    QCOMPARE(e.state(n).mask[AckT], !configuredT);
    pv.writable = true;
    e.tick();
    QCOMPARE(pv.writes.size(), 2);
    QCOMPARE(pv.writes.last().kind, WriteKind::AckTransient);
    QCOMPARE(pv.writes.last().value, double(!configuredT));
    QCOMPARE(e.state(n).mask[AckT], configuredT);
    e.tick();
    QCOMPARE(pv.writes.size(), 2);
  }
  void automaticAckTRecovery() {
    auto d = parseConfig("GROUP NULL root\n$FORCEPV CALC ----- 1 NE\n$FORCEPV_CALC 1\n"
                         "CHANNEL root pv ---T-\nCHANNEL root other ---T-\n");
    FakePv pv;
    pv.unwritable.insert("pv");
    Engine e(d, {true}, &pv);
    e.start();
    auto n = d.channels()[0];
    QVERIFY(e.state(n).mask[AckT]);
    QVERIFY(!e.state(d.channels()[1]).mask[AckT]);
    auto attempts = pv.writes.size();
    e.tick();
    QCOMPARE(pv.writes.size(), attempts); // Do not flood errors while unavailable.
    pv.unwritable.clear();
    e.event(n, {0, 0, 0, 0, "0"});
    e.tick();
    QVERIFY(!e.state(n).mask[AckT]);
    QCOMPARE(pv.writes.size(), attempts + 1);
    QCOMPARE(pv.writes.last().kind, WriteKind::AckTransient);
    QCOMPARE(pv.writes.last().value, 1.0);
    // Successful settings are not replayed over subsequent IOC/operator changes.
    e.event(n, {0, 0, 0, 0, "0"});
    e.tick();
    QCOMPARE(pv.writes.size(), attempts + 1);
    QVERIFY(e.state(n).mask[AckT]);
  }
  void automaticAckTSuperseded_data() {
    QTest::addColumn<QString>("action");
    for (auto action : {"reset", "operator", "disable", "reconfigure", "stop", "passive"})
      QTest::newRow(action) << QString(action);
  }
  void automaticAckTSuperseded() {
    QFETCH(QString, action);
    auto d = parseConfig("GROUP NULL root\n$FORCEPV gate ---T- 1 NE\nCHANNEL root pv\n");
    FakePv pv;
    pv.writable = false;
    Engine e(d, {true}, &pv);
    e.start();
    auto root = d.root.get(), n = d.channels()[0];
    e.forceValue(root, 1);
    if (action == "reset")
      e.forceValue(root, 0);
    else if (action == "operator")
      e.setMask(n, Mask::parse("-D---"));
    else if (action == "disable")
      e.setForceDisabled(root, true);
    else if (action == "reconfigure")
      e.configureForce(root, {}, false);
    else if (action == "stop")
      e.stop();
    else if (action == "passive")
      e.options.passive = true;
    auto attempts = pv.writes.size();
    pv.writable = true;
    e.tick();
    QCOMPARE(pv.writes.size(), attempts + (action == "reset" ? 1 : 0));
    if (action == "reset")
      QCOMPARE(pv.writes.last().value, 1.0);
    QVERIFY(!e.state(n).mask[AckT]);
  }
  void forceAndHeartbeat() {
    auto d = parseConfig(
        "GROUP NULL root\n$HEARTBEATPV beat 0.1 7\nCHANNEL root pv\n$FORCEPV force -D--- 1 NE");
    FakePv pv;
    Engine e(d, {true, false, false, false}, &pv);
    qint64 time = 1000;
    e.now = e.monotonicNow = [&] { return time; };
    e.start();
    auto n = d.channels()[0];
    pv.numbers["force"](1);
    QVERIFY(e.state(n).mask[Disable]);
    pv.numbers["force"](0);
    QVERIFY(!e.state(n).mask[Disable]);
    time += 101;
    e.tick();
    QVERIFY(!pv.writes.isEmpty());
    QCOMPARE(pv.writes.last().name, QString("beat"));
    QCOMPARE(pv.writes.last().value, 7.0);
  }
  void beepHierarchyAndSave() {
    auto d = parseConfig("GROUP NULL root\nGROUP root branch\nCHANNEL branch pv");
    Engine e(d);
    auto n = d.channels()[0];
    e.event(n, {0, 0, 0, 1, "0"});
    e.event(n, {3, 2, 2, 1, "99"});
    QVERIFY(e.audible());
    e.setBeep(n->parent, 3);
    QVERIFY(!e.audible());
    auto saved = parseConfig(writeConfig(d));
    QCOMPARE(saved.channels()[0]->parent->option("BEEPSEVR"), QString("INVALID"));
    e.setBeep(n->parent, 1);
    QVERIFY(e.audible());
    e.silenceCurrent = true;
    QVERIFY(!e.audible());
  }
  void constantCalculationAndReconfigure() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$FORCEPV CALC -D--- 1 "
                         "NE\n$FORCEPV_CALC A+B\n$FORCEPV_CALC_A 0.5\n$FORCEPV_CALC_B 0.5");
    FakePv pv;
    Engine e(d, {}, &pv);
    auto n = d.channels()[0];
    e.start();
    QVERIFY(e.state(n).mask[Disable]);
    e.event(n, {3, 2, 2, 1, "99"});
    e.configureForce(n, {{"FORCEPV", "other -D--- 1 NE"}}, false);
    QCOMPARE(e.state(n).severity, 2);
    QVERIFY(pv.numbers.contains("other"));
    pv.numbers["other"](0);
    pv.numbers["other"](1);
    QVERIFY(e.state(n).mask[Disable]);
    pv.numbers["other"](0);
    QVERIFY(!e.state(n).mask[Disable]);
    QCOMPARE(e.state(n).severity, 2);
  }
  void calculationInputConstantsUseCompleteNumbers_data() {
    QTest::addColumn<QString>("input");
    QTest::addColumn<bool>("constant");
    QTest::addColumn<double>("value");
    // Documented ALH difference: ALH 1.2.35 used atof() (zero meant a PV name)
    // when loading and isalpha() in the Force PV dialog. Qt treats an input as a
    // constant only when the complete token is a number.
    QTest::newRow("zero") << "0" << true << 0.0;
    QTest::newRow("decimal zero") << "0.0" << true << 0.0;
    QTest::newRow("negative") << "-2" << true << -2.0;
    QTest::newRow("exponent") << "2e0" << true << 2.0;
    QTest::newRow("digit-leading PV") << "1ID:gate" << false << 0.0;
    QTest::newRow("digit-leading lowercase PV") << "32idc:shutter" << false << 0.0;
  }
  void calculationInputConstantsUseCompleteNumbers() {
    QFETCH(QString, input);
    QFETCH(bool, constant);
    QFETCH(double, value);
    for (bool dialog : {false, true}) {
      const QString inputs = "$FORCEPV_CALC_A trigger\n$FORCEPV_CALC_B " + input + "\n";
      auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$FORCEPV CALC -D--- 1 0\n"
                           "$FORCEPV_CALC A+B\n" + (dialog ? QString() : inputs));
      FakePv pv;
      Engine e(d, {}, &pv);
      auto n = d.channels()[0];
      e.start();
      if (dialog) {
        // Force PV dialog edits use the same rule as loading.
        auto edited = n->directives;
        edited.push_back({"FORCEPV_CALC_A", "trigger"});
        edited.push_back({"FORCEPV_CALC_B", input});
        e.configureForce(n, edited, false);
      }
      QVERIFY(pv.numbers.contains("trigger"));
      QCOMPARE(pv.numbers.contains(input), !constant);
      pv.numbers["trigger"](1);
      if (!constant) {
        QCOMPARE(e.state(n).forceCurrent, -999.0); // Waits for the PV input.
        QVERIFY(!e.state(n).mask[Disable]);
        pv.numbers[input](value);
      }
      QCOMPARE(e.state(n).forceCurrent, 1 + value);
      QCOMPARE(e.state(n).mask[Disable], 1 + value == 1);
    }
  }
  void commands() {
    auto d = parseConfig(
        "GROUP NULL root\n$SEVRCOMMAND UP_ALARM root-alarm\nCHANNEL root pv\n$SEVRCOMMAND UP_MAJOR "
        "high\n$SEVRCOMMAND DOWN_ANY clear\n$STATCOMMAND HIHI status");
    Engine e(d);
    QStringList commands;
    e.command = [&](QString s) { commands << s; };
    auto n = d.channels()[0];
    e.event(n, {0, 0, 0, 1, "0"});
    commands.clear();
    e.event(n, {3, 2, 2, 1, "99"});
    QVERIFY(commands.contains("high"));
    QVERIFY(commands.contains("status"));
    QVERIFY(commands.contains("root-alarm"));
    e.event(n, {0, 0, 2, 1, "0"});
    QVERIFY(commands.contains("clear"));
  }
  void phoebusExport() {
    auto d = parseConfig(
        "$BEEPSEVERITY MAJOR\nGROUP NULL ring\n$GUIDANCE\nCall the physicist.\n$END\n"
        "GROUP ring vacuum\n$GUIDANCE https://example.invalid/vacuum\n"
        "$COMMAND !Overview!medm vac.adl!Gauges!MASTER_ONLY medm gauges.adl!\n"
        "CHANNEL vacuum gauge1 -D-T-\n$ALIAS Gauge 1 & <pressure>\n$ALARMCOUNTFILTER -1 10\n"
        "CHANNEL vacuum gauge2 --A-L\n$ALARMCOUNTFILTER 3 20\n$SEVRCOMMAND UP_MAJOR echo up\n"
        "CHANNEL vacuum gauge3 C----\n$ACKPV gauge3:ack 1\n");
    QStringList notes;
    const auto xml = writePhoebusXml(d, &notes);
    QXmlStreamReader reader(xml);
    QVERIFY(reader.readNextStartElement());
    QCOMPARE(reader.name().toString(), QString("config"));
    QCOMPARE(reader.attributes().value("name").toString(), QString("ring"));
    const QString text = QString::fromUtf8(xml);
    QVERIFY(text.contains("<component name=\"vacuum\">"));
    QVERIFY(text.contains("<pv name=\"gauge1\">"));
    QVERIFY(text.contains("<description>Gauge 1 &amp; &lt;pressure&gt;</description>"));
    // Disable or Cancel -> not enabled; NoAckT -> not latching; delay-only filter.
    const auto gauge1 = text.mid(text.indexOf("<pv name=\"gauge1\">"), text.indexOf("<pv name=\"gauge2\">") - text.indexOf("<pv name=\"gauge1\">"));
    QVERIFY(gauge1.contains("<enabled>false</enabled>"));
    QVERIFY(gauge1.contains("<latching>false</latching>"));
    QVERIFY(gauge1.contains("<delay>10</delay>"));
    QVERIFY(!gauge1.contains("<count>"));
    const auto gauge2 = text.mid(text.indexOf("<pv name=\"gauge2\">"), text.indexOf("<pv name=\"gauge3\">") - text.indexOf("<pv name=\"gauge2\">"));
    QVERIFY(gauge2.contains("<enabled>true</enabled>"));
    QVERIFY(gauge2.contains("<delay>20</delay>") && gauge2.contains("<count>3</count>"));
    QVERIFY(text.contains("<pv name=\"gauge3\">\n      <enabled>false</enabled>"));
    QVERIFY(text.contains("<title>Overview</title>") && text.contains("<details>medm gauges.adl</details>"));
    QVERIFY(text.contains("<display>") && text.contains("https://example.invalid/vacuum"));
    QVERIFY(text.contains("<details>Call the physicist.</details>"));
    for (const auto& kind : {"NoAck (A)", "NoLog (L)", "SEVRCOMMAND", "ACKPV", "MASTER_ONLY",
                             "$BEEPSEVERITY", "Facility guidance"}) {
      bool found = false;
      for (const auto& note : notes) found |= note.contains(kind);
      QVERIFY2(found, kind);
    }
  }
  void phoebusImport() {
    QTemporaryDir dir;
    QFile include(dir.filePath("rf.xml"));
    QVERIFY(include.open(QIODevice::WriteOnly));
    include.write("<component name=\"RF\"><pv name=\"rf:cavity\"><enabled>true</enabled></pv></component>");
    include.close();
    const QByteArray xml =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<config name=\"Storage Ring\" xmlns:xi=\"http://www.w3.org/2001/XInclude\">\n"
        "  <component name=\"Vacuum\">\n"
        "    <guidance><title>Who</title><details>Call vacuum on-call.</details></guidance>\n"
        "    <guidance><title>What</title><details>Check pumps.\n"
        "$END is not a terminator here.</details></guidance>\n"
        "    <display><title>Overview</title><details>/opt/displays/vac.bob</details></display>\n"
        "    <display><title>Wiki</title><details>https://example.invalid/wiki</details></display>\n"
        "    <command><title>Strip chart</title><details>striptool vac.stp</details></command>\n"
        "    <command><title>Panel</title><details>qtedm -x vac.adl</details></command>\n"
        "    <pv name=\"vac:gauge1\">\n"
        "      <description>Gauge 1</description>\n"
        "      <enabled>false</enabled>\n"
        "      <latching>false</latching>\n"
        "      <annunciating>true</annunciating>\n"
        "      <delay>10</delay>\n"
        "      <count>3</count>\n"
        "      <filter>vac:interlock &gt; 0</filter>\n"
        "      <automated_action><title>Mail</title><details>mailto:ops@example.invalid</details><delay>60</delay></automated_action>\n"
        "    </pv>\n"
        "    <pv name=\"vac:gauge2\"><enabled>2030-01-01T00:00</enabled><delay>5</delay></pv>\n"
        "    <component name=\"Vacuum\"><pv name=\"vac:nested\"/></component>\n"
        "  </component>\n"
        "  <xi:include href=\"rf.xml\"/>\n"
        "</config>";
    QStringList notes;
    auto d = parsePhoebusXml(xml, dir.path(), &notes);
    QCOMPARE(d.root->name, QString("Storage_Ring"));
    QCOMPARE(d.channels().size(), 4);
    Node *vacuum = nullptr, *gauge1 = nullptr, *gauge2 = nullptr, *nested = nullptr;
    for (auto n : d.nodes()) {
      if (n->name == "Vacuum") vacuum = n;
      if (n->name == "vac:gauge1") gauge1 = n;
      if (n->name == "vac:gauge2") gauge2 = n;
      if (n->name == "vac:nested") nested = n;
    }
    QVERIFY(vacuum && gauge1 && gauge2 && nested);
    QCOMPARE(gauge1->mask.text(), QString("-D-T-"));
    QCOMPARE(gauge1->option("ALIAS"), QString("Gauge 1"));
    QCOMPARE(gauge1->option("ALARMCOUNTFILTER"), QString("3 10"));
    QCOMPARE(gauge2->mask.text(), QString("-D---"));
    QCOMPARE(gauge2->option("ALARMCOUNTFILTER"), QString("-1 5"));
    // A component repeating its ancestor's name is renamed for ALH.
    QCOMPARE(nested->parent->name, QString("Vacuum_2"));
    QVERIFY(vacuum->option("GUIDANCE_TEXT").contains("Who:\nCall vacuum on-call."));
    QVERIFY(vacuum->option("GUIDANCE_TEXT").contains("Display Overview: /opt/displays/vac.bob"));
    QVERIFY(vacuum->option("GUIDANCE_TEXT").contains("\n\\$END is not a terminator here."));
    QCOMPARE(vacuum->option("GUIDANCE"), QString("https://example.invalid/wiki"));
    QCOMPARE(vacuum->option("COMMAND"),
             QString("!Strip chart!striptool vac.stp!Panel!qtedm -x vac.adl!"));
    bool rf = false;
    for (auto n : d.nodes()) rf |= n->name == "rf:cavity" && n->parent->name == "RF";
    QVERIFY(rf);
    for (const auto& kind : {"Disable-until", "Enabling filters", "Automated actions", "Annunciation",
                             "Phoebus displays", "renamed"}) {
      bool found = false;
      for (const auto& note : notes) found |= note.contains(kind);
      QVERIFY2(found, kind);
    }
    QVERIFY_THROWS_EXCEPTION(ParseError, parsePhoebusXml("<component name=\"x\"/>"));
    QVERIFY_THROWS_EXCEPTION(ParseError, parsePhoebusXml("<config name=\"x\"><pv/></config>"));
    QVERIFY_THROWS_EXCEPTION(ParseError, parsePhoebusXml("<config name=\"x\"><pv"));
  }
  void phoebusImportGuidanceDollarLinesStayGuidance() {
    // Legacy ALH ends a $GUIDANCE block at the first line whose first character
    // other than space or tab is $, then reads the rest as configuration
    // (alConfig.c GetOptionalLine), so converted guidance must not start a line with $.
    const QByteArray xml =
        "<config name=\"ring\"><pv name=\"ring:pv\">"
        "<guidance><details>x\n$ note\n$SEVRCOMMAND DOWN_ANY touch injected\n\t$ caget ring:pv\n"
        "  $END is text\n$</details></guidance>"
        "<command><title>Run</title><details>first\n$COMMAND evil</details></command>"
        "</pv></config>";
    QStringList notes;
    const auto d = parsePhoebusXml(xml, {}, &notes);
    const auto text = writeConfig(d);
    const auto lines = text.split('\n');
    const int start = lines.indexOf("$GUIDANCE");
    QVERIFY(start > 0);
    auto legacyEnd = [](const QString& line) {
      int i = 0;
      while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
      return i < line.size() && line[i] == '$';
    };
    int end = start + 1;
    while (end < lines.size() && !legacyEnd(lines[end])) ++end;
    QCOMPARE(lines.value(end), QString("$END"));
    QCOMPARE(end - start - 1, 10);
    for (int i = end + 1; i < lines.size(); ++i)
      QVERIFY2(lines[i].trimmed().isEmpty(), qPrintable(lines[i]));
    bool noted = false;
    for (const auto& note : notes) noted |= note.contains("Guidance lines starting with $ written as \\$");
    QVERIFY(noted);
    // QtALH reads the same file back with the guidance intact and no directives.
    const auto back = parseConfig(text);
    QCOMPARE(back.channels().size(), 1);
    const auto channel = back.channels()[0];
    QCOMPARE(channel->option("SEVRCOMMAND"), QString());
    QCOMPARE(channel->option("COMMAND"), QString());
    QCOMPARE(channel->option("GUIDANCE_TEXT"), d.channels()[0]->option("GUIDANCE_TEXT"));
    QVERIFY(channel->option("GUIDANCE_TEXT").contains("\n\\$SEVRCOMMAND DOWN_ANY touch injected\n"));
    QVERIFY(channel->option("GUIDANCE_TEXT").contains("\n\t\\$ caget ring:pv\n  \\$END is text\n\\$\n"));
    // QtALH's reader also skips Unicode whitespace before $END.
    try {
      const auto nbsp = parsePhoebusXml("<config name=\"ring\"><pv name=\"ring:pv\"><guidance><details>"
                                        "x\n\xc2\xa0$END\n$SEVRCOMMAND DOWN_ANY touch injected"
                                        "</details></guidance></pv></config>");
      QCOMPARE(nbsp.channels()[0]->option("SEVRCOMMAND"), QString());
      QVERIFY(nbsp.channels()[0]->option("GUIDANCE_TEXT").contains("\n\xc2\xa0\\$END\n\\$SEVRCOMMAND"));
    } catch (const ParseError& e) {
      QFAIL(e.what());
    }
  }
  void phoebusGuidanceTerminatorWhitespace_data() {
    QTest::addColumn<QString>("element");
    QTest::addColumn<uint>("space");
    QTest::newRow("space") << "guidance" << 0x20u;
    QTest::newRow("tab") << "guidance" << 0x09u;
    QTest::newRow("no-break-space") << "guidance" << 0xA0u;
    QTest::newRow("next-line") << "guidance" << 0x85u;
    QTest::newRow("em-space") << "guidance" << 0x2003u;
    QTest::newRow("line-separator") << "guidance" << 0x2028u;
    QTest::newRow("paragraph-separator") << "guidance" << 0x2029u;
    QTest::newRow("ideographic-space") << "guidance" << 0x3000u;
    QTest::newRow("command-no-break-space") << "command" << 0xA0u;
  }
  void phoebusGuidanceTerminatorWhitespace() {
    // Every line the ALH parser would read as $END must be escaped, whatever
    // whitespace precedes it, or the rest of the text becomes configuration.
    QFETCH(QString, element);
    QFETCH(uint, space);
    const auto xml = QString("<config name=\"root\"><pv name=\"pv\"><%1><title>Help</title>"
                             "<details>Call ops.\n&#x%2;$END\n$SEVRCOMMAND DOWN_ANY touch injected\n"
                             "$SEVRPV injected:sevr\nCHANNEL root injected\n$GUIDANCE\nMore help."
                             "</details></%1></pv></config>")
                         .arg(element).arg(space, 0, 16).toUtf8();
    QStringList notes;
    const auto d = parsePhoebusXml(xml, {}, &notes);
    QCOMPARE(d.nodes().size(), 2);
    for (auto n : d.nodes())
      for (const auto& key : {"SEVRCOMMAND", "STATCOMMAND", "SEVRPV", "COMMAND"})
        QVERIFY2(n->option(key).isEmpty(), key);
    const auto text = d.channels()[0]->option("GUIDANCE_TEXT");
    QVERIFY(text.contains(QChar(space) + QString("\\$END\n\\$SEVRCOMMAND DOWN_ANY touch injected\n")));
    QVERIFY(text.endsWith("\\$GUIDANCE\nMore help."));
    bool noted = false;
    for (const auto& note : notes) noted |= note.contains("written as \\$");
    QVERIFY(noted);
  }
  void phoebusImportLinesFitLegacyLineLimit() {
    // Legacy ALH 1.2.35 reads configuration lines with fgets(buf, 500)
    // (alConfig.c alGetConfig and its $GUIDANCE loop; MAX_STRING_LENGTH 500),
    // so a line of more than 498 bytes is read as several pieces and each piece
    // is parsed as a new line. A converted file must mean the same to legacy
    // ALH as to QtALH, which reads whole lines.
    const QString payload = "$SEVRCOMMAND UP_ANY touch injected";
    const QString url = "http://example.invalid/" + QString(489 - 23, 'u');
    const auto xml =
        QString("<config name=\"F\"><component name=\"A\">"
                "<pv name=\"a\"><description>%1%2</description></pv>"
                "<pv name=\"b\"><command><title>Run</title><details>%3%2</details></command></pv>"
                "<pv name=\"c\"><display><title>Web</title><details>%4%2</details></display></pv>"
                "<pv name=\"d\"><guidance><details>Call ops.\n%5$END\n%6%2\nMore help.</details>"
                "</guidance></pv>"
                "<pv name=\"e\"><description>%7%2</description></pv>"
                "</component></config>")
            .arg(QString(492, 'A'), payload, QString(490, 'B'), url, QString(499, 'C'),
                 QString(499, 'D'), QString(246, QChar(0xe9)))
            .toUtf8();
    QStringList notes;
    const auto d = parsePhoebusXml(xml, {}, &notes);
    QCOMPARE(d.channels().size(), 5);
    const auto bytes = writeConfig(d).toUtf8();
    // The statements ALH's alGetConfig dispatches when fgets returns at most
    // `limit` bytes per call.
    auto statements = [&](int limit) {
      QStringList result;
      bool guidance = false;
      for (const auto& line : bytes.split('\n')) {
        const auto full = line + '\n';
        for (int at = 0; at < full.size(); at += limit) {
          const auto piece = full.mid(at, limit);
          int i = 0;
          while (i < piece.size() &&
                 (piece[i] == ' ' || piece[i] == '\t' || (!guidance && piece[i] == '\n')))
            ++i;
          const auto rest = piece.mid(i);
          if (guidance) {
            if (rest.startsWith('$')) {
              guidance = false;
              if (!rest.startsWith("$END") && !rest.startsWith("$End")) result << "Invalid End";
            }
            continue;
          }
          if (rest.startsWith('$') || rest.startsWith("GROUP") || rest.startsWith("CHANNEL") ||
              rest.startsWith("INCLUDE")) {
            const auto word = rest.simplified().split(' ').value(0);
            result << QString::fromUtf8(word);
            if (word.startsWith("$GUIDANCE") && rest.simplified() == word) guidance = true;
          } else if (!rest.isEmpty() && !rest.startsWith('#'))
            result << "Invalid input line";
        }
      }
      return result;
    };
    const auto legacy = statements(499);
    QVERIFY2(!legacy.contains("$SEVRCOMMAND"), qPrintable(legacy.join(' ')));
    QCOMPARE(legacy, statements(std::numeric_limits<int>::max()));
    // QtALH still reads the converted file with no injected directives.
    const auto back = parseConfig(QString::fromUtf8(bytes));
    QCOMPARE(back.channels().size(), 5);
    for (auto n : back.nodes())
      QVERIFY(n->option("SEVRCOMMAND").isEmpty());
  }
  void phoebusDisplayUrlShellQuoting() {
    // Legacy ALH opens $GUIDANCE URLs through /bin/sh inside double quotes.
    QStringList notes;
    const auto doc = parsePhoebusXml(
        "<config name=\"F\"><pv name=\"a\"><display><title>Panel</title>"
        "<details>https://example.invalid/x?a=1&amp;b=2</details></display></pv>"
        "<pv name=\"b\"><display><title>Bad</title>"
        "<details>https://example.invalid/$(touch x)`id`\"\\</details></display></pv></config>",
        {}, &notes);
    QCOMPARE(doc.channels().size(), 2);
    QCOMPARE(doc.channels()[0]->option("GUIDANCE"), QString("https://example.invalid/x?a=1&b=2"));
    QVERIFY(doc.channels()[1]->option("GUIDANCE").isEmpty());
    QVERIFY(doc.channels()[1]->option("GUIDANCE_TEXT").contains("$(touch x)`id`\"\\"));
    QVERIFY(notes.join('\n').contains("kept as guidance text"));
    for (const auto& line : writeConfig(doc).split('\n'))
      QVERIFY2(!line.startsWith("$GUIDANCE https://example.invalid/$"), qPrintable(line));
  }
  void phoebusRoundTrip() {
    const auto original = parseConfig(
        "GROUP NULL facility\nGROUP facility area\nCHANNEL area pv1 -D---\n$ALIAS First  PV\talias\n"
        "$GUIDANCE\nLine one\nLine two\n$END\n$COMMAND striptool pv1.stp\n$ALARMCOUNTFILTER 2 30\n"
        "CHANNEL area pv2 ---T-\nGROUP area inner\nCHANNEL inner pv3\n");
    QStringList notes;
    const auto back = parsePhoebusXml(writePhoebusXml(original, &notes));
    QCOMPARE(notes.size(), 1);
    QVERIFY(notes[0].contains("also delay clearing"));
    // Directive order within a node is not significant.
    auto normalized = [](const Document& d) {
      QStringList lines;
      for (auto n : d.nodes()) {
        QStringList directives;
        for (const auto& directive : n->directives)
          if (!directive.value.isEmpty()) directives << directive.key + '=' + directive.value;
        directives.sort();
        lines << Engine::channelPath(n) + ' ' + n->mask.text() + ' ' + directives.join(';');
      }
      return lines;
    };
    QCOMPARE(normalized(back), normalized(original));
  }
  void phoebusDescriptionWhitespace_data() {
    QTest::addColumn<QByteArray>("description");
    QTest::addColumn<QString>("alias");
    QTest::newRow("spaces") << QByteArray("Gauge  1") << QString("Gauge  1");
    QTest::newRow("tab") << QByteArray("Gauge&#9;1") << QString("Gauge\t1");
    QTest::newRow("line-feed") << QByteArray("Gauge\n  1") << QString("Gauge   1");
    QTest::newRow("carriage-return") << QByteArray("Gauge&#13;  1") << QString("Gauge   1");
    QTest::newRow("next-line") << QByteArray("Gauge\xc2\x85 1") << QString("Gauge  1");
    QTest::newRow("line-separator") << QByteArray("Gauge\xe2\x80\xa8 1") << QString("Gauge  1");
    QTest::newRow("paragraph-separator") << QByteArray("Gauge&#x2029; 1") << QString("Gauge  1");
  }
  void phoebusDescriptionWhitespace() {
    QFETCH(QByteArray, description);
    QFETCH(QString, alias);
    const auto doc = parsePhoebusXml("<config name=\"root\"><pv name=\"pv\"><description>" +
                                      description + "</description></pv></config>");
    QCOMPARE(doc.channels().size(), 1);
    QCOMPARE(doc.channels()[0]->option("ALIAS"), alias);
    // A multiline XML description must still save as a single ALH alias line.
    const auto saved = writeConfig(doc);
    QVERIFY(saved.contains("$ALIAS " + alias + '\n'));
    const auto back = parseConfig(saved);
    QCOMPARE(back.channels().size(), 1);
    QCOMPARE(back.channels()[0]->option("ALIAS"), alias);
  }
  void phoebusUnreportedChanges() {
    // Documented in docs/site/configure/phoebus.md: these changes have no note.
    QStringList notes;
    const auto cancelled = parsePhoebusXml(
        writePhoebusXml(parseConfig("GROUP NULL r\nCHANNEL r pv C----\n"), &notes), {}, &notes);
    QCOMPARE(cancelled.channels()[0]->mask.text(), QString("-D---"));
    const auto typo = parsePhoebusXml("<config name=\"r\"><comonent name=\"a\"><pv name=\"p\"/>"
                                      "</comonent><pv name=\"q\"><enabeld>false</enabeld></pv></config>",
                                      {}, &notes);
    QCOMPARE(typo.channels().size(), 1);
    QCOMPARE(typo.channels()[0]->name, QString("q"));
    QVERIFY(!typo.channels()[0]->mask[Disable]);
    const auto xml = writePhoebusXml(parseConfig("GROUP NULL r\nCHANNEL r pv\n$ALIAS a\fb\vc\n"), &notes);
    QVERIFY(xml.contains("<description>abc</description>"));
    QVERIFY(notes.isEmpty());
  }
  void alarmChangeTimeIgnoresUninitializedOverrides() {
    auto doc = parseConfig("GROUP NULL root\nCHANNEL root pv\n");
    Engine engine(doc); auto n = doc.channels()[0];
    qint64 time = 1000; engine.now = [&] { return time; };
    engine.setMask(n, Mask::parse("----L"));
    QCOMPARE(engine.state(n).changedAt, qint64(0));
    engine.event(n, {});
    QCOMPARE(engine.state(n).changedAt, time);
    time += 1000;
    engine.event(n, {0, 0, 0, 1, "new value"});
    engine.setMask(n, Mask::parse("-----"));
    QCOMPARE(engine.state(n).changedAt, qint64(1000));
    engine.event(n, {3, 2, 2, 1, "12"});
    QCOMPARE(engine.state(n).changedAt, time);
  }
  void phoebusRejectsTrailingXml() {
    for (const auto& suffix : {QByteArray("<config name=\"other\"/>"), QByteArray("garbage"),
                              QByteArray("<!-- unterminated")})
      QVERIFY_THROWS_EXCEPTION(ParseError, parsePhoebusXml("<config name=\"root\"/>" + suffix));
    QVERIFY(parsePhoebusXml("<config name=\"root\"/><!-- allowed -->").root);
  }
  void phoebusReadBudget() {
    QTemporaryDir dir;
    QFile xml(dir.filePath("alarms.xml"));
    QVERIFY(xml.open(QIODevice::WriteOnly));
    QVERIFY(xml.resize(MaximumConfigurationBytes + 1));
    xml.close();
    try {
      loadPhoebusXml(xml.fileName());
      QFAIL("Oversized Phoebus XML was accepted");
    } catch (const ParseError& e) {
      QVERIFY2(QString::fromStdString(e.what()).contains("exceeds 32 MiB"), e.what());
    }
    QByteArray bytes(MaximumConfigurationBytes + 1, ' ');
    QVERIFY_THROWS_EXCEPTION(ParseError, parsePhoebusXml(bytes));
    QFile child(dir.filePath("child.xml"));
    QVERIFY(child.open(QIODevice::WriteOnly));
    QVERIFY(child.resize(MaximumConfigurationBytes + 1));
    child.close();
    const auto top = QByteArray("<config name=\"root\" xmlns:xi=\"http://www.w3.org/2001/XInclude\">"
                                "<xi:include href=\"child.xml\"/></config>");
    try {
      parsePhoebusXml(top, dir.path());
      QFAIL("Oversized Phoebus include was accepted");
    } catch (const ParseError& e) {
      QVERIFY2(QString::fromStdString(e.what()).contains("exceeds 32 MiB"), e.what());
    }
    QVERIFY(child.open(QIODevice::WriteOnly | QIODevice::Truncate));
    const QByteArray component = "<component name=\"part\"><pv name=\"one\"/></component>";
    QCOMPARE(child.write(component), qint64(component.size()));
    QCOMPARE(child.write("<!--"), qint64(4));
    const QByteArray padding(MaximumConfigurationBytes / 2, ' ');
    QCOMPARE(child.write(padding), qint64(padding.size()));
    QCOMPARE(child.write("-->"), qint64(3));
    child.close();
    const auto repeated = QByteArray("<config name=\"root\" xmlns:xi=\"http://www.w3.org/2001/XInclude\">"
                                     "<xi:include href=\"child.xml\"/>"
                                     "<xi:include href=\"child.xml\"/></config>");
    try {
      parsePhoebusXml(repeated, dir.path());
      QFAIL("Repeated Phoebus includes exceeded the total budget");
    } catch (const ParseError& e) {
      QVERIFY2(QString::fromStdString(e.what()).contains("exceeds 32 MiB"), e.what());
    }
  }
  void phoebusExportRejectsOutputBeyondImportLimit() {
    QString source = "GROUP NULL root\nCHANNEL root pv\n$GUIDANCE\n";
    const QString line(400, '&');
    for (int i = 0; i < 18000; ++i) source += line + '\n';
    source += "$END\n";
    const auto doc = parseConfig(source);
    QVERIFY(source.toUtf8().size() < MaximumConfigurationBytes);

    try {
      writePhoebusXml(doc);
      QFAIL("Export produced XML too large to import");
    } catch (const ParseError& e) {
      QVERIFY2(QString::fromStdString(e.what()).contains("exceeds 32 MiB"), e.what());
    }

    QTemporaryDir dir;
    QFile destination(dir.filePath("alarms.xml"));
    QVERIFY(destination.open(QIODevice::WriteOnly));
    QCOMPARE(destination.write("original"), qint64(8));
    destination.close();
    QVERIFY_THROWS_EXCEPTION(ParseError, savePhoebusXml(doc, destination.fileName()));
    QVERIFY(destination.open(QIODevice::ReadOnly));
    QCOMPARE(destination.readAll(), QByteArray("original"));
  }
  void phoebusIncludesSelectedComponent() {
    QTemporaryDir dir;
    QFile file(dir.filePath("included.xml"));
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write("<config name=\"included\"><component name=\"selected\" id=\"area\">"
               "<pv name=\"included:pv\"/></component><pv name=\"unselected\"/></config>");
    file.close();
    const auto xml = QByteArray("<config name=\"root\" xmlns:xi=\"http://www.w3.org/2001/XInclude\">"
                                "<xi:include href=\"included.xml\" xpointer=\"area\"/></config>");
    auto doc = parsePhoebusXml(xml, dir.path());
    QCOMPARE(doc.channels().size(), 1);
    QCOMPARE(doc.channels()[0]->name, QString("included:pv"));
    QCOMPARE(doc.channels()[0]->parent->name, QString("selected"));
    QVERIFY_THROWS_EXCEPTION(ParseError, parsePhoebusXml(QByteArray(xml).replace("xpointer=\"area\"", "xpointer=\"missing\""), dir.path()));
    QVERIFY_THROWS_EXCEPTION(ParseError, parsePhoebusXml(QByteArray(xml).replace("xpointer=\"area\"", "parse=\"text\""), dir.path()));
  }
  void phoebusIncludeTargetTypes_data() {
    QTest::addColumn<QString>("target");
    QTest::addColumn<bool>("accepted");
    QTest::newRow("regular file") << "child.xml" << true;
    QTest::newRow("link to regular file") << "link.xml" << true;
    QTest::newRow("directory") << "directory" << false;
    QTest::newRow("fifo") << "fifo" << false;
    // /dev/null is a character device like /dev/zero but has bounded reads,
    // keeping the regression safe even if the pre-open check is removed.
    QTest::newRow("character device") << "/dev/null" << false;
  }
  void phoebusIncludeTargetTypes() {
#ifdef Q_OS_WIN
    QSKIP("Uses POSIX FIFOs and /dev/null");
#else
    QFETCH(QString, target); QFETCH(bool, accepted);
    QTemporaryDir dir;
    QFile child(dir.filePath("child.xml"));
    QVERIFY(child.open(QIODevice::WriteOnly));
    child.write("<component name=\"child\"><pv name=\"included\"/></component>");
    child.close();
    QVERIFY(QFile::link(child.fileName(), dir.filePath("link.xml")));
    QVERIFY(QDir(dir.path()).mkdir("directory"));
    const auto fifo = QFile::encodeName(dir.filePath("fifo"));
    QCOMPARE(::mkfifo(fifo.constData(), 0600), 0);
    const auto xml = QString("<config name=\"root\" xmlns:xi=\"http://www.w3.org/2001/XInclude\">"
                             "<xi:include href=\"%1\"/><pv name=\"after\"/></config>").arg(target).toUtf8();
    auto result = std::async(std::launch::async, [&] {
      try {
        return QString("accepted %1 channels").arg(parsePhoebusXml(xml, dir.path()).channels().size());
      } catch (const ParseError& e) {
        return QString::fromStdString(e.what());
      }
    });
    const bool finished = result.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
    if (!finished) {
      // Unblock a regressed FIFO open without leaving a worker behind.
      const int writer = ::open(fifo.constData(), O_WRONLY | O_NONBLOCK);
      if (writer >= 0) ::close(writer);
    }
    const auto outcome = result.get();
    QVERIFY2(finished, "Phoebus XInclude blocked");
    QCOMPARE(outcome, accepted ? QString("accepted 2 channels")
                               : "Phoebus include is not a regular file: " + target);
#endif
  }
  void phoebusCommandTextStaysInDirective() {
    QStringList notes;
    auto doc = parsePhoebusXml(
        "<config name=\"root\"><pv name=\"pv\"><command><title>Run</title>"
        "<details>echo first\nCHANNEL root injected</details></command></pv></config>", {}, &notes);
    QCOMPARE(doc.channels().size(), 1);
    QVERIFY(doc.channels()[0]->option("COMMAND").isEmpty());
    QVERIFY(doc.channels()[0]->option("GUIDANCE_TEXT").contains("echo first\nCHANNEL root injected"));
    QVERIFY(!notes.isEmpty());
    doc = parsePhoebusXml(
        "<config name=\"root\"><pv name=\"pv\">"
        "<command><details>echo first</details></command>"
        "<command><details>echo second</details></command></pv></config>");
    const auto command = doc.channels()[0]->option("COMMAND");
    const auto parts = command.split('!', Qt::SkipEmptyParts);
    QCOMPARE(parts.size(), 4);
    QCOMPARE(parts[1], QString("echo first"));
    QCOMPARE(parts[3], QString("echo second"));
  }
  void phoebusRejectsInvalidDelayAndCount() {
    for (const auto& field : {QByteArray("<delay>nan</delay>"), QByteArray("<delay>1e100</delay>"),
                              QByteArray("<delay>0.5</delay>"), QByteArray("<delay>-1</delay>"),
                              QByteArray("<count>bad</count>"), QByteArray("<count>1000001</count>")})
      QVERIFY_THROWS_EXCEPTION(ParseError, parsePhoebusXml("<config name=\"root\"><pv name=\"pv\">" + field + "</pv></config>"));
  }
  void phoebusReportsGroupAliasLoss() {
    QStringList notes;
    writePhoebusXml(parseConfig("GROUP NULL root\n$ALIAS Operator facility\n"), &notes);
    QCOMPARE(notes.size(), 1);
    QVERIFY(notes[0].contains("Group aliases"));
  }
  void phoebusOptions() {
    auto o = parseOptions({"qtalh", "--to-phoebus", "out.xml", "in.alhConfig"});
    QCOMPARE(o.toPhoebus, QFileInfo("out.xml").absoluteFilePath());
    o = parseOptions({"qtalh", "--from-phoebus", "out.alhConfig", "in.xml"});
    QCOMPARE(o.fromPhoebus, QFileInfo("out.alhConfig").absoluteFilePath());
    QVERIFY(o.config.endsWith("in.xml"));
    QVERIFY_THROWS_EXCEPTION(ParseError, parseOptions({"qtalh", "--to-phoebus"}));
    QVERIFY(usage().contains("--to-phoebus") && usage().contains("--from-phoebus"));
  }
  void usageListsOptionsAndWriteBehavior() {
    // --help must name every switch parseOptions accepts, including aliases.
    const auto text = usage();
    QSet<QString> tokens;
    for (auto token : text.split(QRegularExpression("[\\s,]+"), Qt::SkipEmptyParts))
      tokens.insert(token);
    for (const char* option : {"-c", "-global", "-S", "-D", "-caputackt", "-a", "-o", "-f", "-l",
                               "-m", "-T", "-xml", "-L", "-Lfile", "-B", "-P", "-O", "-s", "-p",
                               "-filter", "-mainwindow", "-maskcolor", "-noerrorpopup", "-notifications",
                               "-desc_field", "-debug", "-style", "-style=name", "-display",
                               "--display", "-geometry", "-fn", "-font", "-platform", "-help",
                               "--help", "-h", "-version", "--version", "-v", "--validate",
                               "--to-phoebus", "--from-phoebus", "--"})
      QVERIFY2(tokens.contains(option), option);
    // An option's description is its line plus indented continuation lines.
    auto entry = [&](const QString& option) {
      QString result;
      bool inside = false;
      for (const auto& line : text.split('\n')) {
        if (line.startsWith("  " + option + ' '))
          inside = true;
        else if (inside && !line.startsWith("                     "))
          break;
        if (inside)
          result += line.simplified() + ' ';
      }
      return result;
    };
    // Passive mode also blocks pvAccess writes (PvAccess::put).
    QVERIFY2(entry("-S").contains("pvAccess"), qPrintable(entry("-S")));
    // ACKT is written when a configured target first becomes writable, which
    // can be long after startup (late IOC, later write access, or a reload).
    const auto ackt = entry("-caputackt");
    QVERIFY2(!ackt.contains("at startup"), qPrintable(ackt));
    QVERIFY2(ackt.contains("writable") && ackt.contains("reload"), qPrintable(ackt));
  }
  void styleOptions() {
    QVERIFY(parseOptions({"qtalh"}).style.isEmpty());
    QCOMPARE(parseOptions({"qtalh", "-style", "motif"}).style, QString("motif"));
    QCOMPARE(parseOptions({"qtalh", "-STYLE", "FuSiOn"}).style, QString("FuSiOn"));
    QCOMPARE(parseOptions({"qtalh", "-style=Fusion"}).style, QString("Fusion"));
    QCOMPARE(parseOptions({"qtalh", "-style", "Windows", "-style=fusion"}).style, QString("fusion"));
    auto terminated = parseOptions({"qtalh", "--", "-style=fusion"});
    QVERIFY(terminated.style.isEmpty());
    QVERIFY(terminated.config.endsWith("-style=fusion"));
    // "--" ends options; it does not replace a configuration already named.
    QVERIFY_THROWS_EXCEPTION(ParseError, parseOptions({"qtalh", "a.alhConfig", "--", "b.alhConfig"}));
    QVERIFY(parseOptions({"qtalh", "a.alhConfig", "--"}).config.endsWith("a.alhConfig"));
    QVERIFY_THROWS_EXCEPTION(ParseError, parseOptions({"qtalh", "-style"}));
    QVERIFY_THROWS_EXCEPTION(ParseError, parseOptions({"qtalh", "-style="}));
    QVERIFY_THROWS_EXCEPTION(ParseError, parseOptions({"qtalh", "-style", ""}));
    QVERIFY_THROWS_EXCEPTION(ParseError, parseOptions({"qtalh", "-style", "-c"}));
    // Availability belongs to GUI startup, not headless option parsing.
    QVERIFY(parseOptions({"qtalh", "--help", "-style=unknown"}).help);
    QVERIFY(parseOptions({"qtalh", "--version", "-style=unknown"}).version);
    QVERIFY(parseOptions({"qtalh", "--validate", "-style=unknown"}).validate);
  }
  void options() {
    auto o = parseOptions({"qtalh", "-D", "-S", "-global", "-c", "-filter", "unack", "-m", "0"});
    QVERIFY(o.noLog);
    QVERIFY(o.engine.passive);
    QVERIFY(o.engine.global);
    QVERIFY(o.editor);
    QCOMPARE(o.filter, 2);
    QCOMPARE(o.maxRecords, 0);
    QVERIFY_THROWS_EXCEPTION(ParseError, parseOptions({"qtalh", "-m", "bad"}));
    QVERIFY_THROWS_EXCEPTION(ParseError, parseOptions({"qtalh", "-xrm", "foo"}));
  }
  void queueCodec() {
    QByteArray record = "1 2 10-Sep-2026 12:00:00 service error";
    auto bytes = encodeQueue(record);
    QCOMPARE(decodeQueue(bytes, record.size()), record);
    long type = 0;
    memcpy(&type, record.constData(), sizeof(long));
    QVERIFY(type > 0);
#ifdef Q_OS_WIN
    QString error;
    QVERIFY(!sendQueue(123, record, &error));
    QVERIFY(error.contains("unavailable on Windows"));
    QVERIFY_THROWS_EXCEPTION(ParseError, parseOptions({"qtalh", "-P", "123"}));
    QVERIFY_THROWS_EXCEPTION(ParseError, parseOptions({"qtalh", "-O", "123"}));
#else
    int id = msgget(IPC_PRIVATE, 0600 | IPC_CREAT);
    QVERIFY(id >= 0);
    QCOMPARE(msgsnd(id, bytes.constData(), record.size(), 0), 0);
    QCOMPARE(receiveQueue(id), record);
    QCOMPARE(msgctl(id, IPC_RMID, nullptr), 0);
#endif
    QVERIFY_THROWS_EXCEPTION(std::runtime_error, encodeQueue(QByteArray(260, 'a')));
  }
  void printerCodec() {
    auto r = QByteArray("1 2 10-Sep-2026 12:00:00 service error");
    QCOMPARE(printerRecord(r, "bw"), QByteArray("10-Sep-2026 12:00:00 service error"));
    QCOMPARE(printerRecord(r, "bw_bold"),
             QByteArray("\033[1m10-Sep-2026 12:00:00 service error\033[0m"));
    QVERIFY_THROWS_EXCEPTION(std::runtime_error, printerRecord("1 1 short", "bw"));
  }
  void noAckReleaseFilteredRecovery() {
    for (int count : {-1, 0, 1, 15})
      for (const QString scenario : {"release-first", "normal-first", "second-outage", "major"}) {
        auto d = parseConfig(QString("GROUP NULL root\nCHANNEL root pv\n$ALARMCOUNTFILTER %1 5\n").arg(count));
        FakePv pv;
        Engine e(d, {}, &pv);
        qint64 time = 1000;
        e.now = e.monotonicNow = [&] { return time; };
        e.start();
        auto n = d.channels()[0];
        const Event down{ALARM_NSTATUS, 4, 0, -1, "0"};
        e.event(n, {});
        e.setMask(n, Mask::parse("A"));
        time += 1000;
        e.event(n, down);
        time += 6000;
        e.tick();
        QCOMPARE(e.state(n).severity, 4);
        if (scenario == "normal-first") e.event(n, {});
        else pv.pending.insert("pv");
        e.resetMask(n);
        pv.pending.clear();
        const int expected = scenario == "second-outage" ? 4 : scenario == "major" ? 2 : 0;
        if (scenario != "normal-first")
          e.event(n, expected == 4 ? down : Event{expected ? 3 : 0, expected, expected, 1, "value"});
        QCOMPARE(e.state(n).unack, expected);
        QCOMPARE(e.audible(), expected != 0);
        time += 6000;
        e.tick();
        QCOMPARE(e.state(n).severity, expected);
        QCOMPARE(e.state(n).unack, expected);
        QCOMPARE(e.state(d.root.get()).unack, expected);
      }
  }
  void forceSettlesExpiredFilter() {
    for (int arrival : {6999, 7000, 7100}) for (QString mask : {"D", "C"}) {
      auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$ALARMCOUNTFILTER -1 5\n"
                           "$FORCEPV gate " + mask + " 1 0\n$SEVRCOMMAND UP_MAJOR signal\n");
      FakePv pv;
      Engine e(d, {}, &pv);
      qint64 time = 1000;
      e.now = e.monotonicNow = [&] { return time; };
      QStringList commands;
      e.command = [&](QString action) { commands << action; };
      e.start();
      auto n = d.channels()[0];
      e.event(n, {});
      time = 2000;
      e.event(n, {3, 2, 2, 1, "high"});
      time = arrival;
      pv.numbers["gate"](1);
      time = 8000;
      e.tick();
      QCOMPARE(commands, arrival < 7000 ? QStringList() : QStringList({"signal"}));
    }
  }
  void timedNoAckRespectsPartialOverrides() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root forced\n$FORCEPV gate A 1 0\n"
                         "CHANNEL root manual\nCHANNEL root ordinary\n");
    FakePv pv;
    Engine e(d, {}, &pv);
    qint64 time = 1000;
    e.monotonicNow = [&] { return time; };
    e.start();
    const auto channels = d.channels();
    pv.numbers["gate"](1);
    e.noAck(d.root.get(), true);
    e.cancelNoAckTimer(channels[1]);
    e.modifyMask(channels[1], Ack, 1);
    time += 3600000;
    e.tick();
    QVERIFY(e.state(channels[0]).mask[Ack]);
    QVERIFY(e.state(channels[1]).mask[Ack]);
    QVERIFY(!e.state(channels[2]).mask[Ack]);
    pv.numbers["gate"](0);
    QVERIFY(!e.state(channels[0]).mask[Ack]);
  }
  void timedNoAckSurvivesForceReset() {
    for (bool group : {false, true}) {
      auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$FORCEPV gate D 1 0\n"
                           "CHANNEL root sibling\n$FORCEPV other A 1 0\n");
      FakePv pv;
      Engine e(d, {}, &pv);
      qint64 time = 1000;
      e.now = e.monotonicNow = [&] { return time; };
      e.start();
      auto n = d.channels()[0], sibling = d.channels()[1];
      for (auto c : d.channels()) e.event(c, {});
      e.noAck(group ? d.root.get() : n, true);
      pv.numbers["gate"](1);
      QVERIFY(e.state(n).mask[Disable]);
      pv.numbers["other"](1);
      pv.numbers["gate"](0);
      QVERIFY(!e.state(n).mask[Disable]);
      QVERIFY(e.state(n).mask[Ack]);
      e.event(n, {3, 2, 2, 1, "high"});
      QCOMPARE(e.state(n).unack, 0);
      QVERIFY(!e.audible());
      time += 3600000;
      e.tick();
      QCOMPARE(e.state(n).unack, 2);
      QVERIFY(e.audible());
      QVERIFY(e.state(sibling).mask[Ack]);
      pv.numbers["other"](0);
      QVERIFY(!e.state(sibling).mask[Ack]);
    }
  }
  void noAckReleaseDuringPendingUpdateRelatchesRepeatOutage() {
    for (bool global : {false, true}) {
      auto d = parseConfig("GROUP NULL root\nCHANNEL root pv --A--\n");
      FakePv pv;
      Engine e(d, {global}, &pv);
      e.start();
      auto n = d.channels()[0];
      // Channel enters NOT_CONNECTED while NoAck is active, then reconnects
      // (update pending) right as NoAck is released.
      e.event(n, {ALARM_NSTATUS, 4, 0, -1, "0"});
      pv.pending.insert("pv");
      e.setMask(n, Mask::parse("-----"));
      QCOMPARE(e.state(n).severity, 4);
      QCOMPARE(e.state(n).unack, 0);
      QVERIFY(e.state(n).awaitingObservation);
      // If the IOC disconnects again with the same status before delivering a
      // normal sample, the repeated outage must still latch unack and beep.
      pv.pending.clear();
      e.event(n, {ALARM_NSTATUS, 4, 0, -1, "0"});
      QCOMPARE(e.state(n).unack, 4);
      QVERIFY(e.audible());
    }
  }
  void severityOutputAfterSuppressedRecovery() {
    for (int seconds : {1, 90}) {
      auto d = parseConfig(QString("GROUP NULL root\nCHANNEL root pv D\n$SEVRPV out\n"
                                   "$ACKPV ack 11\n$ALARMCOUNTFILTER 1 %1\n").arg(seconds));
      FakePv pv;
      Engine e(d, {true}, &pv);
      qint64 time = 1000;
      e.now = e.monotonicNow = [&] { return time; };
      e.start();
      auto n = d.channels()[0];
      e.event(n, {ALARM_NSTATUS, 4, 0, -1, "0"});
      time += seconds * 1000 + 1;
      e.tick();
      pv.writes.clear();
      pv.pending.insert("pv");
      e.setMask(n, Mask{});
      QVERIFY(pv.writes.isEmpty());
      pv.pending.clear();
      for (int i = 0; i < 2; ++i) e.event(n, {0, 0, 2, 1, "normal"});
      QCOMPARE(e.state(n).unack, 0);
      QVERIFY(!e.state(n).deferredSeverityPv);
      QCOMPARE(pv.writes.size(), 1);
      QCOMPARE(pv.writes[0].kind, WriteKind::Severity);
      QCOMPARE(pv.writes[0].name, QString("out"));
      QCOMPARE(pv.writes[0].value, 0.0);
    }
  }
  void disableReleaseDuringPendingUpdateDefersSeverityPv() {
    for (int postSeverity : {0, 2}) {
      auto d = parseConfig("GROUP NULL root\nCHANNEL root pv -D---\n$SEVRPV output\n");
      FakePv pv;
      Engine e(d, {true}, &pv);
      e.start();
      auto n = d.channels()[0];
      e.event(n, {ALARM_NSTATUS, 4, 0, -1, "0"});
      pv.writes.clear();
      pv.pending.insert("pv");
      e.setMask(n, Mask::parse("-----"));
      // Must NOT emit a momentary 0 (NO_ALARM) blip before the pending event arrives.
      QVERIFY(pv.writes.isEmpty());
      pv.pending.clear();
      e.event(n, {postSeverity ? 3 : 0, postSeverity, postSeverity, 1, "v"});
      QCOMPARE(pv.writes.size(), 1);
      QCOMPARE(pv.writes[0].name, QString("output"));
      QCOMPARE(pv.writes[0].kind, WriteKind::Severity);
      QCOMPARE(pv.writes[0].value, double(postSeverity));
    }
  }
  void writeCheckedConfigRejectsWhitespaceNames() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n");
    d.channels()[0]->name = "pv D";
    QVERIFY_THROWS_EXCEPTION(ParseError, writeCheckedConfig(d, ConfigText::Edit));
    d.channels()[0]->name = "pv";
    d.root->name = "bad name";
    QVERIFY_THROWS_EXCEPTION(ParseError, writeCheckedConfig(d, ConfigText::Edit));
  }
  void beepSeverityIgnoresNoAlarmAndCalcNanSubscribesAsPv() {
    auto d = parseConfig("$BEEPSEVERITY NO_ALARM\nGROUP NULL root\nCHANNEL root pv\n"
                         "$FORCEPV CALC D 1 0\n$FORCEPV_CALC A\n$FORCEPV_CALC_A nan\n");
    QCOMPARE(d.beepSeverity, 1);
    FakePv pv;
    Engine e(d, {}, &pv);
    e.start();
    // "nan" is not a finite numeric constant, so it must be subscribed as a PV name.
    QVERIFY(pv.numbers.contains("nan"));
    // HP Color INVALID uses magenta (\033&v5S) per alh/printer.h.
    QByteArray invalid = "1 1 " + QByteArray("10-Sep-2026 12:00:00").leftJustified(21, ' ') +
                         QByteArray("pv").leftJustified(29, ' ') +
                         QByteArray("INVALID").leftJustified(13, ' ') +
                         QByteArray("INVALID").leftJustified(17, ' ') +
                         QByteArray("MAJOR").leftJustified(13, ' ') +
                         QByteArray("MAJOR").leftJustified(17, ' ') + "0.0";
    QVERIFY(printerRecord(invalid, "hp_color").startsWith("\033&v5S"));
  }
  void tenThousandChannels() {
    QString text = "GROUP NULL large\n";
    for (int i = 0; i < 10000; ++i)
      text += QString("CHANNEL large pv%1\n").arg(i);
    auto d = parseConfig(text);
    Engine e(d);
    QElapsedTimer timer;
    timer.start();
    for (auto n : d.channels())
      e.event(n, {3, 2, 2, 1, "99"});
    QCOMPARE(e.state(d.root.get()).counts[2], 10000);
    QCOMPARE(e.state(d.root.get()).unackCounts[2], 10000);
    e.acknowledge(d.root.get());
    QCOMPARE(e.state(d.root.get()).unack, 0);
    qInfo() << "10000 channel burst and acknowledgement (ms):" << timer.elapsed();
    QVERIFY(timer.elapsed() < 10000);
  }
};
QTEST_GUILESS_MAIN(CoreTests)
#include "test_core.moc"
