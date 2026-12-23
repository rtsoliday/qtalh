#include "test_compat.h"
#include "ca_repeater.h"
#include "ui/window.h"
#include "ui/dialogs.h"
#include "ui/help.h"
#include "ui/about_banner.h"
#include "ui/alarm_view.h"
#include "core/phoebus.h"
#include "services/log_browser.h"
#include "services/log_identity.h"
#include "services/ipc.h"
#ifndef Q_OS_WIN
#include <sys/msg.h>
#include <sys/resource.h>
#include <unistd.h>
#include <csignal>
#include <cerrno>
#else
#include <windows.h>
#include <psapi.h>
#endif
#include <QtWidgets>
#include <alarm.h>
#include <QThread>
#include <QSemaphore>
#include <QAbstractItemModelTester>
#include <QCryptographicHash>
#include <QtEndian>
#include <atomic>
#include <clocale>
#include <cstdio>
#include <cmath>
using namespace alh;
#ifdef Q_OS_MACOS
int cocoaSelectedChildCount(QWidget*);
#endif
// Screenshot prefix: classic (motif), modern (default) or the selected Qt style.
static QString artifactStyle() {
  const auto style = qEnvironmentVariable("QTALH_TEST_STYLE").toLower();
  return legacyAppearance() ? QString("classic") : style.isEmpty() ? QString("modern") : style;
}
static QString checkpointFor(const QString& path) {
  QFile file(path);
  if (!file.open(QIODevice::ReadOnly)) return {};
  return logIdentity::checkpointPath(file);
}
#ifndef Q_OS_WIN
struct UiQueue {
  int id = -1, key = 0x54000000 | (QCoreApplication::applicationPid() & 0xFFFFFF);
  UiQueue() {
    while ((id = msgget(key, IPC_CREAT | IPC_EXCL | 0600)) < 0 && errno == EEXIST) ++key;
  }
  ~UiQueue() { if (id >= 0) msgctl(id, IPC_RMID, nullptr); }
};
#endif
class BellTestWindow : public Window {
public:
  using Window::Window;
  int bells = 0;
protected:
  void systemBeep() override { ++bells; }
};
static AlarmSound* alarmSound(Window* w) {
  return static_cast<AlarmSound*>(w->findChild<QObject*>("alarmSound"));
}
static QAction* actionNamed(Window* w, const QString& name) {
  for (auto action : w->findChildren<QAction*>())
    if (QString(action->text()).remove('&') == name) return action;
  return nullptr;
}
// Answers the next file chooser in either appearance with this path.
static void selectFileLater(const QString& path) {
  QTimer::singleShot(0, [path] {
    auto dialog = qApp->activeModalWidget();
    if (!dialog) return;
    if (auto files = qobject_cast<QFileDialog*>(dialog)) {
      files->selectFile(path);
      QMetaObject::invokeMethod(files, "accept");
    } else if (auto selection = dialog->findChild<QLineEdit*>("fileSelection")) {
      selection->setText(path);
      QMetaObject::invokeMethod(selection, "returnPressed");
    }
  });
}
static QSet<Window*> applicationWindows() {
  QSet<Window*> found;
  for (auto widget : QApplication::topLevelWidgets())
    if (auto window = dynamic_cast<Window*>(widget)) found.insert(window);
  return found;
}
// Opens a fresh View → Configuration File dialog.
static QDialog* configurationViewer(Window* w) {
  for (auto dialog : w->findChildren<QDialog*>())
    if (dialog->windowTitle() == "Configuration File") dialog->close();
  QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
  w->findChild<QAction*>("Configuration File")->trigger();
  for (auto dialog : w->findChildren<QDialog*>())
    if (dialog->windowTitle() == "Configuration File") return dialog;
  return nullptr;
}
class UiTests : public QObject {
  Q_OBJECT
  QTemporaryDir notificationConfig;
  struct SuiteEnvironment {
    QMap<QByteArray, QByteArray> previous;
    void set(const QByteArray& name, const QByteArray& value) {
      previous[name] = qgetenv(name.constData());
      qputenv(name.constData(), value);
    }
    ~SuiteEnvironment() {
      for (auto it = previous.cbegin(); it != previous.cend(); ++it)
        if (it.value().isNull()) qunsetenv(it.key().constData());
        else qputenv(it.key().constData(), it.value());
    }
  } suiteEnvironment;
  // Runtime subprocesses and editor activation also create CA contexts. Own
  // their repeater for the whole suite, beyond the per-IOC test harnesses.
  TestCaRepeater suiteRepeater;
  Options options(bool editor) {
    Options o;
    o.editor = editor;
    o.silent = true;
    o.noLog = true;
    o.noErrorPopup = true;
    o.mainWindow = true;
    o.shelving = true; // Hidden by default; see shelvingHiddenUnlessEnabled.
    return o;
  }
  Document sample() {
    return parseConfig(
        "GROUP NULL BOOSTER\n$GUIDANCE\nBooster guidance\n$END\nGROUP BOOSTER "
        "Power_Supplies\nCHANNEL Power_Supplies test:power\nGROUP BOOSTER Timing\nCHANNEL Timing "
        "test:timing\nGROUP BOOSTER Vacuum\nCHANNEL Vacuum test:vacuum\n");
  }
private slots:
  void helpNavigationAndLifetime() {
    auto w = std::make_unique<Window>(sample(), options(false), false);
    w->show();
    w->findChild<QAction*>("Help Topics")->trigger();
    QPointer<QDialog> help = w->findChild<QDialog*>("helpWindow");
    QVERIFY(help); QVERIFY(help->isVisible()); QVERIFY(!help->isModal());
    QVERIFY(!qApp->activeModalWidget());
    auto list = help->findChild<QListWidget*>("helpTopics");
    auto browser = help->findChild<QTextBrowser*>("helpBrowser");
    auto splitter = help->findChild<QSplitter*>("helpSplitter");
    QVERIFY(list && browser && splitter);
    QVERIFY(!splitter->childrenCollapsible());
    QVERIFY(browser->toPlainText().contains("$FORCEPV"));
    QVERIFY(browser->toPlainText().contains("100,000 records or 10 MiB"));
    // Default-mode startup empties the alarm log (HelperTests::alarmLogOpenModes).
    QVERIFY(browser->toPlainText().contains("Without -T or -L, startup empties an existing alarm file"));
    // A subsection must not truncate the configuration topic's INCLUDE and directive text.
    QVERIFY(browser->toPlainText().contains("Include cycles and excessive nesting are errors"));
    QVERIFY(browser->toPlainText().contains("Include is not a regular file before it is opened"));
    // Runtime Overrides restores and mask changes can write to the IOC in global active mode.
    QVERIFY(browser->toPlainText().contains("Auto ack of transient alarms on enable"));
    QVERIFY(browser->toPlainText().contains("mask changes also write to the IOC"));
    QVERIFY(!browser->toPlainText().contains(":::"));
    // Startup log choice, editor reports and the notification indicator are documented.
    QVERIFY(browser->toPlainText().contains("To log to different files, restart the runtime with new options."));
    QVERIFY(!browser->toPlainText().contains("Use Log Series"));
    QVERIFY(browser->toPlainText().contains("writes an indented text outline"));
    QVERIFY(browser->toPlainText().contains("Notifications Enabled: YES"));
    QHash<QString, int> anchors;
    QSet<QString> links;
    for (auto block = browser->document()->begin(); block.isValid(); block = block.next())
      for (auto it = block.begin(); !it.atEnd(); ++it) {
        const auto format = it.fragment().charFormat();
        for (const auto& anchor : format.anchorNames()) anchors[anchor] = block.position();
        if (!format.anchorHref().isEmpty()) links.insert(format.anchorHref());
      }
    QVERIFY(links.contains("#masks"));
    QVERIFY(links.contains("#logging-and-shared-operation"));
    QVERIFY(links.contains("https://ops.aps.anl.gov/manuals/QtALH/downloads/examples/minimal.alhConfig"));
    // The manual is built with cleanUrls: false; static servers publish pages only as .html.
    QStringList extensionless;
    for (const auto& href : links) {
      const QUrl url(href);
      if (url.host() == "ops.aps.anl.gov" && !url.path().endsWith('/') &&
          QFileInfo(url.path()).suffix().isEmpty())
        extensionless << href;
    }
    QVERIFY2(extensionless.isEmpty(), qPrintable(extensionless.join(' ')));
    QVERIFY(links.contains("https://ops.aps.anl.gov/manuals/QtALH/understand/compatibility.html"));
    QVERIFY(links.contains("https://ops.aps.anl.gov/manuals/QtALH/history/logging.html#implemented-changes"));
    for (const auto& href : links) {
      const QUrl url(href);
      if (url.isRelative()) QVERIFY2(url.path().isEmpty() && anchors.contains(url.fragment()), qPrintable(href));
    }
    int topics = 0;
    for (int row = 0; row < list->count(); ++row) {
      auto item = list->item(row);
      auto anchor = item->data(Qt::UserRole).toString();
      if (anchor.isEmpty()) { QVERIFY(!(item->flags() & Qt::ItemIsSelectable)); continue; }
      ++topics;
      QVERIFY2(anchors.contains(anchor), qPrintable(anchor));
      list->setCurrentRow(row);
      QCoreApplication::processEvents();
      QCOMPARE(list->currentItem()->data(Qt::UserRole).toString(), anchor);
      const auto block = browser->document()->findBlock(anchors.value(anchor));
      const int y = int(browser->document()->documentLayout()->blockBoundingRect(block).top());
      QVERIFY(qAbs(browser->verticalScrollBar()->value() - qMin(y, browser->verticalScrollBar()->maximum())) <= 2);
    }
    QVERIFY(topics >= 20);
    QVERIFY(anchors.contains("pvaccess-channels"));
    // Snapshot export has its own offline Help topic, separate from analytics exports.
    QVERIFY(anchors.contains("sdds-alarm-snapshot"));
    QVERIFY(browser->toPlainText().contains("data snapshot, not an ALH configuration"));
    // Following the scrollbar and an internal documentation link updates the topic.
    auto position = anchors.value("log-browser");
    auto block = browser->document()->findBlock(position);
    browser->verticalScrollBar()->setValue(int(browser->document()->documentLayout()->blockBoundingRect(block).top()));
    QCOMPARE(list->currentItem()->data(Qt::UserRole).toString(), QString("log-browser"));
    browser->anchorClicked(QUrl("#masks"));
    QCOMPARE(list->currentItem()->data(Qt::UserRole).toString(), QString("masks"));
    help->resize(900, 600);
    help->findChild<QLineEdit*>("helpFind")->setText("Force PV");
    const auto size = help->size();
    help->close(); QVERIFY(!help->isVisible());
    w->findChild<QAction*>("Keyboard Shortcuts")->trigger();
    QCOMPARE(w->findChildren<QDialog*>("helpWindow").size(), 1);
    QCOMPARE(w->findChild<QDialog*>("helpWindow"), help.data());
    QCOMPARE(help->size(), size);
    QCOMPARE(help->findChild<QLineEdit*>("helpFind")->text(), QString("Force PV"));
    QCOMPARE(list->currentItem()->data(Qt::UserRole).toString(), QString("keyboard-shortcuts"));
    QDir().mkpath(TEST_OUTPUT);
    QVERIFY(help->grab().save(QString(TEST_OUTPUT) + "/" + artifactStyle() + "-help.png"));
    if (!legacyAppearance()) {
      const auto before = list->visualItemRect(list->currentItem()).height();
      const auto startupFont = QApplication::font();
      help->activateWindow(); browser->setFocus(); QCoreApplication::processEvents();
      QTest::keyClick(browser, Qt::Key_Equal, Qt::ControlModifier);
      QCoreApplication::processEvents();
      QCOMPARE(list->font().pointSizeF(), QApplication::font().pointSizeF());
      QCOMPARE(browser->document()->defaultFont().pointSizeF(), QApplication::font().pointSizeF());
      QVERIFY(list->visualItemRect(list->currentItem()).height() > before);
      QTest::keyClick(browser, Qt::Key_0, Qt::ControlModifier);
      QCOMPARE(QApplication::font(), startupFont);
    }
    auto second = std::make_unique<Window>(sample(), options(true), false);
    QVERIFY(showHelp(second.get()) != help);
    w.reset(); QVERIFY(!help);
  }
  void helpDescribesAutomaticAcknowledgementWrites() {
    // Global active mode also writes ACKS/ACKPV/ACKT without operator
    // acknowledgement (Enable/NoAck removal, NoAck expiry, Force PVs).
    QWidget owner;
    auto help = showHelp(&owner);
    auto browser = help->findChild<QTextBrowser*>("helpBrowser");
    QVERIFY(browser);
    const auto text = browser->toPlainText().simplified();
    QVERIFY(!text.contains("Written on global active acknowledgement."));
    QVERIFY(text.contains("including NoAck expiry and Force PV resets"));
    QVERIFY(text.contains("when NoAck for One Hour expires, when a Force PV force or reset removes the setting"));
    QVERIFY(text.contains("writes the resulting T bit to the IOC's ACKT, even without -caputackt"));
    QVERIFY(text.contains("This happens without -caputackt and can change an ACKT that other clients share."));
    help->close();
  }
  void noAckShortcutOpensModifyNoAckMaskDialog() {
    // As in ALH, Ctrl+N opens Modify NoAck Mask for the selection, which starts
    // at the facility root. The toggle applies at once and follows the selection.
    auto w = std::make_unique<Window>(sample(), options(false), false);
    w->show(); w->activateWindow();
    QVERIFY(QTest::qWaitForWindowActive(w.get()));
    auto& engine = w->alarmEngine();
    auto root = w->document().root.get();
    const auto channels = w->document().channels();
    auto noAckDialogs = [&] { return w->findChildren<QDialog*>("noAckDialog"); };
    auto shows = [](QDialog* dialog, const QString& text) {
      for (auto label : dialog->findChildren<QLabel*>()) if (label->text() == text) return true;
      return false;
    };
    QTest::keyClick(w.get(), Qt::Key_N, Qt::ControlModifier);
    QCOMPARE(noAckDialogs().size(), 1);
    auto dialog = noAckDialogs().first(); QVERIFY(dialog->isVisible());
    QCOMPARE(dialog->windowTitle(), QString("Modify NoAck Mask"));
    QVERIFY(shows(dialog, "Group:")); QVERIFY(shows(dialog, root->label()));
    QCOMPARE(dialog->findChild<QLabel*>("noAckChannelCount")->text(),
             QString("Channels affected: %1").arg(channels.size()));
    auto buttons = dialog->findChild<QDialogButtonBox*>(); QVERIFY(buttons);
    QVERIFY(buttons->button(QDialogButtonBox::Close)); QVERIFY(buttons->button(QDialogButtonBox::Help));
    // Opening the dialog changes nothing; its toggle starts and ends the timer.
    auto toggle = dialog->findChild<QCheckBox*>("noAckOneHour"); QVERIFY(toggle);
    QVERIFY(!toggle->isChecked()); QCOMPARE(engine.state(root).noAckUntil, qint64(0));
    for (auto n : channels) QVERIFY(!engine.state(n).mask[Ack]);
    toggle->click();
    QVERIFY(engine.state(root).noAckUntil);
    for (auto n : channels) QVERIFY(engine.state(n).mask[Ack]);
    QTRY_VERIFY(dialog->findChild<QCheckBox*>("noAckOneHour") &&
                dialog->findChild<QCheckBox*>("noAckOneHour")->isChecked());
    // Ctrl+N raises the open dialog rather than toggling or duplicating it.
    QTest::keyClick(w.get(), Qt::Key_N, Qt::ControlModifier);
    QCOMPARE(noAckDialogs().size(), 1); QVERIFY(engine.state(root).noAckUntil);
    dialog->findChild<QCheckBox*>("noAckOneHour")->click();
    QCOMPARE(engine.state(root).noAckUntil, qint64(0));
    for (auto n : channels) QVERIFY(!engine.state(n).mask[Ack]);
    // The dialog follows a group, then a channel, which shows no count.
    auto tree = w->findChild<QTreeView*>("alarmTree");
    auto group = w->findChild<QTreeView*>("groupContents");
    tree->expand(tree->model()->index(0, 0));
    tree->setCurrentIndex(tree->model()->index(0, 2, tree->model()->index(0, 0)));
    QTRY_VERIFY(shows(dialog, "Power_Supplies"));
    QCOMPARE(dialog->findChild<QLabel*>("noAckChannelCount")->text(), QString("Channels affected: 1"));
    group->setCurrentIndex(group->model()->index(0, 2));
    QTRY_VERIFY(shows(dialog, "Channel:"));
    QVERIFY(shows(dialog, "test:power")); QVERIFY(!dialog->findChild<QLabel*>("noAckChannelCount"));
    auto channel = channels[0]; QCOMPARE(channel->name, QString("test:power"));
    dialog->findChild<QCheckBox*>("noAckOneHour")->click();
    QVERIFY(engine.state(channel).noAckUntil); QVERIFY(engine.state(channel).mask[Ack]);
    for (auto n : channels) if (n != channel) QVERIFY(!engine.state(n).mask[Ack]);
    // Ending the timer elsewhere, as expiry or Runtime Overrides does, updates it.
    QTRY_VERIFY(dialog->findChild<QCheckBox*>("noAckOneHour")->isChecked());
    engine.noAck(channel, false);
    QTRY_VERIFY(!dialog->findChild<QCheckBox*>("noAckOneHour")->isChecked());
    QVERIFY(!engine.state(channel).mask[Ack]);
    buttons = dialog->findChild<QDialogButtonBox*>();
    QPointer<QDialog> lifetime = dialog; buttons->button(QDialogButtonBox::Close)->click();
    QTRY_VERIFY(!lifetime);
    // The guide describes ALH's dialog and the root selection at startup.
    QWidget owner;
    auto help = showHelp(&owner);
    auto browser = help->findChild<QTextBrowser*>("helpBrowser");
    QVERIFY(browser);
    const auto text = browser->toPlainText().simplified();
    QVERIFY(!text.contains("Neither appearance has ALH's Modify NoAck Mask dialog"));
    QVERIFY(text.contains("opens the Modify NoAck Mask dialog, as in ALH"));
    QVERIFY(text.contains("turning the toggle on before you select another row "
                          "affects every channel"));
    help->close();
  }
  void helpSurvivesConfigurationReplacement() {
    // Help holds no configuration state, so an edit or reload must leave it usable.
    auto w = std::make_unique<Window>(sample(), options(true), false);
    w->show();
    w->findChild<QAction*>("Help Topics")->trigger();
    QPointer<QDialog> help = w->findChild<QDialog*>("helpWindow");
    QVERIFY(help); QVERIFY(help->isVisible()); QVERIFY(help->isEnabled());
    w->addNode(true, "Added");
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QVERIFY(help);
    QVERIFY(help->isEnabled());
    QVERIFY(help->isVisible());
    help->close();
    w->findChild<QAction*>("Help Topics")->trigger();
    QCOMPARE(w->findChild<QDialog*>("helpWindow"), help.data());
    QVERIFY(help->isVisible());
    QVERIFY(help->isEnabled());
    QVERIFY(help->findChild<QListWidget*>("helpTopics")->isEnabled());
    QVERIFY(help->findChild<QLineEdit*>("helpFind")->isEnabled());
  }
  void helpSearchAndKeyboard() {
    QWidget owner;
    owner.show();
    auto help = showHelp(&owner, "first-run");
    auto find = help->findChild<QLineEdit*>("helpFind");
    auto browser = help->findChild<QTextBrowser*>("helpBrowser");
    auto label = help->findChild<QLabel*>("helpMatches");
    auto next = help->findChild<QToolButton*>("helpNext");
    auto previous = help->findChild<QToolButton*>("helpPrevious");
    QVERIFY(find && browser && label && next && previous);
    help->activateWindow(); QCoreApplication::processEvents();
    browser->setFocus();
    QTest::keyClick(browser, Qt::Key_F, Qt::ControlModifier);
    QTRY_VERIFY(find->hasFocus());
    find->setText("shelv");
    const int count = browser->extraSelections().size();
    QVERIFY(count > 10);
    auto current = [&] { return label->text().section(' ', 0, 0).toInt(); };
    auto expected = current() % count + 1;
    QTest::keyClick(find, Qt::Key_Return);
    QCOMPARE(current(), expected); QVERIFY(help->isVisible());
    QTest::keyClick(find, Qt::Key_Return, Qt::ShiftModifier);
    QCOMPARE(current(), expected == 1 ? count : expected - 1);
    expected = current() % count + 1;
    QTest::keyClick(find, Qt::Key_F3);
    QCOMPARE(current(), expected);
    QTest::keyClick(find, Qt::Key_F3, Qt::ShiftModifier);
    QCOMPARE(current(), expected == 1 ? count : expected - 1);
    // Traverse both ends and ensure each occurrence is emphasized exactly once.
    for (int step = 0; step < count; ++step) next->click();
    QCOMPARE(current(), expected == 1 ? count : expected - 1);
    while (current() != 1) next->click();
    previous->click(); QCOMPARE(current(), count);
    next->click(); QCOMPARE(current(), 1);
    int emphasized = 0;
    for (const auto& selection : browser->extraSelections())
      emphasized += selection.format.background() == browser->palette().highlight();
    QCOMPARE(emphasized, 1);
    find->setText("this phrase does not occur 491625");
    QCOMPARE(label->text(), QString("No matches"));
    QVERIFY(browser->extraSelections().isEmpty());
    QVERIFY(!next->isEnabled()); QVERIFY(!previous->isEnabled());
    QTest::keyClick(find, Qt::Key_Return); QVERIFY(help->isVisible());
    find->clear(); QVERIFY(label->text().isEmpty()); QVERIFY(browser->extraSelections().isEmpty());
    QTest::keyClick(find, Qt::Key_Escape); QVERIFY(!help->isVisible());
  }
  void dialogHelpOpensRelevantTopic() {
    QTemporaryDir dir; // Broadcast lock files belong in scratch, not the source tree.
    auto o = options(false); o.broadcast = true; o.configDir = dir.path(); o.config = dir.filePath("config");
    auto w = std::make_unique<Window>(sample(), o, false);
    w->show();
    const QVector<QStringList> cases = {
        {"Properties Window", "propertiesDialog", "properties"},
        {"Force Mask...", "forceMaskDialog", "masks"},
        {"Modify Mask Settings...", "modifyMaskDialog", "masks"},
        {"Force Process Variable...", "forcePvDialog", "masks"},
        {"Beep Severity...", "beepSeverityDialog", "beep-severity"},
        {"Active Alarms...", "activeAlarmsDialog", "active-alarms"},
        {"Find Alarm...", "findAlarmDialog", "find-alarm"},
        {"Alarm Details...", "alarmDetailsDialog", "alarm-details"},
        {"Runtime Overrides...", "runtimeOverridesDialog", "runtime-overrides"},
        {"Send Message...", "broadcastDialog", "logging-and-shared-operation"}};
    QPointer<QDialog> guide;
    for (const auto& entry : cases) {
      auto action = w->findChild<QAction*>(entry[0]); QVERIFY2(action, qPrintable(entry[0]));
      action->trigger();
      auto dialog = w->findChild<QDialog*>(entry[1]); QVERIFY2(dialog, qPrintable(entry[1]));
      auto buttons = dialog->findChild<QDialogButtonBox*>(); QVERIFY(buttons);
      auto helpButton = buttons->button(QDialogButtonBox::Help); QVERIFY(helpButton);
      helpButton->click();
      auto help = w->findChild<QDialog*>("helpWindow"); QVERIFY(help);
      if (guide) QCOMPARE(help, guide.data());
      guide = help;
      auto list = help->findChild<QListWidget*>("helpTopics");
      QCOMPARE(list->currentItem()->data(Qt::UserRole).toString(), entry[2]);
      QVERIFY(!qApp->activeModalWidget());
      guide->close();
      dialog->activateWindow(); dialog->setFocus(); QCoreApplication::processEvents();
      QTest::keyClick(dialog, Qt::Key_F1);
      QTRY_VERIFY(guide->isVisible());
      dialog->close();
      QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
      QVERIFY(guide); // The guide belongs to the main window, not the source dialog.
      guide->close();
    }
  }
  void modalDialogHelpAndAbout() {
    auto w = std::make_unique<Window>(sample(), options(true), false);
    w->show();
    auto guide = showHelp(w.get()); guide->close();
    QPointer<QDialog> modalGuide;
    {
      QDialog modal(w.get());
      auto column = new QVBoxLayout(&modal);
      auto buttons = dialogActions(column, &modal, QDialogButtonBox::Cancel, "file-selection");
      modal.setModal(true); modal.show();
      buttons->button(QDialogButtonBox::Help)->click();
      modalGuide = modal.findChild<QDialog*>("helpWindow", Qt::FindDirectChildrenOnly);
      QVERIFY(modalGuide); QVERIFY(modalGuide != guide);
      QVERIFY(modalGuide->isVisible()); QVERIFY(modalGuide->isEnabled());
      auto find = modalGuide->findChild<QLineEdit*>("helpFind");
      find->setText("filename");
      QVERIFY(!modalGuide->findChild<QTextBrowser*>("helpBrowser")->extraSelections().isEmpty());
      // The File selection topic covers the default Qt dialog as well as the Motif chooser.
      const auto guideText = modalGuide->findChild<QTextBrowser*>("helpBrowser")->toPlainText();
      QVERIFY(guideText.contains("The modern and other Qt styles use Qt's file dialog"));
      QVERIFY(guideText.contains("With -style motif, choose a directory and file"));
      modal.reject();
    }
    QVERIFY(!modalGuide);
    QTimer::singleShot(0, [&] {
      auto about = qobject_cast<QDialog*>(qApp->activeModalWidget());
      QVERIFY(about); QCOMPARE(about->objectName(), QString("aboutDialog"));
      QString credits;
      for (auto label : about->findChildren<QLabel*>()) credits += label->text();
      QVERIFY(credits.contains("Robert Soliday"));
      QVERIFY(credits.contains("Ben-Chin Cha"));
      QVERIFY(credits.contains(qVersion()));
      auto label = about->findChild<QLabel*>("aboutCredits"); QVERIFY(label);
      QVERIFY(label->text().contains("<a href=\"mailto:soliday@anl.gov\">soliday@anl.gov</a>"));
      QVERIFY(label->openExternalLinks());
      QVERIFY(label->textInteractionFlags() & Qt::LinksAccessibleByKeyboard);
      auto banner = static_cast<AboutBanner*>(about->findChild<QWidget*>("aboutAlarmBanner"));
      QVERIFY(banner);
      QTest::mouseClick(banner, Qt::LeftButton);
      QCOMPARE(banner->phase(), AboutBanner::Phase::Ringing);
      banner->advance(4);
      banner->setFocus();
      QTest::keyClick(banner, Qt::Key_Return);
      QCOMPARE(banner->phase(), AboutBanner::Phase::Ringing);
      QVERIFY(about->isVisible()); // Activating the mascot must not accept About.
      for (auto button : about->findChildren<QPushButton*>())
        if (button->text() == "Open help") { button->click(); return; }
      about->reject(); QFAIL("About has no Open help button");
    });
    w->findChild<QAction*>("About QtALH")->trigger();
    QVERIFY(guide->isVisible());
    QCOMPARE(guide->findChild<QListWidget*>("helpTopics")->currentItem()->data(Qt::UserRole).toString(), QString("first-run"));
  }
  void aboutBannerAnimation() {
    AboutBanner banner;
    banner.resize(banner.sizeHint());
    banner.show();
    QCoreApplication::processEvents();
    auto timer = banner.findChild<QTimer*>("aboutAnimationTimer"); QVERIFY(timer);
    QVERIFY(timer->isActive());
    timer->stop(); // Render known moments without waiting for the full animation.
    QCOMPARE(banner.phase(), AboutBanner::Phase::Watching);
    const auto initial = banner.grab().toImage();
    banner.advance(0.25);
    QVERIFY(banner.grab().toImage() != initial); // Idle animation is moving too.
    QDir().mkpath(TEST_OUTPUT);
    auto capture = [&](const QString& phase) {
      return banner.grab().save(QString(TEST_OUTPUT) + "/" + artifactStyle() + "-beeper-" + phase + ".png");
    };
    QVERIFY(capture("watching"));
    QTest::mouseClick(&banner, Qt::LeftButton, Qt::NoModifier, QPoint(296, 86));
    QCOMPARE(banner.phase(), AboutBanner::Phase::Ringing);
    banner.advance(0.4);
    const auto ringing = banner.grab().toImage();
    QVERIFY(ringing != initial);
    QVERIFY(capture("ringing"));
    QTest::mouseClick(&banner, Qt::LeftButton); // Repeated clicks do not restart it.
    banner.advance(0.6);
    QCOMPARE(banner.phase(), AboutBanner::Phase::Acknowledging);
    banner.advance(0.65);
    QVERIFY(capture("acknowledging"));
    banner.advance(0.3);
    QCOMPARE(banner.phase(), AboutBanner::Phase::Celebrating);
    QVERIFY(banner.grab().toImage() != ringing);
    QVERIFY(capture("celebrating"));
    banner.advance(1.8);
    QCOMPARE(banner.phase(), AboutBanner::Phase::Watching);
    QTest::keyClick(&banner, Qt::Key_Space);
    QCOMPARE(banner.phase(), AboutBanner::Phase::Ringing);
    banner.hide(); QVERIFY(!timer->isActive());
    banner.show(); QVERIFY(timer->isActive());
    banner.hide(); QVERIFY(!timer->isActive());
  }
  void runtimeErrorsAreAudited_data() {
    QTest::addColumn<bool>("noLog");
    QTest::newRow("operation-log") << false;
    QTest::newRow("logging-disabled") << true;
  }
  void runtimeErrorsAreAudited() {
    QFETCH(bool, noLog);
    QTemporaryDir dir;
    auto o = options(false); o.noLog = noLog;
    o.alarmFile = dir.filePath("alarm"); o.opmodFile = dir.filePath("opmod");
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\nCHANNEL root pv\n"), o, false);
    const QString message = "Runtime audit regression";
    QTest::ignoreMessage(QtWarningMsg, "QtALH: Runtime audit regression");
    w->alarmEngine().error(message);
    QFile file(o.opmodFile);
    if (noLog) QVERIFY(!file.exists());
    else {
      QVERIFY(file.open(QIODevice::ReadOnly));
      QCOMPARE(file.readAll().count(message.toUtf8()), 1);
    }
    bool visibleMessage = false;
    for (auto label : w->findChildren<QLabel*>()) visibleMessage |= label->text() == message;
    QVERIFY(visibleMessage);
    QVERIFY(w->findChildren<QMessageBox*>().isEmpty()); // -noerrorpopup still audits.
  }
  void errorPopupDoesNotBlockOperators() {
    // Error messages appear on their own when an IOC goes down. Operators must
    // still be able to open the window, acknowledge and silence.
    auto o = options(false); o.noErrorPopup = false; o.mainWindow = false;
    auto w = std::make_unique<Window>(sample(), o, false);
    w->showInitial();
    QWidget* button = nullptr;
    for (auto widget : QApplication::topLevelWidgets())
      if (widget->objectName() == "runtimeWindow" && widget->isVisible())
        button = widget->findChild<QWidget*>("runtimeAlarm");
    QVERIFY(button);
    QTest::ignoreMessage(QtWarningMsg, "QtALH: first outage");
    w->alarmEngine().error("first outage");
    QPointer<QMessageBox> popup = w->findChild<QMessageBox*>();
    QVERIFY(popup && popup->isVisible());
    QVERIFY(!popup->isModal()); QVERIFY(!qApp->activeModalWidget());
    QVERIFY(!w->isVisible());
    QTest::mouseClick(button, Qt::LeftButton);
    QVERIFY(w->isVisible()); QVERIFY(popup && popup->isVisible());
    // A later error joins the open message and brings it forward.
    struct Raised : QObject {
      int count = 0;
      bool eventFilter(QObject*, QEvent* event) override {
        count += event->type() == QEvent::ZOrderChange;
        return false;
      }
    } raised;
    popup->installEventFilter(&raised);
    QTest::ignoreMessage(QtWarningMsg, "QtALH: second outage");
    w->alarmEngine().error("second outage");
    QCOMPARE(w->findChildren<QMessageBox*>().size(), 1);
    QTRY_VERIFY(popup->detailedText().contains("second outage"));
    QTRY_COMPARE(raised.count, 1);
    popup->close();
    QTRY_VERIFY(!popup);
    // Over a dialog that already blocks the program, the message must accept input.
    QDialog blocking(w.get()); blocking.setModal(true); blocking.show();
    QTest::ignoreMessage(QtWarningMsg, "QtALH: during a dialog");
    w->alarmEngine().error("during a dialog");
    popup = w->findChild<QMessageBox*>(); QVERIFY(popup);
    QVERIFY(popup->isModal());
    popup->button(QMessageBox::Ok)->click();
    QTRY_VERIFY(!popup);
    QVERIFY(blocking.isVisible());
  }
  void errorFloodIsBounded() {
    // Thousands of force PVs report their disconnection at once.
    auto o = options(false); o.noErrorPopup = false;
    auto w = std::make_unique<Window>(sample(), o, false);
    w->show();
    const int count = 2500;
    for (int i = 0; i < count; ++i)
      QTest::ignoreMessage(QtWarningMsg, qPrintable(QString("QtALH: Force PV disconnected: test:%1").arg(i)));
    QElapsedTimer time; time.start();
    for (int i = 0; i < count; ++i) w->alarmEngine().error(QString("Force PV disconnected: test:%1").arg(i));
    auto popup = w->findChild<QMessageBox*>(); QVERIFY(popup);
    QTRY_VERIFY(popup->detailedText().contains("test:2499"));
    QVERIFY2(time.elapsed() < 1000, qPrintable(QString::number(time.elapsed())));
    const auto details = popup->detailedText();
    QVERIFY(details.startsWith("2399 earlier messages are not shown here"));
    QCOMPARE(details.count('\n'), 100);
    QVERIFY(!details.contains("test:2399\n")); QVERIFY(details.contains("test:2400\n"));
    popup->close();
  }
  void windowTitlesNameTheSystem() {
    // Several alarm handlers can be minimized at once; ALH's icons are labelled.
    auto title = [&](const QString& config, bool compact) {
      auto w = std::make_unique<Window>(parseConfig(config), options(false), false);
      if (!compact) return w->windowTitle();
      for (auto widget : QApplication::topLevelWidgets())
        if (widget->objectName() == "runtimeWindow") return widget->windowTitle();
      return QString();
    };
    QCOMPARE(title("GROUP NULL SR_Vacuum\n", true), QString("SR_Vacuum - Alarm Handler"));
    QCOMPARE(title("GROUP NULL SR_Vacuum\n$ALIAS Ring Vacuum\n", true), QString("Ring Vacuum - Alarm Handler"));
    QCOMPARE(title("GROUP NULL SR_Vacuum\n", false), QString("Alarm Handler: SR_Vacuum"));
  }
  void menuCloseKeepsMonitoring() {
    // ALH's File → Close hides the main window; with -mainwindow it exits.
    for (bool mainWindow : {false, true}) {
      auto o = options(false); o.mainWindow = mainWindow;
      auto w = std::make_unique<Window>(sample(), o, false);
      w->setAttribute(Qt::WA_DeleteOnClose, false);
      w->showInitial(); w->show();
      actionNamed(w.get(), "Close")->trigger();
      QCOMPARE(bool(w->findChild<QMessageBox*>("exitConfirmation")), mainWindow);
      QCOMPARE(w->isVisible(), mainWindow);
      QWidget* runtime = nullptr;
      for (auto widget : QApplication::topLevelWidgets())
        if (widget->objectName() == "runtimeWindow") runtime = widget;
      QVERIFY(runtime); QVERIFY(runtime->isVisible());
      if (mainWindow) continue;
      QTest::mouseClick(runtime->findChild<QWidget*>("runtimeAlarm"), Qt::LeftButton);
      QVERIFY(w->isVisible()); // It opens again.
    }
  }
  void compactWindowIsRaisedWithEveryBeep() {
    // As in ALH, so alarms are seen over other programs' windows.
    auto o = options(false); o.silent = false; o.mainWindow = false;
    auto w = std::make_unique<BellTestWindow>(
        parseConfig("GROUP NULL root\nCHANNEL root pv\n"), o, false);
    w->showInitial();
    QWidget* compact = nullptr;
    for (auto widget : QApplication::topLevelWidgets())
      if (widget->objectName() == "runtimeWindow" && widget->isVisible()) compact = widget;
    QVERIFY(compact);
    auto timer = w->findChild<QTimer*>("alarmBeepTimer"); QVERIFY(timer);
    timer->stop();
    struct Raised : QObject {
      int count = 0;
      bool eventFilter(QObject*, QEvent* event) override {
        count += event->type() == QEvent::ZOrderChange;
        return false;
      }
    } raised;
    compact->installEventFilter(&raised);
    auto tick = [&] { QVERIFY(QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection)); };
    auto& engine = w->alarmEngine(); auto n = w->document().channels()[0];
    tick(); QCOMPARE(raised.count, 0); QCOMPARE(w->bells, 0);
    engine.event(n, {3, 2, 2, 1, "alarm"});
    tick(); tick(); QCOMPARE(raised.count, 2); QCOMPARE(w->bells, 2);
    engine.setSilenceCurrent(true); tick(); QCOMPARE(raised.count, 2);
    engine.setSilenceCurrent(false);
    QMenu menu; menu.addAction("open"); menu.popup(QPoint(0, 0));
    QVERIFY(qApp->activePopupWidget());
    tick(); QCOMPARE(raised.count, 2); QCOMPARE(w->bells, 3); // Never over an open menu.
    menu.close();
    engine.acknowledge(n); tick(); QCOMPARE(raised.count, 2); QCOMPARE(w->bells, 3);
  }
  void startupErrorIsShown() {
    // A desktop launcher discards stderr, so the reason needs a window.
    for (bool editor : {false, true}) {
      QString text;
      QTimer::singleShot(0, [&] {
        auto box = qobject_cast<QMessageBox*>(qApp->activeModalWidget());
        QVERIFY(box);
        text = box->text();
        QCOMPARE(box->textFormat(), Qt::PlainText);
        box->button(QMessageBox::Close)->click();
      });
      showStartupError("test.alhConfig: line 3: <b>bad</b>", editor);
      QVERIFY(text.contains("test.alhConfig: line 3: <b>bad</b>"));
      QVERIFY(text.contains(editor ? "Alarm Configuration Tool did not start" : "Alarm Handler did not start"));
      QCOMPARE(text.contains("No alarms are being monitored"), !editor);
    }
  }
  void startupErrorCommandLine() {
    // Without a visible display nobody could close a message box: every startup
    // failure must still print its reason and exit.
    const auto executable = QDir(QCoreApplication::applicationDirPath()).filePath("qtalh");
    QTemporaryDir dir;
    const auto path = dir.filePath("bad.alhConfig");
    QFile file(path); QVERIFY(file.open(QIODevice::WriteOnly));
    file.write("GROUP NULL root\nCHANEL root pv\n"); file.close();
    struct Case { QStringList args; QByteArray reason; };
    const QVector<Case> cases = {
        {{"-platform", "offscreen", path}, "Line 2: Unknown statement"},
        {{"-c", "-platform", "offscreen", path}, "Line 2: Unknown statement"},
        {{"-xrm", "*background: white", path}, "Unsupported option: -xrm"},
        {{"--validate", "-xrm", "*background: white", path}, "Unsupported option: -xrm"},
        {{"--validate", path}, "Line 2: Unknown statement"}};
    for (bool display : {false, true}) for (const auto& test : cases) {
      QProcess process;
      auto env = QProcessEnvironment::systemEnvironment();
      env.remove("DISPLAY"); env.remove("WAYLAND_DISPLAY");
      if (display) env.insert("DISPLAY", ":qtalh-test"); // Never opened: offscreen or no GUI.
      env.insert("QT_QPA_PLATFORM", "offscreen");
      process.setProcessEnvironment(env);
      process.start(executable, test.args);
      QVERIFY(process.waitForFinished(15000));
      QCOMPARE(process.exitStatus(), QProcess::NormalExit); QCOMPARE(process.exitCode(), 1);
      const auto output = process.readAllStandardError();
      QVERIFY2(output.contains(test.reason), output.constData());
      QCOMPARE(output.count(test.reason), 1);
    }
  }
  void runtimeErrorAuditFailureDoesNotRecurse() {
#ifdef Q_OS_LINUX
    QTemporaryDir dir;
    auto o = options(false); o.noLog = false;
    o.alarmFile = dir.filePath("alarm"); o.opmodFile = "/dev/full";
    QTest::ignoreMessage(QtWarningMsg, "QIODevice::seek (QFile, \"/dev/full\"): Cannot call seek on a sequential device");
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\nCHANNEL root pv\n"), o, false);
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression("QtALH: Log write failed:.*"));
    QTest::ignoreMessage(QtWarningMsg, "QtALH: Original runtime failure");
    w->alarmEngine().error("Original runtime failure");
    bool visibleMessage = false;
    for (auto label : w->findChildren<QLabel*>()) visibleMessage |= label->text() == "Original runtime failure";
    QVERIFY(visibleMessage);
#else
    QSKIP("Uses Linux /dev/full to fail operation-log writes");
#endif
  }
  void globalCommunicationErrorRemainsVisible() {
    auto o = options(false); o.engine.global = true; o.filter = 2;
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\nCHANNEL root missing\n"), o, false);
    auto n = w->document().channels()[0]; auto& engine = w->alarmEngine();
    auto tree = w->findChild<QTreeView*>("alarmTree");
    auto group = w->findChild<QTreeView*>("groupContents");
    engine.event(n, {ALARM_NSTATUS, 4, 0, -1, "0"});
    QTRY_COMPARE(tree->model()->rowCount(), 1);
    QTRY_COMPARE(group->model()->rowCount(), 1);
    QCOMPARE(group->model()->index(0, 2).data().toString(), QString("missing"));
    engine.acknowledge(n);
    QTRY_COMPARE(tree->model()->rowCount(), 0);
    QTRY_COMPARE(group->model()->rowCount(), 0);
  }
  void editorIgnoresRuntimeFilters() {
    for (int filter : {1, 2}) {
      auto o = options(true); o.filter = filter;
      auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\nCHANNEL root pv\n"), o, false);
      auto tree = w->findChild<QTreeView*>("alarmTree");
      auto group = w->findChild<QTreeView*>("groupContents");
      QCOMPARE(tree->model()->rowCount(), 1);
      QVERIFY(tree->currentIndex().isValid());
      QCOMPARE(group->model()->rowCount(), 1);
      auto mime = new QMimeData;
      mime->setData("application/x-qtalh-config", "GROUP NULL clipboard\nCHANNEL clipboard copied\n");
      QApplication::clipboard()->setMimeData(mime);
      auto paste = w->findChild<QAction*>("Paste"); QVERIFY(paste);
      paste->trigger();
      QCOMPARE(w->document().channels().size(), 2);
      w->undoEdit();
      QCOMPARE(w->document().channels().size(), 1);
      QVERIFY(tree->currentIndex().isValid());
    }
  }

  void filterChangesKeepActionTargetVisible() {
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\nCHANNEL root pv\n"), options(false), false);
    auto group = w->findChild<QTreeView*>("groupContents");
    auto tree = w->findChild<QTreeView*>("alarmTree");
    auto n = w->document().channels()[0];
    auto& engine = w->alarmEngine();
    engine.event(n, {3, 2, 2, 1, "alarm"});
    group->setCurrentIndex(group->model()->index(0, 2));
    auto action = [&](const QString& name) -> QAction* {
      for (auto a : w->findChildren<QAction*>()) if (a->text() == name) return a;
      return nullptr;
    };
    action("Active Alarms Only")->trigger();
    QVERIFY(group->currentIndex().isValid());
    QCOMPARE(group->currentIndex().data().toString(), QString("pv"));
    QVERIFY(action("NoAck for One Hour...")->isEnabled());
    action("Properties Window")->trigger();
    QPointer<QDialog> properties = w->findChild<QDialog*>("propertiesDialog"); QVERIFY(properties);
    // An alarm which clears and is acknowledged disappears on the next refresh.
    engine.event(n, {}); engine.acknowledge(n);
    QTRY_VERIFY(!group->currentIndex().isValid());
    QVERIFY(!tree->currentIndex().isValid());
    QVERIFY(!action("NoAck for One Hour...")->isEnabled());
    QVERIFY(!action("Force Mask...")->isEnabled());
    QTRY_VERIFY(!properties);
    action("NoAck for One Hour...")->trigger(); QVERIFY(!engine.state(n).mask[Ack]);
    // A new alarm must not silently reselect the old target.
    engine.event(n, {3, 2, 2, 1, "again"});
    QTRY_COMPARE(group->model()->rowCount(), 1);
    QVERIFY(!group->currentIndex().isValid());
    group->setCurrentIndex(group->model()->index(0, 2));
    QVERIFY(action("NoAck for One Hour...")->isEnabled());
    action("No filter")->trigger();
    QCOMPARE(group->currentIndex().data().toString(), QString("pv"));
    // Explicitly selecting a filter which hides the target also clears actions.
    engine.acknowledge(n);
    action("Unacknowledged Alarms Only")->trigger();
    QVERIFY(!group->currentIndex().isValid());
    QVERIFY(!action("Acknowledge Alarm")->isEnabled());
  }
  void statusWarningsFollowRuntimeSettings() {
    auto o = options(false); o.silent = false;
    auto w = std::make_unique<BellTestWindow>(sample(), o, false);
    w->resize(1100, 650); w->show();
    QVERIFY(QTest::qWaitForWindowExposed(w.get()));
    auto footer = w->findChild<QWidget*>("statusFooter");
    auto foreverStatus = w->findChild<QLabel*>("silenceForever");
    auto beep = w->findChild<QLabel*>("beepSeverity");
    auto filter = w->findChild<QLabel*>("displayFilterStatus");
    auto interval = w->findChild<QCheckBox*>("silenceInterval");
    auto tree = w->findChild<QTreeView*>("alarmTree");
    auto timer = w->findChild<QTimer*>("alarmBeepTimer");
    QVERIFY(footer && foreverStatus && beep && filter && interval && tree && timer);
    QCOMPARE(timer->interval(), 2000);
    timer->stop();
    auto trigger = [&](const QString& name) {
      for (auto action : w->findChildren<QAction*>())
        if (action->text() == name) { action->trigger(); return true; }
      return false;
    };
    auto corner = [](QWidget* widget) {
      const auto capture = widget->grab().toImage();
      return capture.pixelColor(QPoint(1, 1) * capture.devicePixelRatio());
    };
    const auto normalFooter = corner(footer);
    QVERIFY(normalFooter != QColor(Qt::blue));
    QVERIFY(!foreverStatus->autoFillBackground());
    QVERIFY(!beep->autoFillBackground());
    QVERIFY(filter->isHidden());
    QVERIFY(trigger("Silence Forever"));
    QVERIFY(w->alarmEngine().silenceForever);
    QCOMPARE(corner(footer), QColor(Qt::blue));
    QVERIFY(foreverStatus->autoFillBackground());
    QCOMPARE(corner(foreverStatus), QColor("#fbbf24"));
    QCOMPARE(foreverStatus->palette().color(QPalette::WindowText), QColor(Qt::black));
    // Rich-text links must retain visible ink on the blue silence footer.
    auto channel = w->document().channels()[0];
    QCOMPARE(w->alarmEngine().shelve(channel, 1, "contrast check", "tester"), 1);
    auto shelves = w->findChild<QLabel*>("shelvedCount"); QVERIFY(shelves);
    QTRY_VERIFY(shelves->isVisible());
    const auto shelfImage = shelves->grab().toImage();
    bool whiteInk = false;
    for (int y = 0; y < shelfImage.height(); ++y)
      for (int x = 0; x < shelfImage.width(); ++x)
        whiteInk |= shelfImage.pixelColor(x, y) == QColor(Qt::white);
    QVERIFY(whiteInk);
    w->alarmEngine().unshelve(channel);
    const auto pane = tree->viewport()->grab().toImage();
    QCOMPARE(pane.pixelColor(pane.width() - 2, pane.height() - 2), QColor(Qt::blue));
    // Permanent silence can be cleared while timed silence remains visible.
    interval->setChecked(true);
    QVERIFY(trigger("Silence Forever"));
    QCOMPARE(corner(footer), QColor(Qt::blue));
    QVERIFY(!foreverStatus->autoFillBackground());
    interval->setChecked(false);
    QCOMPARE(corner(footer), normalFooter);
    QVERIFY(trigger("MAJOR"));
    QCOMPARE(w->document().beepSeverity, 2);
    QVERIFY(beep->autoFillBackground());
    QCOMPARE(corner(beep), QColor("#fbbf24"));
    QVERIFY(trigger("Silence Forever"));
    QCOMPARE(corner(beep), QColor("#fbbf24"));
    QVERIFY(trigger("Silence Forever"));
    QVERIFY(trigger("MINOR"));
    QVERIFY(!beep->autoFillBackground());
    for (const auto& mode : {QString("Active Alarms Only"), QString("Unacknowledged Alarms Only")}) {
      QVERIFY(trigger(mode));
      QVERIFY(!filter->isHidden());
      QVERIFY(filter->text().contains(mode));
      QVERIFY(filter->font().bold());
      QCOMPARE(corner(filter), QColor("#fbbf24"));
      QTRY_VERIFY(filter->width() >= filter->fontMetrics().horizontalAdvance(filter->text()));
    }
    QDir().mkpath(TEST_OUTPUT);
    QVERIFY(w->grab().save(QString(TEST_OUTPUT) + "/" + artifactStyle() + "-status-warnings.png"));
    QVERIFY(trigger("No filter"));
    QVERIFY(filter->isHidden());
    QCOMPARE(corner(footer), normalFooter);
  }
  void displayFilterWarningAtStartup() {
    for (int mode : {0, 1, 2}) {
      auto o = options(false); o.filter = mode;
      auto w = std::make_unique<Window>(sample(), o, false);
      auto status = w->findChild<QLabel*>("displayFilterStatus");
      QVERIFY(status);
      QCOMPARE(status->isHidden(), mode == 0);
      QCOMPARE(status->autoFillBackground(), mode != 0);
    }
  }
  void configurationViewerPreservesSource_data() {
    QTest::addColumn<QByteArray>("source");
    const auto text = QString::fromUtf8("# caf\xc3\xa9 comment\n\nGROUP NULL root\n\n# separate channels\nCHANNEL root pv\n");
    QTest::newRow("utf8") << text.toUtf8();
    QTest::newRow("latin1") << text.toLatin1();
    // As in ALH and the parser, a NUL ends the text of its line only.
    auto embeddedNul = text.toUtf8();
    embeddedNul.insert(embeddedNul.indexOf('\n'), QByteArray("\0ignored", 8));
    QTest::newRow("embedded-nul") << embeddedNul;
    QTest::newRow("crlf") << text.toUtf8().replace("\n", "\r\n");
  }
  void configurationViewerPreservesSource() {
    QFETCH(QByteArray, source);
    const auto expected = QString::fromUtf8("# caf\xc3\xa9 comment\n\nGROUP NULL root\n\n# separate channels\nCHANNEL root pv\n");
    QTemporaryDir dir;
    const auto path = dir.filePath("source.alhConfig");
    QFile file(path); QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(source), qint64(source.size())); file.close();
    auto w = std::make_unique<Window>(loadConfig(path), options(false), false);
    w->show();
    auto dialog = configurationViewer(w.get()); QVERIFY(dialog);
    auto text = dialog->findChild<QPlainTextEdit*>(); QVERIFY(text);
    QCOMPARE(text->toPlainText(), expected);
    QVERIFY(text->isReadOnly());
    QVERIFY(dialog->findChild<QLineEdit*>("findText")); // Search is retained.
    QVERIFY(file.open(QIODevice::ReadOnly)); QCOMPARE(file.readAll(), source); file.close();
    // The view shows the configuration as it was read; the file is not read again.
    QVERIFY(file.remove());
    dialog = configurationViewer(w.get()); QVERIFY(dialog);
    QCOMPARE(dialog->findChild<QPlainTextEdit*>()->toPlainText(), expected);
    QVERIFY(dialog->findChild<QLineEdit*>("findText"));
    QVERIFY(w->findChild<QLabel*>("messageArea")->text().isEmpty());
  }
  void configurationViewerFollowsRunningConfiguration() {
    QTemporaryDir dir;
    auto write = [&](const QString& name, const QByteArray& text, QIODevice::OpenMode mode = QIODevice::WriteOnly) {
      QFile file(dir.filePath(name));
      return file.open(mode) && file.write(text) == text.size();
    };
    QVERIFY(write("part.alhConfig", "# included part\nGROUP NULL branch\n\nCHANNEL branch inner\n"));
    QVERIFY(write("main.alhConfig", "# facility\nGROUP NULL root\n\nINCLUDE root part.alhConfig # shared\n"
                                    "# after the include\nCHANNEL root pv\n"));
    auto w = std::make_unique<Window>(loadConfig(dir.filePath("main.alhConfig")), options(false), false);
    w->show();
    auto shown = [&] {
      auto dialog = configurationViewer(w.get());
      return dialog ? dialog->findChild<QPlainTextEdit*>()->toPlainText() : QString();
    };
    // Included files follow their INCLUDE line, indented as in ALH.
    const QString source = "# facility\nGROUP NULL root\n\nINCLUDE root part.alhConfig # shared\n"
                           "   # included part\n   GROUP NULL branch\n\n   CHANNEL branch inner\n"
                           "# after the include\nCHANNEL root pv\n";
    QCOMPARE(shown(), source);
    // Runtime changes appear in place among the comments.
    auto trigger = [&](const QString& name) {
      for (auto action : w->findChildren<QAction*>())
        if (action->text() == name) { action->trigger(); return true; }
      return false;
    };
    QVERIFY(trigger("MAJOR")); QCOMPARE(w->document().beepSeverity, 2);
    QCOMPARE(shown(), "$BEEPSEVERITY MAJOR\n" + source);
    QVERIFY(trigger("MINOR"));
    QCOMPARE(shown(), source);
    auto inner = w->document().channels().at(0);
    w->alarmEngine().setBeep(inner, 3);
    QCOMPARE(shown(), QString(source).replace("   CHANNEL branch inner\n",
                                              "   CHANNEL branch inner\n   $BEEPSEVR INVALID\n"));
    w->alarmEngine().setBeep(inner, 1);
    // A source edited on disk after it was loaded is not what is running.
    QVERIFY(write("part.alhConfig", "CHANNEL branch later\n", QIODevice::Append));
    QVERIFY(!shown().contains("later"));
  }
  void silenceControlsAndAudit() {
    QTemporaryDir dir; auto o = options(false); o.noLog = false; o.silent = false;
    o.alarmFile = dir.filePath("alarm"); o.opmodFile = dir.filePath("ops");
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\nCHANNEL root pv\n"), o, false);
    auto& engine = w->alarmEngine(); qint64 elapsed = 1000;
    engine.monotonicNow = [&] { return elapsed; };
    auto interval = w->findChild<QCheckBox*>("silenceInterval");
    auto current = w->findChild<QCheckBox*>("silenceCurrent");
    auto trigger = [&](const QString& name) {
      for (auto a : w->findChildren<QAction*>()) if (a->text() == name) a->trigger();
    };
    interval->setChecked(true); const auto deadline = engine.silenceUntil;
    elapsed += 100; trigger("30 minutes"); QCOMPARE(engine.silenceUntil, deadline);
    trigger("5 minutes"); QCOMPARE(engine.silenceUntil, qint64(0)); QVERIFY(!interval->isChecked());
    current->setChecked(true); QVERIFY(engine.silenceCurrent);
    current->setChecked(false); QVERIFY(!engine.silenceCurrent);
    trigger("Silence Forever"); QVERIFY(engine.silenceForever);
    trigger("Silence Forever"); QVERIFY(!engine.silenceForever);
    interval->setChecked(true); QCOMPARE(engine.silenceUntil, elapsed + 5 * 60000);
    elapsed = engine.silenceUntil; engine.tick(); engine.tick();
    QCOMPARE(engine.silenceUntil, qint64(0));
    QFile file(o.opmodFile); QVERIFY(file.open(QIODevice::ReadOnly)); const auto log = file.readAll();
    QCOMPARE(log.count("Silence Selected Minutes set to TRUE"), 2);
    QCOMPARE(log.count("Silence Selected Minutes set to FALSE"), 2);
    QCOMPARE(log.count("Silence Current set to TRUE"), 1);
    QCOMPARE(log.count("Silence Current set to FALSE"), 1);
    QCOMPARE(log.count("Silence Forever set to TRUE"), 1);
    QCOMPARE(log.count("Silence Forever set to FALSE"), 1);
    QVERIFY(log.contains("Silence interval set to 5 minutes"));
    // A new audible alarm also records the automatic end of current silence.
    engine.event(w->document().channels()[0], {});
    current->setChecked(true);
    engine.event(w->document().channels()[0], {3, 2, 2, 1, "alarm"});
    QVERIFY(!engine.silenceCurrent);
    file.seek(0); const auto after = file.readAll();
    QCOMPARE(after.count("Silence Current set to FALSE"), 2);
  }
  void phoebusMenuNeedsEnvironment() {
    // Phoebus conversion stays out of operator menus unless QTALH_PHOEBUS_MENU
    // is set; --to-phoebus and --from-phoebus are unaffected.
    struct Restore {
      QByteArray previous = qgetenv("QTALH_PHOEBUS_MENU");
      ~Restore() {
        if (previous.isNull()) qunsetenv("QTALH_PHOEBUS_MENU");
        else qputenv("QTALH_PHOEBUS_MENU", previous);
      }
    } restore;
    auto phoebusActions = [](Window* w) {
      int count = 0;
      for (auto action : w->findChildren<QAction*>())
        if (action->text().contains("Phoebus XML")) ++count;
      return count;
    };
    for (const char* value : {static_cast<const char*>(nullptr), "", "0", "1"}) {
      if (value) qputenv("QTALH_PHOEBUS_MENU", value);
      else qunsetenv("QTALH_PHOEBUS_MENU");
      for (bool editor : {false, true}) {
        auto w = std::make_unique<Window>(sample(), options(editor), false);
        QCOMPARE(phoebusActions(w.get()), value && QByteArray(value) == "1" ? 2 : 0);
      }
    }
  }
  void compactIndicatorFlashesWhileSilenced_data() {
    QTest::addColumn<int>("severity");
    for (int severity = 1; severity <= 4; ++severity)
      QTest::newRow(qPrintable(severityName(severity))) << severity;
  }
  void compactIndicatorFlashesWhileSilenced() {
    QFETCH(int, severity);
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\nCHANNEL root pv\n"), options(false), false);
    QWidget* compact = nullptr;
    for (auto widget : QApplication::topLevelWidgets())
      if (widget->objectName() == "runtimeWindow") compact = widget;
    QVERIFY(compact);
    auto button = compact->findChild<QPushButton*>("runtimeAlarm"); QVERIFY(button);
    auto timer = w->findChild<QTimer*>("runtimeStatusTimer"); QVERIFY(timer);
    QCOMPARE(timer->interval(), 1000);
    timer->stop();
    auto& engine = w->alarmEngine();
    qint64 time = 2000;
    engine.now = engine.monotonicNow = [&] { return time; };
    engine.setSilenceUntil(time + 30 * 60000);
    auto channel = w->document().channels()[0];
    engine.event(channel, {3, severity, severity, 1, "alarm"});
    QVERIFY(!engine.audible());
    auto tick = [&] { return QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection); };
    auto fill = [&] {
      const auto image = button->grab().toImage();
      return image.pixelColor(QPoint(10, 5) * image.devicePixelRatio());
    };
    QVERIFY(tick());
    // ALH alternates its neutral blue-gray with the highest unacknowledged
    // severity, including white INVALID/ERROR, even during timed silence.
    const QColor neutral("#b0c3ca");
    QCOMPARE(fill(), neutral);
    time += 1000; QVERIFY(tick());
    QCOMPARE(fill(), severityColor(severity));
    time += 1000; QVERIFY(tick());
    QCOMPARE(fill(), neutral);
    engine.acknowledge(channel);
    for (int phase = 0; phase < 2; ++phase) {
      time += 1000; QVERIFY(tick());
      QCOMPARE(fill(), severityColor(severity)); // Acknowledged alarms stay solid.
    }
    engine.event(channel, {});
    engine.acknowledge(channel);
    QVERIFY(tick());
    QCOMPARE(fill(), neutral);
  }
  void alarmLegendContrast_data() {
    QTest::addColumn<bool>("dark");
    QTest::newRow("light") << false;
    QTest::newRow("dark") << true;
  }
  void alarmLegendContrast() {
    if (legacyAppearance()) QSKIP("The collapsible legend belongs to the modern appearance");
    QFETCH(bool, dark);
    struct RestorePalette {
      QPalette palette = QApplication::palette();
      ~RestorePalette() { QApplication::setPalette(palette); }
    } restore;
    auto palette = restore.palette;
    palette.setColor(QPalette::Window, QColor(dark ? "#202227" : "#f3f4f6"));
    palette.setColor(QPalette::Button, QColor(dark ? "#2c2f35" : "#fbfbfc"));
    for (auto role : {QPalette::WindowText, QPalette::ButtonText})
      palette.setColor(role, QColor(dark ? "#e5e7eb" : "#1f2329"));
    QApplication::setPalette(palette);
    auto o = options(false); o.silent = false;
    auto w = std::make_unique<Window>(sample(), o, false);
    w->resize(1000, 600); w->show();
    auto toggle = w->findChild<QToolButton*>("alarmLegendToggle"); QVERIFY(toggle);
    auto legend = w->findChild<QWidget*>("alarmLegend"); QVERIFY(legend);
    auto silence = w->findChild<QCheckBox*>("silenceInterval"); QVERIFY(silence);
    auto linear = [](double c) { return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4); };
    auto luminance = [&](QColor c) {
      return .2126 * linear(c.redF()) + .7152 * linear(c.greenF()) + .0722 * linear(c.blueF());
    };
    for (bool silenced : {false, true, false}) {
      silence->setChecked(silenced);
      for (bool open : {false, true}) {
        toggle->setChecked(open);
        QCOMPARE(legend->isHidden(), !open);
        QCOMPARE(toggle->arrowType(), open ? Qt::DownArrow : Qt::RightArrow);
        QCoreApplication::processEvents();
        toggle->clearFocus();
        const auto image = toggle->grab().toImage().convertToFormat(QImage::Format_RGB32);
        // The dominant interior color is the actual button surface, including
        // the checked-state fill. Check rendered glyph pixels against it.
        QHash<QRgb, int> colors;
        for (int y = 3; y < image.height() - 3; ++y)
          for (int x = 3; x < image.width() - 3; ++x) ++colors[image.pixel(x, y)];
        QRgb surface = 0; int count = 0;
        for (auto it = colors.cbegin(); it != colors.cend(); ++it)
          if (it.value() > count) { surface = it.key(); count = it.value(); }
        const double background = luminance(QColor(surface));
        int readable = 0;
        for (int y = 4; y < image.height() - 4; ++y)
          for (int x = image.width() / 3; x < image.width() * 3 / 4; ++x) {
            const double text = luminance(image.pixelColor(x, y));
            if ((qMax(text, background) + .05) / (qMin(text, background) + .05) >= 4.5) ++readable;
          }
        if (silenced && open) {
          QDir().mkpath(TEST_OUTPUT);
          QVERIFY(w->grab().save(QString(TEST_OUTPUT) + "/legend-silenced-" + (dark ? "dark" : "light") + ".png"));
        }
        QVERIFY2(readable >= 10, "Alarm legend text must contrast with its rendered button surface");
      }
    }
  }
  void silenceIntervalTurnsDisplayBlue_data() {
    QTest::addColumn<bool>("maskColor");
    QTest::newRow("panes") << false;
    QTest::newRow("maskcolor") << true;
  }
  void silenceIntervalTurnsDisplayBlue() {
    // ALH's Silence N minutes turns the message area (footer) blue with white
    // text. Without -maskcolor the panes turn blue too; with it, blue marks
    // silencing masks and the panes keep their color.
    QFETCH(bool, maskColor);
    auto o = options(false);
    o.silent = false; // Exercise timed silence independently of permanent silence.
    o.maskColor = maskColor;
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\nCHANNEL root pv\n"), o, false);
    w->resize(900, 500);
    w->show();
    QVERIFY(QTest::qWaitForWindowExposed(w.get()));
    auto& engine = w->alarmEngine(); qint64 elapsed = 1000;
    engine.monotonicNow = [&] { return elapsed; };
    auto footer = w->findChild<QWidget*>("statusFooter");
    auto label = w->findChild<QLabel*>("executionStatus");
    auto tree = w->findChild<QTreeView*>("alarmTree");
    auto interval = w->findChild<QCheckBox*>("silenceInterval");
    auto timer = w->findChild<QTimer*>("runtimeStatusTimer");
    QVERIFY(footer && label && tree && interval && timer);
    timer->stop();
    const QColor blue(Qt::blue);
    auto footerColor = [&] { return footer->grab().toImage().pixelColor(1, 1); };
    auto paneColor = [&] {
      const auto image = tree->viewport()->grab().toImage();
      return image.pixelColor(image.width() - 2, image.height() - 2);
    };
    auto whiteText = [&] {
      const auto image = footer->grab().toImage();
      const QRect area(label->mapTo(footer, QPoint()), label->size());
      for (int y = area.top(); y <= area.bottom(); ++y)
        for (int x = area.left(); x <= area.right(); ++x)
          if (image.pixelColor(x, y) == QColor(Qt::white)) return true;
      return false;
    };
    const QColor footerBefore = footerColor(), paneBefore = paneColor();
    QVERIFY(footerBefore != blue && paneBefore != blue);
    const auto footerImage = footer->grab().toImage(), paneImage = tree->viewport()->grab().toImage();
    // The classic appearance's pane-width scale belongs to ALH's message area.
    auto scale = w->findChild<QWidget*>("paneWidth");
    const auto scaleImage = scale ? scale->grab().toImage() : QImage();
    interval->setChecked(true);
    QCOMPARE(footerColor(), blue);
    QCOMPARE(paneColor(), maskColor ? paneBefore : blue);
    QVERIFY(whiteText());
    if (scale)
      QCOMPARE(scale->grab().toImage().pixelColor(scale->width() / 4, scale->height() / 2), blue);
    // The colors follow the engine when the interval expires.
    elapsed = engine.silenceUntil;
    engine.tick();
    QVERIFY(QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection));
    QVERIFY(!interval->isChecked());
    QCOMPARE(footerColor(), footerBefore);
    QCOMPARE(paneColor(), paneBefore);
    // Nothing else is left recolored, including label text and the scale.
    QVERIFY(footer->grab().toImage() == footerImage);
    QVERIFY(tree->viewport()->grab().toImage() == paneImage);
    if (scale)
      QVERIFY(scale->grab().toImage() == scaleImage);
  }
  void historicalRingOrder_data() {
    QTest::addColumn<bool>("xml");
    QTest::newRow("text") << false; QTest::newRow("xml") << true;
  }
  void historicalRingOrder() {
    QFETCH(bool, xml);
    QTemporaryDir dir; Options o; o.maxRecords = 3; o.xml = xml;
    o.alarmFile = dir.filePath("ring"); o.opmodFile = dir.filePath("ops");
    Logging log(o, "root"); auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n");
    const auto time = QDateTime(QDate(2026, 9, 13), QTime(12, 0));
    State state; state.severity = 2;
    for (auto value : {"event-A", "event-B", "event-C", "event-D"}) {
      state.value = value; log.alarm(d.channels()[0], state, time.toMSecsSinceEpoch());
    }
    LogSearch request; request.path = o.alarmFile; request.from = time; request.to = time;
    auto check = [&](const QStringList& expected) {
      const auto result = searchLogs(request); QVERIFY(result.errors.isEmpty());
      QCOMPARE(result.records, expected.size());
      auto lines = result.text.split('\n', Qt::SkipEmptyParts);
      for (int i = 0; i < expected.size(); ++i) QVERIFY(lines[i].contains(expected[i]));
    };
    check({"event-B", "event-C", "event-D"});
    request.maximumRecords = 2; check({"event-B", "event-C"}); QVERIFY(searchLogs(request).truncated);
    request.maximumRecords = 100; request.contains = "event-C"; check({"event-C"}); request.contains.clear();
    // A newer intact but stale slot must not outrank the slot matching the log.
    QFile checkpoint(checkpointFor(o.alarmFile)); QVERIFY(checkpoint.open(QIODevice::ReadWrite));
    auto data = checkpoint.readAll(); auto stale = data.mid(96, 96);
    qToBigEndian<quint64>(100, stale.data() + 8);
    stale.replace(64, 32, QCryptographicHash::hash(stale.left(64), QCryptographicHash::Sha256));
    checkpoint.seek(96); QCOMPARE(checkpoint.write(stale), qint64(96)); QVERIFY(checkpoint.flush());
    check({"event-B", "event-C", "event-D"});
    // With no matching checkpoint, retain physical order for equal timestamps.
    checkpoint.seek(0); checkpoint.write("broken!"); QVERIFY(checkpoint.flush());
    check({"event-D", "event-B", "event-C"});
    // Windows cannot unlink the checkpoint while its writer has it open.
    checkpoint.close(); log.setAlarmFile(dir.filePath("other-alarm"));
    QVERIFY(QFile::remove(checkpoint.fileName()));
    check({"event-D", "event-B", "event-C"});
    auto cancelled = searchLogs(request, [] { return true; }); QVERIFY(cancelled.cancelled);
  }
  void logSearchOutlivesReceiver() {
    auto receiver = std::make_unique<QObject>();
    auto entered = std::make_shared<QSemaphore>();
    auto release = std::make_shared<QSemaphore>();
    auto cancelled = std::make_shared<std::atomic<bool>>(false);
    bool delivered = false;
    QPointer<QThread> worker = startLogSearch(receiver.get(), {},
        [&](const LogSearchResult&) { delivered = true; },
        [entered, release, cancelled](const LogSearch&, const std::function<bool()>& stop) {
          entered->release();
          release->tryAcquire(1, 3000); // Simulate I/O which cannot observe cancellation yet.
          *cancelled = stop();
          return LogSearchResult();
        });
    QTRY_VERIFY(entered->available());
    QElapsedTimer duration; duration.start(); receiver.reset();
    QVERIFY2(duration.elapsed() < 500, "Closing a search must not wait for blocked I/O");
    QVERIFY(worker); QVERIFY(worker->isInterruptionRequested());
    bool guiTick = false; QTimer::singleShot(0, this, [&] { guiTick = true; });
    QTRY_VERIFY(guiTick); QVERIFY(!delivered);
    release->release(); QTRY_VERIFY(!worker);
    QVERIFY(cancelled->load()); QVERIFY(!delivered);
    // A surviving receiver gets its result, and also releases the worker.
    receiver = std::make_unique<QObject>();
    worker = startLogSearch(receiver.get(), {}, [&](const LogSearchResult& result) {
      delivered = result.records == 42;
    }, [](const LogSearch&, const std::function<bool()>&) {
      LogSearchResult result; result.records = 42; return result;
    });
    QTRY_VERIFY(delivered); QTRY_VERIFY(!worker);
  }
  void forceDuplicateSurvivesFormEdits() {
    const QString ignored = "# Retain for operations review\n$FORCEPV  second T 1 0 # unused\n";
    for (bool editor : {true, false}) {
      auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$FORCEPV first D 0 1\n" + ignored);
      auto w = std::make_unique<Window>(std::move(d), options(editor), false);
      auto view = w->findChild<QTreeView*>("groupContents");
      view->setCurrentIndex(view->model()->index(0, 2));
      for (auto a : w->findChildren<QAction*>())
        if (a->text() == (editor ? "Properties Window" : "Force Process Variable...")) a->trigger();
      auto dialog = w->findChild<QDialog*>(editor ? "propertiesDialog" : "forcePvDialog");
      QVERIFY(dialog);
      if (editor)
        dialog->findChild<QLineEdit*>("propertyALIAS")->setText("New label");
      else
        dialog->findChild<QLineEdit*>("forcePvName")->setText("replacement");
      dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Apply)->click();
      QTemporaryDir dir;
      w->saveTo(dir.filePath("saved"));
      auto saved = loadConfig(dir.filePath("saved"));
      auto n = saved.channels()[0];
      if (editor) QCOMPARE(n->label(), QString("New label"));
      QCOMPARE(n->option("FORCEPV"), editor ? QString("first -D--- 0 1") : QString("replacement -D--- 0 1"));
      QVERIFY(writeConfig(saved, ConfigText::Source).contains(ignored));
      QCOMPARE(saved.warnings.size(), 1);
      QVERIFY(saved.warnings.first().contains("Ignoring second ---T- 1 0"));
      // Clearing the rule must never promote the ignored PV to active duty.
      Engine e(saved);
      e.configureForce(n, {}, false);
      QVERIFY(parseConfig(writeConfig(saved, ConfigText::Source)).channels()[0]->option("FORCEPV").isEmpty());
    }
  }
  void forceResetThroughEditorAndRuntime() {
    for (bool editor : {false, true}) {
      QTemporaryDir dir;
      auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\nCHANNEL root pv\n"), options(editor), false);
      auto view = w->findChild<QTreeView*>("groupContents"); view->setCurrentIndex(view->model()->index(0, 2));
      for (auto a : w->findChildren<QAction*>())
        if (a->text() == (editor ? "Properties Window" : "Force Process Variable...")) a->trigger();
      auto dialog = w->findChild<QDialog*>(editor ? "propertiesDialog" : "forcePvDialog"); QVERIFY(dialog);
      dialog->findChild<QLineEdit*>(editor ? "propertyFORCE_NAME" : "forcePvName")->setText("gate");
      dialog->findChild<QLineEdit*>(editor ? "propertyFORCE_2" : "forceValue")->setText("2");
      dialog->findChild<QLineEdit*>(editor ? "propertyFORCE_3" : "forceReset")->setText("0.000001");
      dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Apply)->click();
      auto check = [&] { QCOMPARE(w->document().channels()[0]->option("FORCEPV").section(' ', 3, 3).toDouble(), 0.000001); };
      check();
      if (editor) { w->addNode(false, "another"); check(); w->undoEdit(); check(); w->redoEdit(); check(); }
      w->saveTo(dir.filePath("saved"));
      QCOMPARE(loadConfig(dir.filePath("saved")).channels()[0]->option("FORCEPV").section(' ', 3, 3).toDouble(), 0.000001);
    }
  }
  void forceDialogSavesShortestValues() {
    // Legacy ALH reads the reset token with "%9s"; 0.3 must not be saved as
    // 0.29999999999999999, which ALH truncates to 0.2999999 and never matches.
    for (bool editor : {false, true}) {
      auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\nCHANNEL root pv\n"), options(editor), false);
      auto view = w->findChild<QTreeView*>("groupContents"); view->setCurrentIndex(view->model()->index(0, 2));
      for (auto a : w->findChildren<QAction*>())
        if (a->text() == (editor ? "Properties Window" : "Force Process Variable...")) a->trigger();
      auto dialog = w->findChild<QDialog*>(editor ? "propertiesDialog" : "forcePvDialog"); QVERIFY(dialog);
      dialog->findChild<QLineEdit*>(editor ? "propertyFORCE_NAME" : "forcePvName")->setText("gate");
      dialog->findChild<QLineEdit*>(editor ? "propertyFORCE_2" : "forceValue")->setText("0.7");
      dialog->findChild<QLineEdit*>(editor ? "propertyFORCE_3" : "forceReset")->setText("0.3");
      dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Apply)->click();
      QCOMPARE(w->document().channels()[0]->option("FORCEPV").section(' ', 2), QString("0.7 0.3"));
    }
  }
  void forceDialogIndependentDefaults() {
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\n$FORCEPV gate D 1 0\nCHANNEL root pv\n"), options(false), false);
    for (auto a : w->findChildren<QAction*>()) if (a->text() == "Force Process Variable...") a->trigger();
    auto dialog = w->findChild<QDialog*>("forcePvDialog"); QVERIFY(dialog);
    auto force = dialog->findChild<QLineEdit*>("forceValue");
    auto reset = dialog->findChild<QLineEdit*>("forceReset");
    force->clear(); reset->setText("0");
    dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Apply)->click();
    QCOMPARE(w->document().root->option("FORCEPV"), QString("gate -D--- 1 0"));
    auto& e = w->alarmEngine(); auto n = w->document().channels()[0];
    e.forceValue(w->document().root.get(), 0); QVERIFY(!e.state(n).mask[Disable]);
    e.forceValue(w->document().root.get(), 1); QVERIFY(e.state(n).mask[Disable]);
    force->setText("2.5"); reset->clear();
    dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Apply)->click();
    QCOMPARE(w->document().root->option("FORCEPV"), QString("gate -D--- 2.5 0"));
  }
  void propertiesIndependentDefaults() {
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\nCHANNEL root pv\n"), options(true), false);
    auto view = w->findChild<QTreeView*>("groupContents"); view->setCurrentIndex(view->model()->index(0, 2));
    for (auto a : w->findChildren<QAction*>()) if (a->text() == "Properties Window") a->trigger();
    auto dialog = w->findChild<QDialog*>("propertiesDialog"); QVERIFY(dialog);
    dialog->findChild<QLineEdit*>("propertyFORCE_NAME")->setText("gate");
    dialog->findChild<QLineEdit*>("propertyFORCE_2")->setText("5");
    dialog->findChild<QLineEdit*>("propertyFORCE_3")->setText("0");
    dialog->findChild<QLineEdit*>("propertySECONDS")->setText("7");
    dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Apply)->click();
    QCOMPARE(w->document().channels()[0]->option("FORCEPV"), QString("gate ----- 5 0"));
    QCOMPARE(w->document().channels()[0]->option("ALARMCOUNTFILTER"), QString("1 7"));
    w->undoEdit(); QVERIFY(w->document().channels()[0]->option("FORCEPV").isEmpty());
  }
  void scalarForcePreservesCalc() {
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\n$FORCEPV gate D 1 0\n"
        "$FORCEPV_CALC A+B\n$FORCEPV_CALC_A input\n$FORCEPV_CALC_B 2\nCHANNEL root pv\n"), options(false), false);
    for (auto a : w->findChildren<QAction*>()) if (a->text() == "Force Process Variable...") a->trigger();
    auto dialog = w->findChild<QDialog*>("forcePvDialog"); QVERIFY(dialog);
    auto apply = dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Apply);
    apply->click();
    QCOMPARE(w->document().root->option("FORCEPV_CALC"), QString("A+B"));
    QCOMPARE(w->document().root->option("FORCEPV_CALC_A"), QString("input"));
    QCOMPARE(w->document().root->option("FORCEPV_CALC_B"), QString("2"));
    dialog->findChild<QLineEdit*>("forcePvName")->setText("CALC"); apply->click();
    QCOMPARE(w->document().root->option("FORCEPV"), QString("CALC -D--- 1 0"));
    QTemporaryDir dir; w->saveTo(dir.filePath("copy"));
    QCOMPARE(loadConfig(dir.filePath("copy")).root->option("FORCEPV_CALC_A"), QString("input"));
  }
  void configurationAudit_data() {
    QTest::addColumn<bool>("editor"); QTest::addColumn<bool>("noLog");
    QTest::newRow("runtime") << false << false;
    QTest::newRow("editor") << true << false;
    QTest::newRow("runtime-no-log") << false << true;
    QTest::newRow("editor-no-log") << true << true;
  }
  void configurationAudit() {
    QFETCH(bool, editor); QFETCH(bool, noLog);
    QTemporaryDir dir; auto o = options(editor); o.noLog = noLog;
    o.config = dir.filePath("config"); o.alarmFile = dir.filePath("alarm");
    o.opmodFile = dir.filePath("ops"); o.lock = editor; o.broadcast = editor;
    saveConfig(parseConfig("GROUP NULL root\n$ALIAS Facility\nCHANNEL root pv\n"), o.config);
    auto w = std::make_unique<Window>(loadConfig(o.config), o, false);
    w->setAttribute(Qt::WA_DeleteOnClose, false);
    auto records = [&] { QFile f(o.opmodFile); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); };
    QCOMPARE(records().count("Setup Config File : " + o.config.toLocal8Bit()), noLog ? 0 : 1);
    QVERIFY_THROWS_EXCEPTION(ParseError, w->saveTo(dir.filePath("missing/copy")));
    QVERIFY(!records().contains("Setup Save New Config"));
    const auto saved = dir.filePath("copy"); w->saveTo(saved);
    QCOMPARE(records().count("Setup Save New Config: " + saved.toLocal8Bit()), noLog ? 0 : 1);
    QCOMPARE(w->document().filename, editor ? saved : o.config);
    if (editor) {
      // Editor audit logging must never open the alarm destination or runtime locks.
      QVERIFY(!QFile::exists(o.alarmFile));
      QVERIFY(!QFile::exists(o.config + ".LOCK"));
      w->close();
      QCOMPARE(records().count("Setup---Exit"), noLog ? 0 : 1);
    }
    if (noLog) QVERIFY(!QFile::exists(o.opmodFile));
    else QVERIFY(records().contains("Facility: : Setup Config File"));
  }
  void editorRootTitleFollowsUndo() {
    QTemporaryDir dir; auto o = options(true); o.noLog = false;
    o.config = dir.filePath("config"); o.alarmFile = dir.filePath("alarm"); o.opmodFile = dir.filePath("ops");
    saveConfig(parseConfig("GROUP NULL original\nCHANNEL original pv\n"), o.config);
    auto w = std::make_unique<Window>(loadConfig(o.config), o, false);
    QCOMPARE(w->windowTitle(), QString("Alarm Configuration Tool: original"));
    for (auto a : w->findChildren<QAction*>()) if (a->text() == "Properties Window") a->trigger();
    auto dialog = w->findChild<QDialog*>("propertiesDialog"); QVERIFY(dialog);
    dialog->findChild<QLineEdit*>("propertyNAME")->setText("renamed");
    dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Apply)->click();
    QCOMPARE(w->document().root->name, QString("renamed"));
    QCOMPARE(w->windowTitle(), QString("Alarm Configuration Tool: renamed"));
    w->undoEdit(); QCOMPARE(w->windowTitle(), QString("Alarm Configuration Tool: original"));
    w->redoEdit(); QCOMPARE(w->windowTitle(), QString("Alarm Configuration Tool: renamed"));
    QFile f(o.opmodFile); QVERIFY(f.open(QIODevice::ReadOnly));
    QCOMPARE(f.readAll().count("Setup Config File"), 1); // Edits are not file loads.
  }
  void operationAliasFollowsReload_data() {
    QTest::addColumn<QString>("replacementAlias");
    QTest::addColumn<QString>("replacementName");
    QTest::addColumn<bool>("invalid");
    QTest::newRow("alias-renamed") << "New Facility" << "internal" << false;
    QTest::newRow("alias-removed") << "" << "internal" << false;
    QTest::newRow("root-renamed") << "New Facility" << "newroot" << false;
    QTest::newRow("rejected-reload") << "New Facility" << "newroot" << true;
  }
  void operationAliasFollowsReload() {
    QFETCH(QString, replacementAlias); QFETCH(QString, replacementName); QFETCH(bool, invalid);
    QTemporaryDir dir; auto o = options(false); o.broadcast = true; o.noLog = false; o.lock = true;
    o.configDir = dir.path(); o.config = dir.filePath("config");
    o.alarmFile = dir.filePath("alarm"); o.opmodFile = dir.filePath("ops");
#ifndef Q_OS_WIN
    UiQueue queue; QVERIFY(queue.id >= 0); o.databaseKey = queue.key;
#endif
    auto d = parseConfig("GROUP NULL internal\n$ALIAS Operator Facility\nCHANNEL internal pv\n");
    saveConfig(d, o.config);
    auto w = std::make_unique<Window>(loadConfig(o.config), o, false);
    auto record = [&] {
      auto n = w->document().channels()[0];
      w->alarmEngine().event(n, {});
      w->alarmEngine().event(n, {3, 2, 0, 1, "alarm"});
      w->alarmEngine().setMask(n, Mask::parse("A"));
      w->alarmEngine().setSilenceCurrent(true);
    };
    record();
#ifndef Q_OS_WIN
    QVERIFY(receiveQueue(queue.id).startsWith("1 1 internal  "));
    QVERIFY(receiveQueue(queue.id).startsWith("2 7 internal  "));
    QVERIFY(receiveQueue(queue.id).isEmpty());
#endif
    d.root->name = replacementName; d.root->setOption("ALIAS", replacementAlias); saveConfig(d, o.config);
    if (invalid) { QFile file(o.config); QVERIFY(file.open(QIODevice::Append)); file.write("INVALID\n"); }
    auto senderOptions = o; senderOptions.noLog = true; senderOptions.databaseKey = 0;
    Logging sender(senderOptions, "internal"); QVERIFY(sender.sendBroadcast("reload", 0, true));
    if (invalid) {
      QTRY_VERIFY(([&] { for (auto label : w->findChildren<QLabel*>())
        if (label->text().contains("Unknown statement")) return true; return false; })());
    } else QTRY_COMPARE(w->document().root->name + w->document().root->label(), d.root->name + d.root->label());
    const QString expectedName = invalid ? "internal" : replacementName;
    const QString expectedLabel = invalid ? "Operator Facility" : d.root->label();
    QCOMPARE(w->document().root->name, expectedName);
    QCOMPARE(w->windowTitle(), "Alarm Handler: " + expectedName);
    QCOMPARE(w->document().filename, o.config);
    // Existing log destinations and master ownership must survive the update.
    w->alarmEngine().resetMask(w->document().channels()[0]);
#ifndef Q_OS_WIN
    QVERIFY(receiveQueue(queue.id).startsWith("2 7 " + expectedName.toLocal8Bit() + "  "));
#endif
    record();
#ifndef Q_OS_WIN
    // A rejected reload retained its initialized channel, so normal and alarm
    // transitions both log; a successful reload skips its initial connection.
    if (invalid) QVERIFY(receiveQueue(queue.id).startsWith("1 1 internal  "));
    QVERIFY(receiveQueue(queue.id).startsWith("1 1 " + expectedName.toLocal8Bit() + "  "));
    const auto operation = receiveQueue(queue.id);
    QVERIFY(operation.startsWith("2 7 " + expectedName.toLocal8Bit() + "  "));
    QVERIFY(operation.contains(expectedLabel.toLocal8Bit() + ": pv:  Change Mask --A--"));
    QVERIFY(receiveQueue(queue.id).isEmpty());
#endif
    QFile file(o.opmodFile); QVERIFY(file.open(QIODevice::ReadOnly)); const auto text = file.readAll();
    QCOMPARE(text.count("Setup Config File : " + o.config.toLocal8Bit()), invalid ? 1 : 2);
    QVERIFY(text.contains(expectedLabel.toLocal8Bit() + ": : Setup Config File : " + o.config.toLocal8Bit()));
    QVERIFY(text.contains("Operator Facility: pv:  Change Mask --A--"));
    QVERIFY(text.contains(expectedLabel.toLocal8Bit() + ": pv:  Change Mask --A--"));
    QFile alarms(o.alarmFile); QVERIFY(alarms.open(QIODevice::ReadOnly));
    QVERIFY(alarms.readAll().count("MAJOR") >= 2); // No truncation on reload.
  }
  void reloadSelectionIdentity_data() {
    QTest::addColumn<QString>("channels"); QTest::addColumn<bool>("retained");
    QTest::newRow("insert") << "CHANNEL root inserted\nCHANNEL root first\nCHANNEL root target\n$FORCEPV target_gate D 1 0\n" << true;
    QTest::newRow("reorder") << "CHANNEL root target\n$FORCEPV target_gate D 1 0\nCHANNEL root first\n" << true;
    QTest::newRow("removed") << "CHANNEL root first\n" << false;
    QTest::newRow("ambiguous") << "CHANNEL root target\nCHANNEL root target\n" << false;
  }
  void reloadSelectionIdentity() {
    QFETCH(QString, channels); QFETCH(bool, retained);
    QTemporaryDir dir; auto o = options(false); o.broadcast = true; o.configDir = dir.path(); o.config = dir.filePath("config");
    saveConfig(parseConfig("GROUP NULL root\nCHANNEL root first\nCHANNEL root target\n$FORCEPV target_gate D 1 0\n"), o.config);
    auto w = std::make_unique<Window>(loadConfig(o.config), o, false);
    auto view = w->findChild<QTreeView*>("groupContents"); view->setCurrentIndex(view->model()->index(1, 2));
    auto trigger = [&](const QString& name) { for (auto a : w->findChildren<QAction*>()) if (a->text() == name) a->trigger(); };
    trigger("Force Process Variable..."); trigger("Modify Mask Settings...");
    QPointer<QDialog> force = w->findChild<QDialog*>("forcePvDialog");
    QPointer<QDialog> mask = w->findChild<QDialog*>("modifyMaskDialog"); QVERIFY(force && mask);
    auto d = parseConfig("GROUP NULL root\n$ALIAS reloaded\n" + channels); saveConfig(d, o.config);
    Logging sender(o, "root"); QVERIFY(sender.sendBroadcast("reload", 0, true));
    QTRY_COMPARE(w->document().root->label(), QString("reloaded"));
    for (auto n : w->document().channels()) {
      const auto update = w->alarmEngine().channelUpdate(n);
      QCOMPARE(update.identity, Engine::nodeIdentity(n));
      QCOMPARE(update.path, Engine::channelPath(n));
      QCOMPARE(update.pv, n->name);
    }
    if (retained) {
      QTRY_VERIFY(force->findChild<QLineEdit*>("forcePvName"));
      QCOMPARE(force->findChild<QLineEdit*>("forcePvName")->text(), QString("target_gate"));
      QCOMPARE(view->currentIndex().data().toString(), QString("target"));
      mask->findChild<QPushButton*>("maskAction1_1")->click();
      for (auto n : w->document().channels()) QCOMPARE(w->alarmEngine().state(n).mask[Disable], n->name == "target");
    } else {
      QTRY_VERIFY(!force && !mask);
      trigger("Acknowledge Alarm"); trigger("NoAck for One Hour..."); trigger("Display Guidance"); trigger("Start Related Process");
      trigger("Force Process Variable..."); QVERIFY(!w->findChild<QDialog*>("forcePvDialog"));
      for (auto n : w->document().channels()) QCOMPARE(w->alarmEngine().state(n).mask.text(), QString("-----"));
      view->setCurrentIndex(view->model()->index(0, 2)); trigger("Force Process Variable...");
      QVERIFY(w->findChild<QDialog*>("forcePvDialog"));
    }
  }
  void incrementalLiveLogReader() {
    QTemporaryDir dir; const auto path = dir.filePath("log");
    QFile file(path); QVERIFY(file.open(QIODevice::WriteOnly));
    const QByteArray row = "12-Sep-2026 12:00:00 : " + QByteArray(170, 'x') + '\n';
    for (int i = 0; i < 20000; ++i) file.write(row);
    file.close();
    auto initial = readLiveLog({}, path);
    QVERIFY(initial.error.isEmpty()); QVERIFY(initial.reset && initial.limited);
    QCOMPARE(initial.lines.size(), LiveLogMaximumRecords);
    // Initial legacy recovery must examine every slot before retaining its tail.
    QVERIFY(initial.bytesRead >= QFileInfo(path).size());
    QVERIFY(initial.bytesRead <= QFileInfo(path).size() + 17 * 1024);
    auto idle = readLiveLog(initial.cursor, path); QVERIFY(idle.lines.isEmpty()); QVERIFY(idle.bytesRead <= 128);
    QVERIFY(file.open(QIODevice::Append)); file.write("new record\npartial"); file.close();
    auto added = readLiveLog(initial.cursor, path); QCOMPARE(added.lines, QStringList{"new record"});
    QVERIFY(!added.reset); QVERIFY(added.bytesRead < 300);
    QVERIFY(file.open(QIODevice::Append)); file.write(" completed\n"); file.close();
    auto completed = readLiveLog(added.cursor, path); QCOMPARE(completed.lines, QStringList{"partial completed"});
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate)); file.write("replacement\n"); file.close();
    auto replaced = readLiveLog(completed.cursor, path); QVERIFY(replaced.reset); QCOMPARE(replaced.lines, QStringList{"replacement"});
    const auto today = dir.filePath("log.2026-09-13"); QFile next(today); QVERIFY(next.open(QIODevice::WriteOnly)); next.write("today\n"); next.close();
    auto switched = readLiveLog(replaced.cursor, today); QVERIFY(switched.reset); QCOMPARE(switched.lines, QStringList{"today"});
  }
  void legacyLiveRing_data() {
    QTest::addColumn<bool>("stale"); QTest::addColumn<bool>("byteLimit");
    for (bool stale : {false, true}) for (bool byteLimit : {false, true})
      QTest::newRow(qPrintable(QString("stale%1-bytes%2").arg(stale).arg(byteLimit))) << stale << byteLimit;
  }
  void legacyLiveRing() {
    QFETCH(bool, stale); QFETCH(bool, byteLimit);
    QTemporaryDir dir; const auto path = dir.filePath("ring");
    QFile file(path); QVERIFY(file.open(QIODevice::ReadWrite));
    const auto time = QDateTime(QDate(2026, 9, 13), QTime(12, 0));
    auto row = [&](int id) {
      return (QLocale::c().toString(time.addSecs(id), "dd-MMM-yyyy HH:mm:ss") +
              QString(" : id=%1 ").arg(id, 6, 10, QChar('0'))).toLocal8Bit() +
              QByteArray(byteLimit ? 400 : 0, 'x') + '\n';
    };
    const int total = LiveLogMaximumRecords + 500;
    for (int id = LiveLogMaximumRecords + 1; id <= total; ++id) file.write(row(id));
    for (int id = 1; id <= LiveLogMaximumRecords; ++id) file.write(row(id));
    QVERIFY(file.flush());
    if (stale) {
      QByteArray slot(64, 0); slot.replace(0, 8, "ALHPOS01");
      qToBigEndian<quint64>(total + 1, slot.data() + 8);
      qToBigEndian<quint64>(total, slot.data() + 16);
      qToBigEndian<quint64>(1, slot.data() + 24); // Valid structure, stale fingerprint.
      slot += QCryptographicHash::hash(slot, QCryptographicHash::Sha256);
      QFile checkpoint(path + ".qtalh-position"); QVERIFY(checkpoint.open(QIODevice::WriteOnly));
      QCOMPARE(checkpoint.write(slot), qint64(slot.size()));
    }
    const auto live = readLiveLog({}, path);
    QVERIFY(live.error.isEmpty()); QVERIFY(live.reset && live.limited);
    const int retained = qMin<qint64>(LiveLogMaximumRecords, LiveLogMaximumBytes / row(1).size());
    QCOMPARE(live.lines.size(), retained);
    for (int i = 0; i < retained; ++i)
      QCOMPARE(live.lines[i] + '\n', QString::fromLocal8Bit(row(total + 1 - retained + i)));
    const auto idle = readLiveLog(live.cursor, path);
    QVERIFY(idle.lines.isEmpty()); QVERIFY(idle.bytesRead <= 128);
    int polls = 0;
    QVERIFY(readLiveLog({}, path, [&] { return ++polls > 10; }).retry);
  }
  void growingLiveLog() {
    // A dated log of a busy system: large, and written to during every read.
    QTemporaryDir dir; const auto path = dir.filePath("log");
    QFile file(path); QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Append));
    const auto time = QDateTime(QDate(2026, 9, 13), QTime(0, 0));
    int id = 0;
    auto label = [](int number) { return QString("id=%1 ").arg(number, 6, 10, QChar('0')); };
    auto add = [&] {
      file.write((QLocale::c().toString(time.addSecs(id / 5), "dd-MMM-yyyy HH:mm:ss") + " : " +
                  label(id)).toLocal8Bit() + QByteArray(400, 'x') + '\n');
      ++id;
    };
    while (file.pos() < 10 * 1024 * 1024) add();
    QVERIFY(file.flush());
    const int initial = id;
    auto write = [&] { add(); file.flush(); return false; };
    auto live = readLiveLog({}, path, write);
    QVERIFY(live.error.isEmpty()); QVERIFY(!live.retry); QVERIFY(live.reset && live.limited);
    QVERIFY(live.bytesRead <= LiveLogMaximumBytes + 17 * 1024);
    QVERIFY(live.lines.size() > 5000);
    // The first record is whole, and none is missing.
    for (int i = 0; i < live.lines.size(); ++i)
      QVERIFY(live.lines[i].contains(label(initial - live.lines.size() + i)));
    for (int i = 0; i < 3; ++i) {
      const auto next = readLiveLog(live.cursor, path, write);
      QVERIFY(!next.retry && !next.reset); QCOMPARE(next.lines.size(), 1);
      QVERIFY(next.lines[0].contains(label(initial + i)));
      live = next;
    }
  }
  void liveLogFollowsNewRecords() {
    // The first long record brings a horizontal scroll bar, which moves the end.
    QTemporaryDir dir; auto o = options(false); o.noLog = false;
    o.alarmFile = dir.filePath("alarm"); o.opmodFile = dir.filePath("ops"); o.maxRecords = 0;
    auto w = std::make_unique<Window>(sample(), o, false); w->show();
    QFile file(o.alarmFile); QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Append));
    int id = 0;
    auto add = [&](int count) {
      for (int i = 0; i < count; ++i, ++id)
        file.write(QString("13-Sep-2026 12:%1:%2 : record %3 %4\n").arg(id / 60 % 60, 2, 10, QChar('0'))
                       .arg(id % 60, 2, 10, QChar('0')).arg(id).arg(QString(300, 'x')).toLatin1());
      return file.flush();
    };
    QVERIFY(add(200));
    actionNamed(w.get(), "Alarm Log File")->trigger();
    auto text = w->findChild<QPlainTextEdit*>("liveLogText"); QVERIFY(text);
    auto scroll = text->verticalScrollBar();
    QTRY_VERIFY(text->toPlainText().contains("record 199 "));
    QTRY_VERIFY(text->horizontalScrollBar()->isVisible());
    for (int i = 0; i < 2; ++i) {
      QVERIFY(add(50));
      QTRY_VERIFY(text->toPlainText().contains(QString("record %1 ").arg(id - 1)));
      QCOMPARE(scroll->value(), scroll->maximum());
    }
    scroll->setValue(20); // The user looks back: stay there.
    QVERIFY(add(50));
    QTRY_VERIFY(text->toPlainText().contains(QString("record %1 ").arg(id - 1)));
    QCOMPARE(scroll->value(), 20);
  }
  void busyLiveRing() {
    // Without a matching checkpoint, a ring must be read whole. If it changes
    // during every read, show it in time order instead of loading forever.
    QTemporaryDir dir; const auto path = dir.filePath("ring");
    QFile file(path); QVERIFY(file.open(QIODevice::WriteOnly));
    file.write("13-Sep-2026 12:00:03 : newest\n13-Sep-2026 12:00:01 : oldest\n");
    QVERIFY(file.flush());
    LiveLogCursor cursor; cursor.path = path;
    for (int attempt = 1; attempt <= 4; ++attempt) {
      bool written = false;
      const auto live = readLiveLog(cursor, path, [&] {
        if (!written) { file.write("13-Sep-2026 12:00:02 : middle\n"); file.flush(); }
        written = true;
        return false;
      });
      QVERIFY(live.error.isEmpty());
      QCOMPARE(live.retry, attempt <= 3);
      cursor.attempts = live.cursor.attempts; // As the viewer does.
      if (live.retry) continue;
      QVERIFY(live.lines.first().endsWith("oldest")); QVERIFY(live.lines.last().endsWith("newest"));
      // Once it is quiet, the next read is consistent and starts counting anew.
      QCOMPARE(readLiveLog(cursor, path).cursor.attempts, 0);
    }
  }
  void legacyLiveContinuations() {
    QTemporaryDir dir; const auto path = dir.filePath("ring");
    QFile file(path); QVERIFY(file.open(QIODevice::WriteOnly));
    const QByteArray newest = "13-Sep-2026 12:00:02 : newest\nnewest continuation\n";
    const QByteArray oldest = "13-Sep-2026 12:00:01 : oldest\noldest continuation\n";
    file.write(newest + oldest); file.close();
    const auto live = readLiveLog({}, path);
    QVERIFY(live.error.isEmpty());
    QCOMPARE(live.lines.join('\n') + '\n', QString::fromLocal8Bit(oldest + newest));
  }
  void replacedLiveLog_data() {
    QTest::addColumn<bool>("grow"); QTest::addColumn<bool>("partial");
    for (bool grow : {false, true}) for (bool partial : {false, true})
      QTest::newRow(qPrintable(QString("grow%1-partial%2").arg(grow).arg(partial))) << grow << partial;
  }
  void replacedLiveLog() {
    QFETCH(bool, grow); QFETCH(bool, partial);
    QTemporaryDir dir; const auto path = dir.filePath("log");
    const QByteArray anchor = QByteArray(150, 'z') + (partial ? QByteArray() : QByteArray("\n"));
    QFile file(path); QVERIFY(file.open(QIODevice::WriteOnly));
    file.write("old head\n" + anchor); file.close();
    const auto initial = readLiveLog({}, path);
    QVERIFY(initial.error.isEmpty());
    // Preserve size, mtime and the entire anchor: only file identity distinguishes
    // the new snapshot. Keeping the old inode also prevents immediate inode reuse.
    QVERIFY(file.rename(path + ".old"));
    QFile replacement(path); QVERIFY(replacement.open(QIODevice::WriteOnly));
    replacement.write("new head\n" + anchor + (grow ? QByteArray("suffix\n") : QByteArray()));
    QVERIFY(replacement.flush());
    QVERIFY(replacement.setFileTime(initial.cursor.modified, QFileDevice::FileModificationTime));
    replacement.close();
    const auto next = readLiveLog(initial.cursor, path);
    QVERIFY(next.error.isEmpty()); QVERIFY(next.reset);
    const auto fresh = readLiveLog({}, path);
    QCOMPARE(next.lines, fresh.lines);
    QCOMPARE(next.cursor.partial, fresh.cursor.partial);
    QCOMPARE(next.lines.first(), QString("new head"));
  }
  void liveRingReader_data() {
    QTest::addColumn<bool>("xml");
    QTest::newRow("text") << false;
    QTest::newRow("xml") << true;
  }
  void liveRingReader() {
    QFETCH(bool, xml);
    QTemporaryDir dir; Options o; o.maxRecords = 3; o.alarmFile = dir.filePath("ring"); o.opmodFile = dir.filePath("ops");
    o.xml = xml;
    Logging log(o, "root"); auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n"); State s; s.severity = 2;
    const auto time = QDateTime::currentMSecsSinceEpoch();
    auto write = [&](const QString& value) { s.value = value; log.alarm(d.channels()[0], s, time); };
    auto hasValue = [xml](const QString& line, const QString& value) {
      return xml ? line.contains("<value>" + value + "</value>") : line.trimmed().endsWith(value);
    };
    write("A"); write("B"); write("C"); write("D");
    auto first = readLiveLog({}, o.alarmFile); QVERIFY(first.error.isEmpty()); QCOMPARE(first.lines.size(), 3);
    QVERIFY(hasValue(first.lines[0], "B")); QVERIFY(hasValue(first.lines[2], "D"));
    write("E"); auto next = readLiveLog(first.cursor, o.alarmFile); QVERIFY(!next.reset); QCOMPARE(next.lines.size(), 1);
    QVERIFY(hasValue(next.lines[0], "E"));
    // A whole cycle may produce identical physical contents; sequence numbers
    // must still deliver each new event, including equal timestamps and values.
    write("C"); write("D"); write("E");
    auto repeated = readLiveLog(next.cursor, o.alarmFile); QVERIFY(!repeated.reset); QCOMPARE(repeated.lines.size(), 3);
    QVERIFY(hasValue(repeated.lines[0], "C"));
    write(QString(100, 'X'));
    auto longer = readLiveLog(repeated.cursor, o.alarmFile);
    QVERIFY(!longer.reset); QCOMPARE(longer.lines.size(), 1);
    QVERIFY(hasValue(longer.lines[0], QString(xml ? 100 : 20, 'X')));
    auto cancelled = readLiveLog({}, o.alarmFile, [] { return true; }); QVERIFY(cancelled.retry);
  }
  void replacedLiveRing() {
    QTemporaryDir dir;
    Options o; o.maxRecords = 3; o.alarmFile = dir.filePath("ring"); o.opmodFile = dir.filePath("ops");
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n");
    State state;
    LiveLogUpdate initial;
    {
      Logging log(o, "root");
      state.value = "old"; log.alarm(d.channels()[0], state, 1000);
      initial = readLiveLog({}, o.alarmFile);
    }
    QVERIFY(initial.error.isEmpty()); QCOMPARE(initial.cursor.validatedSequence, quint64(1));
    QVERIFY(QFile::rename(o.alarmFile, o.alarmFile + ".old"));
    // The old checkpoint remains at its identity-qualified location. A new
    // file at the same path must acquire an independent cursor.
    {
      Logging log(o, "root");
      for (const auto& value : {"new A", "new B"}) {
        state.value = value; log.alarm(d.channels()[0], state, 2000);
      }
    }
    // The unrelated new ring has a higher valid sequence. Carrying the old
    // sequence across the replacement would deliver only B and retain "old".
    const auto next = readLiveLog(initial.cursor, o.alarmFile);
    QVERIFY(next.error.isEmpty()); QVERIFY(next.reset);
    QCOMPARE(next.cursor.validatedSequence, quint64(2));
    QCOMPARE(next.lines.size(), 2);
    QVERIFY(next.lines[0].trimmed().endsWith("new A"));
    QVERIFY(next.lines[1].trimmed().endsWith("new B"));
  }
  void liveRingCheckpointRecovery_data() {
    QTest::addColumn<bool>("xml"); QTest::addColumn<int>("validSlot");
    for (bool xml : {false, true}) for (int slot : {0, 1})
      QTest::newRow(qPrintable(QString("xml%1-slot%2").arg(xml).arg(slot))) << xml << slot;
  }
  void liveRingCheckpointRecovery() {
    QFETCH(bool, xml); QFETCH(int, validSlot);
    QTemporaryDir dir; Options o; o.maxRecords = 3; o.xml = xml;
    o.alarmFile = dir.filePath("ring"); o.opmodFile = dir.filePath("ops");
    Logging log(o, "root"); auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n");
    State state; state.severity = 2;
    const auto time = QDateTime::currentMSecsSinceEpoch();
    auto write = [&](const QString& value) { state.value = value; log.alarm(d.channels()[0], state, time); };
    QStringList expected;
    for (int i = 0; i < 4 + validSlot; ++i) {
      const auto value = "event-" + QString::number(i);
      write(value); expected << value;
      if (expected.size() > 3) expected.removeFirst();
    }
    // Give the other, stale slot the highest sequence and a valid checksum.
    QFile checkpoint(checkpointFor(o.alarmFile)); QVERIFY(checkpoint.open(QIODevice::ReadWrite));
    const auto data = checkpoint.readAll(); const int staleOffset = (1 - validSlot) * 96;
    auto stale = data.mid(staleOffset, 96);
    qToBigEndian<quint64>(100, stale.data() + 8);
    stale.replace(64, 32, QCryptographicHash::hash(stale.left(64), QCryptographicHash::Sha256));
    QVERIFY(checkpoint.seek(staleOffset)); QCOMPARE(checkpoint.write(stale), qint64(96)); checkpoint.close();
    const auto recovered = readLiveLog({}, o.alarmFile);
    QVERIFY(recovered.error.isEmpty()); QVERIFY(recovered.reset); QCOMPARE(recovered.lines.size(), 3);
    for (int i = 0; i < 3; ++i) QVERIFY(recovered.lines[i].contains(expected[i]));
    const auto idle = readLiveLog(recovered.cursor, o.alarmFile);
    QVERIFY(idle.lines.isEmpty()); QVERIFY(!idle.reset); QVERIFY(idle.bytesRead <= 128);
    // The next real write replaces the stale slot. Its sequence is below 100;
    // incremental delivery must use the checkpoint which actually matched.
    write("event-next");
    const auto next = readLiveLog(recovered.cursor, o.alarmFile);
    QVERIFY(next.error.isEmpty()); QVERIFY(!next.reset); QCOMPARE(next.lines.size(), 1);
    QVERIFY(next.lines[0].contains("event-next"));
  }
#ifndef Q_OS_WIN
  void logCheckpointThroughSymlink_data() {
    QTest::addColumn<bool>("xml"); QTest::addColumn<bool>("writeAlias");
    for (bool xml : {false, true}) for (bool alias : {false, true})
      QTest::newRow(qPrintable(QString("xml%1-writeAlias%2").arg(xml).arg(alias))) << xml << alias;
  }
  void logCheckpointThroughSymlink() {
    QFETCH(bool, xml); QFETCH(bool, writeAlias);
    QTemporaryDir dir;
    const auto real = dir.filePath("ring"), alias = dir.filePath("alias");
    QFile file(real); QVERIFY(file.open(QIODevice::WriteOnly)); file.close();
    QVERIFY(QFile::link(real, alias));
    Options o; o.maxRecords = 3; o.xml = xml;
    o.alarmFile = writeAlias ? alias : real; o.opmodFile = dir.filePath("ops");
    Logging log(o, "root"); auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n");
    State state; state.severity = 2;
    const auto time = QDateTime(QDate(2026, 9, 13), QTime(12, 0));
    auto write = [&](const QString& value) { state.value = value; log.alarm(d.channels()[0], state, time.toMSecsSinceEpoch()); };
    for (auto value : {"event-A", "event-B", "event-C", "event-D"}) write(value);
    for (const auto& path : {real, alias}) {
      const auto live = readLiveLog({}, path);
      QVERIFY(live.error.isEmpty()); QCOMPARE(live.lines.size(), 3);
      const QStringList expected = {"event-B", "event-C", "event-D"};
      for (int i = 0; i < 3; ++i) QVERIFY(live.lines[i].contains(expected[i]));
      LogSearch request; request.path = path; request.from = request.to = time;
      request.maximumRecords = 2;
      const auto search = searchLogs(request);
      QVERIFY(search.errors.isEmpty()); QVERIFY(search.truncated); QCOMPARE(search.records, 2);
      const auto rows = search.text.split('\n', Qt::SkipEmptyParts);
      for (int i = 0; i < 2; ++i) QVERIFY(rows[i].contains(expected[i]));
    }
    const auto before = readLiveLog({}, alias); write("event-E");
    const auto after = readLiveLog(before.cursor, alias);
    QVERIFY(!after.reset); QCOMPARE(after.lines.size(), 1); QVERIFY(after.lines[0].contains("event-E"));
  }
#endif
#ifndef Q_OS_WIN
  void renamedRingCheckpoint_data() {
    QTest::addColumn<bool>("freshReader"); QTest::addColumn<bool>("xml");
    for (bool fresh : {false, true}) for (bool xml : {false, true})
      QTest::newRow(qPrintable(QString("fresh%1-xml%2").arg(fresh).arg(xml))) << fresh << xml;
  }
  void renamedRingCheckpoint() {
    QFETCH(bool, freshReader); QFETCH(bool, xml);
    QTemporaryDir dir; Options o; o.lock = true; o.maxRecords = 3; o.xml = xml;
    o.config = dir.filePath("config"); o.alarmFile = dir.filePath("ring"); o.opmodFile = dir.filePath("ops");
    auto old = std::make_unique<Logging>(o, "root"); QStringList errors;
    auto error = [&](const QString& text) { errors << text; }; old->error = error;
    const auto time = QDateTime(QDate(2026, 9, 13), QTime(12, 0));
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n"); State state;
    auto write = [&](Logging& log, const QString& value) {
      state.value = "event-" + value; log.alarm(d.channels()[0], state, time.toMSecsSinceEpoch());
    };
    for (auto value : {"A", "B", "C", "D"}) write(*old, value);
    const auto oldCheckpoint = checkpointFor(o.alarmFile);
    const auto renamed = dir.filePath("renamed"); QVERIFY(QFile::rename(o.alarmFile, renamed));
    auto next = std::make_unique<Logging>(o, "root"); next->error = error;
    QVERIFY(oldCheckpoint != checkpointFor(o.alarmFile));
    for (auto value : {"X", "Y", "Z", "W"}) write(*next, value);
    write(*old, "E"); // Both descriptors must retain independent checkpoints.
    if (freshReader) {
      QFile file(renamed); QVERIFY(file.open(QIODevice::ReadOnly));
      if (logIdentity::readLocation(file).isEmpty()) QSKIP("Filesystem has no persistent xattrs");
      old.reset(); next.reset();
      QMutexLocker guard(&logIdentity::mutex); logIdentity::locations.clear();
    }
    auto check = [&](const QString& path, const QStringList& expected) {
      auto live = readLiveLog({}, path); QVERIFY(live.error.isEmpty()); QCOMPARE(live.lines.size(), expected.size());
      for (int i = 0; i < expected.size(); ++i) QVERIFY(live.lines[i].contains("event-" + expected[i]));
      LogSearch request; request.path = path; request.from = request.to = time;
      auto search = searchLogs(request); QVERIFY(search.errors.isEmpty());
      auto rows = search.text.split('\n', Qt::SkipEmptyParts); QCOMPARE(rows.size(), expected.size());
      for (int i = 0; i < expected.size(); ++i) QVERIFY(rows[i].contains("event-" + expected[i]));
    };
    check(renamed, {"C", "D", "E"}); check(o.alarmFile, {"Y", "Z", "W"});
    // Reopening an alias with another retention limit also forces recovery.
    o.alarmFile = renamed; o.maxRecords = 2;
    Logging reopened(o, "root"); reopened.error = error; write(reopened, "F");
    check(renamed, {"E", "F"});
    QVERIFY2(errors.isEmpty(), qPrintable(errors.join('\n')));
  }
#endif
  void logCheckpointThroughHardLink_data() {
    QTest::addColumn<bool>("xml"); QTest::addColumn<bool>("writeAlias");
    QTest::addColumn<bool>("freshReader");
    for (bool xml : {false, true}) for (bool alias : {false, true}) for (bool fresh : {false, true})
      QTest::newRow(qPrintable(QString("xml%1-alias%2-fresh%3").arg(xml).arg(alias).arg(fresh)))
          << xml << alias << fresh;
  }
  void logCheckpointThroughHardLink() {
    QFETCH(bool, xml); QFETCH(bool, writeAlias); QFETCH(bool, freshReader);
    QTemporaryDir dir; QVERIFY(QDir(dir.path()).mkdir("different"));
    const auto real = dir.filePath("ring"), alias = dir.filePath("different/alias");
    QFile file(real); QVERIFY(file.open(QIODevice::ReadWrite));
#ifdef Q_OS_WIN
    QVERIFY(CreateHardLinkW(reinterpret_cast<LPCWSTR>(alias.utf16()),
                            reinterpret_cast<LPCWSTR>(real.utf16()), nullptr));
#else
    QCOMPARE(::link(QFile::encodeName(real).constData(), QFile::encodeName(alias).constData()), 0);
#endif
    Options o; o.maxRecords = 3; o.xml = xml; o.lock = true;
    o.lockFile = dir.filePath("lock"); o.alarmFile = writeAlias ? alias : real; o.opmodFile = dir.filePath("ops");
    auto log = std::make_unique<Logging>(o, "root");
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n"); State state; state.severity = 2;
    const auto time = QDateTime(QDate(2026, 9, 13), QTime(12, 0));
    auto write = [&](const QString& value) { state.value = value; log->alarm(d.channels()[0], state, time.toMSecsSinceEpoch()); };
    for (auto value : {"event-A", "event-B", "event-C", "event-D"}) write(value);
    if (freshReader) {
      if (logIdentity::readLocation(file).isEmpty()) QSKIP("Filesystem has no persistent xattrs/streams");
      log.reset();
      // Simulate a separate reader process: only the on-file locator survives.
      QMutexLocker guard(&logIdentity::mutex); logIdentity::locations.clear();
    }
    const QStringList expected = {"event-B", "event-C", "event-D"};
    for (const auto& path : {real, alias}) {
      const auto live = readLiveLog({}, path);
      QVERIFY(live.error.isEmpty()); QCOMPARE(live.lines.size(), 3);
      for (int i = 0; i < 3; ++i) QVERIFY(live.lines[i].contains(expected[i]));
      LogSearch request; request.path = path; request.from = request.to = time; request.maximumRecords = 2;
      const auto search = searchLogs(request); QVERIFY(search.errors.isEmpty()); QVERIFY(search.truncated);
      const auto rows = search.text.split('\n', Qt::SkipEmptyParts); QCOMPARE(rows.size(), 2);
      for (int i = 0; i < 2; ++i) QVERIFY(rows[i].contains(expected[i]));
    }
    const auto before = readLiveLog({}, alias);
    if (freshReader) {
      o.alarmFile = writeAlias ? real : alias; // Reopen through the other link.
      log = std::make_unique<Logging>(o, "root");
    }
    write("event-E");
    const auto after = readLiveLog(before.cursor, alias);
    QVERIFY(!after.reset); QCOMPARE(after.lines.size(), 1); QVERIFY(after.lines[0].contains("event-E"));
  }
#ifndef Q_OS_WIN
  void liveCheckpointWriteFailures() {
    QTemporaryDir dir; Options o; o.maxRecords = 1;
    o.alarmFile = dir.filePath("ring"); o.opmodFile = dir.filePath("ops");
    Logging log(o, "root"); auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n"); State state;
    auto write = [&](int value) { state.value = QString("record-%1").arg(value); log.alarm(d.channels()[0], state, 1000); };
    write(1); write(2); const auto before = readLiveLog({}, o.alarmFile);
    QCOMPARE(before.cursor.validatedSequence, quint64(2));
    QStringList errors; log.error = [&](const QString& message) { errors << message; };
    struct rlimit original{}, restricted{}; QCOMPARE(getrlimit(RLIMIT_FSIZE, &original), 0);
    restricted = original; restricted.rlim_cur = 128;
    auto handler = std::signal(SIGXFSZ, SIG_IGN);
    const int limited = setrlimit(RLIMIT_FSIZE, &restricted);
    if (!limited) { write(3); write(4); }
    const int restored = setrlimit(RLIMIT_FSIZE, &original); std::signal(SIGXFSZ, handler);
    // One outage is reported once, although each alarm retries the checkpoint.
    QCOMPARE(limited, 0); QCOMPARE(restored, 0); QCOMPARE(errors.size(), 1);
    for (const auto& error : errors) QVERIFY(error.contains("Cannot save alarm log position"));
    write(5); QCOMPARE(errors.size(), 1);
    const auto after = readLiveLog(before.cursor, o.alarmFile);
    QVERIFY(after.error.isEmpty()); QCOMPARE(after.cursor.validatedSequence, quint64(5));
    // Three new alarms exceed the retained ring. Do not present this as just
    // one new record appended to the obsolete pre-outage display.
    QVERIFY(after.reset); QVERIFY(after.limited); QCOMPARE(after.lines.size(), 1);
    QVERIFY(after.lines[0].contains("record-5"));
    // A successful checkpoint ends the outage. Slot 0 is below the limit; the
    // following slot-1 failure starts a new outage and is reported again.
    handler = std::signal(SIGXFSZ, SIG_IGN);
    const int relimited = setrlimit(RLIMIT_FSIZE, &restricted);
    if (!relimited) { write(6); write(7); }
    const int rerestored = setrlimit(RLIMIT_FSIZE, &original); std::signal(SIGXFSZ, handler);
    QCOMPARE(relimited, 0); QCOMPARE(rerestored, 0); QCOMPARE(errors.size(), 2);
    QVERIFY(errors[1].contains("Cannot save alarm log position"));
  }
#endif
  void liveLogViews_data() {
    QTest::addColumn<bool>("alarm"); QTest::addColumn<bool>("dated");
    QTest::newRow("alarm") << true << false; QTest::newRow("operation") << false << false;
    QTest::newRow("dated-alarm") << true << true; QTest::newRow("dated-operation") << false << true;
  }
  void liveLogViews() {
    QFETCH(bool, alarm); QFETCH(bool, dated);
    QTemporaryDir dir; auto o = options(false); o.noLog = false; o.maxRecords = 2; o.dated = dated;
    o.alarmFile = dir.filePath("alarm"); o.opmodFile = dir.filePath("opmod");
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\nCHANNEL root pv\n"), o, false);
    auto trigger = [&](const QString& name) { for (auto a : w->findChildren<QAction*>()) if (a->text() == name) a->trigger(); };
    auto n = w->document().channels()[0]; auto& e = w->alarmEngine(); e.event(n, {});
    e.event(n, {3, 2, 0, 1, "event-A"}); e.event(n, {4, 1, 0, 1, "event-B"});
    e.modifyMask(n, Log, 1); e.modifyMask(n, Log, 0);
    trigger(alarm ? "Alarm Log File" : "Operation Log File");
    auto dialog = w->findChild<QDialog*>(alarm ? "liveAlarmLog" : "liveOperationLog"); QVERIFY(dialog);
    auto text = dialog->findChild<QPlainTextEdit*>("liveLogText");
    QTRY_VERIFY(text->toPlainText().contains(alarm ? "event-B" : "Modify Mask"));
    if (alarm) {
      e.event(n, {3, 2, 0, 1, "event-C"});
      QTRY_VERIFY(text->toPlainText().contains("event-C"));
      QVERIFY(text->toPlainText().indexOf("event-B") < text->toPlainText().indexOf("event-C"));
    }
    const auto actual = (alarm ? o.alarmFile : o.opmodFile) +
        (dated ? QDate::currentDate().toString(".yyyy-MM-dd") : QString());
    QCOMPARE(dialog->findChild<QLabel*>("liveLogPath")->text(), "File: " + actual);
    QPointer<QDialog> lifetime = dialog; dialog->close(); QTRY_VERIFY(!lifetime);
  }
  void filteredAlarmAcrossMidnight_data() {
    QTest::addColumn<bool>("xml");
    QTest::newRow("text") << false; QTest::newRow("xml") << true;
  }
  void filteredAlarmAcrossMidnight() {
    QFETCH(bool, xml);
    QTemporaryDir dir;
    Options o; o.dated = true; o.xml = xml; o.maxRecords = 0;
    o.alarmFile = dir.filePath("alarm"); o.opmodFile = dir.filePath("opmod");
    const auto yesterday = QDate::currentDate().addDays(-1);
    qint64 clock = QDateTime(yesterday, QTime(23, 59, 58)).toMSecsSinceEpoch();
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$ALARMCOUNTFILTER -1 2\n");
    Engine e(d); e.now = e.monotonicNow = [&] { return clock; }; Logging log(o, "root");
    e.alarmLog = [&](Node* n, const State& state, qint64 time) { log.alarm(n, state, time); };
    auto n = d.channels()[0]; e.event(n, {}); clock += 1000;
    e.event(n, {3, 2, 0, 1, "before-midnight"});
    QCOMPARE(e.state(n).severity, 0);
    clock += 2000; e.tick(); QCOMPARE(e.state(n).severity, 2);
    e.event(n, {0, 0, 0, 1, "after-midnight"});
    LogSearch request; request.path = o.alarmFile;
    request.from = QDateTime(yesterday, QTime(0, 0));
    request.to = QDateTime(yesterday, QTime(23, 59, 59, 999));
    auto result = searchLogs(request);
    QCOMPARE(result.records, 1); QVERIFY(result.text.contains("before-midnight"));
    request.from = request.from.addDays(1); request.to = request.to.addDays(1);
    result = searchLogs(request);
    QCOMPARE(result.records, 1); QVERIFY(result.text.contains("after-midnight"));
    log.operation(n, "current operation");
    QFile op(log.opmodPath()); QVERIFY(op.open(QIODevice::ReadOnly));
    QVERIFY(op.readAll().contains("current operation"));
  }

  void initTestCase() {
    qputenv("XDG_CONFIG_HOME", notificationConfig.path().toUtf8());
    const int port = 45000 + (QCoreApplication::applicationPid() % 3000) * 4;
    suiteEnvironment.set("EPICS_CA_AUTO_ADDR_LIST", "NO");
    suiteEnvironment.set("EPICS_CA_ADDR_LIST", "127.0.0.1:" + QByteArray::number(port));
    suiteEnvironment.set("EPICS_CA_SERVER_PORT", QByteArray::number(port));
    suiteEnvironment.set("EPICS_CA_REPEATER_PORT", QByteArray::number(port + 1));
    suiteEnvironment.set("EPICS_CAS_INTF_ADDR_LIST", "127.0.0.1");
    suiteEnvironment.set("EPICS_CAS_BEACON_ADDR_LIST", "127.0.0.1:" + QByteArray::number(port + 1));
    suiteEnvironment.set("EPICS_PVA_AUTO_ADDR_LIST", "NO");
    suiteEnvironment.set("EPICS_PVA_ADDR_LIST", "127.0.0.1");
    suiteEnvironment.set("EPICS_PVA_SERVER_PORT", QByteArray::number(port + 2));
    suiteEnvironment.set("EPICS_PVA_BROADCAST_PORT", QByteArray::number(port + 3));
    suiteEnvironment.set("EPICS_PVAS_INTF_ADDR_LIST", "127.0.0.1");
    for (const auto& setting : isolatedEpicsSettings(port))
      suiteEnvironment.set(setting.first, setting.second);
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    // Decode audio without the desktop's output route. A remote session can
    // leave PULSE_SERVER naming a vanished socket, and GStreamer then fails
    // before decoding. Set this variable explicitly to test a real sink.
    // It must take the clip's time, as a device does, to be seen playing.
    if (qEnvironmentVariableIsEmpty("QT_GSTREAMER_PLAYBIN_AUDIOSINK"))
      suiteEnvironment.set("QT_GSTREAMER_PLAYBIN_AUDIOSINK", "fakesink sync=true");
#endif
    suiteEnvironment.set("QTALH_TEST_MUTE_SOUND", "1");
    QVERIFY(suiteRepeater.start(EPICS_TEST_BIN, port + 1));
    QCoreApplication::setApplicationName("qtalh-ui-tests-" + QString::number(QCoreApplication::applicationPid()));
    initializeAppearance(qEnvironmentVariable("QTALH_TEST_STYLE"));
  }
#ifdef Q_OS_WIN
  void windowsShellCommand() {
    QTemporaryDir dir;
    const auto path = dir.filePath("command output.txt");
    auto w = std::make_unique<Window>(sample(), options(false), false);
    w->alarmEngine().command("echo qtalh-command>\"" + QDir::toNativeSeparators(path) + "\"");
    QTRY_VERIFY(QFileInfo::exists(path));
    QFile output(path);
    QVERIFY(output.open(QIODevice::ReadOnly));
    QCOMPARE(output.readAll().trimmed(), QByteArray("qtalh-command"));
  }
#endif
#ifndef Q_OS_WIN
  void legacyDisplayCommand_data() {
    QTest::addColumn<QString>("program");
    QTest::newRow("bare") << "medm";
    QTest::newRow("quoted") << "\"medm\"";
    QTest::newRow("absolute") << "'/legacy tools/bin/medm'";
    QTest::newRow("master only") << "MASTER_ONLY medm";
    QTest::newRow("already qt") << "qtedm";
  }
  void legacyDisplayCommand() {
    QFETCH(QString, program);
    QTemporaryDir dir;
    QFile stub(dir.filePath("qtedm"));
    QVERIFY(stub.open(QIODevice::WriteOnly));
    stub.write("#!/bin/sh\nprintf '%s\\n' \"$@\"\n");
    stub.close();
    QVERIFY(stub.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    const QString command = program + " -x -attach 'medm display.adl' > '" +
                            dir.filePath("output") + "'";
    auto d = parseConfig("GROUP NULL root\n$COMMAND " + command);
    auto w = std::make_unique<Window>(d, options(false), false);
    const auto oldPath = qgetenv("PATH");
    qputenv("PATH", dir.path().toLocal8Bit() + ":" + oldPath);
    w->alarmEngine().command(w->document().root->option("COMMAND"));
    qputenv("PATH", oldPath);
    auto output = [&] {
      QFile file(dir.filePath("output"));
      return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    };
    QTRY_COMPARE(output(), QByteArray("-x\n-attach\nmedm display.adl\n"));
    QCOMPARE(w->document().root->option("COMMAND"), command);
  }
  // ALH process.c: with -L only the lock master spawns MASTER_ONLY commands.
  void masterOnlyCommandGating_data() {
    QTest::addColumn<bool>("lockHeld");
    QTest::newRow("master") << false;
    QTest::newRow("slave") << true;
  }
  void masterOnlyCommandGating() {
    QFETCH(bool, lockHeld);
    struct LockHolder : QProcess {
      ~LockHolder() { if (state() != NotRunning) { kill(); waitForFinished(); } }
    } holder;
    QTemporaryDir dir; QVERIFY(dir.isValid());
    auto o = options(false); o.lock = true; o.config = dir.filePath("config");
    if (lockHeld) {
      holder.start("python3", {"-c", "import fcntl,sys; f=open(sys.argv[1],'a+'); "
          "fcntl.lockf(f,fcntl.LOCK_EX); print('locked',flush=True); sys.stdin.read()",
          o.config + ".LOCK"});
      QVERIFY(holder.waitForStarted()); QVERIFY(holder.waitForReadyRead());
      QVERIFY(holder.readAllStandardOutput().contains("locked"));
    }
    auto w = std::make_unique<Window>(sample(), o, false);
    auto status = w->findChild<QLabel*>("executionStatus"); QVERIFY(status);
    QTRY_VERIFY(status->text().endsWith(lockHeld ? "Slave" : "Master"));
    const auto masterOnly = dir.filePath("master-only"), everyone = dir.filePath("everyone");
    w->alarmEngine().command("MASTER_ONLY touch '" + masterOnly + "'");
    w->alarmEngine().command("touch '" + everyone + "'");
    QTRY_VERIFY(QFileInfo::exists(everyone));
    if (lockHeld) {
      QTest::qWait(500);
      QVERIFY(!QFileInfo::exists(masterOnly));
    } else QTRY_VERIFY(QFileInfo::exists(masterOnly));
  }
  // ALH process.c: no related or severity command starts during Stop Logging.
  void stopLoggingSuppressesCommands() {
    QTemporaryDir dir; QVERIFY(dir.isValid());
    auto o = options(false); o.broadcast = true; o.config = dir.filePath("config");
    auto w = std::make_unique<Window>(sample(), o, false);
    const auto before = dir.filePath("before");
    w->alarmEngine().command("touch '" + before + "'");
    QTRY_VERIFY(QFileInfo::exists(before));
    Logging sender(o, "BOOSTER"); QVERIFY(sender.sendBroadcast("maintenance", 1));
    QTRY_VERIFY(([&] {
      for (auto dialog : w->findChildren<QDialog*>())
        if (dialog->windowTitle() == "Broadcast Message")
          for (auto text : dialog->findChildren<QPlainTextEdit*>())
            if (text->toPlainText().contains("WILL  NOT  SAVE ALARM LOG")) return true;
      return false;
    })());
    const auto plain = dir.filePath("plain"), masterOnly = dir.filePath("master-only");
    w->alarmEngine().command("touch '" + plain + "'");
    w->alarmEngine().command("MASTER_ONLY touch '" + masterOnly + "'");
    QTest::qWait(500);
    QVERIFY(!QFileInfo::exists(plain));
    QVERIFY(!QFileInfo::exists(masterOnly));
  }
#endif

  void analyticsWorkflow() {
    qint64 now = 0;
    auto w = std::make_unique<Window>(sample(), options(false), false); w->show();
    auto service = w->alarmAnalytics(); QVERIFY(service);
    service->monotonicNow = [&] { return now; };
    service->utcNow = [&] { return 1700000000000 + now; }; service->reset();
    auto& engine = w->alarmEngine(); const auto nodes = w->document().channels();
    for (auto n : nodes) engine.event(n, {0,0,0,1,"0"});
    for (int i=0;i<5;++i) {
      now += 1000; engine.event(nodes[0], {3,2,2,1,"20"});
      now += 100; engine.acknowledge(nodes[0]);
      now += 100; engine.event(nodes[0], {0,0,0,1,"0"});
    }
    now += 1000; engine.event(nodes[1], {3,2,2,1,"20"});
    engine.shelve(nodes[1],1,"Analytics screenshot", "tester");
    now += 2000;
    for (auto action:w->findChildren<QAction*>()) if(action->text()=="Alarm Analytics...") action->trigger();
    auto dialog=w->findChild<QDialog*>("analyticsDialog"); QVERIFY(dialog);
    auto tabs=dialog->findChild<QTabWidget*>("analyticsTabs"); QCOMPARE(tabs->count(),4);
    auto table=dialog->findChild<QTableView*>("analyticsTable0"); QVERIFY(table);
    QTRY_COMPARE(table->model()->rowCount(),3);
    QCOMPARE(table->model()->index(0,1).data().toString(),QString("5"));
    QCOMPARE(dialog->findChild<QComboBox*>("analyticsRange")->currentIndex(),1);
    // Unsuppressed activity is the default, so masked and shelved channels do not lead.
    QCOMPARE(dialog->findChild<QComboBox*>("analyticsSuppression")->currentIndex(),1);
    // Every title must fit when its column becomes the sort column.
    for (int t = 0; t < 4; ++t) {
      tabs->setCurrentIndex(t); QCoreApplication::processEvents();
      auto data = dialog->findChild<QTableView*>("analyticsTable" + QString::number(t));
      auto header = data->horizontalHeader();
      for (int col = 0; col < data->model()->columnCount(); ++col) {
        data->sortByColumn(col, Qt::DescendingOrder);
        QVERIFY2(data->columnWidth(col) >= header->sectionSizeHint(col),
                 qPrintable(data->model()->headerData(col, Qt::Horizontal).toString()));
      }
      data->sortByColumn(t == 1 ? 3 : 1, Qt::DescendingOrder);
    }
    QDir().mkpath(TEST_OUTPUT);
    for(int t=0;t<4;++t){tabs->setCurrentIndex(t);QCoreApplication::processEvents();
      QVERIFY(dialog->grab().save(QString(TEST_OUTPUT)+"/"+artifactStyle()+"-analytics-"+QString::number(t)+".png"));}
    tabs->setCurrentIndex(0);table->setCurrentIndex(table->model()->index(0,0));
    dialog->findChild<QPushButton*>("analyticsDetails")->click();
    QVERIFY(dialog->findChild<QDialog*>("analyticsChannelDetails"));
    QTemporaryDir dir; auto output=dir.filePath("analytics.csv");
    QTimer::singleShot(0,dialog,[dialog,output] {
      auto file=dialog->findChild<QDialog*>("fileSelectionDialog"); QVERIFY(file);
      if(auto native=qobject_cast<QFileDialog*>(file)){native->selectFile(output);QMetaObject::invokeMethod(native,"accept");}
      else {auto selection=file->findChild<QLineEdit*>("fileSelection"); QVERIFY(selection);selection->setText(output);QMetaObject::invokeMethod(selection,"returnPressed");}
    });
    dialog->findChild<QPushButton*>("analyticsExportTable")->click();
    QFile csv(output);QVERIFY(csv.open(QIODevice::ReadOnly));QVERIFY(csv.readAll().contains("activation_share_percent"));
    auto search=dialog->findChild<QLineEdit*>("analyticsSearch");search->setText("timing");
    now+=1000;QTRY_COMPARE(table->model()->rowCount(),1);
    dialog->findChild<QPushButton*>("analyticsReset")->click();
    now+=1000;QTRY_COMPARE(table->model()->rowCount(),1);
    QCOMPARE(table->model()->index(0,1).data().toString(),QString("0"));
    auto editor=std::make_unique<Window>(sample(),options(true),false);QVERIFY(!editor->alarmAnalytics());
  }
  void analyticsPreservesScrollOnRefresh() {
    QString config = "GROUP NULL scroll\n";
    for (int i = 0; i < 100; ++i) config += QString("CHANNEL scroll pv%1\n").arg(i);
    qint64 now = 0;
    auto w = std::make_unique<Window>(parseConfig(config), options(false), false);
    w->show();
    auto service = w->alarmAnalytics();
    service->monotonicNow = [&] { return now; };
    service->utcNow = [&] { return 1700000000000LL + now; };
    service->reset();
    for (auto channel : w->document().channels()) {
      w->alarmEngine().event(channel, {0, 0, 0, 1, "0"});
      w->alarmEngine().event(channel, {3, 2, 2, 1, "12"});
    }
    for (auto action : w->findChildren<QAction*>())
      if (action->text() == "Alarm Analytics...") action->trigger();
    auto dialog = w->findChild<QDialog*>("analyticsDialog"); QVERIFY(dialog);
    auto tabs = dialog->findChild<QTabWidget*>("analyticsTabs");
    for (int tab = 0; tab < 4; ++tab) {
      tabs->setCurrentIndex(tab);
      auto table = dialog->findChild<QTableView*>("analyticsTable" + QString::number(tab));
      QTRY_COMPARE(table->model()->rowCount(), 100);
      table->setColumnWidth(0, 1000);
      table->setCurrentIndex(table->model()->index(50, 2));
      table->doItemsLayout();
      auto horizontal = table->horizontalScrollBar();
      auto vertical = table->verticalScrollBar();
      QVERIFY(horizontal->maximum() > 0); QVERIFY(vertical->maximum() > 0);
      horizontal->setValue(qMax(1, horizontal->maximum() / 2));
      vertical->setValue(qMax(1, vertical->maximum() / 2));
      const int x = horizontal->value(), y = vertical->value();
      const auto selected = table->currentIndex().data(Qt::UserRole).toString();
      QSignalSpy refreshed(table->model(), &QAbstractItemModel::modelReset);
      for (int round = 0; round < 2; ++round) {
        const int prior = refreshed.count();
        now += 1000;
        QTRY_VERIFY(refreshed.count() > prior);
        QCoreApplication::processEvents();
        QCOMPARE(horizontal->value(), x); QCOMPARE(vertical->value(), y);
        QCOMPARE(table->currentIndex().column(), 2);
        QCOMPARE(table->currentIndex().data(Qt::UserRole).toString(), selected);
        QCOMPARE(table->columnWidth(0), 1000);
      }
    }
  }

  void analyticsLargeDashboard() {
    QString config="GROUP NULL large\n"; for(int i=0;i<10000;++i)config+=QString("CHANNEL large pv%1\n").arg(i);
    auto w=std::make_unique<Window>(parseConfig(config),options(false),false);
    auto& e=w->alarmEngine(); for(auto n:w->document().channels()){e.event(n,{0,0,0,1,"0"});e.event(n,{3,2,2,1,"20"});}
    for(auto action:w->findChildren<QAction*>())if(action->text()=="Alarm Analytics...")action->trigger();
    auto dialog=w->findChild<QDialog*>("analyticsDialog");QVERIFY(dialog);
    auto table=dialog->findChild<QTableView*>("analyticsTable0");QElapsedTimer time;time.start();
    QTRY_COMPARE_WITH_TIMEOUT(table->model()->rowCount(),10000,10000);
    qInfo()<<"10,000-channel analytics dashboard first result, ms:"<<time.elapsed();
    QElapsedTimer reaction;reaction.start();table->setCurrentIndex(table->model()->index(9999,0));QCoreApplication::processEvents();
    QVERIFY(reaction.elapsed()<1000);
  }

  void configuredNotificationHints() {
    QTemporaryDir dir;
    for (bool withSubscription : {false, true}) {
      const QString text = "GROUP NULL root\n$NOTIFY_WEBHOOK hook http://127.0.0.1:1/x\n" +
          QString(withSubscription ? "$NOTIFY MAJOR hook\n" : "") + "CHANNEL root pv\n";
      auto document = parseConfig(text);
      document.filename = dir.filePath(withSubscription ? "rule.alh" : "destination.alh");
      auto w = std::make_unique<Window>(std::move(document), options(false), false);
      w->findChild<QAction*>("Notifications...")->trigger();
      auto dialog = w->findChild<QDialog*>("notificationsDialog"); QVERIFY(dialog);
      auto destinations = dialog->findChild<QListWidget*>("notificationDestinations");
      QVERIFY(destinations);
      bool found = false;
      for (int i = 0; i < destinations->count(); ++i)
        found |= destinations->item(i)->text().contains("hook (webhook) [configuration file]");
      QVERIFY(found);
      for (auto name : {"notificationSetupHint", "notificationDestinationHint"}) {
        auto hint = dialog->findChild<QLabel*>(name); QVERIFY(hint);
        QVERIFY(hint->text().contains("read-only"));
        QVERIFY(hint->text().contains("personal", Qt::CaseInsensitive));
        QVERIFY(!hint->text().startsWith("Add a destination first"));
      }
      if (withSubscription) {
        // A personal destination changes only the in-memory draft here; it is
        // not saved to the user's notification settings.
        const int before = destinations->count();
        QTimer::singleShot(0, dialog, [dialog] {
          auto editor = dialog->findChild<QDialog*>("notificationDestinationEditor");
          QVERIFY(editor);
          editor->findChild<QLineEdit*>("destinationName")->setText("Personal test");
          editor->findChild<QComboBox*>()->setCurrentText("webhook");
          editor->findChild<QLineEdit*>("webhookUrl")->setText("http://127.0.0.1:1/test");
          editor->accept();
        });
        dialog->findChild<QPushButton*>("addNotificationDestination")->click();
        QCOMPARE(destinations->count(), before + 1);
        QVERIFY(!dialog->findChild<QLabel*>("notificationSetupHint")->text().contains("first add"));
      }
    }
  }

  void notificationFirstRun() {
    NotificationStore store; store.load(); store.save(NotificationSettings{});
    QTemporaryDir dir;
    auto document = sample(); document.filename = dir.filePath("alarms.alh");
    auto w = std::make_unique<Window>(std::move(document), options(false), false);
    for (auto action : w->findChildren<QAction*>())
      if (action->text() == "Notifications...") action->trigger();
    auto dialog = w->findChild<QDialog*>("notificationsDialog"); QVERIFY(dialog);
    auto tabs = dialog->findChild<QTabWidget*>();
    QCOMPARE(tabs->tabText(0), QString("Destinations"));
    QCOMPARE(tabs->currentIndex(), 0);
    tabs->setCurrentIndex(1);
    auto add = dialog->findChild<QPushButton*>("addNotificationSubscription");
    // Cancelling the prerequisite leaves no partial destination or subscription.
    QTimer::singleShot(0, dialog, [dialog] {
      auto editor = dialog->findChild<QDialog*>("notificationDestinationEditor");
      QVERIFY(editor); editor->reject();
    });
    add->click();
    QCOMPARE(dialog->findChild<QListWidget*>("notificationDestinations")->count(), 0);
    QTimer::singleShot(0, dialog, [dialog] {
      auto editor = dialog->findChild<QDialog*>("notificationDestinationEditor");
      QVERIFY(editor);
      editor->findChild<QLineEdit*>("destinationName")->setText("Operators");
      editor->findChild<QComboBox*>()->setCurrentText("webhook");
      editor->findChild<QLineEdit*>("webhookUrl")->setText("http://127.0.0.1:1/test");
      QTimer::singleShot(0, dialog, [dialog] {
        auto subscription = dialog->findChild<QDialog*>("notificationSubscriptionEditor");
        QVERIFY(subscription); subscription->reject();
      });
      editor->accept();
    });
    add->click();
    QCOMPARE(dialog->findChild<QListWidget*>("notificationDestinations")->count(), 1);
    QCOMPARE(dialog->findChild<QListWidget*>("notificationSubscriptions")->count(), 0);
    QVERIFY(!dialog->findChild<QLabel*>("notificationSetupHint")->text().contains("first"));
    dialog->findChild<QPushButton*>("saveNotifications")->click();
    QCOMPARE(store.load().destinations.size(), 1);
    store.save(NotificationSettings{});
  }

  void notificationWorkflow() {
    QTemporaryDir dir;
    auto document = sample(); document.filename = dir.filePath("alarms.alh");
    NotificationSettings settings;
    NotificationDestination destination;
    destination.id = "ops"; destination.name = "Operators";
    destination.kind = "webhook"; destination.url = "http://127.0.0.1:1/test";
    settings.destinations << destination;
    NotificationSubscription subscription;
    subscription.id = "rule"; subscription.name = "Power supply alarms";
    subscription.configuration = notificationConfiguration(document.filename);
    subscription.wildcard = "test:power";
    subscription.stages = {{"initial", 60, {"ops"}}, {"escalate", 600, {"ops"}}};
    settings.subscriptions << subscription;
    NotificationStore store; store.load(); store.save(settings);
    auto open = [](Window* w) {
      for (auto action : w->findChildren<QAction*>())
        if (action->text() == "Notifications...") action->trigger();
      return w->findChild<QDialog*>("notificationsDialog");
    };
    auto w = std::make_unique<Window>(std::move(document), options(false), false);
    w->show();
    auto dialog = open(w.get()); QVERIFY(dialog);
    auto enable = dialog->findChild<QCheckBox*>("notificationsEnabled");
    QVERIFY(enable); QVERIFY(!enable->isChecked());
    auto notificationIndicator = w->findChild<QLabel*>("notificationsEnabledStatus");
    QVERIFY(notificationIndicator); QVERIFY(!notificationIndicator->isHidden());
    QCOMPARE(notificationIndicator->text(), QString("Notifications Enabled: NO"));
    auto footer = w->findChild<QWidget*>("statusFooter"); QVERIFY(footer);
    QTRY_VERIFY(footer->rect().contains(QRect(notificationIndicator->mapTo(footer, QPoint()),
                                            notificationIndicator->size())));
    QWidget* compact = nullptr;
    for (auto widget : QApplication::topLevelWidgets())
      if (widget->objectName() == "runtimeWindow") compact = widget;
    QVERIFY(compact);
    auto compactIndicator = compact->findChild<QLabel*>("runtimeNotificationsEnabledStatus");
    QVERIFY(compactIndicator); QVERIFY(!compactIndicator->isHidden());
    QCOMPARE(compactIndicator->text(), QString("Notifications: OFF"));
    // Every appearance, including classic's fixed-size window, grows to show it.
    compact->show();
    QTRY_VERIFY(compact->rect().contains(QRect(compactIndicator->mapTo(compact, QPoint()),
                                               compactIndicator->sizeHint())));
    auto rules = dialog->findChild<QListWidget*>("notificationSubscriptions");
    auto destinations = dialog->findChild<QListWidget*>("notificationDestinations");
    QCOMPARE(rules->count(), 1); QCOMPARE(destinations->count(), 1);
    rules->setCurrentRow(0);
    QTimer::singleShot(0, dialog, [dialog] {
      auto editor = dialog->findChild<QDialog*>("notificationSubscriptionEditor");
      QVERIFY(editor);
      QCOMPARE(editor->findChild<QLabel*>("subscriptionMatchCount")->text(),
               QString("Matches 1 channels in this configuration"));
      QDir().mkpath(TEST_OUTPUT);
      QVERIFY(editor->grab().save(QString(TEST_OUTPUT) +
          "/" + artifactStyle() + "-notification-subscription.png"));
      editor->findChild<QLineEdit*>("subscriptionName")->setText("Updated subscription");
      editor->accept();
    });
    auto page = dialog->findChild<QTabWidget*>()->currentWidget();
    QVERIFY(page->isAncestorOf(rules));
    for (auto button : page->findChildren<QPushButton*>())
      if (button->text() == "Edit") button->click();
    QVERIFY(!dialog->findChild<QPushButton*>("testNotification")->isEnabled());
    dialog->findChild<QPushButton*>("saveNotifications")->click();
    QCOMPARE(store.load().subscriptions.first().name, QString("Updated subscription"));
    enable->setChecked(true);
    QTRY_COMPARE(notificationIndicator->text(), QString("Notifications Enabled: YES"));
    QTRY_COMPARE(compactIndicator->text(), QString("Notifications: ON"));
    compact->show();
    w->close();
    QVERIFY(w->isHidden());
    QVERIFY(compactIndicator->isVisible());
    QCOMPARE(compactIndicator->text(), QString("Notifications: ON"));
    w->show(); dialog->show();
    enable->setChecked(false);
    QTRY_COMPARE(notificationIndicator->text(), QString("Notifications Enabled: NO"));
    QTRY_COMPARE(compactIndicator->text(), QString("Notifications: OFF"));
    enable->setChecked(true);
    QTest::qWait(550);
    QVERIFY(dialog->findChild<QLabel*>("notificationStatus")->text().contains("enabled"));
    QDir().mkpath(TEST_OUTPUT);
    QVERIFY(dialog->grab().save(QString(TEST_OUTPUT) +
        "/" + artifactStyle() + "-notifications.png"));
    auto freshDocument = sample(); freshDocument.filename = dir.filePath("alarms.alh");
    auto fresh = std::make_unique<Window>(std::move(freshDocument), options(false), false);
    auto freshDialog = open(fresh.get()); QVERIFY(freshDialog);
    QVERIFY(!freshDialog->findChild<QCheckBox*>("notificationsEnabled")->isChecked());
    auto unrelatedDocument = sample(); unrelatedDocument.filename = dir.filePath("other.alh");
    auto unrelated = std::make_unique<Window>(std::move(unrelatedDocument), options(false), false);
    QVERIFY(unrelated->findChild<QLabel*>("notificationsEnabledStatus")->isHidden());
    store.save(NotificationSettings{});
    dialog->findChild<QPushButton*>("reloadNotifications")->click();
    QTRY_VERIFY(notificationIndicator->isHidden());
    QTRY_VERIFY(compactIndicator->isHidden());
  }
  void notificationsOptionStartsEnabled() {
    QTemporaryDir dir;
    NotificationSettings settings;
    NotificationDestination destination;
    destination.id = "ops"; destination.name = "Operators";
    destination.kind = "webhook"; destination.url = "http://127.0.0.1:1/test";
    settings.destinations << destination;
    NotificationSubscription subscription;
    subscription.id = "rule"; subscription.name = "Startup";
    subscription.configuration = notificationConfiguration(dir.filePath("alarms.alh"));
    subscription.stages = {{"initial", 60, {"ops"}}};
    settings.subscriptions << subscription;
    NotificationStore store; store.load(); store.save(settings);
    auto restore = qScopeGuard([&] { store.save(NotificationSettings{}); });
    for (bool option : {false, true}) {
      auto document = sample(); document.filename = dir.filePath("alarms.alh");
      auto o = options(false); o.notifications = option;
      auto w = std::make_unique<Window>(std::move(document), o, false);
      auto status = w->findChild<QLabel*>("notificationsEnabledStatus"); QVERIFY(status);
      QTRY_VERIFY(!status->isHidden());
      QCOMPARE(status->text(), QString("Notifications Enabled: %1").arg(option ? "YES" : "NO"));
    }
  }
  void configurationNotificationsAreReadOnly() {
    QTemporaryDir dir;
    const QString text = "GROUP NULL root\n$NOTIFY_WEBHOOK hook http://127.0.0.1:1/x\n"
                         "GROUP root section\n$NOTIFY MAJOR hook\nCHANNEL section pv\n";
    auto document = parseConfig(text); document.filename = dir.filePath("alarms.alh");
    NotificationStore store; store.load(); store.save(NotificationSettings{});
    auto restore = qScopeGuard([&] { NotificationStore reset; reset.load(); reset.save(NotificationSettings{}); });
    auto w = std::make_unique<Window>(std::move(document), options(false), false);
    w->show();
    // A subscription from the file alone shows the runtime's notification state.
    auto status = w->findChild<QLabel*>("notificationsEnabledStatus"); QVERIFY(status);
    QTRY_VERIFY(!status->isHidden());
    QCOMPARE(status->text(), QString("Notifications Enabled: NO"));
    for (auto action : w->findChildren<QAction*>())
      if (action->text() == "Notifications...") action->trigger();
    auto dialog = w->findChild<QDialog*>("notificationsDialog"); QVERIFY(dialog);
    auto rules = dialog->findChild<QListWidget*>("notificationSubscriptions");
    auto destinations = dialog->findChild<QListWidget*>("notificationDestinations");
    QCOMPARE(rules->count(), 1);
    QCOMPARE(rules->item(0)->text(), QString("section — 1 stages [configuration file]"));
    QCOMPARE(destinations->count(), 1);
    QCOMPARE(destinations->item(0)->text(), QString("hook (webhook) [configuration file]"));
    rules->setCurrentRow(0); destinations->setCurrentRow(0);
    for (auto name : {"editNotificationSubscription", "removeNotificationSubscription",
                      "editNotificationDestination", "removeNotificationDestination"}) {
      auto button = dialog->findChild<QPushButton*>(name); QVERIFY2(button, name);
      QVERIFY2(!button->isEnabled(), name);
      button->click(); // Refused even if invoked.
    }
    QCOMPARE(rules->count(), 1); QCOMPARE(destinations->count(), 1);
    // Saving writes personal settings only.
    dialog->findChild<QPushButton*>("saveNotifications")->click();
    QFile saved(NotificationStore().path()); QVERIFY(saved.open(QIODevice::ReadOnly));
    QVERIFY(!saved.readAll().contains("file:"));
    QCOMPARE(rules->count(), 1);
    // The editor's Properties form has no notification fields, but keeps the directives.
    auto editor = std::make_unique<Window>(parseConfig(text), options(true), false);
    auto tree = editor->findChild<QTreeView*>("alarmTree");
    tree->expand(tree->model()->index(0, 0));
    tree->setCurrentIndex(tree->model()->index(0, 2, tree->model()->index(0, 0)));
    for (auto action : editor->findChildren<QAction*>())
      if (action->text() == "Properties Window") action->trigger();
    auto properties = editor->findChild<QDialog*>("propertiesDialog"); QVERIFY(properties);
    properties->findChild<QLineEdit*>("propertyALIAS")->setText("Section alias");
    properties->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Apply)->click();
    const auto written = writeConfig(editor->document());
    QVERIFY(written.contains("$ALIAS Section alias"));
    QVERIFY(written.contains("$NOTIFY MAJOR hook"));
    QVERIFY(written.contains("$NOTIFY_WEBHOOK hook http://127.0.0.1:1/x"));
  }
  void notificationsUnavailableInEditor() {
    auto w = std::make_unique<Window>(sample(), options(true), false);
    QVERIFY(w->findChild<QLabel*>("notificationsEnabledStatus")->isHidden());
    for (auto action : w->findChildren<QAction*>())
      QVERIFY(action->text() != "Notifications...");
  }
  void placeholdersInNamesAreLiteral() {
    qint64 now = 0;
    QTemporaryDir dir;
    auto document = parseConfig("GROUP NULL top%3\nCHANNEL top%3 pv%2\n");
    document.filename = dir.filePath("alarms.alh");
    NotificationSettings settings;
    NotificationDestination destination;
    destination.id = "ops"; destination.name = "Operators";
    destination.kind = "webhook"; destination.url = "http://127.0.0.1:1/test";
    settings.destinations << destination;
    NotificationSubscription subscription;
    subscription.id = "rule"; subscription.name = "Pumps%1";
    subscription.configuration = notificationConfiguration(document.filename);
    subscription.stages = {{"initial", 60, {"ops"}}, {"escalate", 600, {"ops"}}};
    settings.subscriptions << subscription;
    NotificationStore store; store.load(); store.save(settings);
    auto w = std::make_unique<Window>(std::move(document), options(false), false);
    w->show();
    for (auto action : w->findChildren<QAction*>())
      if (action->text() == "Notifications...") action->trigger();
    auto notifications = w->findChild<QDialog*>("notificationsDialog"); QVERIFY(notifications);
    auto rules = notifications->findChild<QListWidget*>("notificationSubscriptions");
    const auto rule = rules->count() == 1 ? rules->item(0)->text() : QString();
    store.save(NotificationSettings{});
    QCOMPARE(rule, QString("Pumps%1 — 2 stages"));
    auto service = w->alarmAnalytics(); QVERIFY(service);
    service->monotonicNow = [&] { return now; };
    service->utcNow = [&] { return 1700000000000 + now; }; service->reset();
    auto channel = w->document().channels()[0];
    w->alarmEngine().event(channel, {0, 0, 0, 1, "0"});
    now += 1000; w->alarmEngine().event(channel, {3, 2, 2, 1, "20"});
    now += 1000;
    for (auto action : w->findChildren<QAction*>())
      if (action->text() == "Alarm Analytics...") action->trigger();
    auto dialog = w->findChild<QDialog*>("analyticsDialog"); QVERIFY(dialog);
    auto table = dialog->findChild<QTableView*>("analyticsTable0");
    QTRY_COMPARE(table->model()->rowCount(), 1);
    table->setCurrentIndex(table->model()->index(0, 0));
    dialog->findChild<QPushButton*>("analyticsDetails")->click();
    auto details = dialog->findChild<QDialog*>("analyticsChannelDetails"); QVERIFY(details);
    auto text = details->findChild<QPlainTextEdit*>()->toPlainText();
    QVERIFY2(text.contains("top%3") && text.contains("\nPV: pv%2\n") &&
             text.contains("\nActivations: 1\n"), qPrintable(text));
  }

  void shelvingHiddenUnlessEnabled() {
    // Without USE_SHELVING=1 neither the menus nor the context menu offer shelving.
    const auto config = parseConfig("GROUP NULL root\nCHANNEL root one\n");
    auto o = options(false);
    o.shelving = false;
    auto w = std::make_unique<Window>(config, o, false);
    w->show();
    auto texts = [](QWidget* window) {
      QStringList result;
      for (auto action : window->findChildren<QAction*>()) result << action->text();
      return result;
    };
    const QStringList shelving{"Shelve Alarms...", "Unshelve Alarms", "Shelved Alarms..."};
    for (const auto& name : shelving) QVERIFY2(!texts(w.get()).contains(name), qPrintable(name));
    QVERIFY(texts(w.get()).contains("NoAck for One Hour..."));
    auto contents = w->findChild<QTreeView*>("groupContents");
    QCoreApplication::processEvents();
    const auto point = contents->visualRect(contents->model()->index(0, 2)).center();
    QContextMenuEvent context(QContextMenuEvent::Mouse, point, contents->viewport()->mapToGlobal(point));
    QApplication::sendEvent(contents->viewport(), &context);
    auto menu = contents->findChild<QMenu*>("alarmContextMenu"); QVERIFY(menu);
    QVERIFY(!menu->findChild<QAction*>("shelveContextTarget"));
    QCOMPARE(menu->actions().size(), 1);
    menu->close();
    // With it, they are offered.
    auto enabled = std::make_unique<Window>(config, options(false), false);
    for (const auto& name : shelving) QVERIFY2(texts(enabled.get()).contains(name), qPrintable(name));
  }
  void shelvingContextMenu() {
    auto w = std::make_unique<Window>(parseConfig(
        "GROUP NULL root\nCHANNEL root one\nCHANNEL root two\n"
        "GROUP root section\nCHANNEL section three\nCHANNEL section four\n"), options(false), false);
    w->show();
    auto& engine = w->alarmEngine();
    const auto channels = w->document().channels();
    for (auto n : channels) engine.event(n, {3, 2, 2, 1, "12"});
    auto tree = w->findChild<QTreeView*>("alarmTree");
    auto contents = w->findChild<QTreeView*>("groupContents");
    QCoreApplication::processEvents();
    auto openMenu = [](QTreeView* view, const QModelIndex& index) {
      const auto point = view->visualRect(index).center();
      QTest::mouseClick(view->viewport(), Qt::RightButton, Qt::NoModifier, point);
      QContextMenuEvent context(QContextMenuEvent::Mouse, point, view->viewport()->mapToGlobal(point));
      QApplication::sendEvent(view->viewport(), &context);
      return view->findChild<QMenu*>("alarmContextMenu");
    };
    contents->setCurrentIndex(contents->model()->index(2, 2));
    // Right-clicking even the acknowledgement cell must not acknowledge the alarm.
    auto menu = openMenu(contents, contents->model()->index(1, 0)); QVERIFY(menu);
    QCOMPARE(engine.state(channels[0]).unack, 2);
    auto action = menu->findChild<QAction*>("shelveContextTarget"); QVERIFY(action);
    QCOMPARE(action->text(), QString("Shelve this channel..."));
    QCOMPARE(menu->actions().size(), 2);
    auto detailsAction = menu->actions()[1];
    QCOMPARE(detailsAction->text(), QString("Alarm Handler Properties..."));
    detailsAction->trigger();
    auto properties = w->findChild<QDialog*>("propertiesDialog"); QVERIFY(properties);
    QCOMPARE(properties->windowTitle(), QString("Alarm Handler Properties"));
    QCOMPARE(properties->findChild<QLineEdit*>("propertyNAME")->text(), QString("one"));
    properties->close();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    menu = openMenu(contents, contents->model()->index(1, 0)); QVERIFY(menu);
    menu->findChild<QAction*>("shelveContextTarget")->trigger(); menu->close();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QPointer<QDialog> first = w->findChild<QDialog*>("shelveDialog"); QVERIFY(first);
    QCOMPARE(first->findChild<QLabel*>("shelfTarget")->text(), QString("/root/one"));
    contents->setCurrentIndex(contents->model()->index(2, 2));
    QCOMPARE(first->findChild<QLabel*>("shelfTarget")->text(), QString("/root/one"));
    menu = openMenu(contents, contents->model()->index(2, 2)); QVERIFY(menu);
    menu->findChild<QAction*>("shelveContextTarget")->trigger(); menu->close();
    QVERIFY(!first || !first->isEnabled());
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    auto dialog = w->findChild<QDialog*>("shelveDialog"); QVERIFY(dialog);
    QCOMPARE(dialog->findChild<QLabel*>("shelfTarget")->text(), QString("/root/two"));
    dialog->findChild<QLineEdit*>("shelfUsername")->setText("ui_tester");
    dialog->findChild<QLineEdit*>("shelfReason")->setText("Right-click channel");
    dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->click();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QCOMPARE(engine.state(channels[0]).shelf.until, qint64(0));
    QVERIFY(engine.state(channels[1]).shelf.until > engine.now());
    menu = openMenu(contents, contents->model()->index(0, 2)); QVERIFY(menu);
    action = menu->findChild<QAction*>("shelveContextTarget");
    QCOMPARE(action->text(), QString("Shelve this group..."));
    menu->actions()[1]->trigger();
    properties = w->findChild<QDialog*>("propertiesDialog"); QVERIFY(properties);
    QCOMPARE(properties->findChild<QLineEdit*>("propertyNAME")->text(), QString("section"));
    properties->close();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QTest::mouseClick(tree->viewport(), Qt::LeftButton, Qt::NoModifier,
                      tree->visualRect(tree->model()->index(0, 2)).center());
    menu = openMenu(contents, contents->model()->index(0, 2)); QVERIFY(menu);
    menu->findChild<QAction*>("shelveContextTarget")->trigger(); menu->close();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    dialog = w->findChild<QDialog*>("shelveDialog"); QVERIFY(dialog);
    QCOMPARE(dialog->findChild<QLabel*>("shelfTarget")->text(), QString("/root/section"));
    QVERIFY(dialog->findChild<QLabel*>("shelfScope")->text().contains("2 channels"));
    dialog->findChild<QLineEdit*>("shelfUsername")->setText("ui_tester");
    dialog->findChild<QLineEdit*>("shelfReason")->setText("Right-click group");
    dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->click();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    for (int i : {2, 3}) QVERIFY(engine.state(channels[i]).shelf.until > engine.now());
    QCOMPARE(engine.state(channels[0]).shelf.until, qint64(0));
    menu = openMenu(tree, tree->model()->index(0, 2)); QVERIFY(menu);
    QPointer<QAction> stale = menu->findChild<QAction*>("shelveContextTarget");
    QPointer<QAction> staleProperties = menu->findChild<QAction*>("propertiesContextTarget");
    static_cast<AlarmModel*>(tree->model())->reset(&w->document(), &engine);
    if (stale) stale->trigger();
    if (staleProperties) staleProperties->trigger();
    QVERIFY(!w->findChild<QDialog*>("shelveDialog"));
    QVERIFY(!w->findChild<QDialog*>("propertiesDialog"));
    auto editor = std::make_unique<Window>(sample(), options(true), false);
    QVERIFY(editor->findChild<QTreeView*>("alarmTree")->contextMenuPolicy() != Qt::CustomContextMenu);
  }

  void shelvingDialogExplainsNotifications() {
    // Shelving suppresses and cancels personal notifications, not just display and sound.
    auto w = std::make_unique<Window>(sample(), options(false), false);
    for (auto action : w->findChildren<QAction*>())
      if (action->text() == "Shelve Alarms...") action->trigger();
    auto dialog = w->findChild<QDialog*>("shelveDialog"); QVERIFY(dialog);
    QString text;
    for (auto label : dialog->findChildren<QLabel*>()) text += label->text() + '\n';
    QVERIFY2(text.contains("personal notifications"), qPrintable(text));
    QVERIFY2(!text.contains("display and sound only"), qPrintable(text));
  }
  void shelvingCustomUnits_data() {
    QTest::addColumn<QString>("choice");
    QTest::addColumn<int>("amount");
    QTest::addColumn<int>("minutes");
    QTest::newRow("minutes") << "Custom minutes" << 90 << 90;
    QTest::newRow("hours") << "Custom hours" << 36 << 2160;
    QTest::newRow("days") << "Custom days" << 2 << 2880;
    QTest::newRow("maximum-days") << "Custom days" << 365 << 525600;
  }
  void shelvingCustomUnits() {
    QFETCH(QString, choice); QFETCH(int, amount); QFETCH(int, minutes);
    auto w = std::make_unique<Window>(sample(), options(false), false);
    auto& engine = w->alarmEngine();
    const qint64 now = 1700000000000LL; engine.now = engine.monotonicNow = [=] { return now; };
    for (auto action : w->findChildren<QAction*>())
      if (action->text() == "Shelve Alarms...") action->trigger();
    auto dialog = w->findChild<QDialog*>("shelveDialog"); QVERIFY(dialog);
    auto duration = dialog->findChild<QComboBox*>("shelfDuration");
    auto custom = dialog->findChild<QSpinBox*>("shelfCustomMinutes");
    duration->setCurrentText(choice);
    QVERIFY(custom->isEnabled());
    custom->setValue(amount);
    if (choice == "Custom hours") {
      duration->setCurrentText("Custom minutes"); QCOMPARE(custom->value(), minutes);
      duration->setCurrentText(choice); QCOMPARE(custom->value(), amount);
    }
    dialog->findChild<QLineEdit*>("shelfUsername")->setText("ui_tester");
    dialog->findChild<QLineEdit*>("shelfReason")->setText("Custom duration");
    dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->click();
    for (auto n : w->document().channels())
      QCOMPARE(engine.state(n).shelf.until, now + qint64(minutes) * 60000);
    auto shelfList = [&] {
      for (auto action : w->findChildren<QAction*>())
        if (action->text() == "Shelved Alarms...") action->trigger();
      return w->findChild<QDialog*>("shelvedAlarmsDialog");
    }();
    QVERIFY(shelfList);
    auto table = shelfList->findChild<QTableWidget*>("shelvedAlarmsTable");
    QCOMPARE(table->rowCount(), w->document().channels().size());
  }
  void shelvingUntilDateTime() {
    auto w = std::make_unique<Window>(sample(), options(false), false);
    auto& engine = w->alarmEngine();
    const qint64 now = QDateTime(QDate(2026, 10, 23), QTime(14, 37, 25)).toMSecsSinceEpoch();
    engine.now = engine.monotonicNow = [=] { return now; };
    for (auto action : w->findChildren<QAction*>())
      if (action->text() == "Shelve Alarms...") action->trigger();
    auto dialog = w->findChild<QDialog*>("shelveDialog"); QVERIFY(dialog);
    auto duration = dialog->findChild<QComboBox*>("shelfDuration");
    auto custom = dialog->findChild<QSpinBox*>("shelfCustomMinutes");
    auto until = dialog->findChild<QDateTimeEdit*>("shelfUntil"); QVERIFY(until);
    QVERIFY(!until->isEnabled());
    duration->setCurrentText("Until date and time");
    QVERIFY(until->isEnabled()); QVERIFY(!custom->isEnabled());
    if (!legacyAppearance()) { QVERIFY(!until->isHidden()); QVERIFY(custom->isHidden()); }
    QCOMPARE(until->maximumDateTime(), QDateTime::fromMSecsSinceEpoch(now).addDays(365));
    QVERIFY(until->dateTime() > QDateTime::fromMSecsSinceEpoch(now));
    // The end of a run: the deadline is exact rather than a rounded duration.
    const QDateTime deadline(QDate(2026, 10, 27), QTime(8, 0));
    until->setDateTime(deadline);
    dialog->findChild<QLineEdit*>("shelfUsername")->setText("ui_tester");
    dialog->findChild<QLineEdit*>("shelfReason")->setText("Until the end of the run");
    dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->click();
    const auto channels = w->document().channels();
    for (auto n : channels) QCOMPARE(engine.state(n).shelf.until, deadline.toMSecsSinceEpoch());
    // The engine keeps the 1-minute to 365-day bounds for deadlines too.
    auto rejected = [&](qint64 until) {
      try { engine.shelveUntil(channels[0], until, "bounds", "tester", true); }
      catch (const ParseError&) { return true; }
      return false;
    };
    QVERIFY(rejected(now + 30000));
    QVERIFY(rejected(now - 60000));
    QVERIFY(rejected(now + 366LL * 86400000));
    QCOMPARE(engine.shelveUntil(channels[0], now + 365LL * 86400000, "maximum", "tester", true), 1);
    QCOMPARE(engine.state(channels[0]).shelf.until, now + 365LL * 86400000);
  }
  void shelvingHelpMatchesDialog() {
    // The embedded Timed shelving topic must state the limits and fields the dialog enforces.
    auto w = std::make_unique<Window>(sample(), options(false), false);
    for (auto action : w->findChildren<QAction*>())
      if (action->text() == "Shelve Alarms...") action->trigger();
    auto dialog = w->findChild<QDialog*>("shelveDialog"); QVERIFY(dialog);
    dialog->findChild<QComboBox*>("shelfDuration")->setCurrentText("Custom days");
    const int days = dialog->findChild<QSpinBox*>("shelfCustomMinutes")->maximum();
    QCOMPARE(days, Engine::MaximumShelfMinutes / 1440);
    dialog->findChild<QLineEdit*>("shelfReason")->setText("Reason only");
    QVERIFY(!dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->isEnabled());
    auto help = showHelp(w.get(), "timed-shelving");
    const auto text = help->findChild<QTextBrowser*>("helpBrowser")->toPlainText().simplified();
    QVERIFY(text.contains(QString("up to %1 days").arg(days)));
    QVERIFY(text.contains("Enter your Username"));
    QVERIFY(!text.contains("1 to 1,440"));
    help->close();
  }

  void shelvingWorkflow() {
    auto w = std::make_unique<Window>(sample(), options(false), false);
    w->show();
    auto& e = w->alarmEngine();
    const qint64 startTime = QDateTime(QDate(2026, 9, 11), QTime(12, 0)).toMSecsSinceEpoch();
    qint64 time = startTime; e.now = e.monotonicNow = [&] { return time; };
    const auto channels = w->document().channels();
    for (auto n : channels) e.event(n, {3, 2, 2, 1, "99"});
    e.shelve(channels[0], 15, "Individual maintenance", "tester");
    QAction *shelve = nullptr, *list = nullptr;
    for (auto a : w->findChildren<QAction*>()) {
      if (a->text() == "Shelve Alarms...") shelve = a;
      if (a->text() == "Shelved Alarms...") list = a;
    }
    QVERIFY(shelve && list); shelve->trigger();
    auto dialog = w->findChild<QDialog*>("shelveDialog"); QVERIFY(dialog);
    auto reason = dialog->findChild<QLineEdit*>("shelfReason");
    auto username = dialog->findChild<QLineEdit*>("shelfUsername");
    QVERIFY(username); QVERIFY(username->text().isEmpty());
    auto duration = dialog->findChild<QComboBox*>("shelfDuration");
    auto custom = dialog->findChild<QSpinBox*>("shelfCustomMinutes");
    auto apply = dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok);
    QVERIFY(!apply->isEnabled()); QCOMPARE(duration->currentData().toInt(), 60);
    QVERIFY(dialog->findChild<QLabel*>("shelfScope")->text().contains("2 channels"));
    reason->setText("  "); QVERIFY(!apply->isEnabled());
    reason->setText("Vacuum maintenance"); QVERIFY(!apply->isEnabled());
    username->setText("  "); QVERIFY(!apply->isEnabled());
    username->setText("two names"); QVERIFY(!apply->isEnabled());
    username->setText("  operator_one  "); QVERIFY(apply->isEnabled());
    duration->setCurrentIndex(5); QVERIFY(custom->isEnabled()); custom->setValue(2);
    auto tree = w->findChild<QTreeView*>("alarmTree");
    tree->setCurrentIndex(tree->model()->index(0, 0, tree->model()->index(0, 0)));
    QCOMPARE(dialog->findChild<QLabel*>("shelfTarget")->text(), QString("/BOOSTER"));
    const auto name = "/" + artifactStyle();
    QDir().mkpath(QString(TEST_OUTPUT));
    QVERIFY(dialog->grab().save(QString(TEST_OUTPUT) + name + "-shelve-dialog.png"));
    apply->click(); QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QCOMPARE(e.presentation(w->document().root.get()).shelved, 3);
    QCOMPARE(e.state(channels[0]).shelf.until, startTime + 900000);
    QCOMPARE(e.state(channels[1]).shelf.until, startTime + 120000);
    QVERIFY(w->findChild<QLabel*>("shelvedCount")->text().contains("Shelved: 3"));
    QVERIFY(w->grab().save(QString(TEST_OUTPUT) + name + "-shelved-main.png"));
    list->trigger();
    auto browser = w->findChild<QDialog*>("shelvedAlarmsDialog"); QVERIFY(browser);
    auto table = browser->findChild<QTableWidget*>("shelvedAlarmsTable");
    QCOMPARE(table->rowCount(), 3);
    QCOMPARE(table->item(0, 0)->text(), QString("/BOOSTER/Power_Supplies/test:power"));
    QCOMPARE(table->item(0, 5)->text(), QString("Individual maintenance"));
    QCOMPARE(table->item(0, 7)->text(), QString("tester"));
    QCOMPARE(e.state(channels[1]).shelf.username, QString("operator_one"));
    QVERIFY(browser->grab().save(QString(TEST_OUTPUT) + name + "-shelved-list.png"));
    table->selectRow(0); browser->findChild<QPushButton*>("changeShelf")->click();
    dialog = w->findChild<QDialog*>("shelveDialog"); QVERIFY(dialog);
    QCOMPARE(dialog->findChild<QLineEdit*>("shelfReason")->text(), QString("Individual maintenance"));
    QVERIFY(dialog->findChild<QLineEdit*>("shelfUsername")->text().isEmpty());
    QVERIFY(!dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->isEnabled());
    dialog->findChild<QLineEdit*>("shelfUsername")->setText("ui_tester");
    dialog->findChild<QLineEdit*>("shelfReason")->setText("Extended maintenance");
    dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->click();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QCOMPARE(e.state(channels[0]).shelf.until, startTime + 3600000);
    QCOMPARE(e.state(channels[0]).shelf.username, QString("ui_tester"));
    const auto remaining = table->item(0, 4)->text();
    time += 1000;
    QTRY_VERIFY(table->item(0, 4)->text() != remaining);
    QCOMPARE(table->selectionModel()->selectedRows().size(), 1);
    browser->findChild<QPushButton*>("unshelveSelected")->click();
    QCOMPARE(table->rowCount(), 2); QCOMPARE(e.state(channels[0]).shelf.until, qint64(0));
    time = startTime + 120000; e.tick();
    QTRY_COMPARE(table->rowCount(), 0);
    QCOMPARE(e.presentation(w->document().root.get()).unack, 2);
    QVERIFY(!w->findChild<QLabel*>("shelvedCount")->isVisible());
  }
  void shelvingFiltersAndIndicators() {
    auto d = sample(); Engine e(d); qint64 time = 1000; e.now = e.monotonicNow = [&] { return time; };
    for (auto n : d.channels()) e.event(n, {});
    auto n = d.channels()[0]; e.event(n, {3, 2, 2, 1, "99"});
    AlarmModel tree(&d, &e, true), group(&d, &e, false); group.setGroup(n->parent);
    e.shelve(n, 1, "check filters", "tester");
    for (int filter : {1, 2}) {
      tree.setFilter(filter); group.setFilter(filter);
      QCOMPARE(tree.rowCount(), 0); QCOMPARE(group.rowCount(), 0);
    }
    tree.setFilter(0); group.setFilter(0);
    QCOMPARE(tree.index(0, 1).data().toString(), QString(" "));
    QVERIFY(tree.index(0, 2).data().toString().contains("1 shelved"));
    QVERIFY(group.index(0, 2).data().toString().contains("[Shelved]"));
    QVERIFY(group.index(0, 2).data(Qt::ToolTipRole).toString().contains("check filters"));
    QCOMPARE(group.index(0, 6).data().toString(), QString("<----->"));
    e.event(n, {}); time += 60000; e.tick();
    for (int filter : {1, 2}) {
      tree.setFilter(filter); group.setFilter(filter);
      QCOMPARE(tree.rowCount(), 1); QCOMPARE(group.rowCount(), 1);
    }
  }
  void shelvingReloadAndSave() {
    QTemporaryDir dir;
    auto o = options(false); o.broadcast = true; o.configDir = dir.path();
    o.config = dir.filePath("config");
    auto d = parseConfig("GROUP NULL root\nCHANNEL root one\nCHANNEL root two\n");
    saveConfig(d, o.config); d.filename = o.config;
    auto w = std::make_unique<Window>(d, o, false);
    auto old = w->document().channels()[0];
    w->alarmEngine().event(old, {3, 2, 2, 1, "99"}); w->alarmEngine().event(old, {});
    w->alarmEngine().shelve(old, 60, "Preserve across reload", "tester");
    const auto deadline = w->alarmEngine().state(old).shelf.until;
    const auto copy = dir.filePath("saved"); w->saveTo(copy);
    QCOMPARE(w->alarmEngine().state(old).shelf.until, deadline);
    QCOMPARE(writeConfig(loadConfig(copy)), writeConfig(d));
    for (auto a : w->findChildren<QAction*>()) if (a->text() == "Shelve Alarms...") a->trigger();
    QPointer<QDialog> pending = w->findChild<QDialog*>("shelveDialog"); QVERIFY(pending);
    saveConfig(parseConfig("GROUP NULL root\nCHANNEL root two\nCHANNEL root added\nCHANNEL root one\n"), o.config);
    Logging sender(o, "root"); QVERIFY(sender.sendBroadcast("reload", 0, true));
    QTRY_COMPARE_WITH_TIMEOUT(w->document().channels().size(), 3, 5000);
    QVERIFY(!pending || !pending->isEnabled());
    auto n = w->document().channels()[2]; QCOMPARE(n->name, QString("one"));
    QCOMPARE(w->alarmEngine().state(n).shelf.until, deadline);
    QCOMPARE(w->alarmEngine().state(n).shelf.reason, QString("Preserve across reload"));
    QCOMPARE(w->alarmEngine().state(n).shelf.username, QString("tester"));
    w->alarmEngine().event(n, {});
    QCOMPARE(w->alarmEngine().state(n).unack, 2);
    QCOMPARE(w->alarmEngine().state(w->document().channels()[1]).shelf.until, qint64(0));
    auto fresh = std::make_unique<Window>(loadConfig(o.config), o, false);
    QCOMPARE(fresh->alarmEngine().presentation(fresh->document().root.get()).shelved, 0);
    QCOMPARE(w->alarmEngine().presentation(w->document().root.get()).shelved, 1);
  }

  void reloadPreservesUniqueLocalTransients() {
    QTemporaryDir dir;
    auto o = options(false);
    o.broadcast = true;
    o.configDir = dir.path();
    o.config = dir.filePath("config");
    const QString common = "GROUP NULL root\nCHANNEL root cleared\nCHANNEL root acknowledged\n"
                           "CHANNEL root ambiguousOld\nCHANNEL root ambiguousNew\n";
    auto d = parseConfig(common + "CHANNEL root ambiguousOld\nCHANNEL root masked\nCHANNEL root moved\n");
    saveConfig(d, o.config);
    d.filename = o.config;
    auto w = std::make_unique<Window>(d, o, false);
    for (auto n : w->document().channels()) {
      auto& engine = w->alarmEngine();
      engine.event(n, {3, 2, 2, 1, "high"});
      if (n->name == "acknowledged") engine.acknowledge(n);
      else engine.event(n, {});
    }
    saveConfig(parseConfig(common + "CHANNEL root ambiguousNew\nCHANNEL root masked A\n"
                           "GROUP root other\nCHANNEL other moved\nCHANNEL root added\n"), o.config);
    Logging sender(o, "root");
    QVERIFY(sender.sendBroadcast("reload", 0, true));
    QTRY_COMPARE_WITH_TIMEOUT(w->document().channels().size(), 8, 5000);
    QVERIFY(w->findChild<QLabel*>("messageArea")->text().contains("could not restore 5 outstanding"));
    auto& current = w->alarmEngine();
    for (auto n : w->document().channels()) {
      // An active observation after a gap may be a fresh event.
      if (n->name == "acknowledged") current.event(n, {3, 2, 2, 1, "high"});
      else current.event(n, {});
      const bool outstanding = n->name == "cleared" || n->name == "acknowledged";
      QCOMPARE(current.state(n).unack, outstanding ? 2 : 0);
    }
    QCOMPARE(current.state(w->document().root.get()).unackCounts[2], 2);
  }
  void reloadPreservesSilence_data() {
    QTest::addColumn<bool>("startupSilent");
    QTest::newRow("operator-enabled-sound") << true;
    QTest::newRow("operator-muted-sound") << false;
  }
  void reloadPreservesSilence() {
    QFETCH(bool, startupSilent);
    QTemporaryDir dir;
    auto o = options(false);
    o.silent = startupSilent;
    o.broadcast = true;
    o.configDir = dir.path();
    o.config = dir.filePath("config");
    auto d = parseConfig("GROUP NULL root\nCHANNEL root before\n");
    saveConfig(d, o.config);
    d.filename = o.config;
    auto w = std::make_unique<Window>(d, o, false);
    QAction* action = nullptr;
    for (auto a : w->findChildren<QAction*>())
      if (a->text() == "Silence Forever")
        action = a;
    QVERIFY(action);
    action->setChecked(!startupSilent);
    saveConfig(parseConfig("GROUP NULL root\nCHANNEL root after\n"), o.config);
    Logging sender(o, "root");
    QVERIFY(sender.sendBroadcast("reload", 0, true));
    QTRY_COMPARE_WITH_TIMEOUT(w->document().channels()[0]->name, QString("after"), 5000);
    QCOMPARE(w->alarmEngine().silenceForever, !startupSilent);
    QCOMPARE(action->isChecked(), !startupSilent);
    w->alarmEngine().event(w->document().channels()[0], {3, 2, 2, 1, "99"});
    QCOMPARE(w->alarmEngine().audible(), startupSilent);
  }
  void runtimeSaveAsPreservesFacility() {
    QTemporaryDir dir;
    auto o = options(false);
    o.broadcast = true;
    o.configDir = dir.path();
    o.config = dir.filePath("original");
    auto d = parseConfig("GROUP NULL root\nCHANNEL root initial\n");
    saveConfig(d, o.config);
    d.filename = o.config;
    auto w = std::make_unique<Window>(d, o, false);
    w->alarmEngine().setMask(w->document().channels()[0], Mask::parse("-D---"));
    auto copy = dir.filePath("snapshot");
    w->saveTo(copy);
    QCOMPARE(w->document().filename, o.config);
    QVERIFY(loadConfig(copy).channels()[0]->mask[Disable]);
    QVERIFY(!loadConfig(o.config).channels()[0]->mask[Disable]);
    saveConfig(parseConfig("GROUP NULL root\nCHANNEL root original_update\n"), o.config);
    saveConfig(parseConfig("GROUP NULL root\nCHANNEL root snapshot_update\n"), copy);
    Logging sender(o, "root");
    QVERIFY(sender.sendBroadcast("reload", 0, true));
    QTRY_COMPARE_WITH_TIMEOUT(w->document().channels()[0]->name,
                              QString("original_update"), 5000);
    QCOMPARE(w->document().filename, o.config);
  }
  void rejectIncompleteCalcReload() {
    QTemporaryDir dir;
    auto o = options(false);
    o.broadcast = true;
    o.configDir = dir.path();
    o.config = dir.filePath("config");
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n");
    saveConfig(d, o.config);
    d.filename = o.config;
    auto w = std::make_unique<Window>(d, o, false);
    auto n = w->document().channels()[0];
    w->alarmEngine().event(n, {3, 2, 2, 1, "99"});
    w->alarmEngine().shelve(n, 60, "Preserve after failed reload", "tester");
    const auto deadline = w->alarmEngine().state(n).shelf.until;
    QFile file(o.config);
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    file.write("GROUP NULL replacement\n$FORCEPV CALC -D--- 1 NE\n");
    file.close();
    Logging sender(o, "root");
    QVERIFY(sender.sendBroadcast("reload", 0, true));
    QTRY_VERIFY_WITH_TIMEOUT(
        [&] {
          for (auto label : w->findChildren<QLabel*>())
            if (label->text().contains("requires a FORCEPV_CALC expression"))
              return true;
          return false;
        }(),
        5000);
    QCOMPARE(w->document().root->name, QString("root"));
    QCOMPARE(w->document().channels()[0], n);
    QCOMPARE(w->alarmEngine().state(n).unack, 2);
    QCOMPARE(w->alarmEngine().state(n).shelf.until, deadline);
  }
  void heartbeatUsesIndependentTimer() {
    QTemporaryDir dir;
    const auto prefix = "qtalh_ui_heartbeat_" + QString::number(QCoreApplication::applicationPid()) + ":";
    const auto port = QByteArray::number(39000 + QCoreApplication::applicationPid() % 2000);
    struct Environment {
      QMap<QByteArray, QByteArray> previous;
      void set(const QByteArray& name, const QByteArray& value) { previous[name] = qgetenv(name.constData()); qputenv(name.constData(), value); }
      ~Environment() { for (auto it = previous.cbegin(); it != previous.cend(); ++it)
        if (it.value().isNull()) qunsetenv(it.key().constData()); else qputenv(it.key().constData(), it.value()); }
    } environment;
    environment.set("EPICS_CA_AUTO_ADDR_LIST", "NO");
    environment.set("EPICS_CA_ADDR_LIST", "127.0.0.1:" + port);
    environment.set("EPICS_CA_SERVER_PORT", port);
    environment.set("EPICS_CA_REPEATER_PORT", QByteArray::number(port.toInt() + 1));
    environment.set("EPICS_CAS_INTF_ADDR_LIST", "127.0.0.1");
    environment.set("EPICS_CAS_BEACON_ADDR_LIST", "127.0.0.1:" + QByteArray::number(port.toInt() + 1));
    for (const auto& setting : isolatedEpicsSettings(port.toInt()))
      environment.set(setting.first, setting.second);
    TestCaRepeater repeater;
    QVERIFY(repeater.start(EPICS_TEST_BIN, port.toInt() + 1));
    QFile database(dir.filePath("heartbeat.db")); QVERIFY(database.open(QIODevice::WriteOnly));
    database.write(("record(ao,\"" + prefix + "beat\") { field(ASG,\"dynamic\") }\n"
        "record(ao,\"" + prefix + "permit\") { field(VAL,\"1\") }\n").toLatin1()); database.close();
    QFile access(dir.filePath("heartbeat.acf")); QVERIFY(access.open(QIODevice::WriteOnly));
    access.write(("ASG(DEFAULT) { RULE(1,READ) RULE(1,WRITE) }\nASG(dynamic) { INPA(\"" +
        prefix + "permit\") RULE(1,READ) RULE(1,WRITE) { CALC(\"A=1\") } }\n").toLatin1()); access.close();
    struct Ioc {
      QProcess process;
      ~Ioc() { process.kill(); process.waitForFinished(3000); }
    } ioc;
    auto o = options(false); o.engine.global = true;
    auto d = parseConfig("GROUP NULL root\n$HEARTBEATPV " + prefix + "beat 0.1 1\n");
    auto w = std::make_unique<Window>(d, o, true);
    auto timer = w->findChild<QTimer*>("heartbeatTimer"); QVERIFY(timer);
    QVERIFY(!timer->isActive()); QCOMPARE(timer->timerType(), Qt::PreciseTimer);
    QSignalSpy beats(timer, &QTimer::timeout);
    QTest::qWait(300); QCOMPARE(beats.size(), 0);
    ioc.process.start(QString(EPICS_TEST_BIN) + "/softIoc", {"-d", database.fileName(), "-a", access.fileName()});
    QVERIFY(ioc.process.waitForStarted());
    ChannelAccess driver; driver.prepare(prefix + "permit"); driver.prepare(prefix + "beat");
    QTRY_VERIFY_WITH_TIMEOUT(timer->isActive() && driver.canWrite(prefix + "permit"), 10000);
    beats.clear(); QTest::qWait(1150);
    QVERIFY2(beats.size() >= 9, qPrintable(QString("Only %1 heartbeat deadlines serviced").arg(beats.size())));
    QVERIFY(driver.put(prefix + "permit", 0));
    QTRY_VERIFY(!driver.canWrite(prefix + "beat")); QTRY_VERIFY(!timer->isActive());
    beats.clear(); QTest::qWait(350); QCOMPARE(beats.size(), 0);
    QVERIFY(driver.put(prefix + "permit", 1)); QTRY_VERIFY(timer->isActive());
    beats.clear(); QTest::qWait(450); QVERIFY(beats.size() >= 3);
    ioc.process.kill(); QVERIFY(ioc.process.waitForFinished(3000));
    QTRY_VERIFY(!timer->isActive());
  }
  void reloadReplacesLiveChannels() {
    // A runtime reload releases the window's only CA context and pvAccess client,
    // then connects the new file. Outputs, Force inputs and monitors must follow it.
    QTemporaryDir dir;
    const auto pid = QCoreApplication::applicationPid();
    const auto prefix = "qtalh_ui_reload_" + QString::number(pid) + ":";
    // Above the heartbeat test's 39000-40999 range; uses port..port+3.
    const int port = 41000 + pid % 2000;
    struct Environment {
      QMap<QByteArray, QByteArray> previous;
      void set(const QByteArray& name, const QByteArray& value) { previous[name] = qgetenv(name.constData()); qputenv(name.constData(), value); }
      ~Environment() { for (auto it = previous.cbegin(); it != previous.cend(); ++it)
        if (it.value().isNull()) qunsetenv(it.key().constData()); else qputenv(it.key().constData(), it.value()); }
    } environment;
    auto number = [](int value) { return QByteArray::number(value); };
    environment.set("EPICS_CA_AUTO_ADDR_LIST", "NO");
    environment.set("EPICS_CA_ADDR_LIST", "127.0.0.1:" + number(port));
    environment.set("EPICS_CA_SERVER_PORT", number(port));
    environment.set("EPICS_CA_REPEATER_PORT", number(port + 1));
    environment.set("EPICS_CAS_INTF_ADDR_LIST", "127.0.0.1");
    environment.set("EPICS_CAS_BEACON_ADDR_LIST", "127.0.0.1:" + number(port + 1));
    environment.set("EPICS_PVA_AUTO_ADDR_LIST", "NO");
    environment.set("EPICS_PVA_ADDR_LIST", "127.0.0.1");
    environment.set("EPICS_PVA_SERVER_PORT", number(port + 2));
    environment.set("EPICS_PVA_BROADCAST_PORT", number(port + 3));
    environment.set("EPICS_PVAS_INTF_ADDR_LIST", "127.0.0.1");
    for (const auto& setting : isolatedEpicsSettings(port))
      environment.set(setting.first, setting.second);
    TestCaRepeater repeater;
    QVERIFY(repeater.start(EPICS_TEST_BIN, port + 1));
    QByteArray records;
    for (auto name : {"alarm", "pvaAlarm"})
      records += "record(ai,\"" + prefix.toLatin1() + name +
                 "\") { field(VAL,\"0\") field(HIHI,\"10\") field(HHSV,\"MAJOR\") field(ACKT,\"NO\") }\n";
    for (auto name : {"sevA", "sevB", "pvaSevA", "pvaSevB", "force"})
      records += "record(ao,\"" + prefix.toLatin1() + name + "\") { field(VAL,\"-9\") }\n";
    QFile database(dir.filePath("reload.db")); QVERIFY(database.open(QIODevice::WriteOnly));
    database.write(records); database.close();
    struct Ioc {
      QProcess process;
      ~Ioc() { process.kill(); process.waitForFinished(3000); }
    } ioc;
    ioc.process.setProcessChannelMode(QProcess::MergedChannels);
    ioc.process.start(QString(EPICS_TEST_BIN) + "/softIocPVA", {"-d", database.fileName()});
    QVERIFY(ioc.process.waitForStarted());
    QByteArray startup;
    QTRY_VERIFY_WITH_TIMEOUT((startup += ioc.process.readAllStandardOutput())
                                .contains("iocRun: All initialization complete"), 15000);
    // Version A has its own severity outputs and a Force PV; version B replaces both.
    auto config = [&](const QString& version) {
      return parseConfig("GROUP NULL root\n$SEVRPV " + prefix + "sev" + version + "\nCHANNEL root " +
          prefix + "alarm\n" + (version == "A" ? "$FORCEPV " + prefix + "force -D--- 1 NE\n" : QString()) +
          "CHANNEL root pva://" + prefix + "pvaAlarm\n$SEVRPV pva://" + prefix + "pvaSev" + version + "\n");
    };
    auto o = options(false);
    o.broadcast = true; o.configDir = dir.path(); o.config = dir.filePath("config");
    o.engine.global = true; o.engine.caputAckT = true;
    auto d = config("A"); saveConfig(d, o.config); d.filename = o.config;
    auto w = std::make_unique<Window>(d, o, true);
    auto settled = [&] {
      for (auto n : w->document().channels())
        if (!w->alarmEngine().state(n).initialized || w->alarmEngine().state(n).severity) return false;
      return true;
    };
    QHash<QString, int> majors;
    int foreign = 0; // Observations from CA or pvAccess threads instead of the Qt thread.
    auto count = [&](const AlarmObservation& update) {
      if (QThread::currentThread() != QCoreApplication::instance()->thread()) ++foreign;
      if (update.cause == ObservationCause::Processed && update.after.severity == 2) ++majors[update.after.pv];
    };
    auto before = w->alarmEngine().observe(count);
    QTRY_VERIFY_WITH_TIMEOUT(settled(), 10000);
    QHash<QString, double> values;
    auto watch = [&](ChannelAccess& driver) {
      for (QString name : {"sevA", "sevB", "pvaSevA", "pvaSevB", "alarm.ACKT"})
        driver.number(prefix + name, [&values, name](double v) { values[name] = v; });
      for (QString name : {"alarm", "pvaAlarm", "force"}) driver.prepare(prefix + name);
    };
    auto driver = std::make_unique<ChannelAccess>(); watch(*driver);
    QTRY_VERIFY_WITH_TIMEOUT(values.value("sevA", -1) == 0 && values.value("pvaSevA", -1) == 0 &&
                             values.value("sevB", -1) == -9 && values.value("pvaSevB", -1) == -9 &&
                             values.value("alarm.ACKT", -1) == 1, 10000);
    auto alarm = w->document().channels()[0];
    QTRY_VERIFY(driver->put(prefix + "force", 1));
    QTRY_VERIFY(w->alarmEngine().state(alarm).mask[Disable]);
    QVERIFY(driver->put(prefix + "force", 0));
    QTRY_VERIFY(!w->alarmEngine().state(alarm).mask[Disable]);
    QTRY_VERIFY(driver->put(prefix + "alarm", 0, WriteKind::AckTransient));
    QTRY_COMPARE(values.value("alarm.ACKT"), 0.0);
    // Leave the window as the only Channel Access client, so the reload
    // destroys and recreates the CA context.
    driver.reset(); values.clear();
    saveConfig(config("B"), o.config);
    Logging sender(o, "root"); QVERIFY(sender.sendBroadcast("reload", 0, true));
    QTRY_COMPARE_WITH_TIMEOUT(w->document().root->option("SEVRPV"), prefix + "sevB", 5000);
    auto after = w->alarmEngine().observe(count);
    QTRY_VERIFY_WITH_TIMEOUT(settled(), 10000);
    alarm = w->document().channels()[0];
    driver = std::make_unique<ChannelAccess>(); watch(*driver);
    // The new runtime publishes its own outputs and reapplies -caputackt, as ALH's setupConfig.
    QTRY_VERIFY_WITH_TIMEOUT(values.value("sevB", -1) == 0 && values.value("pvaSevB", -1) == 0 &&
                             values.value("alarm.ACKT", -1) == 1 && values.contains("sevA") &&
                             values.contains("pvaSevA"), 10000);
    for (auto name : {"sevA", "pvaSevA"}) QVERIFY(driver->put(prefix + name, 7));
    QTRY_VERIFY(driver->put(prefix + "force", 1));
    QTRY_VERIFY(values.value("sevA") == 7 && values.value("pvaSevA") == 7);
    majors.clear();
    QTRY_VERIFY(driver->put(prefix + "alarm", 20)); QTRY_VERIFY(driver->put(prefix + "pvaAlarm", 20));
    QTRY_VERIFY(values.value("sevB") == 2 && values.value("pvaSevB") == 2);
    QTest::qWait(300);
    // One subscription per channel, and removed outputs and Force inputs stay released.
    QCOMPARE(majors.value(prefix + "alarm"), 1);
    QCOMPARE(majors.value("pva://" + prefix + "pvaAlarm"), 1);
    QCOMPARE(values.value("sevA"), 7.0); QCOMPARE(values.value("pvaSevA"), 7.0);
    QVERIFY(!w->alarmEngine().state(alarm).mask[Disable]);
    QCOMPARE(foreign, 0);
    driver.reset(); w.reset();
  }
  void destroyingVisibleWindowDetachesViews() {
    // The QWidget base destructor hides a visible window after the Window's
    // Document and Engine are destroyed. The focused alarm view then repaints
    // its current row, which must no longer come from the old model.
    struct Watch : QObject {
      QTreeView* view = nullptr;
      bool armed = false, seen = false, attached = false;
      bool eventFilter(QObject*, QEvent* event) override {
        if (armed && (event->type() == QEvent::FocusOut || event->type() == QEvent::Hide)) {
          seen = true;
          attached = attached || view->model();
        }
        return false;
      }
    } watch;
    auto w = std::make_unique<Window>(sample(), options(false), false);
    w->show();
    w->activateWindow();
    QVERIFY(QTest::qWaitForWindowActive(w.get()));
    watch.view = w->findChild<QTreeView*>("alarmTree");
    QVERIFY(watch.view);
    watch.view->setCurrentIndex(watch.view->model()->index(0, 0));
    watch.view->setFocus();
    QTRY_VERIFY(watch.view->hasFocus());
    watch.view->installEventFilter(&watch);
    watch.armed = true;
    w.reset();
    QVERIFY(watch.seen);
    QVERIFY(!watch.attached);
  }
  void runtimeOpenReplacesConfiguration() {
    // ALH's runtime File > Open reuses the window's area, so the previous
    // configuration stops monitoring and writing outputs. The editor opens a new window.
    QTemporaryDir dir;
    QFile file(dir.filePath("second.alhConfig"));
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write("GROUP NULL second\nCHANNEL second test:second\n");
    file.close();
    for (bool editor : {false, true}) {
      auto o = options(editor);
      o.noLog = false; o.alarmFile = dir.filePath("alarm"); o.opmodFile = dir.filePath("ops");
      auto w = std::make_unique<Window>(sample(), o, false);
      w->showInitial();
      const auto before = applicationWindows();
      selectFileLater(file.fileName());
      w->findChild<QAction*>("Open...")->trigger();
      struct Added {
        QSet<Window*> windows;
        ~Added() { qDeleteAll(windows); }
      } cleanup{applicationWindows() - before};
      const auto& added = cleanup.windows;
      const auto opened = added.isEmpty() ? w.get() : *added.begin();
      QCOMPARE(opened->document().root->name, QString("second"));
      QCOMPARE(opened->document().filename, QFileInfo(file.fileName()).absoluteFilePath());
      QCOMPARE(added.size(), editor ? 1 : 0);
      QCOMPARE(w->document().root->name, QString(editor ? "BOOSTER" : "second"));
      if (editor) continue;
      QCOMPARE(w->windowTitle(), QString("Alarm Handler: second"));
      QFile audit(o.opmodFile); QVERIFY(audit.open(QIODevice::ReadOnly));
      QVERIFY(audit.readAll().contains("Setup Config File : " +
                                       QFileInfo(file.fileName()).absoluteFilePath().toUtf8()));
    }
  }
  void initialGeometry_data() {
    QTest::addColumn<int>("mode"); QTest::addColumn<QString>("geometry");
    for (int mode : {0, 1, 2})
      for (auto geometry : {"+100+120", "-20-30", "-0-0", "1200x800+50+60", "=1200x800-0-0"})
        QTest::newRow(qPrintable(QString::number(mode) + ':' + geometry)) << mode << QString(geometry);
  }
  void initialGeometry() {
    QFETCH(int, mode); QFETCH(QString, geometry);
    auto o = options(mode == 2); o.mainWindow = mode == 1; o.geometry = geometry;
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\n"), o, false);
    w->showInitial();
    QWidget* target = w.get();
    if (mode == 0) {
      target = nullptr;
      for (auto widget : QApplication::topLevelWidgets())
        if (widget->objectName() == "runtimeWindow" && widget->isVisible()) target = widget;
    }
    QVERIFY(target); QVERIFY(target->isVisible());
    if (geometry.contains('x')) QCOMPARE(target->size(), QSize(1200, 800));
    auto screen = target->screen()->availableGeometry();
    auto frame = target->frameGeometry();
    if (geometry.endsWith("-0-0")) {
      QCOMPARE(frame.right(), screen.right()); QCOMPARE(frame.bottom(), screen.bottom());
    } else if (geometry == "-20-30") {
      QCOMPARE(frame.right(), screen.right() - 20); QCOMPARE(frame.bottom(), screen.bottom() - 30);
    } else {
      QCOMPARE(frame.topLeft(), screen.topLeft() + (geometry.contains('x') ? QPoint(50, 60) : QPoint(100, 120)));
    }
  }
  void groupBeepIndicators() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root peer\nGROUP root branch\n"
                         "CHANNEL branch leaf\n$BEEPSEVR ERROR\n");
    Engine e(d);
    AlarmModel tree(&d, &e, true), contents(&d, &e, false);
    auto root = d.root.get(), branch = root->children[1].get();
    auto peer = d.channels()[0], leaf = d.channels()[1];
    const auto rootIndex = tree.index(0, 0);
    auto indicator = [&](Node* n) {
      if (n == root) return tree.index(0, 7).data().toString();
      return tree.index(0, 7, rootIndex).data().toString();
    };
    QCOMPARE(indicator(root), QString("E"));
    QCOMPARE(indicator(branch), QString("E"));
    QCOMPARE(contents.index(0, 7).data().toString(), QString("E"));
    QCOMPARE(e.state(root).beepThreshold, 1); // Summary must not change audio thresholds.
    e.setBeep(leaf, 1);
    QCOMPARE(indicator(root), QString()); QCOMPARE(indicator(branch), QString());
    e.setBeep(peer, 2);
    QCOMPARE(indicator(root), QString("R")); QCOMPARE(indicator(branch), QString());
    e.setBeep(branch, 3);
    QCOMPARE(indicator(root), QString("V")); QCOMPARE(indicator(branch), QString("V"));
    e.setBeep(leaf, 4);
    QCOMPARE(indicator(root), QString("E")); QCOMPARE(indicator(branch), QString("E"));
    e.shelve(leaf, 1, "maintenance", "tester");
    QCOMPARE(indicator(branch), QString("E")); // The configured restriction still exists.
    e.setBeep(leaf, 1);
    QCOMPARE(indicator(root), QString("V"));
    e.setBeep(branch, 1);
    QCOMPARE(indicator(root), QString("R"));
    e.setBeep(peer, 1);
    QCOMPARE(indicator(root), QString()); QCOMPARE(indicator(branch), QString());
  }
  void runtimeModels() {
    auto w = std::make_unique<Window>(sample(), options(false), false);
    w->show();
    auto tree = w->findChild<QTreeView*>("alarmTree");
    auto group = w->findChild<QTreeView*>("groupContents");
    QVERIFY(tree);
    QVERIFY(group);
    QCOMPARE(tree->model()->rowCount(), 1);
    QCOMPARE(group->model()->rowCount(), 3);
    auto channels = w->document().channels();
    for (auto n : channels)
      w->alarmEngine().event(n, {0, 0, 0, 1, "0"});
    w->alarmEngine().event(channels.last(), {3, 2, 2, 1, "99"});
    QTest::qWait(250);
    QCOMPARE(tree->model()->index(0, 1).data().toString(), QString("R"));
    QCOMPARE(tree->model()->index(0, 8).data().toString(), QString("(0,0,1,0,2)"));
    QDir().mkpath(QString(TEST_OUTPUT));
    QVERIFY(w->grab().save(QString(TEST_OUTPUT) + "/" + artifactStyle() + "-main.png"));
    auto index = tree->model()->index(0, 0);
    tree->setCurrentIndex(index);
    QTest::mouseClick(tree->viewport(), Qt::LeftButton, Qt::NoModifier,
                      tree->visualRect(index).center());
    QCOMPARE(w->alarmEngine().state(w->document().root.get()).unack, 0);
  }
  void actionTooltips_data() {
    QTest::addColumn<QString>("directives");
    QTest::addColumn<int>("column");
    QTest::addColumn<QString>("expected");
    QTest::newRow("guidance-text")
        << "$GUIDANCE\nCheck <pressure> & temperature.\nKeep  two spaces.\n$END\n" << 4
        << "Check <pressure> & temperature.\nKeep  two spaces.";
    QTest::newRow("guidance-url") << "$GUIDANCE https://example.invalid/operator-help\n" << 4
        << "https://example.invalid/operator-help";
    QTest::newRow("guidance-both")
        << "$GUIDANCE https://example.invalid/help\n$GUIDANCE\nCheck the source.\n$END\n" << 4
        << "Check the source.\nhttps://example.invalid/help";
    QTest::newRow("command-literal") << "$COMMAND echo '<b>alarm</b>' > output.txt\n" << 5
        << "echo '<b>alarm</b>' > output.txt";
    QTest::newRow("command-display")
        << "$COMMAND '/legacy tools/medm' -x -macro \"P=ring\" panel.adl\n" << 5
        << "qtedm -x -macro \"P=ring\" panel.adl";
    QTest::newRow("command-displays")
        << "$COMMAND medm -x a.adl;medm -x b.adl & cd ../adl && /usr/local/bin/medm 'c;medm.adl' | \"medm\" d.adl\n" << 5
        << "qtedm -x a.adl;qtedm -x b.adl & cd ../adl && qtedm 'c;medm.adl' | qtedm d.adl";
    // A backslash escapes the separator for /bin/sh, but not for cmd.exe.
#ifdef Q_OS_WIN
    const QString escaped = "\\; qtedm";
#else
    const QString escaped = "\\; medm";
#endif
    QTest::newRow("command-not-displays")
        << "$COMMAND xterm -e \"medm a.adl; medm b.adl\" ; echo medm \\; medm; exec medm c.adl; medmtool\n" << 5
        << "xterm -e \"medm a.adl; medm b.adl\" ; echo medm " + escaped + "; exec medm c.adl; medmtool";
    QTest::newRow("command-menu")
        << "$COMMAND !First!echo one!Second!MASTER_ONLY medm second.adl!\n" << 5
        << "First:\necho one\nSecond:\nMaster only:\nqtedm second.adl";
  }
  void actionTooltips() {
    QFETCH(QString, directives);
    QFETCH(int, column);
    QFETCH(QString, expected);
    auto d = parseConfig("GROUP NULL root\n" + directives + "CHANNEL root pv\n" + directives);
    auto w = std::make_unique<Window>(std::move(d), options(false), false);
    QStringList commands;
    w->alarmEngine().command = [&](const QString& command) { commands << command; };
    w->show();
    QCoreApplication::processEvents();
    for (const auto& name : {"alarmTree", "groupContents"}) {
      auto view = w->findChild<QTreeView*>(name);
      auto index = view->model()->index(0, column);
      auto position = view->visualRect(index).center();
      QCOMPARE(view->indexAt(position), index);
      QHelpEvent event(QEvent::ToolTip, position, view->viewport()->mapToGlobal(position));
      QApplication::sendEvent(view->viewport(), &event);
      QTextDocument tooltip;
      tooltip.setHtml(QToolTip::text());
      // Plain-text extraction represents paragraph spacing with one newline.
      QCOMPARE(tooltip.toPlainText(), expected);
      QVERIFY(commands.isEmpty());
      QVERIFY(w->findChildren<QDialog*>().isEmpty());
      QToolTip::hideText();
    }
  }
  void footerSpacing() {
    auto w = std::make_unique<Window>(sample(), options(false), false);
    w->show();
    QCoreApplication::processEvents();
    QList<int> centers;
    for (const auto& name :
         {"silenceInterval", "silenceCurrent", "silenceForever", "beepSeverity"}) {
      auto row = w->findChild<QWidget*>(name);
      QVERIFY(row);
      if (legacyAppearance()) QCOMPARE(row->height(), 20);
      else QVERIFY(row->height() >= row->fontMetrics().height());
      centers.append(row->mapTo(w.get(), row->rect().center()).y());
    }
    if (legacyAppearance()) {
      QCOMPARE(centers[1] - centers[0], centers[2] - centers[1]);
      QCOMPARE(centers[2] - centers[1], centers[3] - centers[2]);
    }
    QVERIFY(w->findChild<QLabel*>("silenceForever")->text().startsWith("Silence Forever: "));
    QVERIFY(w->findChild<QLabel*>("beepSeverity")->text().startsWith("ALH Beep Severity: "));
  }
  void editorExitConfirmation() {
    // The configuration tool monitors nothing; it asks as legacy ACT does.
    auto w = std::make_unique<Window>(sample(), options(true), false);
    w->setAttribute(Qt::WA_DeleteOnClose, false);
    w->show();
    for (auto action : w->findChildren<QAction*>())
      if (QString(action->text()).remove('&') == "Exit")
        action->trigger();
    QMessageBox* dialog = nullptr;
    for (auto widget : QApplication::topLevelWidgets())
      if (widget->objectName() == "exitConfirmation" && widget->isVisible())
        dialog = qobject_cast<QMessageBox*>(widget);
    QVERIFY(dialog);
#ifdef Q_OS_MACOS
    // QMessageBox ignores window titles on macOS, including offscreen.
    QCOMPARE(dialog->windowTitle(), QString());
#else
    QCOMPARE(dialog->windowTitle(), QString("Alarm Configuration Tool"));
#endif
    QCOMPARE(dialog->text(), QString("Exit Alarm Configuration Tool?"));
    QVERIFY2(!dialog->informativeText().contains("monitoring"), qPrintable(dialog->informativeText()));
    QTest::mouseClick(dialog->button(QMessageBox::Cancel), Qt::LeftButton);
    QVERIFY(w->isVisible());
  }
  void exitConfirmation_data() {
    QTest::addColumn<QString>("entry");
    QTest::newRow("menu-exit") << "Exit";
    QTest::newRow("menu-close") << "Close";
    QTest::newRow("runtime-close") << "runtime";
  }
  void exitConfirmation() {
    QFETCH(QString, entry);
    QTemporaryDir dir; auto o = options(false); o.noLog = false;
    QVERIFY(o.mainWindow); // Otherwise Close exits nothing; see menuCloseKeepsMonitoring.
    o.alarmFile = dir.filePath("alarm"); o.opmodFile = dir.filePath("ops");
    auto records = [&] { QFile f(o.opmodFile); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); };
    auto w = std::make_unique<Window>(sample(), o, false);
    w->setAttribute(Qt::WA_DeleteOnClose, false);
    w->showInitial();
    QWidget* runtime = nullptr;
    for (auto widget : QApplication::topLevelWidgets())
      if (widget->objectName() == "runtimeWindow")
        runtime = widget;
    QVERIFY(runtime);
    // Closing the main display alone still leaves the compact runtime available.
    w->close();
    QVERIFY(!w->isVisible());
    QVERIFY(runtime->isVisible());
    if (entry != "runtime")
      w->show();
    auto requestExit = [&] {
      if (entry == "runtime") {
        runtime->close();
      } else {
        for (auto action : w->findChildren<QAction*>())
          if (QString(action->text()).remove('&') == entry)
            action->trigger();
      }
    };
    auto confirmation = [&]() -> QMessageBox* {
      for (auto widget : QApplication::topLevelWidgets())
        if (widget->objectName() == "exitConfirmation" && widget->isVisible())
          return qobject_cast<QMessageBox*>(widget);
      return nullptr;
    };
    requestExit();
    auto dialog = confirmation();
    QVERIFY(dialog);
    QCOMPARE(dialog->text(), QString("Exit Alarm Handler?"));
    QCOMPARE(dialog->defaultButton(), dialog->button(QMessageBox::Cancel));
    requestExit();
    QCOMPARE(confirmation(), dialog);
    QTest::mouseClick(dialog->button(QMessageBox::Cancel), Qt::LeftButton);
    QVERIFY(runtime->isVisible());
    QVERIFY(!records().contains("Setup---Exit"));
    requestExit();
    dialog = confirmation();
    QVERIFY(dialog);
    QTest::mouseClick(dialog->button(QMessageBox::Ok), Qt::LeftButton);
    QVERIFY(!runtime->isVisible());
    QVERIFY(!w->isVisible());
    QCOMPARE(records().count("Setup---Exit"), 1);
  }
  void pendingBroadcastDefersExit() {
    QTemporaryDir dir;
    auto o = options(false); o.broadcast = true; o.config = dir.filePath("config");
    o.noLog = false; o.alarmFile = dir.filePath("alarm"); o.opmodFile = dir.filePath("ops");
    auto w = std::make_unique<Window>(sample(), o, false);
    w->setAttribute(Qt::WA_DeleteOnClose, false); w->showInitial();
    QWidget* runtime = nullptr;
    for (auto widget : QApplication::topLevelWidgets())
      if (widget->objectName() == "runtimeWindow") runtime = widget;
    QVERIFY(runtime);
    for (auto action : w->findChildren<QAction*>())
      if (QString(action->text()).remove('&') == "Send Message...") action->trigger();
    auto broadcast = w->findChild<QDialog*>("broadcastDialog"); QVERIFY(broadcast);
    auto message = broadcast->findChild<QLineEdit*>("broadcastMessage"); QVERIFY(message);
    message->setText("deliver before exit");
    auto buttons = broadcast->findChild<QDialogButtonBox*>(); QVERIFY(buttons);
    QTest::mouseClick(buttons->button(QDialogButtonBox::Ok), Qt::LeftButton);
    QVERIFY(QFileInfo(o.config + ".MESS").size() > 0);
    for (auto action : w->findChildren<QAction*>())
      if (QString(action->text()).remove('&') == "Exit") action->trigger();
    auto confirmation = w->findChild<QMessageBox*>("exitConfirmation"); QVERIFY(confirmation);
    QTest::mouseClick(confirmation->button(QMessageBox::Ok), Qt::LeftButton);
    QVERIFY(w->isVisible()); QVERIFY(runtime->isVisible());
    QVERIFY(QFileInfo(o.config + ".MESS").size() > 0);
    QFile audit(o.opmodFile); QVERIFY(audit.open(QIODevice::ReadOnly));
    QVERIFY(!audit.readAll().contains("Setup---Exit"));
  }
  void interruptRefusedWhileSending() {
    // ALH exit_quit refuses while amIsender; a killed sender would leave its
    // .MESS for every later -B startup to execute.
    QTemporaryDir dir;
    auto o = options(false); o.broadcast = true; o.config = dir.filePath("config");
    o.noLog = false; o.alarmFile = dir.filePath("alarm"); o.opmodFile = dir.filePath("ops");
    auto w = std::make_unique<Window>(sample(), o, false);
    w->setAttribute(Qt::WA_DeleteOnClose, false); w->showInitial();
    QWidget* runtime = nullptr;
    for (auto widget : QApplication::topLevelWidgets())
      if (widget->objectName() == "runtimeWindow") runtime = widget;
    QVERIFY(runtime);
    for (auto action : w->findChildren<QAction*>())
      if (QString(action->text()).remove('&') == "Stop Alarm Logging...") action->trigger();
    auto broadcast = w->findChild<QDialog*>("broadcastDialog"); QVERIFY(broadcast);
    broadcast->findChild<QLineEdit*>("broadcastMessage")->setText("maintenance");
    auto buttons = broadcast->findChild<QDialogButtonBox*>(); QVERIFY(buttons);
    QTest::mouseClick(buttons->button(QDialogButtonBox::Ok), Qt::LeftButton);
    QFile message(o.config + ".MESS"); QVERIFY(message.open(QIODevice::ReadOnly));
    const auto payload = message.readAll(); message.close();
    QVERIFY(payload.contains("MIN  ALH  WILL  NOT  SAVE ALARM LOG"));
    w->exitOnInterrupt(); w->exitOnInterrupt();
    QTest::qWait(100);
    QVERIFY(runtime->isVisible());
    QVERIFY(!w->findChild<QMessageBox*>("exitConfirmation"));
    QVERIFY(message.open(QIODevice::ReadOnly)); QCOMPARE(message.readAll(), payload);
    QFile audit(o.opmodFile); QVERIFY(audit.open(QIODevice::ReadOnly));
    const auto ops = audit.readAll();
    QVERIFY(!ops.contains("Setup---Exit"));
    QVERIFY(ops.contains("A broadcast is still being delivered"));
  }
  void editorCloseDoesNotAskToExit() {
    // Closing a configuration tool window (title bar, Close All) closes it as
    // in ALH ACT. Closing its hidden compact runtime widget must not open the
    // "Exit Alarm Configuration Tool?" confirmation, whose answer would be ignored.
    QPointer<Window> w = new Window(sample(), options(true), false);
    w->show();
    QVERIFY(w->close());
    QCoreApplication::processEvents();
    for (auto widget : QApplication::topLevelWidgets())
      QVERIFY2(widget->objectName() != "exitConfirmation", "unexpected exit confirmation");
    QTRY_VERIFY(!w);
  }
  void interruptDuringRuntimeContextMenuExitsAfterIt() {
    // The compact runtime window's context menu is a stack QMenu in exec().
    QPointer<Window> w = new Window(sample(), options(false), false);
    w->showInitial();
    QWidget* button = nullptr;
    for (auto widget : QApplication::topLevelWidgets())
      if (widget->objectName() == "runtimeWindow") button = widget->findChild<QWidget*>("runtimeAlarm");
    QVERIFY(button);
    QTimer::singleShot(100, w, [&] { w->exitOnInterrupt(); });
    emit button->customContextMenuRequested(QPoint(2, 2));
    QTRY_VERIFY(!w);
  }
  void interruptDuringStackModalExitsAfterIt() {
    // -B SIGINT closes the window without confirmation. A stack modal dialog,
    // such as File > Open's chooser, may be inside exec(): it must be rejected
    // and the window closed after exec() returns, not deleted inside its loop.
    QPointer<Window> w = new Window(sample(), options(false), false);
    w->show();
    int result = -1;
    QTimer::singleShot(100, w, [&] { w->exitOnInterrupt(); });
    {
      QDialog chooser(w);
      result = chooser.exec();
    }
    QCOMPARE(result, int(QDialog::Rejected));
    QTRY_VERIFY(!w);
  }
#ifndef Q_OS_WIN
  void interruptMatchesLegacy_data() {
    QTest::addColumn<int>("number"); QTest::addColumn<bool>("broadcast");
    QTest::addColumn<bool>("handled");
    QTest::addColumn<bool>("mainWindow");
    for (bool mainWindow : {false, true}) {
      const auto mode = mainWindow ? "main" : "compact";
      QTest::newRow(qPrintable(QString("%1 -B SIGINT").arg(mode))) << int(SIGINT) << true << true << mainWindow;
      QTest::newRow(qPrintable(QString("%1 SIGINT").arg(mode))) << int(SIGINT) << false << false << mainWindow;
      QTest::newRow(qPrintable(QString("%1 -B SIGTERM").arg(mode))) << int(SIGTERM) << true << false << mainWindow;
    }
  }
  void interruptMatchesLegacy() {
    // ALH installs broadcastMess_exit_quit for SIGINT only with -B; that exit
    // logs Setup---Exit and releases its locks. Other cases keep the default.
    QFETCH(int, number); QFETCH(bool, broadcast); QFETCH(bool, handled);
    QFETCH(bool, mainWindow);
    QTemporaryDir dir; const auto config = dir.filePath("signal.alhConfig"), ops = dir.filePath("ops");
    saveConfig(parseConfig("GROUP NULL root\nCHANNEL root signal:never:connects\n"), config);
    QStringList args{"-platform", "offscreen", "-s", "-a", dir.filePath("alarm"), "-o", ops, config};
    if (broadcast) args.insert(3, "-B");
    if (mainWindow) args.insert(3, "-mainwindow");
    QProcess process;
    const auto previous = std::signal(number, SIG_DFL); // Inherited by the child.
    process.start(QDir(QCoreApplication::applicationDirPath()).filePath("qtalh"), args);
    const bool started = process.waitForStarted();
    std::signal(number, previous);
    QVERIFY(started);
    QTRY_VERIFY_WITH_TIMEOUT(QFileInfo(ops).size() > 0, 10000);
    QTest::qWait(500); // Past window construction, when main installs the handler.
    QCOMPARE(::kill(pid_t(process.processId()), number), 0);
    QVERIFY(process.waitForFinished(10000));
    QFile audit(ops); QVERIFY(audit.open(QIODevice::ReadOnly));
    if (handled) {
      QCOMPARE(process.exitStatus(), QProcess::NormalExit); QCOMPARE(process.exitCode(), 0);
      QCOMPARE(audit.readAll().count("Setup---Exit"), 1);
    } else {
      QCOMPARE(process.exitStatus(), QProcess::CrashExit);
      QVERIFY(!audit.readAll().contains("Setup---Exit"));
    }
  }
#endif
  void failedAlarmSoundFallsBack() {
    QTemporaryDir dir;
    auto o = options(false); o.silent = false;
    o.sound = dir.filePath("missing-alarm.wav");
    auto w = std::make_unique<BellTestWindow>(
        parseConfig("GROUP NULL root\nCHANNEL root pv\n"), o, false);
    QStringList errors;
    auto report = std::move(alarmSound(w.get())->error);
    alarmSound(w.get())->error = [&](const QString& text) { errors << text; report(text); };
    auto timer = w->findChild<QTimer*>("alarmBeepTimer"); QVERIFY(timer);
    timer->stop(); // Drive the real alarm timer callback without making noise.
    QTRY_COMPARE_WITH_TIMEOUT(errors.size(), 1, 10000);
    QVERIFY2(errors[0].contains("missing-alarm.wav"), qPrintable(errors[0]));
    auto& engine = w->alarmEngine(); auto n = w->document().channels()[0];
    engine.event(n, {3, 2, 2, 1, "alarm"});
    auto tick = [&] { QVERIFY(QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection)); };
    tick(); tick(); QCOMPARE(w->bells, 2);
    engine.setSilenceCurrent(true); tick(); QCOMPARE(w->bells, 2);
    engine.setSilenceCurrent(false); engine.setSilenceForever(true);
    tick(); QCOMPARE(w->bells, 2);
    engine.setSilenceForever(false);
    engine.setSilenceUntil(engine.monotonicNow() + 60000);
    tick(); QCOMPARE(w->bells, 2);
    engine.setSilenceUntil(0); tick(); QCOMPARE(w->bells, 3);
    engine.acknowledge(n); tick(); QCOMPARE(w->bells, 3);
    // A file that becomes playable is used again without a restart.
    QTRY_VERIFY(!alarmSound(w.get())->isBusy());
    QVERIFY(QFile::copy(QFINDTESTDATA("alarm.ogg"), o.sound));
    engine.event(n, {}); engine.event(n, {3, 2, 2, 1, "alarm"});
    QTRY_VERIFY_WITH_TIMEOUT((alarmSound(w.get())->isBusy() || (tick(), false),
                              alarmSound(w.get())->isPlaying()), 10000);
    QTRY_VERIFY_WITH_TIMEOUT(!alarmSound(w.get())->isBusy(), 10000);
    const int bells = w->bells;
    tick(); QTRY_VERIFY(alarmSound(w.get())->isPlaying());
    QCOMPARE(w->bells, bells);
    QCOMPARE(errors.size(), 1); // Reported once.
  }
  void oggAlarmSound() {
    const QString file = QFINDTESTDATA("alarm.ogg");
    QVERIFY2(!file.isEmpty(), "The bundled Ogg alarm fixture must be available");
    auto o = options(false);
    o.sound = file;
    auto w = std::make_unique<BellTestWindow>(sample(), o, false);
    auto sound = alarmSound(w.get());
    QStringList errors;
    sound->error = [&](const QString& text) { errors << text; };
    auto timer = w->findChild<QTimer*>("alarmBeepTimer"); QVERIFY(timer);
    timer->stop();
    auto tick = [&] { QVERIFY(QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection)); };
    auto& engine = w->alarmEngine();
    engine.setSilenceForever(false);
    engine.event(w->document().channels()[0], {3, 2, 2, 1, "alarm"});
    QVERIFY(engine.audible());
    // The player may still be starting: the bell rings for that beep.
    for (int repeat = 0; repeat < 3; ++repeat) {
      if (repeat == 1) w->bells = 0;
      tick();
      QTRY_VERIFY_WITH_TIMEOUT(sound->isPlaying() || !errors.isEmpty(), 10000);
      QVERIFY2(errors.isEmpty(), qPrintable(errors.join('\n')));
      const auto id = sound->playerId();
      tick(); // An active clip must not restart.
      QTRY_VERIFY_WITH_TIMEOUT(!sound->isPlaying(), 10000);
      QVERIFY(!sound->isBusy());
      QCOMPARE(sound->playerId(), id);
    }
    QCOMPARE(w->bells, 0);
    // Silence during a clip must stop the player, not just prevent its next start.
    for (bool acknowledge : {false, true}) {
      engine.setSilenceCurrent(false);
      tick();
      QTRY_VERIFY(sound->isPlaying());
      if (acknowledge) engine.acknowledge(w->document().channels()[0]);
      else engine.setSilenceCurrent(true);
      QVERIFY(!engine.audible()); QVERIFY(!sound->isBusy());
    }
    // Setup → Test Beep Sound plays with no alarm, and even when silenced.
    engine.setSilenceForever(true);
    auto test = actionNamed(w.get(), "Test Beep Sound"); QVERIFY(test);
    test->trigger(); QTRY_VERIFY(sound->isPlaying());
    QCOMPARE(w->bells, 0);
#ifndef Q_OS_WIN
    // The player ends with the window.
    const auto id = pid_t(sound->playerId()); QVERIFY(id > 0);
    w.reset();
    QCOMPARE(::kill(id, 0), -1); QCOMPARE(errno, ESRCH);
#endif
  }
  void testBeepRingsBell() {
    auto w = std::make_unique<BellTestWindow>(sample(), options(false), false); // Silenced.
    auto test = actionNamed(w.get(), "Test Beep Sound"); QVERIFY(test);
    test->trigger(); QCOMPARE(w->bells, 1);
    auto editor = std::make_unique<Window>(sample(), options(true), false);
    QVERIFY(!actionNamed(editor.get(), "Test Beep Sound"));
  }
  void stuckAlarmSound_data() {
    QTest::addColumn<QByteArray>("stuck");
    QTest::newRow("while-opening") << QByteArray("open");
    QTest::newRow("while-playing") << QByteArray("play");
  }
  void stuckAlarmSound() {
    // A sound server can accept connections and never answer. Alarms must go
    // on, with the bell, and the file must return when the server does.
    QFETCH(QByteArray, stuck);
    auto o = options(false); o.silent = false; o.sound = QFINDTESTDATA("alarm.ogg");
    qputenv("QTALH_TEST_STUCK_SOUND", stuck);
    auto w = std::make_unique<BellTestWindow>(
        parseConfig("GROUP NULL root\nCHANNEL root pv\n"), o, false);
    auto sound = alarmSound(w.get());
    QTest::qWait(300);
    qunsetenv("QTALH_TEST_STUCK_SOUND");
    QStringList errors;
    sound->error = [&](const QString& text) { errors << text; };
    sound->answerLimit = 1000;
    auto timer = w->findChild<QTimer*>("alarmBeepTimer"); QVERIFY(timer); timer->stop();
    auto tick = [&] {
      QElapsedTimer time; time.start();
      QVERIFY(QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection));
      QVERIFY2(time.elapsed() < 500, qPrintable(QString::number(time.elapsed())));
    };
    w->alarmEngine().event(w->document().channels()[0], {3, 2, 2, 1, "alarm"});
    const auto first = sound->playerId();
    tick(); tick(); tick();
    QVERIFY2(w->bells >= 2, qPrintable(QString::number(w->bells)));
    QVERIFY(!sound->isPlaying());
    QTest::qWait(1100);
    tick(); // Replaces the player.
    QCOMPARE(errors.size(), 1); QVERIFY(errors[0].contains("does not respond"));
    QVERIFY(sound->playerId() != first);
#ifndef Q_OS_WIN
    // Nothing is left of the first one; a helper would stay with each restart.
    QTRY_COMPARE(::kill(-pid_t(first), 0), -1); QCOMPARE(errno, ESRCH);
#endif
    QTRY_VERIFY_WITH_TIMEOUT(sound->isPlaying(), 10000);
    QTRY_VERIFY_WITH_TIMEOUT(!sound->isPlaying(), 10000);
    const int bells = w->bells;
    tick(); QTRY_VERIFY(sound->isPlaying());
    QCOMPARE(w->bells, bells); QCOMPARE(errors.size(), 1);
  }
  void rejectAmbiguousGroupInsertion() {
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\n"), options(true), false);
    auto tree = w->findChild<QTreeView*>("alarmTree");
    auto contents = w->findChild<QTreeView*>("groupContents");
    // Select the root in the tree, or one of the groups among its contents.
    auto showRoot = [&] { tree->setCurrentIndex(tree->model()->index(0, 2)); };
    auto pick = [&](const QString& name) {
      auto model = static_cast<AlarmModel*>(contents->model());
      for (int row = 0; row < model->rowCount(); ++row)
        if (model->node(model->index(row, 2))->name == name) {
          contents->setCurrentIndex(model->index(row, 2));
          return true;
        }
      return false;
    };
    w->addNode(true, "first");
    showRoot();
    QVERIFY(pick("first"));
    // As in ALH a group may repeat an ancestor's name; written last, it reloads in place.
    w->addNode(true, "root");
    QCOMPARE(w->document().root->children.size(), size_t(2));
    QCOMPARE(w->document().root->children[1]->name, QString("root"));
    const auto original = writeConfig(w->document());
    // A later sibling would be written after the inner root and reload under it.
    showRoot();
    QVERIFY(pick("root"));
    QVERIFY_THROWS_EXCEPTION(ParseError, w->addNode(true, "second"));
    QCOMPARE(writeConfig(w->document()), original);
    for (const auto& child : w->document().root->children)
      QCOMPARE(child->parent, w->document().root.get());
    w->undoEdit();
    QCOMPARE(w->document().root->children.size(), size_t(1));
    w->redoEdit();
    QCOMPARE(w->document().root->children.size(), size_t(2));
    // The root's channels are written before its groups, so this is unambiguous.
    showRoot();
    QVERIFY(pick("root"));
    w->addNode(false, "pv");
    QCOMPARE(w->document().root->children.size(), size_t(3));
  }
  void editorInsertsAfterSelection() {
    auto w = std::make_unique<Window>(
        parseConfig("GROUP NULL root\nCHANNEL root a\nCHANNEL root z\nGROUP root g\nCHANNEL g g1\n"),
        options(true), false);
    auto tree = w->findChild<QTreeView*>("alarmTree");
    auto contents = w->findChild<QTreeView*>("groupContents");
    auto model = [&] { return static_cast<AlarmModel*>(contents->model()); };
    auto pick = [&](const QString& name) {
      for (int row = 0; row < model()->rowCount(); ++row)
        if (model()->node(model()->index(row, 2))->name == name) {
          contents->setCurrentIndex(model()->index(row, 2));
          return true;
        }
      return false;
    };
    auto names = [](const Node* n) {
      QStringList result;
      for (const auto& child : n->children) result << child->name;
      return result.join(' ');
    };
    auto picked = [&] {
      auto n = model()->node(contents->currentIndex());
      return n ? n->name : QString();
    };
    // After a selected channel; the new channel is then selected, so the
    // next one follows it.
    tree->setCurrentIndex(tree->model()->index(0, 2));
    QVERIFY(pick("a"));
    w->addNode(false, "b");
    QCOMPARE(picked(), QString("b"));
    w->addNode(false, "c");
    QCOMPARE(names(w->document().root.get()), QString("a b c z g"));
    QCOMPARE(picked(), QString("c"));
    // First in a group selected in the tree.
    tree->setCurrentIndex(tree->model()->index(0, 2, tree->model()->index(0, 0)));
    w->addNode(false, "g0");
    auto g = w->document().root->children.back().get();
    QCOMPARE(names(g), QString("g0 g1"));
    // A new group becomes the group shown, so channels go into it.
    w->addNode(true, "sub");
    g = w->document().root->children.back().get();
    QCOMPARE(names(g), QString("g0 sub g1"));
    QCOMPARE(static_cast<AlarmModel*>(tree->model())->node(tree->currentIndex())->name, QString("sub"));
    w->addNode(false, "s1");
    w->addNode(false, "s2");
    g = w->document().root->children.back().get();
    QCOMPARE(names(g->children[1].get()), QString("s1 s2"));
    // The text keeps that order.
    QVERIFY(writeConfig(w->document(), ConfigText::Source)
                .contains("CHANNEL g g0 -----\nGROUP g sub\nCHANNEL sub s1 -----\nCHANNEL sub s2 -----\n"
                          "CHANNEL g g1\n"));
    w->undoEdit();
    g = w->document().root->children.back().get();
    QCOMPARE(names(g->children[1].get()), QString("s1"));
  }
  void boundedEditorUndo() {
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\n"), options(true), false);
    for (int i = 0; i < 115; ++i) w->addNode(false, "pv" + QString::number(i));
    QCOMPARE(w->document().channels().size(), 115);
    for (int i = 0; i < 120; ++i) w->undoEdit();
    QCOMPARE(w->document().channels().size(), 15);
    for (int i = 0; i < 120; ++i) w->redoEdit();
    QCOMPARE(w->document().channels().size(), 115);
  }
  void editorUndoByteBudget() {
    auto doc = parseConfig("GROUP NULL root\n");
    doc.root->directives.push_back({"GUIDANCE_TEXT", QString(2 * 1024 * 1024, 'x')});
    auto w = std::make_unique<Window>(std::move(doc), options(true), false);
    for (int i = 0; i < 12; ++i) w->addNode(false, "pv" + QString::number(i));
    w->undoEdit();
    QCOMPARE(w->document().channels().size(), 11);
    w->redoEdit();
    QCOMPARE(w->document().channels().size(), 12);
    for (int i = 0; i < 20; ++i) w->undoEdit();
    const auto retained = w->document().channels().size();
    QVERIFY(retained >= 4 && retained < 12);
    for (int i = 0; i < 20; ++i) w->redoEdit();
    QCOMPARE(w->document().channels().size(), 12);
  }
  void editorUndoSave() {
    auto w = std::make_unique<Window>(sample(), options(true), false);
    w->show();
    auto verifySnapshots = [&] {
      for (auto n : w->document().channels()) {
        auto update = w->alarmEngine().channelUpdate(n);
        QCOMPARE(update.identity, Engine::nodeIdentity(n));
        QCOMPARE(update.path, Engine::channelPath(n));
        QCOMPARE(update.pv, n->name);
        QStringList ancestors;
        for (auto p = n; p; p = p->parent) ancestors << Engine::nodeIdentity(p);
        QCOMPARE(update.ancestors, ancestors);
      }
    };
    verifySnapshots();
    int count = w->document().channels().size();
    w->addNode(false, "new:pv");
    QCOMPARE(w->document().channels().size(), count + 1);
    verifySnapshots();
    w->undoEdit();
    QCOMPARE(w->document().channels().size(), count);
    verifySnapshots();
    w->redoEdit();
    QCOMPARE(w->document().channels().size(), count + 1);
    verifySnapshots();
    QTemporaryDir dir;
    w->saveTo(dir.filePath("saved.alhConfig"));
    QCOMPARE(w->document().filename, dir.filePath("saved.alhConfig"));
    QCOMPARE(loadConfig(dir.filePath("saved.alhConfig")).channels().size(), count + 1);
    QVERIFY(w->grab().save(QString(TEST_OUTPUT) + "/" + artifactStyle() + "-editor.png"));
  }
  void saveKeepsLatin1Configuration() {
    // Editor edits, undo/redo and runtime Save As keep ISO-8859-1 bytes.
    QTemporaryDir dir;
    const QByteArray latin1 = "GROUP NULL root\nCHANNEL root pv -----\n$ALIAS K\xfc" "hler\n";
    QFile file(dir.filePath("latin1.alhConfig"));
    QVERIFY(file.open(QIODevice::WriteOnly) && file.write(latin1) == latin1.size());
    file.close();
    for (bool editor : {false, true}) {
      auto w = std::make_unique<Window>(loadConfig(file.fileName()), options(editor), false);
      if (editor) {
        w->addNode(false, "added");
        w->undoEdit();
        w->redoEdit();
      }
      const auto path = dir.filePath(editor ? "editor" : "runtime");
      w->saveTo(path);
      QFile saved(path);
      QVERIFY(saved.open(QIODevice::ReadOnly));
      // The editor inserts a channel first in the selected group.
      QCOMPARE(saved.readAll(), editor ? QByteArray(latin1).replace("GROUP NULL root\n",
                                                                    "GROUP NULL root\nCHANNEL root added -----\n")
                                       : latin1);
    }
  }
  void editorSaveFailureLeavesIncludeFiles() {
#ifdef Q_OS_WIN
    QSKIP("Directory permissions do not prevent creating files on Windows");
#else
    QTemporaryDir dir;
    QVERIFY(QDir(dir.path()).mkpath("top"));
    auto write = [&](const QString& name, const QByteArray& text) {
      QFile file(dir.filePath(name));
      return file.open(QIODevice::WriteOnly) && file.write(text) == text.size();
    };
    auto read = [](const QString& path) {
      QFile file(path);
      return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    };
    const QByteArray main = "GROUP NULL root\nINCLUDE root ../part\n";
    const QByteArray part = "GROUP root part\nCHANNEL part a\n";
    QVERIFY(write("top/main", main));
    QVERIFY(write("part", part));
    const auto path = dir.filePath("top/main");
    auto w = std::make_unique<Window>(loadConfig(path), options(true), false);
    // Renaming the root changes the INCLUDE file's parent line and the top-level file.
    auto tree = w->findChild<QTreeView*>("alarmTree");
    tree->setCurrentIndex(tree->model()->index(0, 2));
    for (auto action : w->findChildren<QAction*>())
      if (action->text() == "Properties Window") action->trigger();
    auto properties = w->findChild<QDialog*>("propertiesDialog"); QVERIFY(properties);
    properties->findChild<QLineEdit*>("propertyNAME")->setText("renamed");
    properties->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Apply)->click();
    properties->close();
    QCOMPARE(w->document().root->name, QString("renamed"));
    // The top-level file's directory accepts no replacement file.
    QFile::Permissions permissions = QFile::permissions(dir.filePath("top"));
    QVERIFY(QFile::setPermissions(dir.filePath("top"), QFile::ReadOwner | QFile::ExeOwner));
    if (QFile probe(dir.filePath("top/probe")); probe.open(QIODevice::WriteOnly)) {
      QFile::setPermissions(dir.filePath("top"), permissions);
      QSKIP("This user can write to a read-only directory");
    }
    QTimer::singleShot(0, w.get(), [] {
      if (auto box = qobject_cast<QMessageBox*>(qApp->activeModalWidget()))
        box->button(QMessageBox::Save)->click();
    });
    QString failure;
    try {
      w->saveTo(path);
    } catch (const ParseError& e) {
      failure = e.what();
    }
    QFile::setPermissions(dir.filePath("top"), permissions);
    QVERIFY2(failure.contains(path), qPrintable(failure));
    // Otherwise the INCLUDE file would name a parent that the unchanged
    // top-level file does not declare, and the facility would not load.
    QVERIFY(!failure.contains("Already saved"));
    QCOMPARE(read(dir.filePath("part")), part);
    QCOMPARE(read(path), main);
    QCOMPARE(loadConfig(path).root->name, QString("root"));
    // After the problem is fixed, Save writes both.
    QTimer::singleShot(0, w.get(), [] {
      if (auto box = qobject_cast<QMessageBox*>(qApp->activeModalWidget()))
        box->button(QMessageBox::Save)->click();
    });
    w->saveTo(path);
    QCOMPARE(loadConfig(path).root->name, QString("renamed"));
#endif
  }
  void editorSaveKeepsCommentsAndIncludeFiles() {
    QTemporaryDir dir;
    auto write = [&](const QString& name, const QByteArray& text) {
      QFile file(dir.filePath(name));
      return file.open(QIODevice::WriteOnly) && file.write(text) == text.size();
    };
    auto read = [](const QString& path) {
      QFile file(path);
      return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    };
    const QByteArray main = "# main\nGROUP NULL root\n$COMMAND   show root   # display\n"
                            "INCLUDE root part.alhConfig   # parts\n"
                            "INCLUDE root other.alhConfig\n\nCHANNEL root top   # top\n";
    const QByteArray part = "# part\nGROUP NULL part\nCHANNEL part a\n";
    const QByteArray other = "# other\nGROUP NULL other\nCHANNEL other b\n";
    QVERIFY(write("main.alhConfig", main));
    QVERIFY(write("part.alhConfig", part));
    QVERIFY(write("other.alhConfig", other));
    const auto path = dir.filePath("main.alhConfig");
    auto w = std::make_unique<Window>(loadConfig(path), options(true), false);
    // Properties keeps the comments and text of the directives it leaves unchanged.
    auto tree = w->findChild<QTreeView*>("alarmTree");
    tree->setCurrentIndex(tree->model()->index(0, 2));
    for (auto action : w->findChildren<QAction*>())
      if (action->text() == "Properties Window") action->trigger();
    auto properties = w->findChild<QDialog*>("propertiesDialog"); QVERIFY(properties);
    properties->findChild<QLineEdit*>("propertyALIAS")->setText("Facility");
    properties->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Apply)->click();
    properties->close();
    // An edit in the top-level file saves only that file.
    w->addNode(false, "added");
    w->saveTo(path);
    // The new channel is the root's first entry, after the INCLUDE line that
    // follows the root's directives.
    QByteArray expected = main;
    expected.replace("$COMMAND   show root   # display\n", "$COMMAND   show root   # display\n$ALIAS Facility\n");
    expected.replace("INCLUDE root part.alhConfig   # parts\n",
                     "INCLUDE root part.alhConfig   # parts\nCHANNEL root added -----\n");
    QCOMPARE(read(path), expected);
    QCOMPARE(read(dir.filePath("part.alhConfig")), part);
    QCOMPARE(read(dir.filePath("other.alhConfig")), other);
    // An edit inside an INCLUDE file asks before saving that file too.
    tree->expand(tree->model()->index(0, 0));
    tree->setCurrentIndex(tree->model()->index(0, 2, tree->model()->index(0, 0)));
    w->addNode(false, "c");
    const QByteArray partWithC = QByteArray(part).replace("GROUP NULL part\n", "GROUP NULL part\nCHANNEL part c -----\n");
    QString asked;
    auto answer = [&](QMessageBox::StandardButton button) {
      asked.clear();
      QTimer::singleShot(0, w.get(), [&, button] {
        auto box = qobject_cast<QMessageBox*>(qApp->activeModalWidget());
        if (!box) return;
        asked = box->objectName() + '\n' + box->text();
        if (box->defaultButton() != box->button(QMessageBox::Cancel)) asked += "\nnot Cancel by default";
        box->button(button)->click();
      });
    };
    answer(QMessageBox::Cancel);
    w->saveTo(path);
    QVERIFY(asked.startsWith("includeSaveConfirmation\n"));
    QVERIFY(asked.contains(dir.filePath("part.alhConfig")));
    QVERIFY(!asked.contains("other.alhConfig"));
    QVERIFY(!asked.contains("not Cancel"));
    QCOMPARE(read(dir.filePath("part.alhConfig")), part); // Cancel writes nothing.
    answer(QMessageBox::Save);
    w->saveTo(path);
    QVERIFY(!asked.isEmpty());
    QCOMPARE(read(dir.filePath("part.alhConfig")), partWithC);
    QCOMPARE(read(dir.filePath("other.alhConfig")), other);
    QCOMPARE(read(path), expected);
    // Saved INCLUDE files are not asked about again.
    answer(QMessageBox::Cancel);
    w->saveTo(path);
    QTest::qWait(0);
    QVERIFY(asked.isEmpty());
    // Save As beside the original keeps the INCLUDE lines.
    const auto beside = dir.filePath("copy.alhConfig");
    w->saveTo(beside);
    QCOMPARE(read(beside), expected);
    QCOMPARE(w->document().filename, beside);
    // Elsewhere, the relative INCLUDE lines would name other files: the copy contains them.
    QTemporaryDir elsewhere;
    const auto copy = elsewhere.filePath("copy.alhConfig");
    w->saveTo(copy);
    QCOMPARE(read(copy), QByteArray("# main\nGROUP NULL root\n$COMMAND   show root   # display\n"
                                    "$ALIAS Facility\n# part\nGROUP NULL part\nCHANNEL part c -----\n"
                                    "CHANNEL part a\nCHANNEL root added -----\n# other\nGROUP NULL other\n"
                                    "CHANNEL other b\n\nCHANNEL root top   # top\n"));
    QCOMPARE(w->document().filename, copy);
    QVERIFY(w->findChild<QLabel*>("messageArea")->text().contains("as one file"));
    QCOMPARE(read(dir.filePath("part.alhConfig")), partWithC);
    // The document is now that one file.
    w->addNode(false, "more");
    answer(QMessageBox::Cancel);
    w->saveTo(copy);
    QTest::qWait(0);
    QVERIFY(asked.isEmpty());
    QVERIFY(read(copy).contains(" more -----\n"));
    QVERIFY(!read(copy).contains("INCLUDE"));
    QCOMPARE(read(dir.filePath("part.alhConfig")), partWithC);
  }
  void editorBeepSeverityUndoAndSave() {
    auto w = std::make_unique<Window>(sample(), options(true), false);
    QTemporaryDir dir;
    auto path = dir.filePath("beep.alhConfig");
    w->saveTo(path);
    auto tree = w->findChild<QTreeView*>("alarmTree");
    QVERIFY(tree);
    auto setSeverity = [&](const QString& name) {
      auto index = tree->model()->index(0, 7);
      if (!QMetaObject::invokeMethod(tree, "clicked", Qt::DirectConnection,
                                     Q_ARG(QModelIndex, index))) return false;
      auto dialog = w->findChild<QDialog*>("beepSeverityDialog");
      if (!dialog) return false;
      auto radio = dialog->findChild<QRadioButton*>("beepSeverity" + QString::number(severityValue(name)));
      if (!radio) return false;
      radio->click(); dialog->close();
      QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
      return true;
    };
    auto modified = [&] {
      for (auto label : w->findChildren<QLabel*>())
        if (label->text().startsWith("Filename:"))
          return label->text().endsWith(" *");
      return false;
    };
    QVERIFY(setSeverity("MAJOR"));
    QVERIFY(modified());
    QCOMPARE(w->alarmEngine().state(w->document().root.get()).beepThreshold, 2);
    w->undoEdit();
    QCOMPARE(w->alarmEngine().state(w->document().root.get()).beepThreshold, 1);
    w->redoEdit();
    QCOMPARE(w->alarmEngine().state(w->document().root.get()).beepThreshold, 2);
    w->saveTo(path);
    QCOMPARE(loadConfig(path).root->option("BEEPSEVR"), QString("MAJOR"));
    QVERIFY(!modified());
    QVERIFY(setSeverity("MAJOR"));
    QVERIFY(!modified()); // Accepting an unchanged value is not an edit.
    w->undoEdit();
    QVERIFY(setSeverity("INVALID"));
    w->redoEdit(); // A new beep edit must discard the old redo branch.
    QCOMPARE(w->alarmEngine().state(w->document().root.get()).beepThreshold, 3);
  }
  void editorSelectionModelsStayBounded() {
    auto w = std::make_unique<Window>(sample(), options(true), false);
    const auto count = w->findChildren<QItemSelectionModel*>().size();
    for (int i = 0; i < 10; ++i) {
      w->addNode(false, "new:" + QString::number(i));
      w->undoEdit();
      w->redoEdit();
      QCoreApplication::processEvents();
      QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
      QCOMPARE(w->findChildren<QItemSelectionModel*>().size(), count);
    }
    auto tree = w->findChild<QTreeView*>("alarmTree");
    auto group = w->findChild<QTreeView*>("groupContents");
    auto child = tree->model()->index(0, 0, tree->model()->index(0, 0));
    tree->setCurrentIndex(child);
    QCOMPARE(group->model()->rowCount(), 1);
    QCOMPARE(group->model()->index(0, 2).data().toString(), QString("test:power"));
  }
  void treeMaskCellsKeepGroupPaneAfterReplace() {
    // Mask and beep cells set the action target only; they must not switch the
    // group pane, before or after an edit rebuilds the tree model.
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\nGROUP root GA\nCHANNEL GA a\n"
                                                  "GROUP root GB\nCHANNEL GB b\n"),
                                      options(true), false);
    auto tree = w->findChild<QTreeView*>("alarmTree");
    auto group = w->findChild<QTreeView*>("groupContents");
    auto check = [&](const char* phase) {
      const auto root = tree->model()->index(0, 0);
      const auto ga = tree->model()->index(0, 0, root), gb = tree->model()->index(1, 0, root);
      tree->setCurrentIndex(ga.siblingAtColumn(2));
      QCOMPARE(group->model()->index(0, 2).data().toString(), QString("a"));
      for (int column : {6, 7}) {
        tree->setCurrentIndex(gb.siblingAtColumn(column));
        QVERIFY2(group->model()->index(0, 2).data().toString() == "a", phase);
      }
      tree->setCurrentIndex(gb.siblingAtColumn(2)); // The name cell still navigates.
      QCOMPARE(group->model()->index(0, 2).data().toString(), QString("b"));
    };
    check("fresh window");
    w->addNode(false, "new:pv");
    w->undoEdit();
    check("after replace");
  }
  void copyBetweenWindows() {
    auto from = std::make_unique<Window>(sample(), options(true), false);
    auto to = std::make_unique<Window>(parseConfig("GROUP NULL destination"), options(true), false);
    auto action = [](Window* window, const QString& name) {
      for (auto item : window->findChildren<QAction*>())
        if (QString(item->text()).remove('&') == name)
          return item;
      return static_cast<QAction*>(nullptr);
    };
    QVERIFY(action(from.get(), "Copy"));
    action(from.get(), "Copy")->trigger();
    from.reset();
    QVERIFY(action(to.get(), "Paste"));
    action(to.get(), "Paste")->trigger();
    QCOMPARE(to->document().channels().size(), 3);
    to->undoEdit();
    QCOMPARE(to->document().channels().size(), 0);
  }
  void cutClipboardNamedGroupBetweenWindows() {
    auto from = std::make_unique<Window>(parseConfig(
        "GROUP NULL root\nGROUP root __QTALH_CLIPBOARD__\n"
        "GROUP __QTALH_CLIPBOARD__ __QTALH_CLIPBOARD__1\n"
        "CHANNEL __QTALH_CLIPBOARD__1 pv\n"), options(true), false);
    auto to = std::make_unique<Window>(parseConfig("GROUP NULL destination"), options(true), false);
    const auto original = writeConfig(from->document());
    auto group = from->findChild<QTreeView*>("groupContents"); QVERIFY(group);
    group->setCurrentIndex(group->model()->index(0, 2));
    auto cut = from->findChild<QAction*>("Cut"); QVERIFY(cut); cut->trigger();
    QCOMPARE(from->document().channels().size(), 0);
    from->undoEdit(); QCOMPARE(writeConfig(from->document()), original);
    from->redoEdit(); QCOMPARE(from->document().channels().size(), 0);
    from.reset(); // Paste must work using only the serialized system clipboard.
    auto paste = to->findChild<QAction*>("Paste"); QVERIFY(paste); paste->trigger();
    QCOMPARE(to->document().channels().size(), 1);
    QCOMPARE(to->document().channels()[0]->name, QString("pv"));
    QCOMPARE(to->document().root->children[0]->name, QString("__QTALH_CLIPBOARD__"));
    QCOMPARE(to->document().channels()[0]->parent->name, QString("__QTALH_CLIPBOARD__1"));
    to->undoEdit(); QCOMPARE(to->document().channels().size(), 0);
    to->redoEdit(); QCOMPARE(to->document().channels().size(), 1);
  }
  void notificationDestinationRemovalIsTransactional_data() {
    QTest::addColumn<QString>("actionName");
    QTest::newRow("clear") << "Clear";
    QTest::newRow("cut") << "Cut";
  }
  void notificationDestinationRemovalIsTransactional() {
    QFETCH(QString, actionName);
    auto w = std::make_unique<Window>(parseConfig(
        "GROUP NULL root\nGROUP root destinations\n"
        "$NOTIFY_WEBHOOK hook http://127.0.0.1:1/hook\n"
        "GROUP root alarms\n$NOTIFY MAJOR hook\nCHANNEL alarms pv\n"), options(true), false);
    const auto original = writeConfig(w->document(), ConfigText::Edit);
    auto tree = w->findChild<QTreeView*>("alarmTree"); QVERIFY(tree);
    tree->setCurrentIndex(tree->model()->index(0, 2, tree->model()->index(0, 0)));
    auto mime = new QMimeData;
    mime->setText("previous clipboard");
    mime->setData("application/x-qtalh-config", "previous payload");
    QApplication::clipboard()->setMimeData(mime);
    auto action = w->findChild<QAction*>(actionName); QVERIFY(action);
    action->trigger();
    QCOMPARE(writeConfig(w->document(), ConfigText::Edit), original);
    QCOMPARE(QApplication::clipboard()->text(), QString("previous clipboard"));
    QCOMPARE(QApplication::clipboard()->mimeData()->data("application/x-qtalh-config"),
             QByteArray("previous payload"));
    QVERIFY(w->findChild<QLabel*>("messageArea")->text().contains("undefined destination hook"));
    // A rejected edit must not add an undo entry or remove an existing node.
    w->undoEdit();
    QCOMPARE(writeConfig(w->document(), ConfigText::Edit), original);
  }
  void notificationClipboardCarriesExternalDestinations_data() {
    QTest::addColumn<bool>("cut");
    QTest::addColumn<bool>("sameWindow");
    QTest::addColumn<bool>("included");
    QTest::newRow("copy within document") << false << true << false;
    QTest::newRow("cut within document") << true << true << false;
    QTest::newRow("copy between windows") << false << false << false;
    QTest::newRow("cut between windows") << true << false << false;
    QTest::newRow("copy included subtree between windows") << false << false << true;
    QTest::newRow("cut included subtree between windows") << true << false << true;
  }
  void notificationClipboardCarriesExternalDestinations() {
    QFETCH(bool, cut); QFETCH(bool, sameWindow); QFETCH(bool, included);
    const auto rootText = QByteArray("GROUP NULL root\n"
        "$NOTIFY_WEBHOOK hook http://127.0.0.1:1/hook\n"
        "$NOTIFY_WEBHOOK unused http://127.0.0.1:1/unused\n");
    QTemporaryDir dir;
    Document source;
    if (included) {
      QFile part(dir.filePath("alarms.alhConfig")); QVERIFY(part.open(QIODevice::WriteOnly));
      const QByteArray partText("GROUP NULL alarms\n$NOTIFY MAJOR hook\nCHANNEL alarms pv\n");
      QCOMPARE(part.write(partText), qint64(partText.size())); part.close();
      QFile main(dir.filePath("main.alhConfig")); QVERIFY(main.open(QIODevice::WriteOnly));
      const auto mainText = rootText + "INCLUDE root alarms.alhConfig\nGROUP root target\n";
      QCOMPARE(main.write(mainText), qint64(mainText.size())); main.close();
      source = loadConfig(main.fileName());
      QVERIFY(source.channels()[0]->parent->origin);
    } else {
      source = parseConfig(QString::fromUtf8(rootText) +
          "GROUP root alarms\n$NOTIFY MAJOR hook\nCHANNEL alarms pv\nGROUP root target\n");
    }
    auto from = std::make_unique<Window>(std::move(source), options(true), false);
    auto tree = from->findChild<QTreeView*>("alarmTree"); QVERIFY(tree);
    tree->setCurrentIndex(tree->model()->index(0, 2, tree->model()->index(0, 0)));
    auto action = from->findChild<QAction*>(cut ? "Cut" : "Copy"); QVERIFY(action);
    action->trigger();
    QCOMPARE(QApplication::clipboard()->text(), QString("alarms"));
    const auto payload = parseConfig(QString::fromUtf8(
        QApplication::clipboard()->mimeData()->data("application/x-qtalh-config")));
    QCOMPARE(payload.root->directives.size(), 1);
    QCOMPARE(payload.root->directives[0].value, QString("hook http://127.0.0.1:1/hook"));
    QCOMPARE(from->document().channels().size(), cut ? 0 : 1);
    std::unique_ptr<Window> separate;
    Window* to = from.get();
    if (sameWindow) {
      const auto parent = tree->model()->index(0, 0);
      tree->setCurrentIndex(tree->model()->index(cut ? 0 : 1, 2, parent));
    } else {
      separate = std::make_unique<Window>(parseConfig("GROUP NULL target\n"), options(true), false);
      to = separate.get();
      from.reset(); // No private clipboard or source-window state may be needed.
    }
    const auto before = writeConfig(to->document(), ConfigText::Edit);
    auto paste = to->findChild<QAction*>("Paste"); QVERIFY(paste); paste->trigger();
    QCOMPARE(to->document().channels().size(), sameWindow && !cut ? 2 : 1);
    auto pv = to->document().channels().last();
    QCOMPARE(pv->parent->name, QString("alarms"));
    QCOMPARE(pv->parent->parent->name, QString("target"));
    QVERIFY(pv->parent->option("NOTIFY").contains("hook"));
    QVERIFY(!pv->parent->origin);
    // External dependencies belong to the document, not the copied alarm group.
    QVERIFY(pv->parent->option("NOTIFY_WEBHOOK").isEmpty());
    const auto settings = configurationNotifications(to->document(), "test", "", "");
    QCOMPARE(settings.destinations.size(), sameWindow ? 2 : 1);
    to->undoEdit(); QCOMPARE(writeConfig(to->document(), ConfigText::Edit), before);
    to->redoEdit(); QCOMPARE(to->document().channels().size(), sameWindow && !cut ? 2 : 1);
  }
  void notificationClipboardHandlesExistingDestinations_data() {
    QTest::addColumn<bool>("internalDefinition");
    QTest::addColumn<bool>("conflict");
    QTest::newRow("external dependency already defined") << false << false;
    QTest::newRow("subtree definition already defined") << true << false;
    QTest::newRow("external dependency conflicts") << false << true;
    QTest::newRow("subtree definition conflicts") << true << true;
  }
  void notificationClipboardHandlesExistingDestinations() {
    QFETCH(bool, internalDefinition); QFETCH(bool, conflict);
    const auto definition = QString("$NOTIFY_WEBHOOK hook http://127.0.0.1:1/hook\n");
    auto from = std::make_unique<Window>(parseConfig(
        "GROUP NULL root\n" + (internalDefinition ? QString() : definition) +
        "GROUP root alarms\n" + (internalDefinition ? definition : QString()) +
        "$NOTIFY MAJOR hook\nCHANNEL alarms pv\n"), options(true), false);
    auto tree = from->findChild<QTreeView*>("alarmTree"); QVERIFY(tree);
    tree->setCurrentIndex(tree->model()->index(0, 2, tree->model()->index(0, 0)));
    auto copy = from->findChild<QAction*>("Copy"); QVERIFY(copy); copy->trigger();
    const auto clipboardPayload = QApplication::clipboard()->mimeData()->data("application/x-qtalh-config");
    from.reset();
    auto to = std::make_unique<Window>(parseConfig("GROUP NULL target\n" +
        (conflict ? QString("$NOTIFY_WEBHOOK hook http://127.0.0.1:1/different\n") : definition)),
        options(true), false);
    const auto original = writeConfig(to->document(), ConfigText::Edit);
    auto paste = to->findChild<QAction*>("Paste"); QVERIFY(paste); paste->trigger();
    QCOMPARE(QApplication::clipboard()->mimeData()->data("application/x-qtalh-config"), clipboardPayload);
    if (conflict) {
      QCOMPARE(writeConfig(to->document(), ConfigText::Edit), original);
      QVERIFY(to->findChild<QLabel*>("messageArea")->text().contains("different definition"));
      to->undoEdit(); QCOMPARE(writeConfig(to->document(), ConfigText::Edit), original);
    } else {
      QCOMPARE(to->document().channels().size(), 1);
      const auto settings = configurationNotifications(to->document(), "test", "", "");
      QCOMPARE(settings.destinations.size(), 1);
      QVERIFY(to->document().channels()[0]->parent->option("NOTIFY_WEBHOOK").isEmpty());
      to->undoEdit(); QCOMPARE(writeConfig(to->document(), ConfigText::Edit), original);
    }
  }
  void dialogs() {
    auto w = std::make_unique<Window>(sample(), options(false), false);
    w->show();
    QStringList names = {"Properties Window", "Display Guidance", "Current Alarm History",
                         "Modify Mask Settings...", "Force Process Variable...", "Force Mask...", "Beep Severity..."};
    for (auto name : names) {
      QAction* action = nullptr;
      for (auto a : w->findChildren<QAction*>())
        if (a->text().remove('&') == name)
          action = a;
      QVERIFY2(action, qPrintable(name));
      action->trigger();
      QCoreApplication::processEvents();
      bool found = false;
      for (auto dialog : w->findChildren<QDialog*>())
        if (dialog->isVisible()) {
          found = true;
          dialog->close();
        }
      QVERIFY2(found, qPrintable(name));
      QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
  }
  void motifFileSelection() {
    if (!legacyAppearance()) {
      QTemporaryDir dir;
      QFile file(dir.filePath("existing.alhConfig"));
      QVERIFY(file.open(QIODevice::WriteOnly)); file.write("reference"); file.close();
      QTimer::singleShot(0, [&] {
        auto dialog = qobject_cast<QFileDialog*>(qApp->activeModalWidget());
        QVERIFY(dialog);
        QVERIFY(dialog->testOption(QFileDialog::DontUseNativeDialog));
        QCOMPARE(dialog->fileMode(), QFileDialog::ExistingFile);
        QCOMPARE(dialog->nameFilters(), QStringList{"Configurations (*.alhConfig)"});
        dialog->selectFile(file.fileName());
        QMetaObject::invokeMethod(dialog, "accept");
      });
      QCOMPARE(chooseFile(nullptr, "Open", dir.path(), "Configurations (*.alhConfig)"), file.fileName());
      QTimer::singleShot(0, [&] {
        auto dialog = qobject_cast<QFileDialog*>(qApp->activeModalWidget());
        QVERIFY(dialog); QCOMPARE(dialog->acceptMode(), QFileDialog::AcceptSave);
        dialog->selectFile(dir.filePath("new.alhConfig"));
        QMetaObject::invokeMethod(dialog, "accept");
      });
      QCOMPARE(chooseFile(nullptr, "Save", dir.path(), "Configurations (*.alhConfig)", true),
               dir.filePath("new.alhConfig"));
      QVERIFY(!QFileInfo::exists(dir.filePath("new.alhConfig")));
      for (bool overwrite : {false, true}) {
        QTimer::singleShot(0, [&] {
          auto dialog = qobject_cast<QFileDialog*>(qApp->activeModalWidget());
          QVERIFY(dialog); dialog->selectFile(file.fileName());
          QTimer::singleShot(0, [&] {
            auto confirmation = qobject_cast<QMessageBox*>(qApp->activeModalWidget());
            QVERIFY(confirmation);
            confirmation->button(overwrite ? QMessageBox::Yes : QMessageBox::No)->click();
          });
          QMetaObject::invokeMethod(dialog, "accept");
          if (!overwrite) { QVERIFY(dialog->isVisible()); dialog->reject(); }
        });
        QCOMPARE(chooseFile(nullptr, "Overwrite", dir.path(), "Configurations (*.alhConfig)", true),
                 overwrite ? file.fileName() : QString());
      }
      QVERIFY(file.open(QIODevice::ReadOnly)); QCOMPARE(file.readAll(), QByteArray("reference")); file.close();
      QTimer::singleShot(0, [] { qobject_cast<QDialog*>(qApp->activeModalWidget())->reject(); });
      QVERIFY(chooseFile(nullptr, "Cancel", dir.path(), "All files (*)").isEmpty());
      return;
    }
    QTemporaryDir dir;
    QVERIFY(QDir(dir.path()).mkdir("child"));
    QFile file(dir.filePath("child/example.alhConfig"));
    QVERIFY(file.open(QIODevice::WriteOnly)); file.write("reference"); file.close();
    QTimer::singleShot(0, [&] {
      auto dialog = qApp->activeModalWidget();
      QVERIFY(dialog);
      auto filter = dialog->findChild<QLineEdit*>("fileFilter");
      auto selection = dialog->findChild<QLineEdit*>("fileSelection");
      QVERIFY(filter); QVERIFY(selection);
      filter->setText(dir.filePath("child/*.alhConfig"));
      QMetaObject::invokeMethod(filter, "returnPressed");
      auto files = dialog->findChild<QListWidget*>("fileNames");
      QCOMPARE(files->count(), 1);
      files->setCurrentRow(0);
      QCOMPARE(selection->text(), file.fileName());
      dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->click();
    });
    QCOMPARE(chooseFile(nullptr, "Open", dir.path(), "Configurations (*.alhConfig)"), file.fileName());
    QTimer::singleShot(0, [&] {
      auto dialog = qApp->activeModalWidget();
      dialog->findChild<QLineEdit*>("fileSelection")->setText("new.alhConfig");
      dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->click();
    });
    QCOMPARE(chooseFile(nullptr, "Save", dir.path(), "Configurations (*.alhConfig)", true),
             dir.filePath("new.alhConfig"));
    QVERIFY(!QFileInfo::exists(dir.filePath("new.alhConfig"))); // Selection does not write.
    QTimer::singleShot(0, [&] {
      qApp->activeModalWidget()->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Cancel)->click();
    });
    QVERIFY(chooseFile(nullptr, "Cancel", dir.path(), "All files (*)").isEmpty());
  }
#ifndef Q_OS_WIN
  void fileSelectionKeepsLocks() {
    // File > Open starts in the configuration directory beside .LOCK and
    // .MESSLOCK. Listing it (the modern dialog sniffs MIME content) must not
    // release this process's master or pending broadcast lock.
    QTemporaryDir dir; QVERIFY(dir.isValid());
    auto o = options(false); o.lock = true; o.broadcast = true;
    o.configDir = dir.path(); o.config = dir.filePath("test.alhConfig");
    saveConfig(parseConfig("GROUP NULL root\nCHANNEL root pv\n"), o.config);
    Logging log(o, "root");
    QVERIFY(log.isMaster());
    QVERIFY(log.sendBroadcast("pending"));
    auto held = [](const QString& path) {
      QProcess probe;
      probe.start("python3", {"-c", "import fcntl,sys; f=open(sys.argv[1],'a+'); "
                              "fcntl.lockf(f,fcntl.LOCK_EX|fcntl.LOCK_NB)", path});
      return probe.waitForFinished() && probe.exitStatus() == QProcess::NormalExit &&
             probe.exitCode() == 1;
    };
    QVERIFY(held(o.config + ".LOCK"));
    QVERIFY(held(o.config + ".MESSLOCK"));
    QTimer::singleShot(0, [&] {
      auto dialog = qobject_cast<QDialog*>(qApp->activeModalWidget());
      QVERIFY(dialog);
      if (auto model = dialog->findChild<QFileSystemModel*>())
        QTRY_VERIFY(!model->type(model->index(o.config)).isEmpty());
      QTest::qWait(500); // Let every directory entry's details be gathered.
      dialog->reject();
    });
    QVERIFY(chooseFile(nullptr, "Alarm Configuration File", o.configDir,
                       "Alarm configurations (*.alhConfig);;All files (*)").isEmpty());
    QVERIFY(log.isMaster());
    QVERIFY(held(o.config + ".LOCK"));
    QVERIFY(held(o.config + ".MESSLOCK"));
  }
#endif
  void forceDialogActions() {
    auto d = parseConfig("GROUP NULL root\n$FORCEPV gate -D--- 1 NE\nCHANNEL root pv\n");
    auto w = std::make_unique<Window>(d, options(false), false);
    for (auto action : w->findChildren<QAction*>())
      if (action->text() == "Force Process Variable...") action->trigger();
    auto dialog = w->findChild<QDialog*>("forcePvDialog");
    QVERIFY(dialog);
    auto pv = dialog->findChild<QLineEdit*>("forcePvName");
    auto buttons = dialog->findChild<QDialogButtonBox*>();
    pv->setText("discarded");
    buttons->button(QDialogButtonBox::Cancel)->click();
    QVERIFY(dialog->isVisible());
    QCOMPARE(pv->text(), QString("gate"));
    pv->setText("new_gate");
    dialog->findChild<QCheckBox*>("maskBit4")->setChecked(true);
    buttons->button(QDialogButtonBox::Apply)->click();
    QCOMPARE(w->document().root->option("FORCEPV"), QString("new_gate -D--L 1 NE"));
    pv->clear();
    buttons->button(QDialogButtonBox::Cancel)->click();
    QCOMPARE(pv->text(), QString("new_gate"));
    buttons->button(QDialogButtonBox::Close)->click();
  }
  void groupMaskActions() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root first -D---\nCHANNEL root second ----L\n");
    auto w = std::make_unique<Window>(d, options(false), false);
    auto trigger = [&](const QString& name) {
      for (auto action : w->findChildren<QAction*>())
        if (action->text() == name) action->trigger();
    };
    trigger("Modify Mask Settings...");
    auto modify = w->findChild<QDialog*>("modifyMaskDialog");
    QVERIFY(modify);
    modify->findChild<QPushButton*>("maskAction0_1")->click();
    auto channels = w->document().channels();
    QCOMPARE(w->alarmEngine().state(channels[0]).mask.text(), QString("CD---"));
    QCOMPARE(w->alarmEngine().state(channels[1]).mask.text(), QString("C---L"));
    modify->close();
    trigger("Force Mask...");
    auto forced = w->findChild<QDialog*>("forceMaskDialog");
    QVERIFY(forced);
    for (int bit = 0; bit < 5; ++bit)
      forced->findChild<QCheckBox*>("maskBit" + QString::number(bit))->setChecked(bit == 2);
    auto buttons = forced->findChild<QDialogButtonBox*>();
    buttons->button(QDialogButtonBox::Apply)->click();
    for (auto channel : channels)
      QCOMPARE(w->alarmEngine().state(channel).mask.text(), QString("--A--"));
    buttons->button(QDialogButtonBox::Reset)->click();
    QCOMPARE(w->alarmEngine().state(channels[0]).mask.text(), QString("-D---"));
    QCOMPARE(w->alarmEngine().state(channels[1]).mask.text(), QString("----L"));
  }
  void explicitLogSearchPaths_data() {
    QTest::addColumn<QString>("name");
    QTest::newRow("ordinary") << QString("alarm");
    QTest::newRow("hidden") << QString(".alarm");
    QTest::newRow("literal-date") << QString("alarm.2026-09-13");
    QTest::newRow("hidden-literal-date") << QString(".alarm.2026-09-13");
  }
  void explicitLogSearchPaths() {
    QFETCH(QString, name);
    QTemporaryDir dir;
    auto write = [&](const QString& path, const QByteArray& text) {
      QFile file(dir.filePath(path)); QVERIFY(file.open(QIODevice::WriteOnly));
      QCOMPARE(file.write(text), qint64(text.size()));
    };
    write(name, "14-Sep-2026 10:00:00 : selected-match\n13-Sep-2026 10:00:00 : out-of-range\n");
    const auto base = name.endsWith("2026-09-13") ? name.left(name.size() - 11) : name;
    write(base + ".2026-09-14", "14-Sep-2026 11:00:00 : sibling-match\n");
    write(base + ".extra.2026-09-14", "14-Sep-2026 12:00:00 : wrong-family-match\n");
    LogSearch request; request.path = dir.filePath(name); request.contains = "match";
    request.from = QDateTime(QDate(2026, 9, 14), QTime(0, 0));
    request.to = request.from.addDays(1).addMSecs(-1);
    const auto result = searchLogs(request);
    QVERIFY2(result.errors.isEmpty(), qPrintable(result.errors.join('\n')));
    QCOMPARE(result.records, 2);
    QCOMPARE(result.text.count("selected-match"), 1);
    QCOMPARE(result.text.count("sibling-match"), 1);
    QVERIFY(!result.text.contains("wrong-family"));
    QVERIFY(!result.text.contains("out-of-range"));
    QVERIFY(result.text.indexOf("selected-match") < result.text.indexOf("sibling-match"));
  }
  void historicalLogSearchMatchesXmlEscapedText() {
    // -xml escapes & < > " in alarm values and operation text (F-119, F-706);
    // the With filter must still find the text the operator types.
    QTemporaryDir dir;
    Options o; o.xml = true; o.maxRecords = 0;
    o.alarmFile = dir.filePath("alarm"); o.opmodFile = dir.filePath("opmod");
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n");
    State state; state.severity = 2; state.status = 3; state.value = "a<b & \"c\"";
    {
      Logging log(o, "RF & vacuum");
      log.operation(nullptr, "Reset <mask> & retry");
      log.alarm(d.channels()[0], state, QDateTime::currentMSecsSinceEpoch());
    }
    LogSearch request;
    request.from = QDateTime::currentDateTime().addSecs(-3600);
    request.to = QDateTime::currentDateTime().addSecs(3600);
    request.path = o.opmodFile;
    for (const auto& text : {"RF & vacuum", "Reset <mask> & retry"}) {
      request.contains = text;
      const auto result = searchLogs(request);
      QVERIFY2(result.errors.isEmpty(), qPrintable(result.errors.join('\n')));
      QCOMPARE(result.records, 1);
    }
    request.path = o.alarmFile; request.contains = "a<b & \"c\"";
    QCOMPARE(searchLogs(request).records, 1);
    request.contains = "&amp;"; // Escaped forms still match the raw record.
    QCOMPARE(searchLogs(request).records, 1);
  }
  void historicalLogSearch() {
    QTemporaryDir dir;
    auto write = [&](const QString& name, const QByteArray& text) {
      QFile file(dir.filePath(name));
      QVERIFY(file.open(QIODevice::WriteOnly));
      QCOMPARE(file.write(text), qint64(text.size()));
    };
    write("alarm.2026-09-10", "10-Sep-2026 11:59:59 : PV before\n"
          "10-Sep-2026 12:00:00 : PV start\n"
          "<entry><date>10-Sep-2026</date> <time>23:00:00</time> PV xml</entry>\n"
          "a header without a timestamp\n");
    write("alarm", "Fri Sep 11 08:00:00 2026 : PV legacy\n");
    write("alarm.2026-09-11", "11-Sep-2026 12:00:00 : PV end\n"
          "11-Sep-2026 12:00:01 : PV after\n11-Sep-2026 10:00:00 : OTHER\n");
    write("alarm.extra.2026-09-11", "11-Sep-2026 09:00:00 : PV wrong family\n");
    write("alarm.2026-09-09", "09-Sep-2026 09:00:00 : PV wrong date\n");
    LogSearch request;
    request.path = dir.filePath("alarm.2026-09-12"); // Today's file need not exist.
    request.contains = "PV";
    request.from = QDateTime(QDate(2026, 9, 10), QTime(12, 0));
    request.to = QDateTime(QDate(2026, 9, 11), QTime(12, 0));
    auto result = searchLogs(request);
    QVERIFY2(result.errors.isEmpty(), qPrintable(result.errors.join('\n')));
    QCOMPARE(result.records, 4);
    QCOMPARE(result.skipped, 1);
    QVERIFY(result.text.indexOf("start") < result.text.indexOf("xml"));
    QVERIFY(result.text.indexOf("xml") < result.text.indexOf("legacy"));
    QVERIFY(result.text.indexOf("legacy") < result.text.indexOf("end"));
    QVERIFY(!result.text.contains("wrong"));
    QVERIFY(!result.text.contains("before"));
    QVERIFY(!result.text.contains("after"));
    request.contains = "pv";
    QCOMPARE(searchLogs(request).records, 0); // Legacy With is case-sensitive.
    request.contains = "PV";
    request.maximumRecords = 2;
    QVERIFY(searchLogs(request).truncated);
    request.maximumRecords = 100000;
    request.maximumBytes = 10;
    QVERIFY(searchLogs(request).truncated);
    QVERIFY(searchLogs(request, [] { return true; }).cancelled);
    request.to = request.from.addSecs(-1);
    QVERIFY(!searchLogs(request).errors.isEmpty());
  }
  void multilineHistoricalSearch_data() {
    QTest::addColumn<bool>("checkpoint");
    QTest::newRow("legacy") << false; QTest::newRow("checkpoint") << true;
  }
  void multilineHistoricalSearch() {
    QFETCH(bool, checkpoint);
    QTemporaryDir dir; const auto path = dir.filePath("alarm");
    const QList<QByteArray> rows = {
      "13-Sep-2026 12:00:00 : newest\nonly-in-continuation C\n",
      "Sun Sep 13 12:00:00 2026 : oldest\nonly-in-continuation A\n",
      "<entry><date>13-Sep-2026</date> <time>12:00:00</time> middle\nonly-in-continuation B</entry>\n"};
    QFile file(path); QVERIFY(file.open(QIODevice::WriteOnly));
    for (const auto& row : rows) file.write(row);
    file.close();
    if (checkpoint) {
      QByteArray slot(64, 0), digest(32, 0); slot.replace(0, 8, "ALHPOS01");
      qToBigEndian<quint64>(4, slot.data() + 8); qToBigEndian<quint64>(3, slot.data() + 16);
      qToBigEndian<quint64>(1, slot.data() + 24);
      for (int index = 0; index < rows.size(); ++index) {
        const auto hash = QCryptographicHash::hash(QByteArray::number(index) + ':' + rows[index], QCryptographicHash::Sha256);
        for (int i = 0; i < digest.size(); ++i) digest[i] = char(digest.at(i) ^ hash.at(i));
      }
      slot.replace(32, 32, digest); slot += QCryptographicHash::hash(slot, QCryptographicHash::Sha256);
      QFile position(path + ".qtalh-position"); QVERIFY(position.open(QIODevice::WriteOnly));
      position.write(slot);
    }
    LogSearch request; request.path = path; request.contains = "only-in-continuation";
    request.from = request.to = QDateTime(QDate(2026, 9, 13), QTime(12, 0));
    const auto result = searchLogs(request);
    QVERIFY(result.errors.isEmpty()); QCOMPARE(result.records, 3); QCOMPARE(result.skipped, 0);
    QCOMPARE(result.text, QString::fromLocal8Bit(checkpoint ? rows[1] + rows[2] + rows[0] : rows[0] + rows[1] + rows[2]));
    request.maximumRecords = 1;
    const auto limited = searchLogs(request); QVERIFY(limited.truncated); QCOMPARE(limited.records, 1);
    QCOMPARE(limited.text, QString::fromLocal8Bit(rows[checkpoint ? 1 : 0]));
    request.maximumRecords = 100; request.maximumBytes = 40;
    QVERIFY(searchLogs(request).truncated);
    request.contains = "absent"; QVERIFY(!searchLogs(request).truncated);
    // Search past multiple chunks and recognize a match spanning their boundary.
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    file.write("13-Sep-2026 12:00:00 : large\n");
    file.write(QByteArray(2 * 64 * 1024 - file.pos() - 2, 'x'));
    file.write("needle\n"); file.close();
    request.contains = "needle"; QVERIFY(searchLogs(request).truncated);
    int polls = 0;
    QVERIFY(searchLogs(request, [&] { return ++polls > 2; }).cancelled);
  }
  void historicalBrowserUi() {
    QTemporaryDir dir;
    QFile file(dir.filePath("events.2026-09-10"));
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write("10-Sep-2026 12:00:59 : wanted\n10-Sep-2026 12:01:00 : outside\n");
    file.close();
    auto o = options(false);
    o.alarmFile = dir.filePath("events");
    o.opmodFile = dir.filePath("events");
    auto w = std::make_unique<Window>(sample(), o, false);
    for (const auto& actionName : {"Browser for Alarm Log", "Browser for Operation Log"}) {
      for (auto action : w->findChildren<QAction*>())
        if (action->text() == actionName) action->trigger();
      auto dialog = w->findChild<QDialog*>(QString(actionName).contains("Alarm")
                                             ? "alarmLogBrowser" : "opmodLogBrowser");
      QVERIFY(dialog);
      auto search = dialog->findChild<QPushButton*>("logSearch");
      QCoreApplication::processEvents();
      QTRY_VERIFY(search->isEnabled());
      dialog->findChild<QDateTimeEdit*>("logFrom")->setDateTime(QDateTime(QDate(2026, 9, 10), QTime(12, 0)));
      dialog->findChild<QDateTimeEdit*>("logTo")->setDateTime(QDateTime(QDate(2026, 9, 10), QTime(12, 0)));
      search->click();
      QTRY_VERIFY(search->isEnabled());
      auto text = dialog->findChild<QPlainTextEdit*>("logResults")->toPlainText();
      QVERIFY(text.contains("wanted"));
      QVERIFY(!text.contains("outside"));
      search->click();
      dialog->close(); // Closing also interrupts and joins any active reader.
      QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
  }
  void selectionFollowingDialogs() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root first -D---\n$FORCEPV gate1 -D--- 1 NE\n"
                         "$BEEPSEVR MAJOR\nCHANNEL root second ----L\n$FORCEPV gate2 ----L 1 NE\n"
                         "$BEEPSEVR INVALID\n");
    auto w = std::make_unique<Window>(d, options(false), false);
    auto view = w->findChild<QTreeView*>("groupContents");
    view->setCurrentIndex(view->model()->index(0, 2));
    for (const auto& name : {"Properties Window", "Modify Mask Settings...", "Force Mask...",
                             "Force Process Variable...", "Beep Severity..."})
      for (auto action : w->findChildren<QAction*>())
        if (action->text() == name) action->trigger();
    auto properties = w->findChild<QDialog*>("propertiesDialog");
    auto force = w->findChild<QDialog*>("forcePvDialog");
    auto masks = w->findChild<QDialog*>("forceMaskDialog");
    auto beep = w->findChild<QDialog*>("beepSeverityDialog");
    QVERIFY(properties && force && masks && beep);
    int savedScroll = 0;
    if (auto tabs = properties->findChild<QTabWidget*>("propertyTabs")) {
      properties->resize(640, 300); tabs->setCurrentIndex(1);
      QCoreApplication::processEvents();
      auto scroll = properties->findChild<QScrollArea*>("propertyForceScroll")->verticalScrollBar();
      savedScroll = qMin(40, scroll->maximum()); QVERIFY(savedScroll > 0);
      scroll->setValue(savedScroll);
    }
    view->setCurrentIndex(view->model()->index(1, 2));
    QTRY_COMPARE(properties->findChild<QLineEdit*>("propertyNAME")->text(), QString("second"));
    QCOMPARE(w->findChild<QDialog*>("propertiesDialog"), properties);
    if (!legacyAppearance()) {
      QCOMPARE(properties->findChild<QTabWidget*>("propertyTabs")->currentIndex(), 1);
      QTRY_COMPARE(properties->findChild<QScrollArea*>("propertyForceScroll")->verticalScrollBar()->value(), savedScroll);
    }
    QCOMPARE(force->findChild<QLineEdit*>("forcePvName")->text(), QString("gate2"));
    QVERIFY(masks->findChild<QCheckBox*>("maskBit4")->isChecked());
    QVERIFY(beep->findChild<QRadioButton*>("beepSeverity3")->isChecked());
    auto second = w->document().channels()[1];
    w->alarmEngine().setMask(second, Mask::parse("C----"));
    w->alarmEngine().setBeep(second, 2);
    QTRY_VERIFY(masks->findChild<QCheckBox*>("maskBit0")->isChecked());
    QTRY_VERIFY(beep->findChild<QRadioButton*>("beepSeverity2")->isChecked());
    // The rebinding must update action targets too, not only labels.
    auto modify = w->findChild<QDialog*>("modifyMaskDialog");
    modify->findChild<QPushButton*>("maskAction1_1")->click();
    QCOMPARE(w->alarmEngine().state(second).mask.text(), QString("CD---"));
    QCOMPARE(w->alarmEngine().state(w->document().channels()[0]).mask.text(), QString("-D---"));
    QCoreApplication::processEvents();
    auto pv = force->findChild<QLineEdit*>("forcePvName");
    pv->setFocus();
    pv->selectAll();
    QTest::keyClicks(pv, "unfinished");
    w->alarmEngine().setBeep(second, 3);
    QTest::qWait(250);
    QCOMPARE(force->findChild<QLineEdit*>("forcePvName")->text(), QString("unfinished"));
    force->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Cancel)->click();
    QCOMPARE(force->findChild<QLineEdit*>("forcePvName")->text(), QString("gate2"));
  }
  void persistentPropertiesApplyCancel() {
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\nGROUP root branch\nCHANNEL root one\nCHANNEL root two\n"),
                                      options(true), false);
    auto view = w->findChild<QTreeView*>("groupContents");
    view->setCurrentIndex(view->model()->index(2, 2));
    for (auto action : w->findChildren<QAction*>())
      if (action->text() == "Properties Window") action->trigger();
    auto dialog = w->findChild<QDialog*>("propertiesDialog");
    QVERIFY(dialog);
    dialog->findChild<QLineEdit*>("propertyALIAS")->setText("saved alias");
    dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Apply)->click();
    QVERIFY(dialog->isVisible());
    QCOMPARE(w->document().channels()[1]->option("ALIAS"), QString("saved alias"));
    QTRY_VERIFY(dialog->findChild<QLineEdit*>("propertyNAME"));
    QCOMPARE(dialog->findChild<QLineEdit*>("propertyNAME")->text(), QString("two"));
    dialog->findChild<QLineEdit*>("propertyALIAS")->setText("discarded");
    dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Cancel)->click();
    QTRY_COMPARE(dialog->findChild<QLineEdit*>("propertyALIAS")->text(), QString("saved alias"));
    w->undoEdit();
    QTRY_VERIFY(dialog->findChild<QLineEdit*>("propertyALIAS"));
    QVERIFY(dialog->findChild<QLineEdit*>("propertyALIAS")->text().isEmpty());
    w->redoEdit();
    QTRY_VERIFY(dialog->findChild<QLineEdit*>("propertyALIAS"));
    QCOMPARE(dialog->findChild<QLineEdit*>("propertyALIAS")->text(), QString("saved alias"));
  }
  void disabledForceIndicator() {
    auto d = parseConfig("GROUP NULL root\n$FORCEPV rootgate -D--- 1 NE\n"
                         "CHANNEL root pv\n$FORCEPV gate -D--- 1 NE\n");
    auto w = std::make_unique<Window>(d, options(false), false);
    auto label = w->findChild<QLabel*>("disabledForcePvCount");
    QVERIFY(label);
    QVERIFY(label->text().isEmpty());
    w->alarmEngine().setForceDisabled(w->document().root.get(), true);
    w->alarmEngine().setForceDisabled(w->document().channels()[0], true);
    QTRY_COMPARE(label->text(), QString("Disabled forcePVs: 2"));
    w->alarmEngine().setForceDisabled(w->document().root.get(), false);
    QTRY_COMPARE(label->text(), QString("Disabled forcePVs: 1"));
    w->alarmEngine().setForceDisabled(w->document().channels()[0], false);
    QTRY_VERIFY(label->text().isEmpty());
  }
  void activateEditedRuntime() {
    QTemporaryDir dir;
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n");
    d.filename = dir.filePath("runtime.alhConfig");
    saveConfig(d, d.filename);
    auto o = options(true);
    o.config = d.filename;
    auto editor = std::make_unique<Window>(d, o, false);
    editor->addNode(false, "unsaved");
    auto before = writeConfig(editor->document());
    Window* runtime = nullptr;
    for (auto action : editor->findChildren<QAction*>())
      if (action->text() == "Activate ALH...") action->trigger();
    for (auto widget : QApplication::topLevelWidgets())
      if (widget != editor.get() && widget->windowTitle() == "Alarm Handler: root")
        runtime = dynamic_cast<Window*>(widget);
    QVERIFY(runtime);
    std::unique_ptr<Window> owner(runtime);
    QCOMPARE(runtime->document().channels().size(), 2);
    QCOMPARE(loadConfig(d.filename).channels().size(), 1); // Activation does not save over disk.
    runtime->alarmEngine().setMask(runtime->document().channels()[0], Mask::parse("-D---"));
    QCOMPARE(writeConfig(editor->document()), before);
    editor.reset();
    QCOMPARE(runtime->document().channels().size(), 2); // Independent window lifetime.
  }
  void debugCommandLine() {
    QTemporaryDir dir;
    auto path = dir.filePath("debug.alhConfig");
    saveConfig(sample(), path);
    auto executable = QDir(QCoreApplication::applicationDirPath()).filePath("qtalh");
    for (bool debug : {false, true}) {
      QProcess process;
      QStringList args{"--validate", path};
      if (debug) args.prepend("-debug");
      process.start(executable, args);
      QVERIFY(process.waitForFinished());
      QCOMPARE(process.exitCode(), 0);
      auto output = process.readAllStandardError();
      QCOMPARE(output.contains("qtalh debug"), debug);
      if (debug) {
        QVERIFY(output.contains("[startup]"));
        QVERIFY(output.contains("[config]"));
      }
    }
  }
  void styleCommandLine() {
    const auto executable = QDir(QCoreApplication::applicationDirPath()).filePath("qtalh");
    QTemporaryDir dir;
    auto config = dir.filePath("style.alhConfig");
    saveConfig(parseConfig("GROUP NULL root\n"), config);
    for (const auto& command : {"--help", "--version", "--validate"}) {
      QProcess process;
      auto env = QProcessEnvironment::systemEnvironment();
      env.remove("DISPLAY"); env.insert("QT_QPA_PLATFORM", "not-a-platform");
      process.setProcessEnvironment(env);
      process.start(executable, {"-style=unknown", command, config});
      QVERIFY(process.waitForFinished()); QCOMPARE(process.exitCode(), 0);
    }
    {
      QProcess process;
      process.start(executable, {"-platform", "offscreen", "-style=unknown", config});
      QVERIFY(process.waitForFinished()); QCOMPARE(process.exitCode(), 1);
      auto error = process.readAllStandardError();
      QVERIFY(error.contains("Unknown widget style")); QVERIFY(error.contains("Fusion"));
    }
    for (const auto& style : QStringList{"", "modern", "motif", "FuSiOn"}) {
      QProcess process;
      auto env = QProcessEnvironment::systemEnvironment();
      env.insert("QT_STYLE_OVERRIDE", "Fusion");
      process.setProcessEnvironment(env);
      process.setReadChannel(QProcess::StandardError);
      QStringList arguments{"-platform", "offscreen", "-c", "-D", "-s", "-debug", config};
      if (!style.isEmpty()) arguments.prepend("-style=" + style);
      process.start(executable, arguments);
      QVERIFY(process.waitForStarted());
      QByteArray output;
      for (int attempt = 0; attempt < 10 && !output.contains("[appearance]"); ++attempt) {
        process.waitForReadyRead(500); output += process.readAllStandardError();
      }
      process.terminate();
      if (!process.waitForFinished(3000)) { process.kill(); process.waitForFinished(); }
      const char* expected = style == "FuSiOn" ? "style=fusion" : style == "motif" ? "style=motif" : "style=modern";
      QVERIFY2(output.contains(expected), output.constData());
      QVERIFY(!output.contains("invalid style override"));
    }
  }
  void numericLocaleCommandLine() {
    // QApplication adopts the user's locale on Unix. FORCEPV values and CALC
    // literals still use '.' decimals, as in legacy ALH and --validate.
    const QByteArray previous = std::setlocale(LC_NUMERIC, nullptr);
    QByteArray comma;
    for (const char* name : {"de_DE.UTF-8", "de_DE.utf8", "fr_FR.UTF-8", "fr_FR.utf8"})
      if (std::setlocale(LC_NUMERIC, name) && std::localeconv()->decimal_point[0] == ',') {
        comma = name;
        break;
      }
    std::setlocale(LC_NUMERIC, previous.constData());
    if (comma.isEmpty()) QSKIP("No comma-decimal locale is installed");
    const auto executable = QDir(QCoreApplication::applicationDirPath()).filePath("qtalh");
    QTemporaryDir dir;
    auto run = [&](const QString& name, const QByteArray& text) {
      const auto path = dir.filePath(name);
      QFile file(path);
      if (!file.open(QIODevice::WriteOnly) || file.write(text) != text.size()) return QByteArray();
      file.close();
      QProcess process;
      auto env = QProcessEnvironment::systemEnvironment();
      env.insert("LC_ALL", comma);
      process.setProcessEnvironment(env);
      process.setWorkingDirectory(dir.path());
      process.setReadChannel(QProcess::StandardError);
      process.start(executable, {"-platform", "offscreen", "-S", "-D", "-s", "-noerrorpopup",
                                 "-debug", "-l", dir.path(), path});
      if (!process.waitForStarted()) return QByteArray();
      QByteArray output;
      for (int attempt = 0; attempt < 20 && !output.contains("Force Mask") &&
                            process.state() == QProcess::Running; ++attempt) {
        process.waitForReadyRead(500); output += process.readAllStandardError();
      }
      process.terminate();
      if (!process.waitForFinished(3000)) { process.kill(); process.waitForFinished(); }
      return output + process.readAllStandardError();
    };
    // The constant 1.5 result matches force value 1.5 (not a truncated 1).
    auto output = run("force.alhConfig", "GROUP NULL root\n$FORCEPV CALC -D--- 1.5 2.5\n"
                                          "$FORCEPV_CALC A\n$FORCEPV_CALC_A 1.5\n");
    QVERIFY2(output.contains("root: Force Mask -D---"), output.constData());
    // A decimal CALC literal compiles.
    output = run("calc.alhConfig", "GROUP NULL root\n$FORCEPV CALC -D--- 1 NE\n"
                                   "$FORCEPV_CALC A>0.5\n$FORCEPV_CALC_A 0.75\n");
    QVERIFY2(output.contains("root: Force Mask -D---"), output.constData());
  }
  void versionIdentifiesQtalhRelease() {
    // Bug reports must be able to tell QtALH releases apart, so --version and
    // About name the QtALH release, not only the legacy ALH base version.
    QProcess process;
    process.start(QDir(QCoreApplication::applicationDirPath()).filePath("qtalh"), {"--version"});
    QVERIFY(process.waitForFinished()); QCOMPARE(process.exitCode(), 0);
    const auto output = QString::fromLocal8Bit(process.readAllStandardOutput()).trimmed();
    const auto match = QRegularExpression("^QtALH (\\d+\\.\\d+\\.\\d+\\S*) \\(based on ALH \\d+\\.\\d+\\.\\d+\\) Qt ")
                           .match(output);
    QVERIFY2(match.hasMatch(), qPrintable(output));
    QString about;
    QTimer::singleShot(0, [&] {
      auto dialog = qobject_cast<QDialog*>(qApp->activeModalWidget());
      if (!dialog) return;
      for (auto label : dialog->findChildren<QLabel*>()) about += label->text();
      dialog->reject();
    });
    showAbout(nullptr);
    QVERIFY2(about.contains("Version " + match.captured(1)), qPrintable(about));
  }
  void propertiesEditRoundTrip() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv -D---\n$ACKPV ack 2\n"
                         "$FORCEPV gate -D--- 1 NE\n$ALARMCOUNTFILTER 2 10\n"
                         "$SEVRCOMMAND UP_MAJOR command\n$STATCOMMAND HIHI status-command\n"
                         "$GUIDANCE https://example.invalid/help\n$GUIDANCE\nOperator instructions\n$END\n"
                         "$GUIDANCE\nAdditional instructions\n$END\n");
    auto w = std::make_unique<Window>(d, options(true), false);
    auto view = w->findChild<QTreeView*>("groupContents");
    auto index = view->model()->index(0, 2);
    QVERIFY(QMetaObject::invokeMethod(view, "clicked", Qt::DirectConnection, Q_ARG(QModelIndex, index)));
    for (auto action : w->findChildren<QAction*>())
      if (action->text() == "Properties Window") action->trigger();
    auto dialog = w->findChild<QDialog*>("propertiesDialog");
    QVERIFY(dialog);
    dialog->findChild<QLineEdit*>("propertyALIAS")->setText("Edited alarm");
    dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Apply)->click();
    auto n = w->document().channels()[0];
    QCOMPARE(n->option("ALIAS"), QString("Edited alarm"));
    QVERIFY(n->option("BEEPSEVR").isEmpty());
    QCOMPARE(n->option("FORCEPV"), QString("gate -D--- 1 NE"));
    QCOMPARE(n->option("ACKPV"), QString("ack 2"));
    QCOMPARE(n->option("ALARMCOUNTFILTER"), QString("2 10"));
    QCOMPARE(n->option("SEVRCOMMAND"), QString("UP_MAJOR command"));
    QCOMPARE(n->option("STATCOMMAND"), QString("HIHI status-command"));
    QCOMPARE(n->option("GUIDANCE"), QString("https://example.invalid/help"));
    QCOMPARE(n->option("GUIDANCE_TEXT"), QString("Operator instructions\nAdditional instructions"));
    QTemporaryDir saved; QVERIFY(saved.isValid());
    const auto path = saved.filePath("guidance.alhConfig");
    w->saveTo(path);
    QCOMPARE(loadConfig(path).channels()[0]->option("GUIDANCE_TEXT"),
             QString("Operator instructions\nAdditional instructions"));
    QVERIFY(n->mask[Disable]);
    w->undoEdit();
    QVERIFY(w->document().channels()[0]->option("ALIAS").isEmpty());
  }
  void filtering() {
    auto d = sample();
    Engine e(d);
    auto channels = d.channels();
    for (auto n : channels)
      e.event(n, {0, 0, 0, 1, "0"});
    AlarmModel m(&d, &e, true);
    m.setFilter(1);
    QCOMPARE(m.rowCount(), 0);
    e.event(channels[0], {3, 2, 2, 1, "1"});
    m.refresh();
    QCOMPARE(m.rowCount(), 1);
    QCOMPARE(m.rowCount(m.index(0, 0)), 1);
  }
  void activeFilterRetainsTransientAlarms() {
    auto d = sample();
    Engine e(d);
    for (auto n : d.channels())
      e.event(n, {0, 0, 0, 1, "0"});
    auto n = d.channels()[0];
    AlarmModel tree(&d, &e, true), group(&d, &e, false);
    group.setGroup(n->parent);
    tree.setFilter(1);
    group.setFilter(1);
    e.event(n, {3, 2, 2, 1, "99"});
    e.event(n, {0, 0, 2, 1, "0"});
    tree.refresh();
    group.refresh();
    QCOMPARE(tree.rowCount(), 1);
    QCOMPARE(tree.rowCount(tree.index(0, 0)), 1);
    QCOMPARE(group.rowCount(), 1);
    e.acknowledge(n);
    tree.refresh();
    group.refresh();
    QCOMPARE(tree.rowCount(), 0);
    QCOMPARE(group.rowCount(), 0);
  }
  void manualMasksResetSilenceCurrent_data() {
    QTest::addColumn<bool>("group"); QTest::addColumn<int>("action");
    for (bool group : {false, true}) for (int action : {0, 1, 2})
      QTest::newRow(qPrintable(QString("group-%1-action-%2").arg(group).arg(action))) << group << action;
  }
  void manualMasksResetSilenceCurrent() {
    QFETCH(bool, group); QFETCH(int, action);
    auto o = options(false); o.silent = false;
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\nCHANNEL root pv\n"), o, false);
    auto& e = w->alarmEngine(); auto n = w->document().channels()[0];
    e.event(n, {3, 2, 0, 1, "20"});
    if (!group) {
      auto view = w->findChild<QTreeView*>("groupContents");
      view->setCurrentIndex(view->model()->index(0, 2));
    }
    e.silenceCurrent = true; QVERIFY(!e.audible());
    auto menuAction = w->findChild<QAction*>(action == 0 ? "Modify Mask Settings..." : "Force Mask...");
    QVERIFY(menuAction); menuAction->trigger();
    if (action == 0) {
      auto dialog = w->findChild<QDialog*>("modifyMaskDialog"); QVERIFY(dialog);
      auto button = dialog->findChild<QPushButton*>("maskAction4_1"); QVERIFY(button);
      button->click();
    } else {
      auto dialog = w->findChild<QDialog*>("forceMaskDialog"); QVERIFY(dialog);
      auto buttons = dialog->findChild<QDialogButtonBox*>(); QVERIFY(buttons);
      buttons->button(action == 1 ? QDialogButtonBox::Apply : QDialogButtonBox::Reset)->click();
    }
    QVERIFY(!e.silenceCurrent); QVERIFY(e.audible());
    QCOMPARE(e.state(n).unack, 2); // Resuming sound must not acknowledge the alarm.
  }
  void manualNoAckCancelsTimer() {
    auto w = std::make_unique<Window>(sample(), options(false), false);
    auto& e = w->alarmEngine();
    qint64 time = 1000;
    e.now = e.monotonicNow = [&] { return time; };
    auto root = w->document().root.get();
    e.noAck(root, true);
    e.noAck(w->document().channels()[0], true);
    for (auto action : w->findChildren<QAction*>())
      if (action->text() == "Modify Mask Settings...")
        action->trigger();
    QDialog* dialog = nullptr;
    for (auto candidate : w->findChildren<QDialog*>())
      if (candidate->windowTitle() == "Modify Mask Settings")
        dialog = candidate;
    QVERIFY(dialog);
    auto noAck = dialog->findChild<QPushButton*>("maskAction2_1");
    QVERIFY(noAck);
    noAck->click(); // Explicitly set NoAck On, without changing other fields.
    QCOMPARE(e.state(root).noAckUntil, qint64(0));
    time += 3600001;
    e.tick();
    for (auto n : w->document().channels()) {
      QVERIFY(e.state(n).mask[Ack]);
      QCOMPARE(e.state(n).noAckUntil, qint64(0));
    }
  }
  void expandViewActions_data() {
    QTest::addColumn<bool>("editor"); QTest::addColumn<int>("column");
    for (bool editor : {false, true})
      for (int column : {0, 2, 3, 6})
        QTest::newRow(qPrintable(QString("%1-column-%2").arg(editor ? "editor" : "runtime").arg(column)))
            << editor << column;
  }
  void expandViewActions() {
    QFETCH(bool, editor); QFETCH(int, column);
    auto w = std::make_unique<Window>(parseConfig(
        "GROUP NULL root\nGROUP root A\nGROUP A B\nGROUP B C\nCHANNEL C one\n"
        "GROUP root X\nGROUP X Y\nCHANNEL Y two\n"), options(editor), false);
    w->show();
    auto tree = w->findChild<QTreeView*>("alarmTree");
    auto model = tree->model();
    const auto root = model->index(0, 0);
    const auto a = model->index(0, 0, root), b = model->index(0, 0, a);
    const auto x = model->index(1, 0, root);
    auto trigger = [&](const QString& title) {
      for (auto action : w->findChildren<QAction*>())
        if (action->text() == title) { action->trigger(); return; }
      QFAIL("View action missing");
    };
    tree->collapseAll(); tree->expand(root);
    tree->setCurrentIndex(a.sibling(a.row(), column));
    trigger("Expand Branch");
    QVERIFY(tree->isExpanded(a)); QVERIFY(tree->isExpanded(b));
    QVERIFY(!tree->isExpanded(x));
    trigger("Collapse Branch"); QVERIFY(!tree->isExpanded(a));
    trigger("Expand One Level");
    QVERIFY(tree->isExpanded(a)); QVERIFY(!tree->isExpanded(b));
    trigger("Expand One Level"); QVERIFY(!tree->isExpanded(a));
    trigger("Expand One Level"); QVERIFY(tree->isExpanded(a));
    trigger("Expand All");
    QVERIFY(tree->isExpanded(root)); QVERIFY(tree->isExpanded(a));
    QVERIFY(tree->isExpanded(b)); QVERIFY(tree->isExpanded(x));
    trigger("Collapse Branch"); QVERIFY(!tree->isExpanded(a)); QVERIFY(tree->isExpanded(x));
    tree->collapseAll(); tree->setCurrentIndex(QModelIndex());
    trigger("Expand Branch"); QVERIFY(!tree->isExpanded(root));
    tree->expand(root); tree->setCurrentIndex(a.sibling(a.row(), column));
    w->activateWindow(); tree->setFocus(); QCoreApplication::processEvents();
    QTest::keyClick(tree, Qt::Key_Asterisk);
    QVERIFY(tree->isExpanded(a)); QVERIFY(tree->isExpanded(b));
    QTest::keyClick(tree, Qt::Key_Minus); QVERIFY(!tree->isExpanded(a));
    QTest::keyClick(tree, Qt::Key_Plus);
    QVERIFY(tree->isExpanded(a)); QVERIFY(!tree->isExpanded(b));
    QTest::keyClick(tree, Qt::Key_Plus); QVERIFY(!tree->isExpanded(a));
    QTest::keyClick(tree, Qt::Key_Asterisk, Qt::ControlModifier);
    QVERIFY(tree->isExpanded(a)); QVERIFY(tree->isExpanded(b)); QVERIFY(tree->isExpanded(x));
  }

  void cocoaSelectionSurvivesTableChanges() {
#if !defined(Q_OS_MACOS) || QT_VERSION < QT_VERSION_CHECK(6, 11, 0) || QT_VERSION >= QT_VERSION_CHECK(6, 12, 0)
    QSKIP("Regression for Qt 6.11 Cocoa accessibility");
#else
    if (QGuiApplication::platformName() != "cocoa")
      QSKIP("Run with QT_QPA_PLATFORM=cocoa for native selection queries");
    QAccessible::setActive(true); // Deliver model changes as with VoiceOver/Computer Use.
    // Cache an empty native table, then add and select multiple columns. Cocoa
    // may rebuild its rows while converting the first selected cell, deleting
    // accessible siblings that the unpatched traversal still intends to visit.
    QTreeView view;
    QStandardItemModel model(0, 9);
    view.setModel(&model);
    view.setSelectionBehavior(QAbstractItemView::SelectRows);
    view.setSelectionMode(QAbstractItemView::ExtendedSelection);
    view.resize(1100, 300); // All nine columns must be visible to native AX.
    view.show();
    QCoreApplication::processEvents();
    QCOMPARE(cocoaSelectedChildCount(&view), 0);
    for (int rows : {2, 0, 3, 1}) {
      model.setRowCount(rows);
      for (int row = 0; row < rows; ++row)
        for (int col = 0; col < 9; ++col)
          model.setData(model.index(row, col), QString("%1:%2").arg(row).arg(col));
      view.selectAll();
      QCoreApplication::processEvents();
      for (int query = 0; query < 3; ++query)
        QVERIFY(cocoaSelectedChildCount(&view) >= 0);
      // A second query must see the complete live selection after any rebuild.
      QCOMPARE(cocoaSelectedChildCount(&view), rows * 9);
    }
#endif
  }

  void cancelledRowSelection_data() {
    QTest::addColumn<bool>("editor");
    QTest::addColumn<bool>("treePane");
    QTest::newRow("runtime-tree") << false << true;
    QTest::newRow("runtime-group") << false << false;
    QTest::newRow("editor-tree") << true << true;
    QTest::newRow("editor-group") << true << false;
  }
  void cancelledRowSelection() {
    QFETCH(bool, editor);
    QFETCH(bool, treePane);
    auto w = std::make_unique<Window>(parseConfig(treePane
        ? "GROUP NULL root\nGROUP root first\nCHANNEL first one\nGROUP root second\nCHANNEL second two\n"
        : "GROUP NULL root\nCHANNEL root first\nCHANNEL root second\n"), options(editor), false);
    w->show(); QCoreApplication::processEvents();
    auto tree = w->findChild<QTreeView*>("alarmTree");
    auto group = w->findChild<QTreeView*>("groupContents");
    auto view = treePane ? tree : group;
    const auto parent = treePane ? tree->model()->index(0, 0) : QModelIndex();
    const auto first = view->model()->index(0, 2, parent);
    const auto second = view->model()->index(1, 2, parent);
    view->setCurrentIndex(first);
    QCoreApplication::processEvents();
    const auto contents = group->model()->index(0, 2).data().toString();
    const auto point = view->visualRect(second).center();
    const auto blank = QPoint(view->viewport()->width() / 2, view->viewport()->height() - 10);
    QVERIFY(!view->indexAt(blank).isValid());
    for (const auto release : {blank, view->visualRect(first).center()}) {
      QTest::mousePress(view->viewport(), Qt::LeftButton, Qt::NoModifier, point);
      QCOMPARE(view->currentIndex(), first);
      QCOMPARE(group->model()->index(0, 2).data().toString(), contents);
      QTest::mouseMove(view->viewport(), release);
      QTest::mouseRelease(view->viewport(), Qt::LeftButton, Qt::NoModifier, release);
      QCOMPARE(view->currentIndex(), first);
      QCOMPARE(group->model()->index(0, 2).data().toString(), contents);
    }
    QTest::mouseClick(view->viewport(), Qt::LeftButton, Qt::NoModifier, point);
    QCOMPARE(view->currentIndex(), second);
    if (treePane) QCOMPARE(group->model()->index(0, 2).data().toString(), QString("two"));
  }

  void mouseNavigation_data() {
    QTest::addColumn<bool>("editor");
    QTest::newRow("runtime") << false;
    QTest::newRow("editor") << true;
  }
  void mouseNavigation() {
    QFETCH(bool, editor);
    auto w = std::make_unique<Window>(parseConfig(
        "GROUP NULL root\nGROUP root A\nGROUP A B\nGROUP B C\nCHANNEL C one\n"
        "GROUP root X\nCHANNEL X two\n"), options(editor), false);
    w->show(); QCoreApplication::processEvents();
    auto tree = w->findChild<QTreeView*>("alarmTree");
    auto group = w->findChild<QTreeView*>("groupContents");
    const auto root = tree->model()->index(0, 0);
    const auto a = tree->model()->index(0, 0, root);
    const auto b = tree->model()->index(0, 0, a);
    const auto c = tree->model()->index(0, 0, b);
    auto doubleClick = [](QTreeView* view, QModelIndex index) {
      const auto point = view->visualRect(index).center();
      QTest::mouseClick(view->viewport(), Qt::LeftButton, Qt::NoModifier, point);
      QTest::mouseDClick(view->viewport(), Qt::LeftButton, Qt::NoModifier, point);
      QTest::mouseRelease(view->viewport(), Qt::LeftButton, Qt::NoModifier, point);
    };
    for (auto view : {tree, group}) {
      tree->setCurrentIndex(root.sibling(0, 2));
      for (bool expanded : {false, true}) {
        tree->collapseAll(); tree->expand(root);
        if (expanded) { tree->expand(a); tree->expand(b); }
        QCoreApplication::processEvents();
        const auto arrow = view == tree ? a.sibling(a.row(), 3) : group->model()->index(0, 3);
        doubleClick(view, arrow);
        QVERIFY(tree->isExpanded(a)); QVERIFY(tree->isExpanded(b));
        QCOMPARE(tree->currentIndex(), root.sibling(0, 2));
        QCOMPARE(group->model()->index(0, 2).data().toString(), QString("A"));
        QTest::qWait(QApplication::doubleClickInterval() + 30);
        QVERIFY(tree->isExpanded(a)); QVERIFY(tree->isExpanded(b));
      }
    }
    doubleClick(group, group->model()->index(0, 2));
    QCOMPARE(tree->currentIndex(), a.sibling(a.row(), 2));
    QCOMPARE(group->model()->index(0, 2).data().toString(), QString("B"));
    QVERIFY(!group->currentIndex().isValid());
    for (auto action : w->findChildren<QAction*>())
      if (action->text() == "Collapse Branch") action->trigger();
    QVERIFY(!tree->isExpanded(a));
    tree->expand(a); tree->expand(b); tree->setCurrentIndex(c.sibling(c.row(), 2));
    doubleClick(group, group->model()->index(0, 2));
    QVERIFY(!w->findChild<QDialog*>("propertiesDialog"));
    QCOMPARE(group->currentIndex(), group->model()->index(0, 2));
    for (int column : {0, 1, 6, 7, 8}) {
      auto index = group->model()->index(0, column);
      if (!group->visualRect(index).isEmpty()) doubleClick(group, index);
      if (!(editor && column >= 6)) QVERIFY(!w->findChild<QDialog*>("propertiesDialog"));
      QCOMPARE(group->model()->index(0, 2).data().toString(), QString("one"));
    }
  }
  void rowButtonsPreserveSelection_data() {
    QTest::addColumn<bool>("treePane");
    QTest::newRow("tree") << true;
    QTest::newRow("group") << false;
  }
  void rowButtonsPreserveSelection() {
    QFETCH(bool, treePane);
    auto d = parseConfig(treePane
        ? "GROUP NULL root\nGROUP root first\nCHANNEL first one\nGROUP root second\n"
          "$GUIDANCE\nSecond guidance\n$END\n$COMMAND First choice!unused-one!Second choice!unused-two\nCHANNEL second two\n"
        : "GROUP NULL root\nCHANNEL root first\nCHANNEL root second\n"
          "$GUIDANCE\nSecond guidance\n$END\n$COMMAND First choice!unused-one!Second choice!unused-two\n");
    auto w = std::make_unique<Window>(d, options(false), false);
    const auto nodes = w->document().channels();
    for (auto node : nodes) w->alarmEngine().event(node, {3, 2, 2, 1, "12"});
    w->show(); QCoreApplication::processEvents();
    auto view = w->findChild<QTreeView*>(treePane ? "alarmTree" : "groupContents");
    const auto parent = treePane ? view->model()->index(0, 0) : QModelIndex();
    const auto first = view->model()->index(0, 2, parent);
    view->setCurrentIndex(first);
    for (auto action : w->findChildren<QAction*>())
      if (action->text() == "Properties Window") action->trigger();
    auto properties = w->findChild<QDialog*>("propertiesDialog"); QVERIFY(properties);
    for (int column : {0, 4, 5}) {
      const auto index = view->model()->index(1, column, parent);
      const auto point = view->visualRect(index).center();
      QCOMPARE(view->indexAt(point), index);
      QTest::mouseClick(view->viewport(), Qt::LeftButton, Qt::NoModifier, point);
      QTest::mouseDClick(view->viewport(), Qt::LeftButton, Qt::NoModifier, point);
      QTest::mouseRelease(view->viewport(), Qt::LeftButton, Qt::NoModifier, point);
      QCoreApplication::processEvents();
      QCOMPARE(view->currentIndex(), first);
      QCOMPARE(properties->findChild<QLineEdit*>("propertyNAME")->text(), QString("first"));
      if (column == 4) {
        bool found = false;
        for (auto dialog : w->findChildren<QDialog*>())
          if (dialog->windowTitle() == "Guidance: second") {
            QCOMPARE(dialog->findChild<QPlainTextEdit*>()->toPlainText(), QString("Second guidance"));
            found = true; dialog->close();
          }
        QVERIFY(found);
      }
      if (column == 5) {
        bool found = false;
        for (auto menu : w->findChildren<QMenu*>())
          if (menu->isVisible() && !menu->actions().isEmpty() && menu->actions().first()->text() == "First choice") {
            found = true; menu->close();
          }
        QVERIFY(found);
      }
    }
    QCOMPARE(w->alarmEngine().state(nodes[0]).unack, 2);
    QCOMPARE(w->alarmEngine().state(nodes[1]).unack, 0);
    for (auto action : w->findChildren<QAction*>())
      if (action->text().contains("Acknowledge Alarm")) action->trigger();
    QCOMPARE(w->alarmEngine().state(nodes[0]).unack, 0);
  }
  void middleButtonNameCopy_data() {
    QTest::addColumn<bool>("treePane"); QTest::addColumn<int>("row");
    QTest::newRow("left group") << true << 0;
    QTest::newRow("right group") << false << 0;
    QTest::newRow("channel") << false << 1;
  }
  void middleButtonNameCopy() {
    QFETCH(bool, treePane); QFETCH(int, row);
    auto d = parseConfig("GROUP NULL root\nGROUP root branch\nCHANNEL branch child\nCHANNEL root test:pv\n");
    Engine engine(d); AlarmModel model(&d, &engine, treePane);
    AlarmView view(treePane); view.setModel(&model); view.resize(800, 200); view.show();
    QCoreApplication::processEvents();
    auto clipboard = QApplication::clipboard();
    clipboard->setText("previous clipboard");
    if (clipboard->supportsSelection()) clipboard->setText("previous selection", QClipboard::Selection);
    const auto index = model.index(row, 2);
    const auto selected = view.currentIndex();
    const auto expected = index.data().toString();
    const auto point = view.visualRect(index).center();
    QTest::mouseMove(view.viewport(), point);
    QCOMPARE(clipboard->text(), QString("previous clipboard"));
    QTest::mouseClick(view.viewport(), Qt::MiddleButton, Qt::NoModifier, point);
    QCOMPARE(view.currentIndex(), selected);
    QCOMPARE(clipboard->text(), expected);
    if (clipboard->supportsSelection()) QCOMPARE(clipboard->text(QClipboard::Selection), expected);
    // Non-name controls must leave the copied name alone.
    QTest::mouseClick(view.viewport(), Qt::MiddleButton, Qt::NoModifier,
                      view.visualRect(model.index(row, 0)).center());
    QCOMPARE(clipboard->text(), expected);
    view.hide(); // Copy remains available after leaving the source, without a drag/drop.
    QPlainTextEdit destination; destination.show(); destination.setFocus();
    QCoreApplication::processEvents();
    destination.paste();
    QCOMPARE(destination.toPlainText(), expected);
    if (clipboard->supportsSelection()) {
      destination.clear();
      QTest::mouseClick(destination.viewport(), Qt::MiddleButton, Qt::NoModifier, QPoint(10, 10));
      QTRY_COMPARE(destination.toPlainText(), expected);
    }
  }

  void middleButtonNameDrag() {
    class DragView : public AlarmView {
    public:
      DragView() : AlarmView(false) {}
      QStringList dragged;
      QPixmap preview;
      void executeNameDrag(QDrag* drag) override {
        dragged << drag->mimeData()->text();
        preview = drag->pixmap();
      }
    };
    auto d = parseConfig("GROUP NULL root\nCHANNEL root first\nCHANNEL root second\n");
    Engine engine(d); AlarmModel model(&d, &engine, false);
    DragView view; view.setModel(&model); view.resize(800, 200); view.show();
    QCoreApplication::processEvents();
    const auto first = model.index(0, 2), second = model.index(1, 2);
    view.setCurrentIndex(first);
    auto drag = [&](QModelIndex index, Qt::MouseButton button) {
      const auto point = view.visualRect(index).center();
      QTest::mousePress(view.viewport(), button, Qt::NoModifier, point);
      const auto movePoint = point + QPoint(QApplication::startDragDistance() + 2, 0);
      QMouseEvent move(QEvent::MouseMove, movePoint, view.viewport()->mapToGlobal(movePoint),
                       Qt::NoButton, button, Qt::NoModifier);
      QApplication::sendEvent(view.viewport(), &move);
      QTest::mouseRelease(view.viewport(), button, Qt::NoModifier, point);
    };
    drag(second, Qt::MiddleButton);
    QCOMPARE(view.dragged, QStringList({"second"}));
    QCOMPARE(QApplication::clipboard()->text(), QString("second"));
    if (QApplication::clipboard()->supportsSelection())
      QCOMPARE(QApplication::clipboard()->text(QClipboard::Selection), QString("second"));
    QVERIFY(!view.preview.isNull());
    QVERIFY(view.preview.width() >= QFontMetrics(QToolTip::font()).horizontalAdvance("second"));
    QCOMPARE(view.currentIndex(), first);
    drag(model.index(1, 0), Qt::MiddleButton);
    QCOMPARE(view.dragged.size(), 1);
    drag(second, Qt::LeftButton);
    QCOMPARE(view.dragged.size(), 1);
    QCOMPARE(view.currentIndex(), second);
    QVERIFY(!second.data(Qt::ToolTipRole).toString().contains("middle mouse button"));
    QVERIFY(model.flags(second) & Qt::ItemIsDragEnabled);
    QVERIFY(!(model.flags(model.index(1, 0)) & Qt::ItemIsDragEnabled));
    // A reset invalidates an armed drag or delayed arrow; no old node may be used.
    QTest::mousePress(view.viewport(), Qt::MiddleButton, Qt::NoModifier, view.visualRect(second).center());
    model.reset(&d, &engine);
    const QPoint movePoint(500, 100);
    QMouseEvent move(QEvent::MouseMove, movePoint, view.viewport()->mapToGlobal(movePoint),
                     Qt::NoButton, Qt::MiddleButton, Qt::NoModifier);
    QApplication::sendEvent(view.viewport(), &move);
    QCOMPARE(view.dragged.size(), 1);
  }

  void channelSelectionFeedback_data() {
    QTest::addColumn<int>("filter");
    QTest::newRow("all") << 0;
    QTest::newRow("active") << 1;
  }
  void channelSelectionFeedback() {
    QFETCH(int, filter);
    auto opts = options(false); opts.filter = filter;
    auto w = std::make_unique<Window>(parseConfig(
        "GROUP NULL root\nCHANNEL root first\nCHANNEL root second\n"), opts, false);
    auto& engine = w->alarmEngine(); const auto nodes = w->document().channels();
    for (auto node : nodes) engine.event(node, {3, 2, 2, 1, "12"});
    w->show();
    auto view = w->findChild<QTreeView*>("groupContents");
    QTRY_COMPARE(view->model()->rowCount(), 2);
    QCoreApplication::processEvents();
    auto clickName = [&](int row) {
      const auto index = view->model()->index(row, 2);
      QTest::mouseClick(view->viewport(), Qt::LeftButton, Qt::NoModifier,
                        view->visualRect(index).center());
    };
    auto checkBevel = [&](int row, bool down) {
      if (!legacyAppearance()) return;
      const auto image = view->viewport()->grab().toImage();
      const auto rect = view->visualRect(view->model()->index(row, 2));
      const auto point = (rect.topLeft() + QPoint(5, 0)) * image.devicePixelRatio();
      QCOMPARE(image.pixelColor(point), QColor(down ? "#5f696d" : "#dde6e9"));
    };
    clickName(0); checkBevel(0, true); checkBevel(1, false);
    QCOMPARE(engine.state(nodes[0]).unack, 2); QCOMPARE(engine.state(nodes[1]).unack, 2);
    for (auto action : w->findChildren<QAction*>())
      if (action->text() == "Properties Window") action->trigger();
    auto properties = w->findChild<QDialog*>("propertiesDialog"); QVERIFY(properties);
    QCOMPARE(properties->findChild<QLineEdit*>("propertyNAME")->text(), QString("first"));
    checkBevel(0, true); // Opening another window must not remove the selection indicator.
    clickName(1);
    QTRY_COMPARE(properties->findChild<QLineEdit*>("propertyNAME")->text(), QString("second"));
    checkBevel(0, false); checkBevel(1, true);
    engine.event(nodes[1], {3, 2, 2, 1, "13"});
    QTest::qWait(1200); checkBevel(1, true);
    for (auto action : w->findChildren<QAction*>())
      if (action->text().contains("Acknowledge Alarm")) action->trigger();
    QCOMPARE(engine.state(nodes[0]).unack, 2); QCOMPARE(engine.state(nodes[1]).unack, 0);
    QDir().mkpath(TEST_OUTPUT);
    QVERIFY(w->grab().save(QString(TEST_OUTPUT) + "/" + artifactStyle() + "-channel-selection.png"));
  }

  void filteredPendingClicks_data() {
    QTest::addColumn<bool>("treePane");
    QTest::addColumn<int>("filter");
    QTest::addColumn<QString>("change");
    for (bool tree : {false, true})
      for (int filter : {1, 2})
        for (const auto change : {"value", "sibling", "target"})
          QTest::newRow(qPrintable(QString("%1-filter%2-%3")
              .arg(tree ? "arrow" : "ack").arg(filter).arg(change))) << tree << filter << QString(change);
  }
  void filteredPendingClicks() {
    QFETCH(bool, treePane); QFETCH(int, filter); QFETCH(QString, change);
    auto d = parseConfig(treePane
        ? "GROUP NULL root\nGROUP root target\nGROUP target leaf\nCHANNEL leaf pv\n"
          "GROUP root sibling\nCHANNEL sibling other\n"
        : "GROUP NULL root\nCHANNEL root pv\nCHANNEL root other\n");
    Engine engine(d);
    for (auto n : d.channels()) engine.event(n, {3, 2, 2, 1, "alarm"});
    AlarmModel model(&d, &engine, treePane); model.setFilter(filter);
    QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);
    AlarmView view(treePane); view.setModel(&model); view.resize(700, 300); view.show();
    if (treePane) view.expand(model.index(0, 0));
    QCoreApplication::processEvents();
    auto parent = treePane ? model.index(0, 0) : QModelIndex();
    QPersistentModelIndex target(model.index(0, treePane ? 3 : 0, parent));
    auto targetNode = model.node(target);
    auto point = view.visualRect(target).center();
    QCOMPARE(view.indexAt(point), QModelIndex(target));
    int clicks = 0; Node* clicked = nullptr;
    connect(&view, &QTreeView::clicked, &view, [&](QModelIndex index) {
      ++clicks; clicked = model.node(index);
      if (!treePane) engine.acknowledge(clicked);
    });
    QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
    if (treePane) QTest::mouseClick(view.viewport(), Qt::LeftButton, Qt::NoModifier, point);
    else QTest::mousePress(view.viewport(), Qt::LeftButton, Qt::NoModifier, point);
    if (change == "value") engine.event(d.channels()[0], {3, 2, 2, 1, "new value"});
    else {
      auto n = d.channels()[change == "target" ? 0 : 1];
      engine.event(n, {}); engine.acknowledge(n);
    }
    model.refresh();
    // Also reinsert a sibling while the action is armed; surviving indexes must
    // remain usable across both removals and insertions, not only value changes.
    if (change == "sibling") {
      engine.event(d.channels()[1], {3, 2, 2, 1, "again"}); model.refresh();
    }
    if (treePane) QTest::qWait(QApplication::doubleClickInterval() + 30);
    else QTest::mouseRelease(view.viewport(), Qt::LeftButton, Qt::NoModifier, point);
    QCOMPARE(resets.count(), 0);
    // The timer can be dispatched later than its interval on a busy host.
    QTRY_COMPARE(clicks, change == "target" ? 0 : 1);
    if (change == "target") QVERIFY(!target.isValid());
    else {
      QCOMPARE(clicked, targetNode);
      if (!treePane) QCOMPARE(engine.state(d.channels()[0]).unack, 0);
    }
  }
  void filteredSelectionSurvivesUpdates() {
    auto o = options(false);
    o.filter = 1;
    auto w = std::make_unique<Window>(sample(), o, false);
    w->show();
    for (auto n : w->document().channels())
      w->alarmEngine().event(n, {3, 2, 2, 1, "99"});
    QTest::qWait(250);
    auto tree = w->findChild<QTreeView*>("alarmTree");
    auto root = tree->model()->index(0, 0);
    tree->expand(root);
    auto branch = tree->model()->index(1, 0, root);
    tree->setCurrentIndex(branch);
    auto name = branch.sibling(branch.row(), 2).data().toString();
    w->alarmEngine().event(w->document().channels()[0], {3, 2, 2, 1, "100"});
    QTest::qWait(1200);
    QVERIFY(tree->isExpanded(tree->model()->index(0, 0)));
    auto current = tree->currentIndex();
    QCOMPARE(current.sibling(current.row(), 2).data().toString(), name);
  }
  void rowTextMeasurementsFollowChanges() {
    QStandardItemModel model(1, 9);
    QFont font = QApplication::font(); font.setPointSize(12);
    for (int column = 0; column < 9; ++column)
      model.setData(model.index(0, column), font, Qt::FontRole);
    model.setData(model.index(0, 2), "initial channel");
    model.setData(model.index(0, 6), "<----->");
    model.setData(model.index(0, 8), "<HIHI,MAJOR>");
    AlarmView view(false); view.resize(800, 200); view.show();
    QCoreApplication::processEvents(); view.setModel(&model);
    auto verify = [&] {
      QCoreApplication::processEvents();
      view.horizontalScrollBar()->setValue(0);
      // A newly created view measures this model without any retained widths.
      AlarmView fresh(false); fresh.resize(view.size()); fresh.show();
      QCoreApplication::processEvents(); fresh.setModel(&model);
      QCoreApplication::processEvents();
      QCOMPARE(view.columnWidth(0), fresh.columnWidth(0));
      QCOMPARE(view.horizontalScrollBar()->maximum(), fresh.horizontalScrollBar()->maximum());
      for (int column = 0; column < 9; ++column) {
        const auto index = model.index(0, column);
        const auto rect = view.visualRect(index);
        QCOMPARE(rect, fresh.visualRect(index));
        if (!rect.isEmpty() && view.viewport()->rect().contains(rect.center()))
          QCOMPARE(view.indexAt(rect.center()), index);
      }
      const auto name = model.index(0, 2);
      const int advance = QFontMetrics(name.data(Qt::FontRole).value<QFont>())
                              .horizontalAdvance(name.data().toString());
      QVERIFY(view.visualRect(name).width() >= advance);
      if (legacyAppearance()) QCOMPARE(view.visualRect(name).width(), advance + 10);
    };
    verify(); verify(); // Warm repeated measurement must agree with fresh geometry.
    model.setData(model.index(0, 2), QString::fromUtf8("longer renamed channel / é 中文 [Shelved]"));
    model.setData(model.index(0, 4), "G"); model.setData(model.index(0, 5), "P");
    model.setData(model.index(0, 6), "<CDATL>");
    model.setData(model.index(0, 8), "(0,20000,0,0,0)");
    verify();
    font.setPointSize(20); font.setBold(true); font.setStretch(120);
    for (int column = 0; column < 9; ++column)
      model.setData(model.index(0, column), font, Qt::FontRole);
    verify();
    // Distinct long labels exercise bounded-cache eviction; returning to an old
    // label must still produce exactly the same geometry.
    const auto name = model.index(0, 2);
    const auto retainedName = name.data().toString();
    const auto retainedRect = view.visualRect(name);
    for (int i = 0; i < 512; ++i) {
      model.setData(name, QString::number(i) + QString(300, 'M'));
      view.visualRect(name);
    }
    model.setData(name, retainedName); verify();
    QCOMPARE(view.visualRect(name), retainedRect);
    model.setData(model.index(0, 2), "short");
    model.setData(model.index(0, 4), ""); model.setData(model.index(0, 5), "");
    model.setData(model.index(0, 8), ""); verify();
    for (auto type : {QEvent::FontChange, QEvent::ApplicationFontChange,
                      QEvent::StyleChange, QEvent::ScreenChangeInternal}) {
      QEvent event(type); QCoreApplication::sendEvent(&view, &event); verify();
    }
    // A reset/replacement can reuse row positions with entirely different text.
    model.removeRows(0, model.rowCount()); model.insertRow(0);
    for (int column = 0; column < 9; ++column)
      model.setData(model.index(0, column), font, Qt::FontRole);
    model.setData(model.index(0, 2), "replacement channel"); verify();
  }

  void motifLayoutAndHitTargets() {
    auto d = parseConfig(
        "GROUP NULL Radiation_Monitors\nGROUP Radiation_Monitors Gamma_and_Neutron_Readings\nGROUP "
        "Gamma_and_Neutron_Readings Linac/PAR\nCHANNEL Linac/PAR test:pv -D---\nGROUP "
        "Radiation_Monitors Masking\nCHANNEL Masking test:mask");
    auto w = std::make_unique<Window>(std::move(d), options(false), false);
    for (auto node : w->document().channels())
      w->alarmEngine().event(node, {0, 0, 0, 1, "0"});
    w->showInitial();
    QTest::qWait(250);
    QWidget* runtime = nullptr;
    for (auto widget : QApplication::topLevelWidgets())
      if (widget->objectName() == "runtimeWindow")
        runtime = widget;
    QVERIFY(runtime);
    if (legacyAppearance()) {
      QCOMPARE(runtime->findChild<QPushButton*>("runtimeAlarm")->font(), w->font());
      QCOMPARE(runtime->size(), QSize(220, 35));
    }
    else { QVERIFY(runtime->width() >= 220); QVERIFY(runtime->height() >= 35); }
    QCOMPARE(runtime->findChildren<QPushButton*>().size(), 1);
    QCOMPARE(runtime->findChild<QPushButton*>("runtimeAlarm")->text(),
             QString("Radiation_Monitors  <-D--->"));
    auto tree = w->findChild<QTreeView*>("alarmTree");
    auto group = w->findChild<QTreeView*>("groupContents");
    auto root = tree->model()->index(0, 0);
    auto gamma = tree->model()->index(0, 0, root);
    QVERIFY(tree->isExpanded(root));
    QVERIFY(!tree->isExpanded(gamma));
    QCOMPARE(root.sibling(0, 8).data().toString(), QString());
    auto name = gamma.sibling(gamma.row(), 2);
    auto nameRect = tree->visualRect(name);
    auto font = name.data(Qt::FontRole).value<QFont>();
    QVERIFY(nameRect.width() >= QFontMetrics(font).horizontalAdvance(name.data().toString()) + 8);
    QCOMPARE(tree->indexAt(nameRect.center()), name);
    auto arrow = gamma.sibling(gamma.row(), 3);
    QCOMPARE(tree->indexAt(tree->visualRect(arrow).center()), arrow);
    QTest::mouseClick(tree->viewport(), Qt::LeftButton, Qt::NoModifier,
                      tree->visualRect(arrow).center());
    QTRY_VERIFY(tree->isExpanded(gamma));
    auto leaf = tree->model()->index(0, 0, gamma);
    QVERIFY(leaf.sibling(0, 3).data().toString().isEmpty());
    QTest::mouseClick(tree->viewport(), Qt::LeftButton, Qt::NoModifier,
                      tree->visualRect(leaf.sibling(0, 2)).center());
    QCOMPARE(group->model()->rowCount(), 1);
    QCOMPARE(group->model()->index(0, 2).data().toString(), QString("test:pv"));
    QVERIFY(group->model()->index(0, 8).data().toString().isEmpty());
    // Classic ALH resizes the panes with its width slider; the modern view
    // drags the splitter handle directly.
    if (legacyAppearance()) {
      auto slider = w->findChild<QSlider*>("paneWidth");
      QVERIFY(slider);
      slider->setValue(70);
    } else {
      QVERIFY(!w->findChild<QSlider*>("paneWidth"));
      auto panes = w->findChild<QSplitter*>("alarmPanes");
      QVERIFY(panes);
      auto handle = panes->handle(1);
      const QPoint grip = handle->rect().center();
      QTest::mousePress(handle, Qt::LeftButton, Qt::NoModifier, grip);
      QTest::mouseMove(handle, grip + QPoint(panes->width() / 5, 0));
      QTest::mouseRelease(handle, Qt::LeftButton, Qt::NoModifier, grip + QPoint(panes->width() / 5, 0));
    }
    QVERIFY(tree->width() > group->width());
  }
  void fontSizeShortcuts() {
    const auto startup = QApplication::font();
    // Always reset the application-wide setting, including after a failed check.
    struct ResetFont {
      ~ResetFont() {
        QWidget target;
        QTest::keyClick(&target, Qt::Key_0, Qt::ControlModifier);
      }
    } reset;
    auto o = options(false);
    QFont custom("monospace", 14);
    o.font = custom.toString();
    auto w = std::make_unique<Window>(sample(), o, false);
    w->showInitial();
    auto view = w->findChild<QTreeView*>("groupContents");
    QVERIFY(view);
    QWidget* runtime = nullptr;
    for (auto widget : QApplication::topLevelWidgets())
      if (widget->objectName() == "runtimeWindow") runtime = widget;
    QVERIFY(runtime);
    auto button = runtime->findChild<QPushButton*>("runtimeAlarm");
    QVERIFY(button);
    QCoreApplication::processEvents();
    auto index = view->model()->index(0, 2);
    const auto originalRect = view->visualRect(index);
    const auto originalButtonFont = button->font();
    for (auto action : w->findChildren<QAction*>())
      if (action->text() == "Current Alarm History") action->trigger();
    auto history = w->findChild<QDialog*>("historyDialog");
    QVERIFY(history);
    // Both appearances share a table whose headings track the cell columns.
    QAbstractScrollArea* reader = history->findChild<QPlainTextEdit*>();
    if (!reader) reader = history->findChild<QTableWidget*>("historyTable");
    QVERIFY(reader);
    const auto originalReaderFont = reader->font();
    QTest::keyClick(view, Qt::Key_Equal, Qt::ControlModifier);
    if (legacyAppearance()) {
      QTest::keyClick(view, Qt::Key_Plus, Qt::ControlModifier | Qt::ShiftModifier);
      QTest::keyClick(view, Qt::Key_Minus, Qt::ControlModifier);
      QTest::keyClick(view, Qt::Key_0, Qt::ControlModifier);
      QCOMPARE(QApplication::font(), startup);
      QCOMPARE(view->visualRect(index), originalRect);
      QCOMPARE(button->font(), originalButtonFont);
      QCOMPARE(reader->font(), originalReaderFont);
      return;
    }
    auto points = [](const QFont& font) {
      return font.pointSizeF() > 0 ? font.pointSizeF() : QFontInfo(font).pointSizeF();
    };
    const qreal base = points(startup);
    QCOMPARE(QApplication::font().pointSizeF(), base + 1);
    // Modal dialogs and text editors use the same global shortcuts.
    history->setWindowModality(Qt::ApplicationModal);
    QTest::keyClick(reader, Qt::Key_Plus, Qt::ControlModifier | Qt::ShiftModifier);
    QCOMPARE(QApplication::font().pointSizeF(), base + 2);
    QCOMPARE(reader->font().pointSizeF(), points(originalReaderFont) + 2);
    QCOMPARE(reader->font().family(), originalReaderFont.family());
    QVERIFY(QFontInfo(reader->font()).fixedPitch());
    QCOMPARE(button->font().pointSizeF(), points(originalButtonFont) + 2);
    QCOMPARE(button->font().family(), originalButtonFont.family());
    QCoreApplication::processEvents();
    QVERIFY(view->visualRect(index).height() > originalRect.height());
    QVERIFY(view->visualRect(index).width() > originalRect.width());
    QCOMPARE(view->indexAt(view->visualRect(index).center()), index);
    auto second = std::make_unique<Window>(sample(), options(true), false);
    QCOMPARE(second->font().pointSizeF(), base + 2);
    for (auto action : second->findChildren<QAction*>())
      if (action->text() == "Properties Window") action->trigger();
    auto properties = second->findChild<QDialog*>("propertiesDialog");
    QVERIFY(properties);
    auto command = properties->findChild<QPlainTextEdit*>("propertySEVRCOMMAND");
    QVERIFY(command);
    QCOMPARE(command->font().pointSizeF(), points(contentFont()) + 2);
    QTest::keyClick(button, Qt::Key_Minus, Qt::ControlModifier);
    QCOMPARE(QApplication::font().pointSizeF(), base + 1);
    QTRY_COMPARE(second->font().pointSizeF(), base + 1);
    QTest::keyClick(command, Qt::Key_0, Qt::ControlModifier);
    QCOMPARE(QApplication::font(), startup);
    QCOMPARE(reader->font(), originalReaderFont);
    QCOMPARE(button->font(), originalButtonFont);
    QCoreApplication::processEvents();
    QCOMPARE(view->visualRect(index), originalRect);
    // Guard against invalid/negative sizes and excessive growth on auto-repeat.
    for (int n = 0; n < 100; ++n) QTest::keyClick(view, Qt::Key_Minus, Qt::ControlModifier);
    QVERIFY(QApplication::font().pointSizeF() >= 6);
    auto smallest = QApplication::font();
    QTest::keyClick(view, Qt::Key_Minus, Qt::ControlModifier);
    QCOMPARE(QApplication::font(), smallest);
    for (int n = 0; n < 100; ++n) QTest::keyClick(view, Qt::Key_Plus, Qt::ControlModifier);
    QVERIFY(QApplication::font().pointSizeF() <= 72);
    auto largest = QApplication::font();
    QTest::keyClick(view, Qt::Key_Plus, Qt::ControlModifier);
    QCOMPARE(QApplication::font(), largest);
  }
  void shelvedNameBackgroundsAndRestoration() {
    struct RestorePalette {
      QPalette palette = QApplication::palette();
      ~RestorePalette() { QApplication::setPalette(palette); }
    } restore;
    auto d = parseConfig("GROUP NULL root\nGROUP root section\n"
                         "CHANNEL section shelved_pv\nCHANNEL section active_pv\n");
    Engine engine(d); qint64 time = 1000;
    engine.now = engine.monotonicNow = [&] { return time; };
    const auto channels = d.channels();
    for (auto channel : channels) engine.event(channel, {3, 2, 2, 1, "1"});
    engine.setMask(channels[0], Mask::parse("D"));
    AlarmModel tree(&d, &engine, true), group(&d, &engine, false);
    group.setGroup(channels[0]->parent); tree.coloredMasks = group.coloredMasks = true;
    engine.changed = [&] { tree.refresh(); group.refresh(); };
    AlarmView treeView(true), groupView(false);
    treeView.setModel(&tree); groupView.setModel(&group);
    treeView.resize(600, 180); groupView.resize(600, 180);
    treeView.expandAll(); treeView.show(); groupView.show();
    const auto root = tree.index(0, 2), section = tree.index(0, 2, root.sibling(0, 0));
    const auto first = group.index(0, 2), second = group.index(1, 2);
    const auto rootDefault = root.data(Qt::BackgroundRole).value<QColor>();
    const auto sectionDefault = section.data(Qt::BackgroundRole).value<QColor>();
    const auto channelDefault = first.data(Qt::BackgroundRole).value<QColor>();
    QCOMPARE(engine.shelve(channels[0], 1, "Background verification", "tester"), 1);
    const auto shelf = first.data(Qt::BackgroundRole).value<QColor>();
    QVERIFY(shelf.isValid()); QVERIFY(shelf != channelDefault); QVERIFY(shelf != rootDefault);
    QCOMPARE(root.data(Qt::BackgroundRole).value<QColor>(), shelf);
    QCOMPARE(section.data(Qt::BackgroundRole).value<QColor>(), shelf);
    QVERIFY(first.data().toString().contains("[Shelved]"));
    QVERIFY(root.data().toString().contains("1 shelved"));
    QVERIFY(section.data().toString().contains("1 shelved"));
    QCOMPARE(second.data(Qt::BackgroundRole).value<QColor>(), channelDefault);
    QCOMPARE(second.sibling(1, 0).data(Qt::BackgroundRole).value<QColor>(), severityColor(2));
    QCOMPARE(second.sibling(1, 1).data(Qt::BackgroundRole).value<QColor>(), severityColor(2));
    QCOMPARE(first.sibling(0, 6).data(Qt::BackgroundRole).value<QColor>(), QColor("blue"));
    for (bool darkPalette : {false, true}) {
      auto palette = restore.palette;
      if (darkPalette) {
        palette.setColor(QPalette::Base, QColor("#202020"));
        palette.setColor(QPalette::Text, Qt::white);
        palette.setColor(QPalette::Window, QColor("#303030"));
        palette.setColor(QPalette::WindowText, Qt::white);
      }
      QApplication::setPalette(palette);
      for (const auto& target : {qMakePair(&treeView, root), qMakePair(&treeView, section),
                                 qMakePair(&groupView, first)})
        for (bool selected : {false, true}) {
          auto view = target.first;
          view->setCurrentIndex(selected ? target.second : QModelIndex());
          QCoreApplication::processEvents();
          const auto image = view->viewport()->grab().toImage();
          const auto rect = view->visualRect(target.second);
          auto pixel = [&](QPoint point) { return image.pixelColor(point * image.devicePixelRatio()); };
          QCOMPARE(pixel(QPoint(rect.left() + 3, rect.center().y())), shelf);
          if (legacyAppearance())
            QCOMPARE(pixel(rect.topLeft() + QPoint(5, 0)),
                     QColor(selected ? "#5f696d" : "#dde6e9"));
          else if (selected)
            QCOMPARE(pixel(QPoint(1, rect.center().y())), view->palette().color(QPalette::Highlight));
        }
      QDir().mkpath(TEST_OUTPUT);
      QVERIFY(groupView.grab().save(QString(TEST_OUTPUT) + "/" + artifactStyle() +
                                   (darkPalette ? "-shelved-background-dark.png" : "-shelved-background.png")));
    }
    QCOMPARE(engine.shelve(channels[1], 2, "Parent count verification", "tester"), 1);
    QVERIFY(root.data().toString().contains("2 shelved"));
    engine.unshelve(channels[0]);
    QCOMPARE(first.data(Qt::BackgroundRole).value<QColor>(), channelDefault);
    QCOMPARE(root.data(Qt::BackgroundRole).value<QColor>(), shelf);
    QVERIFY(section.data().toString().contains("1 shelved"));
    time += 120000; engine.tick();
    QCOMPARE(root.data(Qt::BackgroundRole).value<QColor>(), rootDefault);
    QCOMPARE(section.data(Qt::BackgroundRole).value<QColor>(), sectionDefault);
    QCOMPARE(second.data(Qt::BackgroundRole).value<QColor>(), channelDefault);
    QVERIFY(!first.data().toString().contains("[Shelved]"));
    QVERIFY(!root.data().toString().contains("shelved"));
    for (const auto& target : {qMakePair(&treeView, root), qMakePair(&treeView, section),
                               qMakePair(&groupView, first), qMakePair(&groupView, second)}) {
      auto view = target.first; view->setCurrentIndex(QModelIndex());
      QEvent leave(QEvent::Leave); QApplication::sendEvent(view->viewport(), &leave);
      QCoreApplication::processEvents();
      const auto image = view->viewport()->grab().toImage();
      const auto rect = view->visualRect(target.second);
      const auto background = target.second.data(Qt::BackgroundRole).value<QColor>();
      QCOMPARE(image.pixelColor(QPoint(rect.left() + 3, rect.center().y()) * image.devicePixelRatio()),
               background.isValid() ? background : view->palette().color(QPalette::Base));
    }
  }
  void whiteSeveritiesStandOut_data() {
    QTest::addColumn<int>("severity");
    QTest::newRow("invalid") << 3; QTest::newRow("error") << 4;
  }
  void whiteSeveritiesStandOut() {
    // ALH's INVALID and ERROR are white, as is the modern list. Their boxes
    // need a dark frame to be told from the empty box of a healthy channel.
    if (legacyAppearance()) QSKIP("The classic pane is gray");
    QFETCH(int, severity);
    auto d = parseConfig("GROUP NULL root\nCHANNEL root bad\nCHANNEL root good\n");
    Engine engine(d);
    engine.event(d.channels()[0], {severity == 4 ? int(ALARM_NSTATUS) : 3, severity, severity == 4 ? 0 : severity, 1, "1"});
    engine.event(d.channels()[1], {});
    AlarmModel model(&d, &engine, false);
    AlarmView view(false); view.setModel(&model); view.resize(500, 120); view.show();
    QCoreApplication::processEvents();
    view.horizontalScrollBar()->setValue(0);
    const auto image = view.viewport()->grab().toImage();
    const auto ink = view.palette().color(QPalette::Text).lightnessF();
    auto frame = [&](int row, int column) {
      const auto rect = view.visualRect(model.index(row, column));
      int dark = 0;
      for (int y = 0; y < rect.height() / 2; ++y) // Down from the middle of the top edge.
        dark += qAbs(image.pixelColor(QPoint(rect.center().x() - rect.width() / 4, rect.top() + y) *
                                      image.devicePixelRatio()).lightnessF() - ink) < 0.25;
      return dark;
    };
    for (int column : {0, 1}) {
      QVERIFY2(frame(0, column) >= 2, qPrintable(QString::number(frame(0, column))));
      QCOMPARE(frame(1, column), 0);
    }
    QVERIFY(QDir().mkpath(TEST_OUTPUT));
    QVERIFY(image.save(QString(TEST_OUTPUT) + "/white-severity-" + QTest::currentDataTag() + ".png"));
  }
  void matchedCurrentAndLatchedIndicatorGeometry() {
    auto d = parseConfig("GROUP NULL root\nCHANNEL root pv\n");
    Engine engine(d);
    auto channel = d.channels()[0];
    engine.event(channel, {3, 2, 2, 1, "1"});
    AlarmModel model(&d, &engine, false);
    AlarmView view(false); view.setModel(&model); view.resize(500, 120); view.show();
    QCoreApplication::processEvents();
    const auto latchedIndex = model.index(0, 0), currentIndex = model.index(0, 1);
    const auto latched = view.visualRect(latchedIndex), current = view.visualRect(currentIndex);
    QVERIFY(!latched.isEmpty());
    QCOMPARE(current.size(), latched.size());
    QCOMPARE(current.top(), latched.top());
    QCOMPARE(currentIndex.data(Qt::DisplayRole), latchedIndex.data(Qt::DisplayRole));
    const auto major = severityColor(2);
    for (bool selected : {false, true})
      for (bool silenced : {false, true}) {
        view.setCurrentIndex(selected ? model.index(0, 2) : QModelIndex());
        view.setSilenced(silenced);
        QCoreApplication::processEvents();
        // QTreeView may scroll its hidden header sections to the selection;
        // keep the custom-painted chips and name inside this capture.
        view.horizontalScrollBar()->setValue(0);
        const auto image = view.viewport()->grab().toImage();
        auto pixel = [&](QPoint point) { return image.pixelColor(point * image.devicePixelRatio()); };
        if (legacyAppearance()) {
          // Current severity fills the same visible height as the latched
          // bevel, including the two pixels previously missing at each edge.
          for (const auto point : {current.topLeft(), current.topRight(),
                                   current.bottomLeft(), current.bottomRight()})
            QCOMPARE(pixel(point), major);
          const auto pane = view.palette().color(QPalette::Base);
          QCOMPARE(pixel(current.topLeft() - QPoint(0, 1)), pane);
          QCOMPARE(pixel(current.bottomLeft() + QPoint(0, 1)), pane);
          QCOMPARE(pixel(latched.topLeft() + QPoint(5, 0)), QColor("#dde6e9"));
          QCOMPARE(pixel(latched.bottomLeft() + QPoint(5, 0)), QColor("#5f696d"));
          QCOMPARE(pixel(latched.topLeft() + QPoint(2, 2)), major);
          const auto name = view.visualRect(model.index(0, 2));
          QVERIFY(view.viewport()->rect().contains(name.topLeft() + QPoint(5, 0)));
          QCOMPARE(pixel(name.topLeft() + QPoint(5, 0)),
                   QColor(selected ? "#5f696d" : "#dde6e9"));
        } else {
          // Both styled chips use the same shape, color and label; selection
          // and the silenced pane must leave their pixels identical.
          for (int y = 0; y < current.height(); ++y)
            for (int x = 0; x < current.width(); ++x)
              QCOMPARE(pixel(current.topLeft() + QPoint(x, y)),
                       pixel(latched.topLeft() + QPoint(x, y)));
        }
      }
    // A recovered current alarm retains the major latch independently.
    engine.event(channel, {}); model.refresh();
    QCOMPARE(latchedIndex.data(Qt::BackgroundRole).value<QColor>(), major);
    QCOMPARE(currentIndex.data(Qt::BackgroundRole).value<QColor>(), severityColor(0));
    QCOMPARE(view.visualRect(currentIndex).size(), view.visualRect(latchedIndex).size());
    QDir().mkpath(TEST_OUTPUT);
    QVERIFY(view.grab().save(QString(TEST_OUTPUT) + "/" + artifactStyle() + "-matched-alarm-indicators.png"));
  }
  void styledRowGeometryAndPalette() {
    if (legacyAppearance()) QSKIP("Styled presentation contract; run without QTALH_TEST_STYLE=motif");
    QVERIFY(QFontInfo(contentFont()).fixedPitch());
    struct Restore {
      QFont font = QApplication::font();
      QPalette palette = QApplication::palette();
      ~Restore() { QApplication::setFont(font); QApplication::setPalette(palette); }
    } restore;
    auto d = parseConfig("GROUP NULL root\nCHANNEL root very_long_channel_name_for_geometry\n$GUIDANCE\nGuidance\n$END\n$COMMAND echo test\n");
    auto w = std::make_unique<Window>(d, options(false), false);
    w->show();
    auto view = w->findChild<QTreeView*>("groupContents");
    QCoreApplication::processEvents();
    auto index = view->model()->index(0, 2);
    auto initial = view->visualRect(index);
    QVERIFY(!index.data(Qt::BackgroundRole).value<QColor>().isValid());
    auto large = QApplication::font(); large.setPointSize(20); QApplication::setFont(large);
    QCoreApplication::processEvents();
    auto enlarged = view->visualRect(index);
    QVERIFY(enlarged.height() > initial.height());
    QVERIFY(enlarged.width() > initial.width());
    for (int column : {0, 1, 2, 4, 5, 6, 7, 8}) {
      auto cell = index.sibling(0, column);
      auto rect = view->visualRect(cell);
      if (!rect.isEmpty()) QTRY_COMPARE(view->indexAt(view->visualRect(cell).center()), cell);
    }
    auto dark = QApplication::palette();
    dark.setColor(QPalette::Base, QColor("#202020")); dark.setColor(QPalette::Text, Qt::white);
    dark.setColor(QPalette::Window, QColor("#303030")); dark.setColor(QPalette::WindowText, Qt::white);
    dark.setColor(QPalette::Button, QColor("#404040")); dark.setColor(QPalette::ButtonText, Qt::white);
    QApplication::setPalette(dark);
    auto channel = w->document().channels()[0];
    for (int severity = 0; severity <= 4; ++severity) {
      w->alarmEngine().event(channel, {severity ? 3 : 0, severity, severity, 1, "1"});
      QTest::qWait(150);
      auto badge = view->visualRect(view->model()->index(0, 1));
      auto capture = view->viewport()->grab().toImage();
      if (severity) {
        auto expected = view->model()->index(0, 1).data(Qt::BackgroundRole).value<QColor>();
        QCOMPARE(capture.pixelColor((badge.topLeft() + QPoint(3, 3)) * capture.devicePixelRatio()), expected);
      }
    }
    QVERIFY(w->grab().save(QString(TEST_OUTPUT) + "/" + artifactStyle() + "-large-dark.png"));
    QVERIFY(w->findChild<QWidget*>("alarmLegend")->isHidden());
  }
  void relatedCommandDelimiters_data() {
    QTest::addColumn<QString>("command");
    QTest::addColumn<QStringList>("labels");
    QTest::addColumn<QStringList>("commands");
    QTest::newRow("plain") << "echo hello" << QStringList{} << QStringList{"echo hello"};
    QTest::newRow("wrapped-single") << "!echo hello!" << QStringList{} << QStringList{"echo hello"};
    QTest::newRow("leading-and-trailing")
        << "!Display!echo hello!" << QStringList{"Display"} << QStringList{"echo hello"};
    QTest::newRow("repeated-delimiters")
        << "!!First!!echo one!!Second!echo two!" << QStringList{"First", "Second"}
        << QStringList{"echo one", "echo two"};
    QTest::newRow("malformed-pairs") << "First!echo one!Second" << QStringList{} << QStringList{};
  }
  void relatedCommandDelimiters() {
    QFETCH(QString, command);
    QFETCH(QStringList, labels);
    QFETCH(QStringList, commands);
    auto d = parseConfig("GROUP NULL root\n$COMMAND " + command);
    auto w = std::make_unique<Window>(std::move(d), options(false), false);
    QStringList launched;
    w->alarmEngine().command = [&](const QString& s) { launched << s; };
    auto action = w->findChild<QAction*>("Start Related Process");
    QVERIFY(action);
    auto before = w->findChildren<QMenu*>();
    action->trigger();
    QStringList actualLabels;
    for (auto menu : w->findChildren<QMenu*>())
      if (!before.contains(menu)) {
        for (auto item : menu->actions()) {
          actualLabels << item->text();
          item->trigger();
        }
        menu->close();
      }
    QCOMPARE(actualLabels, labels);
    QCOMPARE(launched, commands);
  }
#ifndef Q_OS_WIN
  void editorRelatedProcessRuns_data() {
    QTest::addColumn<bool>("phoebus");
    QTest::newRow("configuration-tool") << false;
    QTest::newRow("phoebus-import-review") << true;
  }
  void editorRelatedProcessRuns() {
    // The documentation promises ALH configuration-tool behavior: P runs the
    // related process, but no PV connects, so severity/status commands never run.
    QFETCH(bool, phoebus);
    QTemporaryDir dir;
    const auto related = dir.filePath("related"), severity = dir.filePath("severity");
    auto o = options(true); o.noLog = false;
    o.config = dir.filePath("config"); o.alarmFile = dir.filePath("alarm"); o.opmodFile = dir.filePath("ops");
    Document d;
    if (phoebus) {
      QFile xml(dir.filePath("import.xml")); QVERIFY(xml.open(QIODevice::WriteOnly));
      xml.write(("<config name=\"root\"><pv name=\"pv\"><command><title>Run</title><details>touch '" +
                 related + "'</details></command></pv></config>").toUtf8());
      xml.close();
      d = loadPhoebusXml(xml.fileName());
      o.config.clear();
    } else
      d = parseConfig("GROUP NULL root\nCHANNEL root pv\n$COMMAND touch '" + related +
                      "'\n$SEVRCOMMAND UP_ANY touch '" + severity + "'\n");
    auto w = std::make_unique<Window>(std::move(d), o, true);
    w->show();
    QCoreApplication::processEvents();
    auto view = w->findChild<QTreeView*>("groupContents");
    const auto index = view->model()->index(0, 5);
    QVERIFY(!view->visualRect(index).isEmpty());
    const auto position = view->visualRect(index).center();
    QHelpEvent hover(QEvent::ToolTip, position, view->viewport()->mapToGlobal(position));
    QApplication::sendEvent(view->viewport(), &hover);
    QVERIFY(QToolTip::text().contains("touch"));
    QToolTip::hideText();
    QTest::qWait(200);
    QVERIFY(!QFileInfo::exists(related)); // The documented safe review is the P preview.
    QTest::mouseClick(view->viewport(), Qt::LeftButton, Qt::NoModifier, position);
    QTRY_VERIFY(QFileInfo::exists(related));
    QTest::qWait(300);
    QVERIFY(!QFileInfo::exists(severity));
  }
#endif
  void idleRefreshKeepsLiveIndicators() {
    auto o = options(false);
    o.filter = 1;
    auto w = std::make_unique<Window>(sample(), o, false);
    qint64 time = 2000;
    auto& engine = w->alarmEngine();
    engine.now = engine.monotonicNow = [&] { return time; };
    for (auto n : w->document().channels()) engine.event(n, {0, 0, 0, 1, "0"});
    w->show();
    for (auto action : w->findChildren<QAction*>())
      if (action->text() == "Current Alarm History") action->trigger();
    auto historyDialog = w->findChild<QDialog*>("historyDialog");
    QVERIFY(historyDialog);
    auto historyLines = historyDialog->findChild<QPlainTextEdit*>();
    auto historyTable = historyDialog->findChild<QTableWidget*>("historyTable");
    QVERIFY(historyLines || historyTable);
    auto historyContent = [&] {
      if (historyLines) return historyLines->toPlainText();
      QStringList cells;
      for (int row = 0; row < historyTable->rowCount(); ++row)
        for (int column = 0; column < historyTable->columnCount(); ++column)
          if (auto item = historyTable->item(row, column)) cells << item->text();
      return cells.join(' ');
    };
    auto tree = w->findChild<QTreeView*>("alarmTree");
    QVERIFY(tree);
    QTest::qWait(300);
    QSignalSpy resets(tree->model(), &QAbstractItemModel::modelReset);
    QSignalSpy insertions(tree->model(), &QAbstractItemModel::rowsInserted);
    std::unique_ptr<QSignalSpy> historyChanges(historyLines
        ? new QSignalSpy(historyLines, &QPlainTextEdit::textChanged)
        : new QSignalSpy(historyTable->model(), &QAbstractItemModel::dataChanged));
    QTest::qWait(1200);
    QCOMPARE(resets.count(), 0);
    QCOMPARE(historyChanges->count(), 0);
    auto n = w->document().channels()[0];
    engine.event(n, {3, 2, 2, 1, "99"});
    // A new visible alarm updates membership without invalidating other rows.
    QTRY_VERIFY(insertions.count() > 0);
    QCOMPARE(tree->model()->rowCount(), 1);
    QCOMPARE(resets.count(), 0);
    QTRY_VERIFY(historyContent().contains("99"));
    MotifButton* runtime = nullptr;
    for (auto widget : QApplication::topLevelWidgets())
      if (widget->objectName() == "runtimeWindow")
        runtime = static_cast<MotifButton*>(widget->findChild<QPushButton*>("runtimeAlarm"));
    QVERIFY(runtime);
    const auto initialColor = runtime->background;
    resets.clear();
    historyChanges->clear();
    time = 3000;
    QTRY_VERIFY_WITH_TIMEOUT(runtime->background != initialColor, 1500);
    QCOMPARE(resets.count(), 0);
    QCOMPARE(historyChanges->count(), 0);
    engine.silenceUntil = 3500;
    auto silence = w->findChild<QCheckBox*>("silenceInterval");
    QVERIFY(silence);
    QTRY_VERIFY_WITH_TIMEOUT(silence->isChecked(), 1500);
    time = 4000;
    QTRY_VERIFY_WITH_TIMEOUT(!silence->isChecked(), 1500);
    QSignalSpy updates(tree->model(), &QAbstractItemModel::dataChanged);
    engine.acknowledge(n);
    QTRY_VERIFY(updates.count() > 0);
    QCOMPARE(tree->model()->index(0, 0).data().toString().trimmed(), QString());
    QCOMPARE(resets.count(), 0);
  }
  void incrementalRepaint() {
    // Views repaint only changed rows. The displayed pixels must still match a
    // complete render after alarm, selection and acknowledgement changes.
    if (QGuiApplication::platformName() != "offscreen")
      QSKIP("Screen grabs equal the backing store only on the offscreen platform");
    auto w = std::make_unique<Window>(parseConfig(
        "GROUP NULL root\nGROUP root first\nCHANNEL first a\nCHANNEL first b\nCHANNEL first c\n"
        "GROUP root second\nCHANNEL second d\n"), options(false), false);
    w->show();
    QVERIFY(QTest::qWaitForWindowExposed(w.get()));
    if (w->devicePixelRatioF() != 1) QSKIP("Pixel comparison requires an unscaled display");
    auto& engine = w->alarmEngine();
    const auto channels = w->document().channels();
    auto tree = w->findChild<QTreeView*>("alarmTree");
    auto group = w->findChild<QTreeView*>("groupContents");
    QVERIFY(tree && group);
    auto displayed = [&](const char* step) {
      QTest::qWait(450); // Refresh timer, extent update and repaint.
      const auto screen = w->screen()->grabWindow(w->winId()).toImage();
      for (auto view : {tree, group}) {
        const auto viewport = view->viewport();
        const QRect area(viewport->mapTo(w.get(), QPoint()), viewport->size());
        const auto actual = screen.copy(area).convertToFormat(QImage::Format_RGB32);
        const auto expected = viewport->grab().toImage().convertToFormat(QImage::Format_RGB32);
        if (actual != expected) {
          QDir().mkpath(QString(TEST_OUTPUT));
          const auto name = QString("%1/repaint-%2-%3-").arg(TEST_OUTPUT, step, view->objectName());
          actual.save(name + "actual.png");
          expected.save(name + "expected.png");
          return false;
        }
      }
      return true;
    };
    QVERIFY(displayed("initial"));
    for (auto n : channels) engine.event(n, {0, 0, 0, 1, "0"});
    QVERIFY(displayed("connected"));
    engine.event(channels[1], {3, 2, 2, 1, "7"});
    QVERIFY(displayed("alarm"));
    group->setCurrentIndex(group->model()->index(0, 2));
    QVERIFY(displayed("select-group"));
    group->setCurrentIndex(group->model()->index(1, 2));
    QVERIFY(displayed("reselect-group"));
    const auto first = tree->model()->index(0, 0, tree->model()->index(0, 0));
    QTest::mouseClick(tree->viewport(), Qt::LeftButton, Qt::NoModifier, tree->visualRect(first.sibling(first.row(), 2)).center());
    QVERIFY(displayed("open-group"));
    QCOMPARE(group->model()->rowCount(), 3);
    group->setCurrentIndex(group->model()->index(0, 2));
    group->setCurrentIndex(group->model()->index(2, 2));
    QVERIFY(displayed("select-channel"));
    w->activateWindow();
    if (QTest::qWaitForWindowActive(w.get())) {
      group->setFocus();
      QVERIFY(displayed("focus"));
      tree->setFocus();
      QVERIFY(displayed("focus-moved"));
    }
    engine.event(channels[2], {4, 1, 1, 1, "longer value text"});
    engine.event(channels[3], {3, 2, 2, 1, "8"});
    QVERIFY(displayed("more-alarms"));
    engine.event(channels[1], {0, 0, 2, 1, "0"});
    QVERIFY(displayed("transient"));
    engine.acknowledge(w->document().root.get());
    QVERIFY(displayed("acknowledged"));
    // Changing filters and removing a recovered, selected row must repaint
    // both panes even though other branches remain in alarm.
    for (auto n : channels) engine.event(n, {0, 0, 0, 1, "0"});
    engine.event(channels[0], {3, 2, 2, 1, "12"});
    engine.event(channels[1], {3, 2, 2, 1, "12"});
    engine.event(channels[3], {4, 1, 1, 1, "7"});
    QVERIFY(displayed("filter-alarms"));
    group->setCurrentIndex(group->model()->index(0, 2));
    QAction *activeFilter = nullptr, *noFilter = nullptr;
    for (auto action : w->findChildren<QAction*>()) {
      if (action->text() == "Active Alarms Only") activeFilter = action;
      if (action->text() == "No filter") noFilter = action;
    }
    QVERIFY(activeFilter && noFilter);
    activeFilter->trigger();
    QVERIFY(displayed("filter-on"));
    engine.event(channels[0], {0, 0, 0, 1, "0"});
    QVERIFY(displayed("filter-recovered"));
    engine.acknowledge(channels[0]);
    QVERIFY(displayed("filter-acknowledged"));
    noFilter->trigger();
    QVERIFY(displayed("filter-off"));
  }
  void phoebusHeadlessCommandLine() {
    QTemporaryDir dir;
    const auto input = dir.filePath("input.alhConfig"), xml = dir.filePath("output.xml"),
               output = dir.filePath("output.alhConfig");
    saveConfig(sample(), input);
    const auto executable = QDir(QCoreApplication::applicationDirPath()).filePath("qtalh");
    auto run = [&](const QStringList& arguments) {
      QProcess process;
      auto environment = QProcessEnvironment::systemEnvironment();
      environment.remove("DISPLAY"); environment.insert("QT_QPA_PLATFORM", "not-a-platform");
      process.setProcessEnvironment(environment);
      process.start(executable, arguments);
      if (!process.waitForFinished()) return -1;
      return process.exitCode();
    };
    QCOMPARE(run({"--to-phoebus", xml, input}), 0);
    QCOMPARE(run({"--from-phoebus", output, xml}), 0);
    QCOMPARE(loadConfig(output).channels().size(), 3);
    QCOMPARE(run({"--to-phoebus", xml, "--from-phoebus", output, input}), 1);
    QFile file(xml); QVERIFY(file.open(QIODevice::Append)); file.write("<extra/>"); file.close();
    QCOMPARE(run({"--from-phoebus", output, xml}), 1);
    QCOMPARE(loadConfig(output).channels().size(), 3); // A failed conversion preserves its destination.
  }
  void classicDisabledButtonAppearance() {
    if (!legacyAppearance()) QSKIP("Classic appearance only");
    auto o = options(false); o.engine.passive = true;
    auto w = std::make_unique<Window>(sample(), o, false);
    w->show();
    auto channel = w->document().channels().front();
    w->alarmEngine().event(channel, {3, 2, 2, 1, "12"});
    w->findChild<QAction*>("Active Alarms...")->trigger();
    auto dialog = w->findChild<QDialog*>("activeAlarmsDialog"); QVERIFY(dialog);
    auto table = dialog->findChild<QTableView*>("activeAlarmsTable"); QVERIFY(table);
    QTRY_VERIFY(table->model()->rowCount() > 0);
    table->selectRow(0);
    auto button = dialog->findChild<QPushButton*>("activeAcknowledge"); QVERIFY(button);
    QVERIFY(!button->isEnabled());
    QVERIFY(button->palette().color(QPalette::Disabled, QPalette::ButtonText) !=
            button->palette().color(QPalette::Active, QPalette::ButtonText));
    const auto disabled = button->grab().toImage();
    button->setEnabled(true); // Compare the same control and text, without invoking it.
    const auto enabled = button->grab().toImage();
    QCOMPARE(disabled.size(), enabled.size());
    int changed = 0;
    for (int y = 2; y < disabled.height() - 2; ++y)
      for (int x = 2; x < disabled.width() - 2; ++x)
        if (disabled.pixel(x, y) != enabled.pixel(x, y)) ++changed;
    QVERIFY2(changed > 10, "Disabled and enabled button labels must render differently");
  }

  void activeAlarmSelectionColors() {
    auto w = std::make_unique<Window>(sample(), options(false), false);
    w->show();
    auto channels = w->document().channels();
    for (auto n : channels) w->alarmEngine().event(n, {0, 0, 0, 1, "0"});
    w->alarmEngine().event(channels[0], {3, 2, 2, 1, "12"});
    w->alarmEngine().event(channels[1], {4, 1, 1, 1, "7"});
    w->findChild<QAction*>("Active Alarms...")->trigger();
    auto dialog = w->findChild<QDialog*>("activeAlarmsDialog"); QVERIFY(dialog);
    auto table = dialog->findChild<QTableView*>("activeAlarmsTable"); QVERIFY(table);
    QTRY_COMPARE(table->model()->rowCount(), 2);
    for (int row = 0; row < 2; ++row) {
      table->selectRow(row);
      QCoreApplication::processEvents();
      const auto image = table->viewport()->grab().toImage();
      const auto ratio = image.devicePixelRatio();
      for (int column : {0, 1}) {
        const auto index = table->model()->index(row, column);
        const auto color = index.data(Qt::BackgroundRole).value<QColor>();
        QVERIFY(color.isValid());
        const auto point = table->visualRect(index).topLeft() + QPoint(4, 4);
        QCOMPARE(image.pixelColor(qRound(point.x() * ratio), qRound(point.y() * ratio)), color);
      }
    }
  }

  void activeAlarmList() {
    auto w = std::make_unique<Window>(sample(), options(false), false);
    w->show();
    auto& engine = w->alarmEngine();
    const auto channels = w->document().channels();
    for (auto n : channels) engine.event(n, {0, 0, 0, 1, "0"});
    engine.event(channels[0], {4, 1, 1, 1, "7"});  // test:power MINOR
    engine.event(channels[2], {3, 2, 2, 1, "12"}); // test:vacuum MAJOR
    for (auto a : w->findChildren<QAction*>()) if (a->text() == "Active Alarms...") a->trigger();
    auto dialog = w->findChild<QDialog*>("activeAlarmsDialog");
    QVERIFY(dialog);
    auto table = dialog->findChild<QTableView*>("activeAlarmsTable");
    QTRY_COMPARE(table->model()->rowCount(), 2);
    // Highest severity first.
    QCOMPARE(table->model()->index(0, 3).data().toString(), QString("test:vacuum"));
    QCOMPARE(table->model()->index(0, 1).data().toString(), QString("MAJOR"));
    QCOMPARE(table->model()->index(0, 0).data(Qt::BackgroundRole).value<QColor>(), severityColor(2));
    QVERIFY(dialog->findChild<QLabel*>("activeAlarmsStatus")->text().startsWith("2 alarms, 2 unacknowledged"));
    // Acknowledge the selected row; it stays listed while still in alarm.
    table->selectRow(0);
    dialog->findChild<QPushButton*>("activeAcknowledge")->click();
    QCOMPARE(engine.state(channels[2]).unack, 0);
    QTRY_COMPARE(table->model()->index(0, 0).data().toString(), QString());
    auto unackOnly = dialog->findChild<QCheckBox*>("activeUnacknowledgedOnly");
    unackOnly->setChecked(true);
    QCOMPARE(table->model()->rowCount(), 1);
    QCOMPARE(table->model()->index(0, 3).data().toString(), QString("test:power"));
    unackOnly->setChecked(false);
    dialog->findChild<QLineEdit*>("activeAlarmsFilter")->setText("vacuum");
    QCOMPARE(table->model()->rowCount(), 1);
    dialog->findChild<QLineEdit*>("activeAlarmsFilter")->clear();
    // A recovered, acknowledged channel leaves the list.
    engine.event(channels[2], {0, 0, 0, 1, "0"});
    QTRY_COMPARE(table->model()->rowCount(), 1);
    // Show in Tree selects the channel in the main window.
    table->selectRow(0);
    dialog->findChild<QPushButton*>("activeShowInTree")->click();
    auto group = w->findChild<QTreeView*>("groupContents");
    QCOMPARE(group->model()->data(group->currentIndex().siblingAtColumn(2)).toString(), QString("test:power"));
    // Shelved alarms are counted but not listed.
    engine.shelve(channels[0], 30, "Maintenance", "tester");
    QTRY_COMPARE(table->model()->rowCount(), 0);
    QTRY_VERIFY(dialog->findChild<QLabel*>("activeAlarmsStatus")->text().contains("1 shelved not shown"));
  }
  void activeAlarmGlobalAckMatchesDisplay() {
    auto o = options(false);
    o.engine.global = true;
    auto w = std::make_unique<Window>(
        parseConfig("GROUP NULL root\nCHANNEL root masked A\nCHANNEL root recovered\n"), o, false);
    auto& e = w->alarmEngine();
    const auto channels = w->document().channels();
    for (auto n : channels) {
      e.event(n, {ALARM_NSTATUS, 4, 0, -1, "0"});
      e.event(n, {3, 2, 2, 1, "high"});
    }
    w->findChild<QAction*>("Active Alarms...")->trigger();
    auto table = w->findChild<QTableView*>("activeAlarmsTable");
    auto acknowledge = w->findChild<QPushButton*>("activeAcknowledge");
    QVERIFY(table && acknowledge);
    QTRY_COMPARE(table->model()->rowCount(), 2);
    const int masked = table->model()->index(0, 3).data().toString() == "masked" ? 0 : 1;
    table->selectRow(masked);
    QVERIFY(table->model()->index(masked, 0).data().toString().trimmed().isEmpty());
    QVERIFY(!acknowledge->isEnabled());
    table->selectAll();
    QVERIFY(acknowledge->isEnabled());
    acknowledge->click();
    QCOMPARE(e.state(channels[0]).unack, 4);
    QCOMPARE(e.state(channels[1]).unack, 2);
  }
  void activeAlarmAcknowledgeOnlySelectedRows() {
    auto w = std::make_unique<Window>(sample(), options(false), false);
    w->show();
    auto& engine = w->alarmEngine();
    const auto channels = w->document().channels();
    for (auto n : channels) engine.event(n, {0, 0, 0, 1, "0"});
    engine.event(channels[0], {3, 2, 2, 1, "12"});
    engine.event(channels[2], {3, 2, 2, 1, "12"});
    w->findChild<QAction*>("Active Alarms...")->trigger();
    auto dialog = w->findChild<QDialog*>("activeAlarmsDialog");
    auto table = dialog->findChild<QTableView*>("activeAlarmsTable");
    auto acknowledge = dialog->findChild<QPushButton*>("activeAcknowledge");
    QTRY_COMPARE(table->model()->rowCount(), 2);
    auto unackedCount = [&] {
      int count = 0;
      for (auto n : channels) count += engine.state(n).unack != 0;
      return count;
    };
    // A Ctrl+click that deselects the only selected row leaves it current but
    // not selected, so Acknowledge must not act on it.
    table->selectRow(0);
    QVERIFY(acknowledge->isEnabled());
    const auto row0 = table->visualRect(table->model()->index(0, 3)).center();
    QTest::mouseClick(table->viewport(), Qt::LeftButton, Qt::ControlModifier, row0);
    QVERIFY(table->selectionModel()->selectedRows().isEmpty());
    QVERIFY(table->currentIndex().isValid());
    QVERIFY(!acknowledge->isEnabled());
    QTest::mouseClick(acknowledge, Qt::LeftButton);
    QCOMPARE(unackedCount(), 2);
    // With only unacknowledged alarms listed, the acknowledged row leaves the
    // list; a second click must not acknowledge the row that becomes current.
    dialog->findChild<QCheckBox*>("activeUnacknowledgedOnly")->setChecked(true);
    table->selectRow(0);
    QVERIFY(acknowledge->isEnabled());
    QTest::mouseClick(acknowledge, Qt::LeftButton);
    QCOMPARE(unackedCount(), 1);
    QCOMPARE(table->model()->rowCount(), 1);
    QVERIFY(!acknowledge->isEnabled());
    QTest::mouseClick(acknowledge, Qt::LeftButton);
    QCOMPARE(unackedCount(), 1);
  }
  void activeAlarmFilterMatchesAliasedPv() {
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\nCHANNEL root unique:pv\n$ALIAS Pressure gauge\n"), options(false), false);
    w->alarmEngine().event(w->document().channels()[0], {3, 2, 2, 1, "12"});
    w->findChild<QAction*>("Active Alarms...")->trigger();
    auto dialog = w->findChild<QDialog*>("activeAlarmsDialog");
    auto table = dialog->findChild<QTableView*>("activeAlarmsTable");
    dialog->findChild<QLineEdit*>("activeAlarmsFilter")->setText("unique:pv");
    QCOMPARE(table->model()->rowCount(), 1);
    QCOMPARE(table->model()->index(0, 3).data().toString(), QString("Pressure gauge"));
  }
  void activeAlarmDetailsSkipHiddenChannel() {
    auto o = options(false); o.filter = 2; // Unacknowledged Alarms Only
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\nCHANNEL root first\nCHANNEL root second\n"), o, false);
    w->show();
    auto& engine = w->alarmEngine();
    const auto channels = w->document().channels();
    for (auto n : channels) engine.event(n, {3, 2, 2, 1, "12"});
    engine.acknowledge(channels[0]); // Still in alarm, so listed, but hidden in the main window.
    auto group = w->findChild<QTreeView*>("groupContents");
    QTRY_COMPARE(group->model()->rowCount(), 1);
    group->setCurrentIndex(group->model()->index(0, 2));
    QCOMPARE(group->currentIndex().data().toString(), QString("second"));
    w->findChild<QAction*>("Active Alarms...")->trigger();
    auto dialog = w->findChild<QDialog*>("activeAlarmsDialog");
    auto table = dialog->findChild<QTableView*>("activeAlarmsTable");
    QTRY_COMPARE(table->model()->rowCount(), 2);
    auto chooseRow = [&](const QString& name) {
      for (int row = 0; row < table->model()->rowCount(); ++row)
        if (table->model()->index(row, 3).data().toString() == name) table->selectRow(row);
    };
    QPushButton* details = nullptr;
    for (auto button : dialog->findChildren<QPushButton*>()) if (button->text() == "Details...") details = button;
    QVERIFY(details);
    chooseRow("first");
    QVERIFY(details->isEnabled());
    details->click();
    QCoreApplication::processEvents();
    auto detailsDialog = w->findChild<QDialog*>("alarmDetailsDialog");
    const auto shown = detailsDialog ? detailsDialog->findChild<QLabel*>("detailsPath")->text() : QString();
    QVERIFY2(!detailsDialog, qPrintable("Details opened for " + shown));
    bool reported = false;
    for (auto label : w->findChildren<QLabel*>())
      reported |= label->text().contains("/root/first is hidden by the display filter");
    QVERIFY(reported);
    // A visible channel still opens its own details.
    auto tree = w->findChild<QTreeView*>("alarmTree");
    tree->setCurrentIndex(tree->model()->index(0, 2));
    chooseRow("second");
    details->click();
    detailsDialog = w->findChild<QDialog*>("alarmDetailsDialog");
    QVERIFY(detailsDialog);
    QCOMPARE(detailsDialog->findChild<QLabel*>("detailsPath")->text(), QString("/root/second"));
  }
  void findAlarmInTree() {
    auto w = std::make_unique<Window>(sample(), options(true), false);
    w->show();
    for (auto a : w->findChildren<QAction*>()) if (a->text() == "Find Alarm...") a->trigger();
    auto dialog = w->findChild<QDialog*>("findAlarmDialog");
    QVERIFY(dialog);
    auto text = dialog->findChild<QLineEdit*>("findAlarmText");
    auto results = dialog->findChild<QListWidget*>("findAlarmResults");
    QTest::keyClicks(text, "TIMING");
    QTRY_COMPARE(results->count(), 2); // The group and its channel.
    QTest::keyClick(text, Qt::Key_Down);
    QCOMPARE(results->currentRow(), 1);
    QTest::keyClick(text, Qt::Key_Return);
    auto group = w->findChild<QTreeView*>("groupContents");
    QCOMPARE(group->model()->data(group->currentIndex().siblingAtColumn(2)).toString(), QString("test:timing"));
    auto tree = w->findChild<QTreeView*>("alarmTree");
    QCOMPARE(tree->model()->data(tree->currentIndex().siblingAtColumn(2)).toString(), QString("Timing"));
    text->setText("no such alarm");
    QTRY_COMPARE(dialog->findChild<QLabel*>("findAlarmStatus")->text(), QString("No matches."));
  }
  void findHiddenChannelPreservesSelection() {
    auto o = options(false); o.filter = 1;
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\nCHANNEL root alarming\nCHANNEL root hidden\n"), o, false);
    w->show();
    auto channels = w->document().channels();
    w->alarmEngine().event(channels[0], {3, 2, 2, 1, "12"});
    w->alarmEngine().event(channels[1], {});
    auto group = w->findChild<QTreeView*>("groupContents");
    QTRY_COMPARE(group->model()->rowCount(), 1);
    group->setCurrentIndex(group->model()->index(0, 2));
    w->findChild<QAction*>("Find Alarm...")->trigger();
    auto dialog = w->findChild<QDialog*>("findAlarmDialog");
    dialog->findChild<QLineEdit*>("findAlarmText")->setText("hidden");
    QTRY_COMPARE(dialog->findChild<QListWidget*>("findAlarmResults")->count(), 1);
    dialog->findChild<QPushButton*>("findShowInTree")->click();
    QCOMPARE(group->currentIndex().siblingAtColumn(2).data().toString(), QString("alarming"));
    bool reported = false;
    for (auto label : w->findChildren<QLabel*>())
      reported |= label->text().contains("/root/hidden is hidden by the display filter");
    QVERIFY(reported);
  }
  void operatorToolsReload() {
    QTemporaryDir dir; auto o = options(false); o.broadcast = true;
    o.configDir = dir.path(); o.config = dir.filePath("config");
    saveConfig(sample(), o.config);
    auto w = std::make_unique<Window>(loadConfig(o.config), o, false);
    w->show();
    for (const auto& name : {"Active Alarms...", "Find Alarm...", "Runtime Overrides...", "Alarm Summary Panel..."})
      w->findChild<QAction*>(name)->trigger();
    QPointer<QDialog> original = w->findChild<QDialog*>("alarmSummaryDialog");
    QVERIFY(original && original->isVisible());
    saveConfig(parseConfig("GROUP NULL BOOSTER\nGROUP BOOSTER Replacement\nCHANNEL Replacement new:pv\n"), o.config);
    Logging sender(o, "BOOSTER"); QVERIFY(sender.sendBroadcast("reload", 0, true));
    QTRY_COMPARE(w->document().channels()[0]->name, QString("new:pv"));
    auto summary = w->findChild<QDialog*>("alarmSummaryDialog");
    QVERIFY(summary && summary->isVisible() && summary->isEnabled());
    QVERIFY(!original);
    auto tiles = summary->findChildren<QPushButton*>("summaryTile");
    QCOMPARE(tiles.size(), 1);
    QVERIFY(tiles[0]->text().startsWith("Replacement\n"));
    tiles[0]->click();
    QCOMPARE(w->findChild<QTreeView*>("alarmTree")->currentIndex().siblingAtColumn(2).data().toString(), QString("Replacement"));
  }
  void plainBroadcastRejectsControlText_data() {
    QTest::addColumn<QString>("text"); QTest::addColumn<QString>("control");
    QTest::newRow("reload") << "RELOAD_FACILITY: test" << "Reload Facility";
    QTest::newRow("stop") << "1 MIN  ALH  WILL  NOT  SAVE ALARM LOG!!!! test" << "Stop Alarm Logging";
  }
  void plainBroadcastRejectsControlText() {
    QFETCH(QString, text); QFETCH(QString, control);
    QTemporaryDir dir; auto o = options(false); o.broadcast = true;
    o.config = dir.filePath("config");
    auto w = std::make_unique<Window>(sample(), o, false); w->show();
    w->findChild<QAction*>("Send Message...")->trigger();
    auto dialog = w->findChild<QDialog*>("broadcastDialog"); QVERIFY(dialog);
    dialog->findChild<QLineEdit*>("broadcastMessage")->setText(text);
    auto buttons = dialog->findChild<QDialogButtonBox*>(); QVERIFY(buttons);
    QTest::mouseClick(buttons->button(QDialogButtonBox::Ok), Qt::LeftButton);
    QVERIFY(dialog->isVisible());
    QVERIFY(!QFileInfo::exists(o.config + ".MESS"));
    bool explained = false;
    for (auto label : w->findChildren<QLabel*>())
      explained |= label->text().contains("This message would be read as a " + control + " command");
    QVERIFY(explained);
    QTest::mouseClick(buttons->button(QDialogButtonBox::Cancel), Qt::LeftButton);
  }
  void reloadBroadcastMessageStaysOpen() {
    // ALH shows the received reload reason and then reloads in place. The
    // reload must not close the message it was announced with.
    QTemporaryDir dir; auto o = options(false); o.broadcast = true;
    o.configDir = dir.path(); o.config = dir.filePath("config");
    saveConfig(sample(), o.config);
    auto w = std::make_unique<Window>(loadConfig(o.config), o, false);
    w->show();
    w->findChild<QAction*>("Active Alarms...")->trigger();
    QPointer<QDialog> active = w->findChild<QDialog*>("activeAlarmsDialog");
    QVERIFY(active && active->isVisible());
    saveConfig(parseConfig("GROUP NULL BOOSTER\nCHANNEL BOOSTER new:pv\n"), o.config);
    Logging sender(o, "BOOSTER");
    QVERIFY(sender.sendBroadcast("Reload config. Reason: new booster channel", 0, true));
    QTRY_COMPARE(w->document().channels()[0]->name, QString("new:pv"));
    QTest::qWait(50);
    QDialog* shown = nullptr;
    for (auto d : w->findChildren<QDialog*>(QString(), Qt::FindDirectChildrenOnly))
      if (d->windowTitle() == "Broadcast Message" && d->isVisible() && d->isEnabled()) shown = d;
    QVERIFY2(shown, "the received reload broadcast was closed by the reload");
    QVERIFY(shown->findChild<QPlainTextEdit*>()->toPlainText().contains(
        "RELOAD_FACILITY: Reload config. Reason: new booster channel"));
    // Tools holding node pointers still close, as documented.
    QVERIFY(!active);
  }
  void reloadFacilityPastedLineBreak() {
    // The Reload Facility reason is a QLineEdit, which keeps a pasted line
    // ending. A reload the dialog reports as sent must reach the sender and
    // its peers, as it reaches legacy ALH peers.
    QTemporaryDir dir; auto o = options(false); o.broadcast = true;
    o.configDir = dir.path(); o.config = dir.filePath("config");
    saveConfig(sample(), o.config);
    auto w = std::make_unique<Window>(loadConfig(o.config), o, false);
    w->show();
    Logging peer(o, "BOOSTER"); int peerMessages = 0, peerReloads = 0;
    peer.message = [&](const QString&) { ++peerMessages; };
    peer.reload = [&] { ++peerReloads; };
    saveConfig(parseConfig("GROUP NULL BOOSTER\nCHANNEL BOOSTER new:pv\n"), o.config);
    w->findChild<QAction*>("Reload Facility...")->trigger();
    QPointer<QDialog> dialog = w->findChild<QDialog*>("broadcastDialog"); QVERIFY(dialog);
    auto edit = dialog->findChild<QLineEdit*>("broadcastMessage"); QVERIFY(edit);
    QApplication::clipboard()->setText("IOC rebooted\n");
    edit->end(false); edit->paste();
    QCOMPARE(edit->text(), QString("Reload config. Reason: IOC rebooted\n"));
    auto buttons = dialog->findChild<QDialogButtonBox*>(); QVERIFY(buttons);
    QTest::mouseClick(buttons->button(QDialogButtonBox::Ok), Qt::LeftButton);
    QTRY_VERIFY(!dialog || !dialog->isVisible()); // Reported as sent.
    QTRY_COMPARE_WITH_TIMEOUT(peerMessages, 1, 5000);
    QCOMPARE(peerReloads, 1);
    QTRY_COMPARE(w->document().channels()[0]->name, QString("new:pv"));
  }
  void forcePvWarningSurvivesDialogTeardown_data() {
    QTest::addColumn<bool>("reload");
    QTest::newRow("reload") << true;
    QTest::newRow("filtered-selection") << false;
  }
  void forcePvWarningSurvivesDialogTeardown() {
    // Timers keep running while the Force PV error is shown. A reload or a
    // filtered-out selection tears down the dialog's children; the warning must
    // never be an object on a blocked stack frame when that happens.
    QFETCH(bool, reload);
    QTemporaryDir dir; auto o = options(false); o.broadcast = true;
    o.configDir = dir.path(); o.config = dir.filePath("config");
    saveConfig(parseConfig("GROUP NULL root\nCHANNEL root pv\n"), o.config);
    auto w = std::make_unique<Window>(loadConfig(o.config), o, false);
    auto n = w->document().channels()[0];
    auto group = w->findChild<QTreeView*>("groupContents");
    auto trigger = [&](const QString& name) { for (auto a : w->findChildren<QAction*>()) if (a->text() == name) a->trigger(); };
    if (!reload) { w->alarmEngine().event(n, {3, 2, 2, 1, "alarm"}); trigger("Active Alarms Only"); }
    group->setCurrentIndex(group->model()->index(0, 2));
    trigger("Force Process Variable...");
    QPointer<QDialog> force = w->findChild<QDialog*>("forcePvDialog"); QVERIFY(force);
    force->findChild<QLineEdit*>("forcePvName")->setText("gate");
    force->findChild<QLineEdit*>("forceValue")->setText("abc");
    QPointer<QMessageBox> warning;
    bool shown = false;
    QTimer::singleShot(100, w.get(), [&] {
      for (auto box : force->findChildren<QMessageBox*>())
        if (box->text().contains("Invalid Force PV value: abc")) {
          warning = box; shown = box->isVisible() && qApp->activeModalWidget() == box;
        }
      if (reload) {
        saveConfig(parseConfig("GROUP NULL root\n$ALIAS reloaded\nCHANNEL root pv\n"), o.config);
        Logging sender(o, "root"); sender.sendBroadcast("reload", 0, true);
      } else {
        auto& engine = w->alarmEngine(); engine.event(n, {}); engine.acknowledge(n);
      }
    });
    // An unfixed build that survives the teardown must not block the test forever.
    QTimer::singleShot(10000, w.get(), [&] { if (warning) warning->done(QMessageBox::Ok); });
    force->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Apply)->click();
    QTRY_VERIFY(shown);
    if (reload) {
      QTRY_COMPARE_WITH_TIMEOUT(w->document().root->label(), QString("reloaded"), 8000);
      QTRY_VERIFY(force && force->findChild<QLineEdit*>("forcePvName"));
    } else {
      QTRY_VERIFY(!group->currentIndex().isValid());
      QTRY_VERIFY(!force);
    }
    QTRY_VERIFY(!warning);
    QVERIFY(!qApp->activeModalWidget());
  }
  void reloadWaitsForToolModal_data() {
    QTest::addColumn<QString>("action"); QTest::addColumn<QString>("tool");
    QTest::addColumn<QString>("button"); QTest::addColumn<QString>("modal");
    QTest::newRow("log-browser-file") << "Browser for Alarm Log" << "alarmLogBrowser" << "Browse..."
                                      << "fileSelectionDialog";
    QTest::newRow("notification-editor") << "Notifications..." << "notificationsDialog"
                                         << "addNotificationDestination" << "notificationDestinationEditor";
  }
  void reloadWaitsForToolModal() {
    // A reload closes every tool dialog. Their file choosers and editors are
    // stack objects inside exec(), so the reload waits until they return.
    QFETCH(QString, action); QFETCH(QString, tool); QFETCH(QString, button); QFETCH(QString, modal);
    QTemporaryDir dir; auto o = options(false); o.broadcast = true;
    o.configDir = dir.path(); o.config = dir.filePath("config");
    saveConfig(parseConfig("GROUP NULL root\nCHANNEL root one\n"), o.config);
    auto w = std::make_unique<Window>(loadConfig(o.config), o, false);
    w->show();
    for (auto a : w->findChildren<QAction*>()) if (a->text() == action) a->trigger();
    QPointer<QDialog> dialog = w->findChild<QDialog*>(tool); QVERIFY(dialog);
    QPushButton* open = nullptr;
    for (auto b : dialog->findChildren<QPushButton*>())
      if (b->objectName() == button || b->text() == button) open = b;
    QVERIFY(open);
    saveConfig(parseConfig("GROUP NULL root\n$ALIAS reloaded\nCHANNEL root one\n"), o.config);
    Logging sender(o, "root");
    QString shown; bool sent = false, reloadedInside = true;
    QTimer::singleShot(0, [&] {
      if (auto child = qApp->activeModalWidget()) shown = child->objectName();
      sent = sender.sendBroadcast("reload", 0, true);
      // Logging polls for broadcasts every 2 s, here inside the modal's own loop.
      QTimer::singleShot(4000, [&] {
        reloadedInside = w->document().root->label() == "reloaded";
        if (auto child = qobject_cast<QDialog*>(qApp->activeModalWidget())) child->reject();
      });
    });
    open->click();
    QCOMPARE(shown, modal); QVERIFY(sent); QVERIFY(!reloadedInside);
    QTRY_COMPARE(w->document().root->label(), QString("reloaded"));
    QTRY_VERIFY(!dialog);
  }
  void summaryIncludesFacilityChannels() {
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\nCHANNEL root direct\nGROUP root branch\nCHANNEL branch nested\n"), options(false), false);
    auto channels = w->document().channels();
    w->alarmEngine().event(channels[0], {3, 2, 2, 1, "12"});
    w->alarmEngine().event(channels[1], {});
    w->findChild<QAction*>("Alarm Summary Panel...")->trigger();
    auto dialog = w->findChild<QDialog*>("alarmSummaryDialog");
    QCOMPARE(dialog->findChild<QLabel*>("summaryTotals")->text(), QString("1 in alarm, 1 unacknowledged"));
    bool alarmVisible = false;
    for (auto tile : dialog->findChildren<QPushButton*>("summaryTile"))
      alarmVisible |= tile->text().contains("1 in alarm");
    QVERIFY(alarmVisible);
  }
  void overridesSelectionControlsFollowRefresh() {
    auto w = std::make_unique<Window>(sample(), options(false), false);
    auto n = w->document().channels()[0];
    w->alarmEngine().setBeep(n, 2);
    w->findChild<QAction*>("Runtime Overrides...")->trigger();
    auto dialog = w->findChild<QDialog*>("runtimeOverridesDialog");
    auto table = dialog->findChild<QTableWidget*>("runtimeOverridesTable");
    auto restore = dialog->findChild<QPushButton*>("restoreOverrides");
    table->selectRow(0); QVERIFY(restore->isEnabled());
    w->alarmEngine().setBeep(n, 1);
    QTRY_COMPARE(table->rowCount(), 0);
    QVERIFY(!restore->isEnabled());
  }
  void passiveControlsOfferNoWrites() {
    auto o = options(false); o.engine.passive = true;
    auto w = std::make_unique<Window>(sample(), o, false);
    auto& e = w->alarmEngine(); const auto channels = w->document().channels();
    auto trigger = [&](const QString& name) {
      for (auto a : w->findChildren<QAction*>()) if (a->text() == name) a->trigger();
    };
    for (auto n : channels) e.event(n, {0, 0, 0, 1, "0"});
    e.event(channels[2], {3, 2, 2, 1, "12"}); QCOMPARE(e.state(channels[2]).unack, 2);
    trigger("Active Alarms...");
    auto active = w->findChild<QDialog*>("activeAlarmsDialog"); QVERIFY(active);
    auto table = active->findChild<QTableView*>("activeAlarmsTable");
    QTRY_COMPARE(table->model()->rowCount(), 1);
    table->selectRow(0);
    QVERIFY(active->findChild<QPushButton*>("activeShowInTree")->isEnabled());
    QVERIFY(!active->findChild<QPushButton*>("activeAcknowledge")->isEnabled());
    e.setBeep(channels[0], 2);
    trigger("Runtime Overrides...");
    auto overrides = w->findChild<QDialog*>("runtimeOverridesDialog"); QVERIFY(overrides);
    overrides->findChild<QTableWidget*>("runtimeOverridesTable")->selectRow(0);
    QVERIFY(!overrides->findChild<QPushButton*>("restoreOverrides")->isEnabled());
    // Local mask bits stay available; ACKT is an IOC write.
    trigger("Force Mask...");
    auto forced = w->findChild<QDialog*>("forceMaskDialog"); QVERIFY(forced);
    for (int bit = 0; bit < 5; ++bit)
      QCOMPARE(forced->findChild<QCheckBox*>("maskBit" + QString::number(bit))->isEnabled(), bit != AckT);
    trigger("Modify Mask Settings...");
    auto modify = w->findChild<QDialog*>("modifyMaskDialog"); QVERIFY(modify);
    for (int bit = 0; bit < 5; ++bit)
      for (int choice = 0; choice < 3; ++choice)
        QCOMPARE(modify->findChild<QPushButton*>(QString("maskAction%1_%2").arg(bit).arg(choice))
                     ->isEnabled(), bit != AckT);
  }
  void facilityBeepOverrideCanBeRestored() {
    QTemporaryDir dir;
    auto o = options(false); o.noLog = false;
    o.alarmFile = dir.filePath("alarm"); o.opmodFile = dir.filePath("ops");
    auto w = std::make_unique<Window>(sample(), o, false);
    for (auto menu : w->findChildren<QMenu*>())
      if (menu->title() == "ALH Beep Severity...")
        for (auto action : menu->actions())
          if (action->text() == "ERROR") { action->trigger(); action->trigger(); }
    QCOMPARE(w->document().beepSeverity, 4);
    w->findChild<QAction*>("Runtime Overrides...")->trigger();
    auto dialog = w->findChild<QDialog*>("runtimeOverridesDialog");
    auto table = dialog->findChild<QTableWidget*>("runtimeOverridesTable");
    QCOMPARE(table->rowCount(), 1);
    QCOMPARE(table->item(0, 1)->text(), QString("ALH beep severity"));
    table->selectRow(0);
    dialog->findChild<QPushButton*>("restoreOverrides")->click();
    QCOMPARE(w->document().beepSeverity, 1);
    QCOMPARE(table->rowCount(), 0);
    QFile audit(o.opmodFile); QVERIFY(audit.open(QIODevice::ReadOnly));
    const auto records = audit.readAll();
    QCOMPARE(records.count("Set ALH beep severity ERROR"), 1);
    QCOMPARE(records.count("Restore ALH beep severity MINOR"), 1);
  }
  void alarmDetailsDescribeHeldRecovery() {
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\nCHANNEL root pv\n$ALARMCOUNTFILTER 0 10\n"), options(false), false);
    auto& engine = w->alarmEngine(); auto n = w->document().channels()[0];
    qint64 time = 1000; engine.now = engine.monotonicNow = [&] { return time; };
    engine.event(n, {});
    engine.event(n, {3, 2, 2, 1, "12"});
    time += 10001; engine.tick();
    QCOMPARE(engine.state(n).severity, 2);
    engine.event(n, {0, 0, 2, 1, "0"});
    QCOMPARE(engine.state(n).severity, 2);
    w->findChild<QTreeView*>("groupContents")->setCurrentIndex(w->findChild<QTreeView*>("groupContents")->model()->index(0, 2));
    w->findChild<QAction*>("Alarm Details...")->trigger();
    auto dialog = w->findChild<QDialog*>("alarmDetailsDialog");
    const auto explanation = dialog->findChild<QLabel*>("alarmExplanation")->text();
    QVERIFY2(!explanation.contains("value 0 is at or above"), qPrintable(explanation));
    QVERIFY(explanation.contains("count filter", Qt::CaseInsensitive));
  }
  void alarmDetailsDescribeHeldDisconnect() {
    // A held connection loss is an ERROR input with no reading, not "value 0".
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\nCHANNEL root pv\n$ALARMCOUNTFILTER 2 10\n"), options(false), false);
    auto& engine = w->alarmEngine(); auto n = w->document().channels()[0];
    qint64 time = 1000; engine.now = engine.monotonicNow = [&] { return time; };
    engine.event(n, {0, 0, 0, 1, "5.5"});
    engine.event(n, {ALARM_NSTATUS, 4, 0, -1, "0"});
    QCOMPARE(engine.state(n).severity, 0);
    QVERIFY(engine.state(n).filterUntil);
    w->findChild<QTreeView*>("groupContents")->setCurrentIndex(w->findChild<QTreeView*>("groupContents")->model()->index(0, 2));
    w->findChild<QAction*>("Alarm Details...")->trigger();
    auto dialog = w->findChild<QDialog*>("alarmDetailsDialog");
    QVERIFY(dialog);
    auto explanation = dialog->findChild<QLabel*>("alarmExplanation")->text();
    QVERIFY2(explanation.contains("holding a new ERROR input (NOT_CONNECTED); the channel is not "
                                  "yet reported in alarm."),
             qPrintable(explanation));
    QVERIFY2(!explanation.contains("value 0"), qPrintable(explanation));
    // A held real reading keeps its value and names its condition.
    engine.event(n, {0, 0, 0, 1, "5.5"});
    time += 20000; engine.tick();
    engine.event(n, {3, 2, 2, 1, "12"});
    QCOMPARE(engine.state(n).severity, 0);
    QTRY_VERIFY2(dialog->findChild<QLabel*>("alarmExplanation")->text().contains(
                     "holding a new MAJOR input (HIHI, value 12)"),
                 qPrintable(dialog->findChild<QLabel*>("alarmExplanation")->text()));
    QVERIFY(!dialog->findChild<QLabel*>("alarmExplanation")->text().contains("NO_ALARM alarm"));
  }
  void alarmDetailsDescribeFailedChannelAccessRead() {
    // ChannelAccess::updated() delivers {READ_ALARM, ERROR} when QtALH's
    // own alarm subscription callback fails while the channel is connected and
    // readable (F-713). The IOC record did not report a READ alarm: IOC
    // severities are bounded to INVALID, so READ/ERROR is always this
    // client-side failure. Alarm Details must not blame record hardware.
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\nCHANNEL root pv\n"), options(false), false);
    auto& engine = w->alarmEngine(); auto n = w->document().channels()[0];
    engine.event(n, {0, 0, 0, 1, "5.5"});
    engine.event(n, {READ_ALARM, 4, 0, -1, "0"});
    QCOMPARE(statusName(engine.state(n).status), QString("READ"));
    QCOMPARE(severityName(engine.state(n).severity), QString("ERROR"));
    auto group = w->findChild<QTreeView*>("groupContents");
    group->setCurrentIndex(group->model()->index(0, 2));
    w->findChild<QAction*>("Alarm Details...")->trigger();
    auto dialog = w->findChild<QDialog*>("alarmDetailsDialog");
    QVERIFY(dialog);
    const auto explanation = dialog->findChild<QLabel*>("alarmExplanation")->text();
    QVERIFY2(!explanation.contains("record reports a hardware read problem"), qPrintable(explanation));
    QVERIFY2(explanation.contains("Channel Access"), qPrintable(explanation));
    // A genuine record READ alarm (IOC severity <= INVALID) keeps its wording.
    engine.event(n, {READ_ALARM, 3, 0, 1, "1"});
    QTRY_VERIFY2(dialog->findChild<QLabel*>("alarmExplanation")->text().contains(
                     "The record reports a hardware read problem (INVALID)."),
                 qPrintable(dialog->findChild<QLabel*>("alarmExplanation")->text()));
  }
  void alarmDetailsDescribeHeldChange() {
    // A held change of an active alarm names both the held alarm and the input.
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\nCHANNEL root pv\n$ALARMCOUNTFILTER 0 10\n"), options(false), false);
    auto& engine = w->alarmEngine(); auto n = w->document().channels()[0];
    qint64 time = 1000; engine.now = engine.monotonicNow = [&] { return time; };
    engine.event(n, {});
    engine.event(n, {3, 2, 2, 1, "12"});
    time += 10001; engine.tick();
    QCOMPARE(engine.state(n).severity, 2);
    engine.event(n, {0, 0, 2, 1, "0"});
    QCOMPARE(engine.state(n).severity, 2);
    w->findChild<QTreeView*>("groupContents")->setCurrentIndex(w->findChild<QTreeView*>("groupContents")->model()->index(0, 2));
    w->findChild<QAction*>("Alarm Details...")->trigger();
    const auto explanation = w->findChild<QDialog*>("alarmDetailsDialog")->findChild<QLabel*>("alarmExplanation")->text();
    QVERIFY2(explanation.contains("A count filter is holding the previous MAJOR alarm (HIHI). The "
                                  "latest input is NO_ALARM (NO_ALARM) with value 0."),
             qPrintable(explanation));
  }
  void alarmDetailsFollowNoAckInGlobalMode() {
    // In global mode the IOC ACKS stays raised under NoAck; Details shows the
    // main window's value and notes the hidden one.
    auto o = options(false); o.engine.global = true;
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\nCHANNEL root pv\n"), o, false);
    auto& engine = w->alarmEngine(); auto n = w->document().channels()[0];
    engine.event(n, {3, 2, 2, 1, "12"});
    engine.setMask(n, Mask::parse("--A--"));
    engine.event(n, {4, 1, 2, 1, "8"});
    QCoreApplication::processEvents();
    QCOMPARE(engine.state(n).unack, 2);
    auto group = w->findChild<QTreeView*>("groupContents");
    QCOMPARE(group->model()->index(0, 0).data().toString(), QString(" "));
    group->setCurrentIndex(group->model()->index(0, 2));
    w->findChild<QAction*>("Alarm Details...")->trigger();
    auto dialog = w->findChild<QDialog*>("alarmDetailsDialog");
    QVERIFY(dialog);
    QCOMPARE(dialog->findChild<QLabel*>("detailsUnacknowledged")->text(),
             QString("NO_ALARM  (underlying MAJOR, ignored by the mask)"));
    const auto explanation = dialog->findChild<QLabel*>("alarmExplanation")->text();
    QVERIFY2(!explanation.contains("still unacknowledged"), qPrintable(explanation));
    QVERIFY2(explanation.contains("NoAck mask is set"), qPrintable(explanation));
  }
  void alarmDetailsFollowSelection() {
    auto w = std::make_unique<Window>(sample(), options(false), false);
    w->show();
    auto& engine = w->alarmEngine();
    const auto channels = w->document().channels();
    for (auto n : channels) engine.event(n, {0, 0, 0, 1, "0"});
    engine.event(channels[2], {3, 2, 2, 1, "99"});
    engine.setBeep(channels[2], 3);
    QCoreApplication::processEvents();
    auto tree = w->findChild<QTreeView*>("alarmTree");
    auto vacuum = tree->model()->index(2, 0, tree->model()->index(0, 0));
    QTest::mouseClick(tree->viewport(), Qt::LeftButton, Qt::NoModifier, tree->visualRect(vacuum.siblingAtColumn(2)).center());
    auto group = w->findChild<QTreeView*>("groupContents");
    group->setCurrentIndex(group->model()->index(0, 2));
    for (auto a : w->findChildren<QAction*>()) if (a->text() == "Alarm Details...") a->trigger();
    auto dialog = w->findChild<QDialog*>("alarmDetailsDialog");
    QVERIFY(dialog);
    QCOMPARE(dialog->findChild<QLabel*>("detailsPath")->text(), QString("/BOOSTER/Vacuum/test:vacuum"));
    QCOMPARE(dialog->findChild<QLabel*>("detailsSeverity")->text(), QString("MAJOR"));
    QCOMPARE(dialog->findChild<QLabel*>("detailsStatus")->text(), QString("HIHI"));
    auto changed = dialog->findChild<QLabel*>("detailsChanged");
    QVERIFY(!changed->text().isEmpty());
    QTRY_VERIFY(changed->width() >= changed->fontMetrics().horizontalAdvance(changed->text())); // On one line.
    QCOMPARE(dialog->findChild<QLabel*>("detailsBeep")->text(), QString("INVALID  (configured MINOR)"));
    QVERIFY(dialog->findChild<QLabel*>("alarmExplanation")->text().contains("HIHI limit alarm"));
    QCOMPARE(dialog->findChild<QLabel*>("alarmLimits")->text(), QString("Not available without Channel Access."));
    engine.setMask(channels[2], Mask::parse("-D---"));
    QTRY_VERIFY(dialog->findChild<QLabel*>("alarmExplanation")->text().contains("disabled by its mask"));
    // The window follows a group selection.
    tree->setCurrentIndex(tree->model()->index(0, 2));
    QTRY_VERIFY(dialog->findChild<QLabel*>("detailsCounts"));
    QCOMPARE(w->findChildren<QDialog*>("alarmDetailsDialog").size(), 1);
  }
  void runtimeOverrides() {
    auto w = std::make_unique<Window>(sample(), options(false), false);
    w->show();
    auto& engine = w->alarmEngine();
    const auto channels = w->document().channels();
    for (auto n : channels) engine.event(n, {0, 0, 0, 1, "0"});
    for (auto a : w->findChildren<QAction*>()) if (a->text() == "Runtime Overrides...") a->trigger();
    auto dialog = w->findChild<QDialog*>("runtimeOverridesDialog");
    QVERIFY(dialog);
    auto table = dialog->findChild<QTableWidget*>("runtimeOverridesTable");
    QCOMPARE(table->rowCount(), 0);
    engine.setMask(channels[1], Mask::parse("C----"));
    engine.setBeep(channels[0], 2);
    engine.shelve(channels[2], 15, "Repair", "tester");
    QTRY_COMPARE(table->rowCount(), 3);
    QStringList kinds;
    for (int row = 0; row < table->rowCount(); ++row) kinds << table->item(row, 1)->text();
    kinds.sort();
    QCOMPARE(kinds, (QStringList{"Beep severity", "Mask", "Shelved"}));
    table->selectAll();
    dialog->findChild<QPushButton*>("restoreOverrides")->click();
    QTRY_COMPARE(table->rowCount(), 0);
    QCOMPARE(engine.state(channels[1]).mask.text(), QString("-----"));
    QCOMPARE(engine.state(channels[0]).beepThreshold, 1);
    QCOMPARE(engine.state(channels[2]).shelf.until, qint64(0));
    QVERIFY(dialog->findChild<QLabel*>("runtimeOverridesStatus")->text().startsWith("No runtime overrides"));
  }
  void runtimeOverridesRetriesOnlyFailedAckValue() {
    // SuiteEnvironment and TestCaRepeater isolate this IOC on loopback. All
    // records/files belong to this test. A local permit gates submission of
    // the action while ACKS remains writable, producing a known rejection.
    QTemporaryDir dir;
    const auto prefix = "qtalh_ui_ackpv_" + QString::number(QCoreApplication::applicationPid()) + ":";
    QFile database(dir.filePath("alarm.db")); QVERIFY(database.open(QIODevice::WriteOnly));
    database.write(("record(ai,\"" + prefix + "alarm\") { field(VAL,\"0\") "
        "field(HIHI,\"10\") field(HHSV,\"MAJOR\") }\n"
        "record(ao,\"" + prefix + "action\") { field(VAL,\"-1\") field(ASG,\"dynamic\") }\n"
        "record(ao,\"" + prefix + "permit\") { field(VAL,\"0\") }\n").toLatin1()); database.close();
    QFile access(dir.filePath("action.acf")); QVERIFY(access.open(QIODevice::WriteOnly));
    access.write(("ASG(DEFAULT) { RULE(1,READ) RULE(1,WRITE) }\nASG(dynamic) { INPA(\"" +
        prefix + "permit\") RULE(1,READ) RULE(1,WRITE) { CALC(\"A=1\") } }\n").toLatin1()); access.close();
    struct Ioc {
      QProcess process;
      ~Ioc() { process.kill(); process.waitForFinished(3000); }
    } ioc;
    ioc.process.start(QString(EPICS_TEST_BIN) + "/softIoc", {"-d", database.fileName(), "-a", access.fileName()});
    QVERIFY(ioc.process.waitForStarted());
    auto o = options(false); o.engine.global = true;
    auto d = parseConfig("GROUP NULL root\nCHANNEL root " + prefix + "alarm\n$ACKPV " + prefix + "action 7\n");
    auto w = std::make_unique<Window>(d, o, true); w->show();
    auto& engine = w->alarmEngine(); auto n = w->document().channels()[0];
    ChannelAccess driver; driver.prepare(prefix + "alarm"); driver.prepare(prefix + "action");
    driver.prepare(prefix + "permit");
    double actionValue = -999;
    driver.number(prefix + "action", [&](double value) { actionValue = value; });
    QTRY_VERIFY_WITH_TIMEOUT(driver.canWrite(prefix + "alarm"), 10000);
    QTRY_VERIFY(driver.canWrite(prefix + "permit"));
    QTRY_COMPARE(actionValue, -1.0); QVERIFY(!driver.canWrite(prefix + "action"));
    QTRY_COMPARE(engine.state(n).severity, 0);
    // Under a loaded suite the IOC can connect after the initial connection
    // deadline. Explicitly clear that startup latch before testing MAJOR ACKS.
    QCOMPARE(engine.state(n).iocUnack, 0);
    if (engine.state(n).unack) engine.acknowledge(n);
    QCOMPARE(engine.state(n).unack, 0);
    QVERIFY(engine.pendingAckValues().isEmpty());
    QVERIFY(driver.put(prefix + "alarm", 20)); QTRY_COMPARE(engine.state(n).unack, 2);
    engine.acknowledge(n); QTRY_COMPARE(engine.state(n).unack, 0);
    QCOMPARE(engine.pendingAckValues().size(), 1);
    w->findChild<QAction*>("Runtime Overrides...")->trigger();
    auto dialog = w->findChild<QDialog*>("runtimeOverridesDialog"); QVERIFY(dialog);
    auto table = dialog->findChild<QTableWidget*>("runtimeOverridesTable");
    auto retry = dialog->findChild<QPushButton*>("retryAckValue"); QVERIFY(retry);
    QTRY_COMPARE(table->rowCount(), 1); QVERIFY(!retry->isEnabled());
    table->selectRow(0); QVERIFY(retry->isEnabled());
    QVERIFY(!dialog->findChild<QPushButton*>("restoreOverrides")->isEnabled());
    QCOMPARE(table->item(0, 1)->text(), QString("ACKPV action pending"));
    QTest::keyClick(table, Qt::Key_Return);
    QCOMPARE(engine.pendingAckValues()[0].count, quint64(1));
    QVERIFY(driver.put(prefix + "permit", 1));
    QTRY_VERIFY_WITH_TIMEOUT(driver.canWrite(prefix + "action"), 10000);
    QTRY_COMPARE(actionValue, -1.0);
    QTest::qWait(300); QCOMPARE(actionValue, -1.0); // Recovery never submits an automatic replay.
    QCOMPARE(engine.pendingAckValues()[0].count, quint64(1));
    // Now that a retry would succeed, Enter still must not press Retry ACKPV.
    QVERIFY(retry->isEnabled());
    QTest::keyClick(table, Qt::Key_Return); QTest::keyClick(table, Qt::Key_Enter);
    QTest::qWait(300); QCOMPARE(actionValue, -1.0);
    QCOMPARE(engine.pendingAckValues()[0].count, quint64(1));
    retry->click(); QTRY_COMPARE(actionValue, 7.0);
    QTRY_COMPARE(table->rowCount(), 0); QVERIFY(engine.pendingAckValues().isEmpty());
    QCOMPARE(engine.state(n).unack, 0);
  }
  void forceMaskApplyKeepsStaleDuplicateAckT() {
    // SuiteEnvironment and TestCaRepeater isolate this IOC on loopback. The
    // cancelled duplicate row never receives the record's ACKT, so Force Mask
    // shows a stale T. Adding it back without touching T must not write ACKT.
    QTemporaryDir dir;
    const auto prefix = "qtalh_ui_ackt_" + QString::number(QCoreApplication::applicationPid()) + ":";
    QFile database(dir.filePath("ackt.db")); QVERIFY(database.open(QIODevice::WriteOnly));
    database.write(("record(ai,\"" + prefix + "alarm\") { field(VAL,\"0\") }\n").toLatin1());
    database.close();
    struct Ioc {
      QProcess process;
      ~Ioc() { process.kill(); process.waitForFinished(3000); }
    } ioc;
    ioc.process.start(QString(EPICS_TEST_BIN) + "/softIoc", {"-d", database.fileName()});
    QVERIFY(ioc.process.waitForStarted());
    auto o = options(false); o.engine.global = true;
    auto d = parseConfig("GROUP NULL root\nCHANNEL root " + prefix + "alarm\nCHANNEL root " +
                         prefix + "alarm.VAL C----\n");
    auto w = std::make_unique<Window>(d, o, true); w->show();
    auto& engine = w->alarmEngine();
    auto active = w->document().channels()[0], stale = w->document().channels()[1];
    ChannelAccess driver;
    double ackt = -1;
    driver.number(prefix + "alarm.ACKT", [&](double value) { ackt = value; });
    QTRY_COMPARE_WITH_TIMEOUT(ackt, 1.0, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(engine.state(active).observedAckT >= 0, 10000);
    engine.modifyMask(active, AckT, 1);
    QTRY_COMPARE(ackt, 0.0); QTRY_VERIFY(engine.state(active).mask[AckT]);
    QVERIFY(!engine.state(stale).mask[AckT]);
    auto view = w->findChild<QTreeView*>("groupContents"); QVERIFY(view);
    view->setCurrentIndex(view->model()->index(1, 2));
    w->findChild<QAction*>("Force Mask...")->trigger();
    auto forced = w->findChild<QDialog*>("forceMaskDialog"); QVERIFY(forced);
    QVERIFY(!forced->findChild<QCheckBox*>("maskBit3")->isChecked());
    forced->findChild<QCheckBox*>("maskBit0")->setChecked(false);
    forced->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Apply)->click();
    QVERIFY(!engine.state(stale).mask[Cancel]);
    QTest::qWait(500);
    QCOMPARE(ackt, 0.0);
    QVERIFY(engine.state(active).mask[AckT]);
    // Changing T in the same dialog is an explicit request through that row.
    forced->findChild<QCheckBox*>("maskBit3")->setChecked(true);
    forced->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Apply)->click();
    forced->findChild<QCheckBox*>("maskBit3")->setChecked(false);
    forced->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Apply)->click();
    QTRY_COMPARE(ackt, 1.0);
  }
  void runtimeOverridesShowsAckValueNameLiterally() {
    // SuiteEnvironment and TestCaRepeater isolate this IOC on loopback. ACKS
    // is accepted; the $ACKPV PV does not exist, so its submission is refused
    // and listed. Its name contains %1 and must be shown literally.
    QTemporaryDir dir;
    const auto prefix = "qtalh_ui_ackname_" + QString::number(QCoreApplication::applicationPid()) + ":";
    QFile database(dir.filePath("alarm.db")); QVERIFY(database.open(QIODevice::WriteOnly));
    database.write(("record(ai,\"" + prefix + "alarm\") { field(VAL,\"0\") "
        "field(HIHI,\"10\") field(HHSV,\"MAJOR\") }\n").toLatin1()); database.close();
    struct Ioc {
      QProcess process;
      ~Ioc() { process.kill(); process.waitForFinished(3000); }
    } ioc;
    ioc.process.start(QString(EPICS_TEST_BIN) + "/softIoc", {"-d", database.fileName()});
    QVERIFY(ioc.process.waitForStarted());
    auto o = options(false); o.engine.global = true;
    const auto missing = prefix + "missing%1";
    auto d = parseConfig("GROUP NULL root\nCHANNEL root " + prefix + "alarm\n$ACKPV " + missing + " 7\n");
    auto w = std::make_unique<Window>(d, o, true); w->show();
    auto& engine = w->alarmEngine(); auto n = w->document().channels()[0];
    ChannelAccess driver; driver.prepare(prefix + "alarm");
    QTRY_VERIFY_WITH_TIMEOUT(driver.canWrite(prefix + "alarm"), 10000);
    QTRY_COMPARE(engine.state(n).severity, 0);
    if (engine.state(n).unack) engine.acknowledge(n);
    QVERIFY(driver.put(prefix + "alarm", 20)); QTRY_COMPARE(engine.state(n).unack, 2);
    engine.acknowledge(n); QTRY_COMPARE(engine.state(n).unack, 0);
    QTRY_COMPARE(engine.pendingAckValues().size(), 1);
    w->findChild<QAction*>("Runtime Overrides...")->trigger();
    auto dialog = w->findChild<QDialog*>("runtimeOverridesDialog"); QVERIFY(dialog);
    auto table = dialog->findChild<QTableWidget*>("runtimeOverridesTable");
    QTRY_COMPARE(table->rowCount(), 1);
    QCOMPARE(table->item(0, 2)->text(), "1 pending: " + missing + " = 7");
  }
  void toolDialogsIgnoreEnter() {
    // Enter in a filter or list never presses an operator action as an implicit default button.
    auto w = std::make_unique<Window>(sample(), options(false), false);
    w->show();
    auto& engine = w->alarmEngine();
    const auto channels = w->document().channels();
    for (auto n : channels) engine.event(n, {0, 0, 0, 1, "0"});
    engine.event(channels[2], {3, 2, 2, 1, "12"});
    w->findChild<QAction*>("Active Alarms...")->trigger();
    QPointer<QDialog> active = w->findChild<QDialog*>("activeAlarmsDialog");
    QVERIFY(active);
    auto activeTable = active->findChild<QTableView*>("activeAlarmsTable");
    QTRY_COMPARE(activeTable->model()->rowCount(), 1);
    activeTable->selectRow(0);
    QVERIFY(active->findChild<QPushButton*>("activeAcknowledge")->isEnabled());
    QTest::keyClick(active->findChild<QLineEdit*>("activeAlarmsFilter"), Qt::Key_Return);
    QTest::keyClick(activeTable, Qt::Key_Return);
    QTest::keyClick(activeTable, Qt::Key_Enter, Qt::KeypadModifier);
    QCOMPARE(engine.state(channels[2]).unack, 2);
    QVERIFY(active && active->isVisible());
    engine.setBeep(channels[0], 2);
    w->findChild<QAction*>("Runtime Overrides...")->trigger();
    QPointer<QDialog> overrides = w->findChild<QDialog*>("runtimeOverridesDialog");
    QVERIFY(overrides);
    auto overridesTable = overrides->findChild<QTableWidget*>("runtimeOverridesTable");
    QTRY_COMPARE(overridesTable->rowCount(), 1);
    overridesTable->selectRow(0);
    QVERIFY(overrides->findChild<QPushButton*>("restoreOverrides")->isEnabled());
    QTest::keyClick(overridesTable, Qt::Key_Return);
    QCOMPARE(engine.state(channels[0]).beepThreshold, 2);
    QVERIFY(overrides && overrides->isVisible());
    engine.shelve(channels[1], 30, "Maintenance", "tester");
    w->findChild<QAction*>("Shelved Alarms...")->trigger();
    QPointer<QDialog> shelved = w->findChild<QDialog*>("shelvedAlarmsDialog");
    QVERIFY(shelved);
    auto shelvedTable = shelved->findChild<QTableWidget*>("shelvedAlarmsTable");
    QCOMPARE(shelvedTable->rowCount(), 1);
    shelvedTable->selectRow(0);
    QVERIFY(shelved->findChild<QPushButton*>("unshelveSelected")->isEnabled());
    QTest::keyClick(shelvedTable, Qt::Key_Return);
    QVERIFY(engine.state(channels[1]).shelf.until != 0);
    QVERIFY(shelved && shelved->isVisible());
  }
  void alarmSummaryPanel() {
    auto w = std::make_unique<Window>(sample(), options(false), false);
    w->show();
    auto& engine = w->alarmEngine();
    const auto channels = w->document().channels();
    for (auto n : channels) engine.event(n, {0, 0, 0, 1, "0"});
    engine.event(channels[2], {3, 2, 2, 1, "12"});
    for (auto a : w->findChildren<QAction*>()) if (a->text() == "Alarm Summary Panel...") a->trigger();
    auto dialog = w->findChild<QDialog*>("alarmSummaryDialog");
    QVERIFY(dialog);
    auto tiles = dialog->findChildren<QPushButton*>("summaryTile");
    QCOMPARE(tiles.size(), 3);
    MotifButton* vacuum = nullptr;
    for (auto tile : tiles) if (tile->text().startsWith("Vacuum")) vacuum = static_cast<MotifButton*>(tile);
    QVERIFY(vacuum);
    QVERIFY(vacuum->text().contains("1 in alarm") && vacuum->text().contains("1 unacknowledged"));
    QCOMPARE(dialog->findChild<QLabel*>("summaryTotals")->text(), QString("1 in alarm, 1 unacknowledged"));
    // Unacknowledged tiles blink between the alarm color and normal.
    QSet<QRgb> colors;
    QElapsedTimer blinking;
    blinking.start();
    while (colors.size() < 2 && blinking.elapsed() < 3000) {
      colors.insert(vacuum->background.rgba());
      QTest::qWait(100);
    }
    QCOMPARE(colors.size(), 2);
    engine.acknowledge(channels[2]);
    QTRY_COMPARE(vacuum->background, severityColor(2));
    vacuum->click();
    auto tree = w->findChild<QTreeView*>("alarmTree");
    QCOMPARE(tree->model()->data(tree->currentIndex().siblingAtColumn(2)).toString(), QString("Vacuum"));
  }
  void countOnlyUpdatesRepaintCounts() {
    // A change that leaves a group's severities alone updates only its counts
    // cell; a severity change still reports the whole row.
    auto w = std::make_unique<Window>(parseConfig(
        "GROUP NULL root\nGROUP root area\nCHANNEL area a\nCHANNEL area b\nCHANNEL area c\n"),
        options(false), false);
    w->show();
    auto& engine = w->alarmEngine();
    const auto channels = w->document().channels();
    for (auto n : channels) engine.event(n, {0, 0, 0, 1, "0"});
    engine.event(channels[0], {3, 2, 2, 1, "9"});
    QTest::qWait(300);
    auto group = w->findChild<QTreeView*>("groupContents");
    QVERIFY(group);
    QCOMPARE(group->model()->index(0, 8).data().toString(), QString("(0,0,1,0,2)"));
    QSignalSpy changes(group->model(), &QAbstractItemModel::dataChanged);
    engine.event(channels[1], {4, 1, 1, 1, "4"});
    QTRY_VERIFY(!changes.isEmpty());
    QCOMPARE(changes.size(), 1);
    QCOMPARE(changes[0][0].value<QModelIndex>().column(), 8);
    QCOMPARE(group->model()->index(0, 8).data().toString(), QString("(0,0,1,1,1)"));
    changes.clear();
    engine.event(channels[0], {0, 0, 0, 1, "0"});
    QTRY_VERIFY(!changes.isEmpty());
    QCOMPARE(changes[0][0].value<QModelIndex>().column(), 1);
  }
  void largeGroup() {
    QString text = "GROUP NULL large\n";
    for (int i = 0; i < 10000; ++i)
      text += QString("CHANNEL large pv%1\n").arg(i);
    QElapsedTimer timer;
    timer.start();
    auto w = std::make_unique<Window>(parseConfig(text), options(false), false);
    w->show();
    for (auto node : w->document().channels())
      w->alarmEngine().event(node, {3, 2, 2, 1, "99"});
    QTest::qWait(250);
    auto group = w->findChild<QTreeView*>("groupContents");
    QCOMPARE(group->model()->rowCount(), 10000);
    QCOMPARE(group->model()->index(9999, 2).data().toString(), QString("pv9999"));
    QCOMPARE(w->alarmEngine().state(w->document().root.get()).counts[2], 10000);
    qInfo() << "10000-row window and alarm burst (ms):" << timer.elapsed();
    QVERIFY(timer.elapsed() < 10000);
  }
  void expandedHistoryKeepsNewestAndAlignedColumns() {
    const QString pv = "history:" + QString(180, 'x');
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\nCHANNEL root " + pv + '\n'),
                                      options(false), false);
    w->show();
    auto& engine = w->alarmEngine();
    auto channel = w->document().channels()[0];
    qint64 time = 1000;
    engine.now = engine.monotonicNow = [&] { return time; };
    engine.event(channel, {0, 0, 0, 1, "initial"});
    for (int i = 0; i < 125; ++i) {
      time += 1000;
      engine.event(channel, {3, i % 2 + 1, i % 2 + 1, 1, QString::number(i)});
    }
    QCOMPARE(engine.history.size(), 100);
    QVERIFY(engine.history.front().endsWith(" 124"));
    QVERIFY(engine.history.back().endsWith(" 25"));
    w->findChild<QAction*>("Current Alarm History")->trigger();
    auto dialog = w->findChild<QDialog*>("historyDialog"); QVERIFY(dialog);
    auto table = dialog->findChild<QTableWidget*>("historyTable"); QVERIFY(table);
    QTRY_COMPARE(table->rowCount(), 100);
    QCOMPARE(table->item(0, 1)->text(), pv);
    QCOMPARE(table->item(0, 4)->text(), QString("124"));
    QCOMPARE(table->item(99, 4)->text(), QString("25"));
    QVERIFY(!dialog->findChild<QLineEdit*>("findText"));
    QTRY_VERIFY(table->verticalScrollBar()->maximum() > 0);
    QTRY_VERIFY(table->horizontalScrollBar()->maximum() > 0);
    table->scrollToItem(table->item(99, 4));
    QTRY_VERIFY(table->visualRect(table->model()->index(99, 4)).intersects(table->viewport()->rect()));
    for (int position : {0, table->horizontalScrollBar()->maximum()}) {
      table->horizontalScrollBar()->setValue(position);
      for (int column = 0; column < table->columnCount(); ++column)
        QCOMPARE(table->horizontalHeader()->sectionViewportPosition(column),
                 table->visualRect(table->model()->index(99, column)).left());
    }
  }
#ifndef Q_OS_WIN
  void openFileHeadroom() {
    OpenFileMonitor monitor;
    QVERIFY(monitor.check({100, 1000}).isEmpty());
    QVERIFY(monitor.check({800, 1000}).contains("800 of 1000 descriptors"));
    QVERIFY(monitor.check({900, 1000}).isEmpty()); // Once per crossing.
    QVERIFY(monitor.check({750, 1000}).isEmpty()); // Not yet re-armed.
    QVERIFY(monitor.check({650, 1000}).isEmpty());
    QVERIFY(!monitor.check({820, 1000}).isEmpty());
    QVERIFY(OpenFileMonitor().check({-1, 1000}).isEmpty());
    const auto before = openFiles();
    QVERIFY(before.open > 0); QVERIFY(before.limit > 0);
    {
      QTemporaryFile files[4];
      for (auto& file : files) QVERIFY(file.open());
      QCOMPARE(openFiles().open, before.open + 4);
    }
    struct rlimit original{};
    QCOMPARE(getrlimit(RLIMIT_NOFILE, &original), 0);
    auto restore = qScopeGuard([&] { setrlimit(RLIMIT_NOFILE, &original); });
    QTemporaryDir dir;
    auto o = options(false); o.noLog = false;
    o.alarmFile = dir.filePath("alarm"); o.opmodFile = dir.filePath("opmod");
    auto w = std::make_unique<Window>(sample(), o, false);
    // Near the limit, a runtime warns in its message area and operation log.
    const auto used = openFiles().open;
    struct rlimit tight = original;
    tight.rlim_cur = rlim_t(used + used / 4);
    QCOMPARE(setrlimit(RLIMIT_NOFILE, &tight), 0);
    auto timer = w->findChild<QTimer*>("runtimeStatusTimer"); QVERIFY(timer);
    for (int i = 0; i < 10; ++i)
      QVERIFY(QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection));
    QCOMPARE(setrlimit(RLIMIT_NOFILE, &original), 0);
    QVERIFY(w->findChild<QLabel*>("messageArea")->text().contains("Open files are near"));
    QFile operations(dir.filePath("opmod"));
    QVERIFY(operations.open(QIODevice::ReadOnly));
    QCOMPARE(operations.readAll().count("Open files are near"), 1);
    // Starting from a 1024-file soft limit, startup raises it to the hard limit,
    // and children, including the mailer's ChildProcess and shell commands, get 1024.
    if (original.rlim_max <= 1024) QSKIP("The hard open-file limit is too low to raise");
    struct rlimit desktop = original;
    desktop.rlim_cur = 1024;
    QCOMPARE(setrlimit(RLIMIT_NOFILE, &desktop), 0);
    QVERIFY(raiseOpenFileLimit());
    struct rlimit now{};
    QCOMPARE(getrlimit(RLIMIT_NOFILE, &now), 0);
    auto ceiling = now.rlim_max;
#ifdef Q_OS_MACOS
    ceiling = qMin(ceiling, rlim_t(OPEN_MAX)); // macOS allows no higher soft limit.
#endif
    QCOMPARE(now.rlim_cur, ceiling);
    QCOMPARE(inheritedOpenFileLimit(), qint64(1024));
    QCOMPARE(inheritedLimitShellPrefix(), QString("ulimit -S -n 1024 2>/dev/null; "));
    ChildProcess child;
    child.start("/bin/sh", {"-c", "ulimit -S -n"});
    QVERIFY(child.waitForFinished(5000));
    QCOMPARE(child.readAllStandardOutput().trimmed(), QByteArray("1024"));
    w->alarmEngine().command("ulimit -S -n > '" + dir.filePath("limit") + "'");
    QFile limit(dir.filePath("limit"));
    QTRY_VERIFY(limit.exists() && limit.size() > 0);
    QVERIFY(limit.open(QIODevice::ReadOnly));
    QCOMPARE(limit.readAll().trimmed(), QByteArray("1024"));
  }
#endif
  void modifiedMarkerFollowsRuntimeChanges() {
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\n$FORCEPV gate -D--- 1 NE\n"
                                                  "GROUP root section\nCHANNEL section pv\n"),
                                      options(false), false);
    w->show();
    auto& engine = w->alarmEngine();
    auto root = w->document().root.get();
    auto section = root->children[0].get();
    auto channel = w->document().channels()[0];
    auto tree = w->findChild<QTreeView*>("alarmTree");
    auto group = w->findChild<QTreeView*>("groupContents");
    const auto rootIndex = tree->model()->index(0, 2);
    tree->expand(tree->model()->index(0, 0));
    const auto sectionIndex = tree->model()->index(0, 2, tree->model()->index(0, 0));
    tree->setCurrentIndex(sectionIndex);
    QTRY_COMPARE(group->model()->rowCount(), 1);
    const auto pvIndex = group->model()->index(0, 2);
    const QString mark = QStringLiteral(" ✎");
    auto marked = [](const QModelIndex& i) { return i.data().toString().contains(QStringLiteral("✎")); };
    auto tip = [](const QModelIndex& i) { return i.data(Qt::ToolTipRole).toString(); };
    QVERIFY(!marked(rootIndex)); QVERIFY(!marked(sectionIndex)); QVERIFY(!marked(pvIndex));
    QVERIFY(!tip(pvIndex).contains("Changed in this runtime"));
    // A runtime mask differs from the configured one until it is restored.
    engine.setMask(channel, Mask::parse("-D---"));
    QTRY_COMPARE(pvIndex.data().toString(), "pv" + mark);
    QVERIFY(tip(pvIndex).contains("Changed in this runtime:\nMask -D--- (configured -----)"));
    engine.resetMask(channel);
    QTRY_VERIFY(!marked(pvIndex));
    // Node beep thresholds, the facility threshold and Force PV state count too.
    engine.setBeep(section, 2);
    QTRY_VERIFY(marked(sectionIndex));
    QVERIFY(tip(sectionIndex).contains("Beep severity MAJOR (configured MINOR)"));
    engine.setBeep(section, 1);
    QTRY_VERIFY(!marked(sectionIndex));
    auto trigger = [&](const QString& name) {
      for (auto action : w->findChildren<QAction*>()) if (action->text() == name) { action->trigger(); return true; }
      return false;
    };
    QVERIFY(trigger("MAJOR"));
    QTRY_VERIFY(marked(rootIndex));
    QVERIFY(tip(rootIndex).contains("ALH beep severity MAJOR (configured MINOR)"));
    QVERIFY(trigger("MINOR"));
    QTRY_VERIFY(!marked(rootIndex));
    // Through the Force PV dialog: disabling, then edited settings, each
    // until they match the file again. The name repaints though no alarm changed.
    tree->setCurrentIndex(rootIndex);
    QVERIFY(trigger("Force Process Variable..."));
    auto force = w->findChild<QDialog*>("forcePvDialog"); QVERIFY(force);
    auto apply = [&](const QString& value, bool disable) {
      QTRY_VERIFY(force->findChild<QLineEdit*>("forceValue"));
      force->findChild<QLineEdit*>("forceValue")->setText(value);
      for (auto box : force->findChildren<QCheckBox*>())
        if (box->text() == "ForcePV Disabled") box->setChecked(disable);
      force->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Apply)->click();
    };
    QSignalSpy repaint(tree->model(), &QAbstractItemModel::dataChanged);
    apply("1", true);
    QVERIFY(engine.state(root).forceDisabled);
    QTRY_VERIFY(!repaint.isEmpty());
    QVERIFY(marked(rootIndex));
    QVERIFY(tip(rootIndex).contains("Force PV disabled"));
    QVERIFY(!tip(rootIndex).contains("Force PV settings edited"));
    apply("1", false);
    QTRY_VERIFY(!marked(rootIndex));
    apply("2", false);
    QTRY_VERIFY(marked(rootIndex));
    QVERIFY(tip(rootIndex).contains("Force PV settings edited"));
    apply("1", false);
    QTRY_VERIFY(!marked(rootIndex));
    // NoAck marks the timed group and each channel whose mask it changed;
    // the marker precedes a shelf label.
    engine.noAck(section, true);
    QTRY_VERIFY(marked(sectionIndex)); QTRY_VERIFY(marked(pvIndex));
    QVERIFY(tip(sectionIndex).contains("NoAck for one hour"));
    engine.noAck(section, false);
    QCOMPARE(engine.shelve(channel, 30, "marker order", "tester"), 1);
    QTRY_COMPARE(pvIndex.data().toString(), "pv" + mark + " [Shelved]");
    QVERIFY(tip(pvIndex).contains("Shelved"));
    engine.unshelve(channel);
    QTRY_COMPARE(pvIndex.data().toString(), QString("pv"));
    // The editor shows its configuration, not runtime state, so it marks nothing.
    auto editor = std::make_unique<Window>(parseConfig("GROUP NULL root\nCHANNEL root pv\n"), options(true), false);
    auto editorGroup = editor->findChild<QTreeView*>("groupContents");
    QCOMPARE(editorGroup->model()->index(0, 2).data().toString(), QString("pv"));
  }
  void offscreenAlarmBarCountsHiddenAlarms() {
    QString text = "GROUP NULL root\n";
    for (int i = 0; i < 60; ++i) text += QString("CHANNEL root pv%1\n").arg(i, 2, 10, QChar('0'));
    for (int i = 0; i < 40; ++i) text += QString("GROUP root g%1\nCHANNEL g%1 c%1\n").arg(i, 2, 10, QChar('0'));
    auto w = std::make_unique<Window>(parseConfig(text), options(false), false);
    w->resize(900, 420); w->show();
    QVERIFY(QTest::qWaitForWindowExposed(w.get()));
    auto& engine = w->alarmEngine();
    auto find = [&](const QString& name) {
      for (auto n : w->document().nodes()) if (n->name == name) return n;
      return static_cast<Node*>(nullptr);
    };
    auto tree = w->findChild<QTreeView*>("alarmTree");
    auto group = w->findChild<QTreeView*>("groupContents");
    auto bar = [](QTreeView* view) { return view->findChild<QWidget*>("offscreenAlarmBar"); };
    auto above = [](QTreeView* view) { return view->findChild<QPushButton*>("offscreenAlarmsAbove"); };
    auto below = [](QTreeView* view) { return view->findChild<QPushButton*>("offscreenAlarmsBelow"); };
    QVERIFY(bar(group) && bar(tree));
    // Unconnected channels report an error; start every channel without an alarm.
    for (auto n : w->document().channels()) engine.event(n, {0, 0, 0, 1, "0"});
    QTRY_VERIFY(group->verticalScrollBar()->maximum() > 0);
    QTRY_VERIFY(bar(group)->isHidden()); QTRY_VERIFY(bar(tree)->isHidden());
    auto rowOf = [&](QTreeView* view, Node* n) {
      for (auto i = view->model()->index(0, 0, view->rootIndex()); i.isValid(); i = view->indexBelow(i))
        if (static_cast<AlarmModel*>(view->model())->node(i) == n) return i;
      return QModelIndex();
    };
    auto shown = [&](QTreeView* view, Node* n) {
      const auto rect = view->QTreeView::visualRect(rowOf(view, n));
      return rect.top() >= 0 && rect.bottom() < view->viewport()->height() - bar(view)->height();
    };
    // A MAJOR alarm below the visible rows.
    auto low = find("pv55");
    engine.event(low, {3, 2, 2, 1, "x"});
    QTRY_VERIFY(bar(group)->isVisible());
    QVERIFY(below(group)->isVisible()); QVERIFY(!above(group)->isVisible());
    QCOMPARE(below(group)->text(), QStringLiteral("▼ 1 MAJOR"));
    QCOMPARE(bar(group)->geometry().bottom(), group->viewport()->geometry().bottom());
    QVERIFY(bar(group)->height() >= below(group)->sizeHint().height());
    QTRY_VERIFY(below(group)->width() > 12);
    const auto chip = below(group)->grab().toImage();
    QCOMPARE(chip.pixelColor(QPoint(6, chip.height() / 2) * chip.devicePixelRatio()), severityColor(2));
    QDir().mkpath(TEST_OUTPUT);
    QVERIFY(w->grab().save(QString(TEST_OUTPUT) + "/" + artifactStyle() + "-offscreen-alarms.png"));
    // The facility row showing the same alarm is visible, so the tree has no bar.
    QVERIFY(bar(tree)->isHidden());
    below(group)->click();
    QTRY_VERIFY(bar(group)->isHidden());
    QVERIFY(shown(group, low));
    // After the alarm clears and is acknowledged, a MINOR alarm above.
    engine.event(low, {}); engine.acknowledge(low);
    auto high = find("pv00");
    engine.event(high, {4, 1, 1, 1, "x"});
    group->verticalScrollBar()->setValue(group->verticalScrollBar()->maximum());
    QTRY_VERIFY(above(group)->isVisible());
    QCOMPARE(above(group)->text(), QStringLiteral("▲ 1 MINOR"));
    QVERIFY(!below(group)->isVisible());
    above(group)->click();
    QTRY_VERIFY(bar(group)->isHidden());
    QVERIFY(shown(group, high));
    // Shelved channels do not count.
    group->verticalScrollBar()->setValue(group->verticalScrollBar()->maximum());
    QTRY_VERIFY(bar(group)->isVisible());
    QCOMPARE(engine.shelve(high, 30, "not counted", "tester"), 1);
    QTRY_VERIFY(bar(group)->isHidden());
    // The group tree counts group rows; a collapsed branch counts only its row.
    engine.event(find("c39"), {3, 2, 2, 1, "x"});
    QTRY_VERIFY(bar(tree)->isVisible());
    QCOMPARE(below(tree)->text(), QStringLiteral("▼ 1 MAJOR"));
    tree->collapse(tree->model()->index(0, 0));
    QTRY_VERIFY(bar(tree)->isHidden());
  }
  void offscreenAlarmBarLeavesLastRowReachable() {
    QStandardItemModel model(60, 9);
    AlarmView view(false);
    // Isolate vertical row visibility from style-specific horizontal bars.
    view.setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    view.setModel(&model);
    view.resize(600, 240); view.show();
    QVERIFY(QTest::qWaitForWindowExposed(&view));
    auto bar = view.findChild<QWidget*>("offscreenAlarmBar");
    auto above = view.findChild<QPushButton*>("offscreenAlarmsAbove");
    auto below = view.findChild<QPushButton*>("offscreenAlarmsBelow");
    auto scroll = view.verticalScrollBar();
    // Capture the range after the initial item layout has settled.
    QTRY_COMPARE(scroll->maximum(), model.rowCount() *
                 view.QTreeView::visualRect(model.index(0, 0)).height() - view.viewport()->height());
    QTRY_VERIFY(scroll->maximum() > 0);
    const int normalMaximum = scroll->maximum();
    const auto last = model.index(59, 0);
    auto lastVisible = [&] {
      const auto row = view.QTreeView::visualRect(last);
      const int band = view.viewport()->height() - (bar->isHidden() ? 0 : bar->height());
      return row.top() >= 0 && row.bottom() < band;
    };
    // The last row alone must become visible when its indicator is clicked.
    model.setData(last, 2, AlarmSeverityRole);
    QTRY_VERIFY(below->isVisible());
    below->click();
    QTRY_VERIFY(bar->isHidden());
    QTRY_VERIFY(lastVisible());
    // With another alarm above, the bar stays open and needs real scroll space.
    model.setData(model.index(0, 0), 1, AlarmSeverityRole);
    QTRY_VERIFY(above->isVisible());
    QTRY_COMPARE(scroll->maximum(), normalMaximum + bar->height());
    // Both arrow targets are persistent indexes replaced synchronously by a
    // scroll-triggered recount. Exercise each direction before using it again.
    above->click();
    QTRY_VERIFY(!above->isVisible());
    QTRY_VERIFY(below->isVisible());
    below->click();
    QTRY_VERIFY(above->isVisible());
    QTRY_VERIFY(lastVisible());
    scroll->setValue(scroll->maximum());
    QTRY_VERIFY(lastVisible());
    QTRY_VERIFY(!below->isVisible());
    QVERIFY(above->isVisible());
    // A geometry refresh must keep the spacer and the bottom scroll position.
    view.resize(620, 240);
    QTRY_COMPARE(scroll->value(), scroll->maximum());
    QTRY_VERIFY(lastVisible());
    // Enlarging the viewport to fit every row must not retain a spacer that
    // preserves the old scroll offset and hides the first alarm artificially.
    view.resize(620, 2400);
    QTRY_COMPARE(scroll->maximum(), 0);
    QTRY_COMPARE(scroll->value(), 0);
    QTRY_VERIFY(bar->isHidden());
    QTRY_VERIFY(lastVisible());
    view.resize(620, 240);
    QTRY_VERIFY(below->isVisible());
    below->click();
    QTRY_VERIFY(lastVisible());
    model.setData(model.index(0, 0), 0, AlarmSeverityRole);
    model.setData(last, 0, AlarmSeverityRole);
    QTRY_VERIFY(bar->isHidden());
    QTRY_COMPARE(scroll->maximum(), normalMaximum);
    QCOMPARE(scroll->value(), normalMaximum);
  }
  void offscreenAlarmBarRecountsAfterFontChanges() {
    if (legacyAppearance()) QSKIP("Classic rows keep a fixed height when the font changes");
    QStandardItemModel model(60, 9);
    const auto alarm = model.index(4, 0);
    model.setData(alarm, 2, AlarmSeverityRole);
    AlarmView view(false);
    view.setModel(&model);
    view.resize(1000, 240); view.show();
    QVERIFY(QTest::qWaitForWindowExposed(&view));
    auto bar = view.findChild<QWidget*>("offscreenAlarmBar");
    auto below = view.findChild<QPushButton*>("offscreenAlarmsBelow");
    QTRY_VERIFY(view.QTreeView::visualRect(alarm).bottom() < view.viewport()->height());
    QTRY_VERIFY(bar->isHidden());
    const auto viewportSize = view.viewport()->size();
    auto originalFont = view.font();
    auto enlarged = originalFont; enlarged.setPixelSize(40);
    view.setFont(enlarged);
    QTRY_COMPARE(view.viewport()->size(), viewportSize);
    QTRY_VERIFY(view.QTreeView::visualRect(alarm).center().y() > view.viewport()->height());
    QTRY_VERIFY(below->isVisible());
    QVERIFY(bar->height() >= below->sizeHint().height());
    QCOMPARE(below->text(), QStringLiteral("\u25BC 1 MAJOR"));
    view.setFont(originalFont);
    QTRY_VERIFY(bar->isHidden());
    QTRY_VERIFY(view.QTreeView::visualRect(alarm).bottom() < view.viewport()->height());
  }
  void forceDialogShowsTwelveCalcInputs() {
    QTemporaryDir dir;
    const auto path = dir.filePath("calc.alhConfig");
    QFile file(path); QVERIFY(file.open(QIODevice::WriteOnly));
    file.write("GROUP NULL root\nCHANNEL root pv\n$FORCEPV CALC D 1 0\n$FORCEPV_CALC A+G\n"
               "$FORCEPV_CALC_A 1\n$FORCEPV_CALC_G 0\n");
    file.close();
    auto w = std::make_unique<Window>(loadConfig(path), options(false), false);
    w->show();
    // Loading reports the legacy-ALH difference in the message area.
    QVERIFY(w->findChild<QLabel*>("messageArea")->text().contains("Line 6: $FORCEPV_CALC_G is a QtALH extension"));
    auto group = w->findChild<QTreeView*>("groupContents");
    group->setCurrentIndex(group->model()->index(0, 2));
    for (auto action : w->findChildren<QAction*>())
      if (action->text() == "Force Process Variable...") action->trigger();
    auto dialog = w->findChild<QDialog*>("forcePvDialog"); QVERIFY(dialog);
    // Every input is fully visible without scrolling.
    QTRY_VERIFY(dialog->isVisible());
    QCoreApplication::processEvents();
    for (int i = 0; i < ForceCalcInputs; ++i) {
      auto field = dialog->findChild<QLineEdit*>("forceInput" + QString(QChar('A' + i)));
      QVERIFY2(field && field->isVisibleTo(dialog), qPrintable(QString(QChar('A' + i))));
      QVERIFY2(field->visibleRegion().boundingRect() == field->rect(), qPrintable(QString(QChar('A' + i))));
    }
    QCOMPARE(dialog->findChild<QLineEdit*>("forceInputG")->text(), QString("0"));
    dialog->findChild<QLineEdit*>("forceInputL")->setText("5");
    dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Apply)->click();
    QCOMPARE(w->document().channels()[0]->option("FORCEPV_CALC_L"), QString("5"));
    QDir().mkpath(TEST_OUTPUT);
    QVERIFY(dialog->grab().save(QString(TEST_OUTPUT) + "/" + artifactStyle() + "-force-twelve-inputs.png"));
  }
  void historySortsByClickedHeading() {
    auto w = std::make_unique<Window>(parseConfig("GROUP NULL root\nCHANNEL root pv\n"), options(false), false);
    w->show();
    auto& engine = w->alarmEngine();
    auto channel = w->document().channels()[0];
    qint64 time = 1000;
    engine.now = engine.monotonicNow = [&] { return time; };
    // Text order would put "10" before "9" and the severity names alphabetically.
    const QVector<Event> events = {{3, 2, 2, 1, "10"}, {4, 1, 1, 1, "9"},
                                          {0, 0, 0, 1, "100"}, {17, 3, 3, 1, "abc"}};
    for (const auto& event : events) { time += 1000; engine.event(channel, event); }
    QCOMPARE(engine.history.size(), 4);
    auto open = [&] {
      w->findChild<QAction*>("Current Alarm History")->trigger();
      return w->findChild<QDialog*>("historyDialog")->findChild<QTableWidget*>("historyTable");
    };
    auto table = open(); QVERIFY(table);
    auto column = [&](int c) {
      QStringList values;
      for (int row = 0; row < table->rowCount(); ++row) values << table->item(row, c)->text();
      return values;
    };
    auto click = [&](int c) {
      auto header = table->horizontalHeader();
      QTest::mouseClick(header->viewport(), Qt::LeftButton, Qt::NoModifier,
                        QPoint(header->sectionViewportPosition(c) + header->sectionSize(c) / 2,
                               header->height() / 2));
    };
    QTRY_COMPARE(table->rowCount(), 4);
    QCOMPARE(column(4), (QStringList{"abc", "100", "9", "10"})); // Newest first by default.
    QVERIFY(table->horizontalHeader()->isSortIndicatorShown());
    click(0); QCOMPARE(column(4), (QStringList{"10", "9", "100", "abc"}));
    click(0); QCOMPARE(column(4), (QStringList{"abc", "100", "9", "10"}));
    click(3); QCOMPARE(column(3), (QStringList{"NO_ALARM", "MINOR", "MAJOR", "INVALID"}));
    click(4); QCOMPARE(column(4), (QStringList{"9", "10", "100", "abc"}));
    QCOMPARE(table->item(0, 3)->background().color(), severityColor(1)); // Colors move with rows.
    // A new transition joins the chosen order, which also survives reopening.
    time += 1000; engine.event(channel, {4, 1, 1, 1, "50"});
    QTRY_COMPARE(table->rowCount(), 5);
    QCOMPARE(column(4), (QStringList{"9", "10", "50", "100", "abc"}));
    QPointer<QDialog> dialog = w->findChild<QDialog*>("historyDialog");
    dialog->close(); QTRY_VERIFY(!dialog);
    table = open(); QVERIFY(table);
    QTRY_COMPARE(table->rowCount(), 5);
    QCOMPARE(table->horizontalHeader()->sortIndicatorSection(), 4);
    QCOMPARE(column(4), (QStringList{"9", "10", "50", "100", "abc"}));
  }
#ifdef Q_OS_WIN
  void liveLogReaderMemory() {
    // Qt 6.9 and later return each line with the maximum size allocated, which
    // Windows charges in full: these 200 short records once took 800 MB.
    QTemporaryDir dir;
    const auto path = dir.filePath("log");
    QFile file(path); QVERIFY(file.open(QIODevice::WriteOnly));
    for (int i = 0; i < 200; ++i) file.write(QByteArray::number(i) + '\n');
    file.close();
    auto peak = [] {
      PROCESS_MEMORY_COUNTERS counters{};
      return GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof counters)
          ? qint64(counters.PeakPagefileUsage) : qint64(-1);
    };
    const auto before = peak();
    const auto live = readLiveLog({}, path);
    const auto after = peak();
    QVERIFY(live.error.isEmpty());
    QCOMPARE(live.lines.size(), 200);
    QVERIFY(before > 0 && after > 0);
    QVERIFY2(after - before < 64 * 1024 * 1024, qPrintable(QString::number(after - before)));
  }
#endif
  void expandedLiveLogBounds() {
    QCOMPARE(LiveLogMaximumRecords, 10000);
    QCOMPARE(LiveLogMaximumBytes, 2560 * 1024);
    QTemporaryDir dir;
    const auto path = dir.filePath("log");
    QFile file(path); QVERIFY(file.open(QIODevice::WriteOnly));
    for (int i = 0; i <= LiveLogMaximumRecords; ++i)
      file.write(QByteArray::number(i).rightJustified(6, '0') + '\n');
    file.close();
    const auto records = readLiveLog({}, path);
    QVERIFY(records.error.isEmpty()); QVERIFY(records.limited);
    QCOMPARE(records.lines.size(), 10000);
    QCOMPARE(records.lines.front(), QString("000001"));
    QCOMPARE(records.lines.back(), QString("010000"));
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    for (int i = 0; i <= 3000; ++i)
      file.write(QByteArray::number(i).rightJustified(6, '0') + QByteArray(1017, 'x') + '\n');
    file.close();
    const auto bytes = readLiveLog({}, path);
    QVERIFY(bytes.error.isEmpty()); QVERIFY(bytes.limited);
    QCOMPARE(bytes.lines.size(), 2560);
    QVERIFY(bytes.lines.front().startsWith("000441"));
    QVERIFY(bytes.lines.back().startsWith("003000"));
    int retainedBytes = 0;
    for (const auto& line : bytes.lines) retainedBytes += line.toUtf8().size() + 1;
    QCOMPARE(retainedBytes, LiveLogMaximumBytes);
    const auto idle = readLiveLog(bytes.cursor, path);
    QVERIFY(idle.lines.isEmpty()); QVERIFY(idle.bytesRead <= 128);
  }
  void guidanceFollowsContentAndKeepsConfigurationSearch() {
    const QStringList contents = {
      "Short guidance.",
      QString("Step: inspect the local indication.\n").repeated(12),
      QString(100, 'W'),
      QString("Detailed instruction: " + QString(120, 'W') + '\n').repeated(400)
    };
    QVector<QSize> sizes;
    for (const auto& content : contents) {
      auto doc = sample(); doc.root->setOption("GUIDANCE_TEXT", content);
      auto w = std::make_unique<Window>(std::move(doc), options(false), false);
      w->show();
      w->findChild<QAction*>("Display Guidance")->trigger();
      QDialog* guidance = nullptr;
      for (auto dialog : w->findChildren<QDialog*>())
        if (dialog->windowTitle().startsWith("Guidance:")) guidance = dialog;
      QVERIFY(guidance);
      auto text = guidance->findChild<QPlainTextEdit*>(); QVERIFY(text);
      QCOMPARE(text->toPlainText(), content);
      QVERIFY(!guidance->findChild<QLineEdit*>("findText"));
      const auto available = guidance->screen()->availableGeometry();
      QVERIFY(guidance->width() <= available.width() - 64);
      QVERIFY(guidance->height() <= available.height() - 80);
      sizes << guidance->size();
      if (sizes.size() == contents.size())
        QTRY_VERIFY(text->verticalScrollBar()->maximum() > 0);
      w->findChild<QAction*>("Configuration File")->trigger();
      QDialog* configuration = nullptr;
      for (auto dialog : w->findChildren<QDialog*>())
        if (dialog->windowTitle() == "Configuration File") configuration = dialog;
      QVERIFY(configuration);
      QVERIFY(configuration->findChild<QLineEdit*>("findText"));
    }
    QVERIFY(sizes[1].height() > sizes[0].height());
    QVERIFY(sizes[2].width() > sizes[0].width());
    QVERIFY(sizes[3].height() > sizes[1].height());
  }
  void propertiesRejectsWhitespaceInNodeName() {
    auto doc = parseConfig("GROUP NULL root\nCHANNEL root pv:a\n");
    auto w = std::make_unique<Window>(std::move(doc), options(true), false);
    w->show();
    // Attempt to rename channel with whitespace ("pv:a D") which would silently set Disable mask.
    auto view = w->findChild<QTreeView*>("groupContents"); QVERIFY(view);
    view->setCurrentIndex(view->model()->index(0, 2));
    auto propAction = actionNamed(w.get(), "Properties Window"); QVERIFY(propAction);
    propAction->trigger();
    auto prop = w->findChild<QDialog*>("propertiesDialog"); QVERIFY(prop);
    auto nameEdit = prop->findChild<QLineEdit*>("propertyNAME"); QVERIFY(nameEdit);
    auto buttons = prop->findChild<QDialogButtonBox*>(); QVERIFY(buttons);
    QString warningText;
    QTimer::singleShot(0, [&] {
      QTRY_VERIFY(QApplication::activeModalWidget());
      if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
        warningText = box->text();
        box->accept();
      }
    });
    nameEdit->setText("pv:a D");
    buttons->button(QDialogButtonBox::Apply)->click();
    QVERIFY(warningText.contains("nonempty token"));
    QCOMPARE(w->document().channels()[0]->name, QString("pv:a"));
    QCOMPARE(w->document().channels()[0]->mask.text(), QString("-----"));
  }
  void failedSavePreservesUntouchedIncludeSnapshots() {
#ifdef Q_OS_WIN
    QSKIP("POSIX read-only permission check");
#else
    QTemporaryDir dir;
    const auto incPath = dir.filePath("shared.alhConfig");
    const auto topPath = dir.filePath("top.alhConfig");
    {
      QFile inc(incPath); QVERIFY(inc.open(QIODevice::WriteOnly));
      inc.write("CHANNEL sub pv:inc\n");
    }
    {
      QFile top(topPath); QVERIFY(top.open(QIODevice::WriteOnly));
      top.write("GROUP NULL root\nGROUP root sub\nINCLUDE sub shared.alhConfig\nCHANNEL root pv:top\n");
    }
    auto o = options(true); o.config = topPath; o.configDir = dir.path();
    auto w = std::make_unique<Window>(loadConfig(topPath, dir.path()), o, false);
    w->addNode(false, "pv:new");
    // Make top-level file read-only so the first save fails.
    QVERIFY(QFile::setPermissions(topPath, QFileDevice::ReadOwner | QFileDevice::ReadGroup | QFileDevice::ReadOther));
    QVERIFY_THROWS_EXCEPTION(ParseError, w->saveTo(topPath));
    // Restore write permission on top-level file, make INCLUDE read-only: if
    // savedIncludes had been wiped, saveTo() would prompt/try to rewrite shared.alhConfig.
    QVERIFY(QFile::setPermissions(topPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
    QVERIFY(QFile::setPermissions(incPath, QFileDevice::ReadOwner));
    w->saveTo(topPath);
    QVERIFY(QFile::setPermissions(incPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
    QFile saved(topPath); QVERIFY(saved.open(QIODevice::ReadOnly));
    QVERIFY(saved.readAll().contains("pv:new"));
#endif
  }
  void treeKeyboardNavigationAfterMaskClick() {
    auto doc = parseConfig("GROUP NULL root\nGROUP root g1\nCHANNEL g1 p1\nGROUP root g2\nCHANNEL g2 p2\n");
    auto w = std::make_unique<Window>(std::move(doc), options(false), false);
    w->show();
    auto tree = w->findChild<QTreeView*>("alarmTree"); QVERIFY(tree);
    tree->expandAll();
    auto g1 = w->document().root->children[0].get();
    auto g2 = w->document().root->children[1].get();
    w->alarmEngine().event(g1->children[0].get(), {3, 2, 2, 1, "1"});
    w->alarmEngine().event(g2->children[0].get(), {3, 2, 2, 1, "2"});
    const auto rootIdx = tree->model()->index(0, 0);
    const auto g1Mask = tree->model()->index(0, 6, rootIdx);
    tree->setCurrentIndex(g1Mask);
    tree->setFocus();
    QTest::keyClick(tree, Qt::Key_Down);
    QCOMPARE(tree->currentIndex().column(), 2);
    QCOMPARE(static_cast<AlarmModel*>(tree->model())->node(tree->currentIndex()), g2);
    // Acknowledge Alarm (Ctrl+A) must now acknowledge g2 (highlighted), not g1!
    auto ackAction = actionNamed(w.get(), "Acknowledge Alarm"); QVERIFY(ackAction);
    ackAction->trigger();
    QCOMPARE(w->alarmEngine().state(g2->children[0].get()).unack, 0);
    QCOMPARE(w->alarmEngine().state(g1->children[0].get()).unack, 2);
  }
  void activeAlarmsBulkClearPerformance_data() {
    QTest::addColumn<int>("runs");
    QTest::addColumn<bool>("survives");
    QTest::newRow("incremental") << 64 << true;
    QTest::newRow("reset") << 65 << true;
    QTest::newRow("removed") << 65 << false;
    QTest::newRow("large") << 1000 << true;
  }
  void activeAlarmsBulkClearPerformance() {
    QFETCH(int, runs);
    QFETCH(bool, survives);
    QString text = "GROUP NULL root\n";
    for (int i = 0; i < 2 * runs; ++i) text += QString("CHANNEL root pv%1\n").arg(i);
    auto w = std::make_unique<Window>(parseConfig(text), options(false), false);
    w->show();
    auto channels = w->document().channels();
    for (auto* c : channels) w->alarmEngine().event(c, {3, 2, 2, 1, "2"});
    auto action = actionNamed(w.get(), "Active Alarms..."); QVERIFY(action);
    action->trigger();
    auto dialog = w->findChild<QDialog*>("activeAlarmsDialog"); QVERIFY(dialog);
    auto table = dialog->findChild<QTableView*>(); QVERIFY(table);
    QTRY_COMPARE(table->model()->rowCount(), 2 * runs);
    auto acknowledge = dialog->findChild<QPushButton*>("activeAcknowledge");
    QVERIFY(acknowledge);
    const auto chosen = survives ? QString("pv1") : QString("pv0");
    for (int r = 0; r < table->model()->rowCount(); ++r)
      if (table->model()->index(r, 3).data().toString() == chosen) {
        table->selectRow(r);
        break;
      }
    QVERIFY(acknowledge->isEnabled());
    QElapsedTimer timer; timer.start();
    // Clear every other alarm, leaving the others unacknowledged.
    for (int i = 0; i < channels.size(); i += 2) {
      w->alarmEngine().event(channels[i], {0, 0, 0, 1, "0"});
      w->alarmEngine().acknowledge(channels[i]);
    }
    QTRY_COMPARE_WITH_TIMEOUT(table->model()->rowCount(), runs, 3000);
    QVERIFY2(timer.elapsed() < 3000, qPrintable(QString::number(timer.elapsed())));
    const auto selected = table->selectionModel()->selectedRows(3);
    QCOMPARE(selected.size(), int(survives));
    if (survives) QCOMPARE(selected.first().data().toString(), chosen);
    QCOMPARE(acknowledge->isEnabled(), survives);
    acknowledge->click();
    QCOMPARE(w->alarmEngine().state(channels[1]).unack, survives ? 0 : 2);
    QCOMPARE(w->alarmEngine().state(channels[3]).unack, 2);
  }
  void alarmSoundColdStartupRecovery() {
#if defined(Q_OS_LINUX) && QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    if (qEnvironmentVariableIsSet("GST_PLUGIN_LOADING_WHITELIST"))
      QSKIP("A plugin set was specified by the caller");
    QTemporaryDir dir;
    SuiteEnvironment env;
    env.set("GST_REGISTRY", dir.filePath("normal.bin").toLocal8Bit());
    env.set("QTALH_TEST_STUCK_SOUND", "open");
    AlarmSound sound(QFINDTESTDATA("alarm.ogg"));
    int bells = 0;
    sound.bell = [&] { ++bells; };
    sound.play(true);
    const auto first = sound.playerId();
    QVERIFY(first > 0);
    qunsetenv("QTALH_TEST_STUCK_SOUND");
    // A single test request must recover without a second play() or tick.
    QTRY_VERIFY_WITH_TIMEOUT(sound.isPlaying(), 10000);
    QCOMPARE(bells, 1);
    QVERIFY(sound.playerId() != first);
    QTRY_COMPARE(::kill(-pid_t(first), 0), -1);
    QCOMPARE(errno, ESRCH);
    QVERIFY(!QFileInfo::exists(dir.filePath("normal.bin")));
#else
    QSKIP("This fallback is specific to the Linux Qt 5 GStreamer backend");
#endif
  }
  void alarmSoundRapidPlayStopPlay() {
    const QString file = QFINDTESTDATA("alarm.ogg");
    QVERIFY(!file.isEmpty());
    AlarmSound sound(file);
    QStringList errors;
    sound.error = [&](const QString& e) { errors << e; };
    sound.play(false);
    sound.stop();
    sound.play(false);
    QTRY_VERIFY_WITH_TIMEOUT(sound.isPlaying() || !errors.isEmpty(), 10000);
    QVERIFY2(errors.isEmpty(), qPrintable(errors.join('\n')));
    sound.stop();
    QVERIFY(!sound.isBusy());
  }
  void errorPopupPlainTextAndInformativeText() {
    auto o = options(false); o.noErrorPopup = false; o.mainWindow = true;
    auto w = std::make_unique<Window>(sample(), o, false);
    w->setAttribute(Qt::WA_DeleteOnClose, false);
    w->showInitial();
    QTest::ignoreMessage(QtWarningMsg, "QtALH: First <script>err</script>");
    w->alarmEngine().error("First <script>err</script>");
    auto popup = w->findChild<QMessageBox*>(); QVERIFY(popup);
    QCOMPARE(popup->textFormat(), Qt::PlainText);
    QTest::ignoreMessage(QtWarningMsg, "QtALH: Second error");
    w->alarmEngine().error("Second error");
    QTRY_VERIFY(popup->informativeText().contains("1 additional message"));
    popup->close();
  }
  void displayFilterReexpandsRootAfterAllClear() {
    auto o = options(false); o.filter = 1; // active alarms only
    auto doc = parseConfig("GROUP NULL root\nGROUP root sub\nCHANNEL sub pv\n");
    auto w = std::make_unique<Window>(std::move(doc), o, false);
    w->show();
    auto tree = w->findChild<QTreeView*>("alarmTree"); QVERIFY(tree);
    auto ch = w->document().channels()[0];
    w->alarmEngine().event(ch, {0, 0, 0, 1, "0"});
    w->alarmEngine().acknowledge(ch);
    QTRY_COMPARE(tree->model()->rowCount(), 0);
    // New alarm arrives: ROOT must reappear expanded so sub is immediately visible.
    w->alarmEngine().event(ch, {3, 2, 2, 1, "2"});
    QTRY_COMPARE(tree->model()->rowCount(), 1);
    const auto rootIdx = tree->model()->index(0, 0);
    QVERIFY(tree->isExpanded(rootIdx));
  }
  void searchLogsScansChronologicallyBeforeTruncating() {
    QTemporaryDir dir;
    auto writeDay = [&](const QString& date, const QString& stamp, const QString& tag) {
      QFile f(dir.filePath("alarm." + date));
      QVERIFY(f.open(QIODevice::WriteOnly));
      f.write((stamp + " : pv " + tag + "\n").toUtf8());
    };
    writeDay("2026-09-10", "10-Sep-2026 12:00:00", "day1");
    writeDay("2026-09-11", "11-Sep-2026 12:00:00", "day2");
    writeDay("2026-09-12", "12-Sep-2026 12:00:00", "day3");
    LogSearch req;
    req.path = dir.filePath("alarm.2026-09-12"); // Selected file is the latest day.
    req.from = QDateTime(QDate(2026, 9, 10), QTime(0, 0));
    req.to = QDateTime(QDate(2026, 9, 12), QTime(23, 59));
    req.maximumRecords = 2;
    const auto result = searchLogs(req);
    QVERIFY(result.truncated);
    QCOMPARE(result.records, 2);
    QVERIFY(result.text.contains("day1"));
    QVERIFY(result.text.contains("day2"));
    QVERIFY(!result.text.contains("day3"));
  }
  void runtimeOverridesListsAndRestoresEditedForcePv() {
    auto doc = parseConfig("GROUP NULL root\nCHANNEL root pv\n");
    auto w = std::make_unique<Window>(std::move(doc), options(false), false);
    w->show();
    auto group = w->findChild<QTreeView*>("groupContents"); QVERIFY(group);
    group->setCurrentIndex(group->model()->index(0, 2));
    actionNamed(w.get(), "Force Process Variable...")->trigger();
    auto fpv = w->findChild<QDialog*>("forcePvDialog"); QVERIFY(fpv);
    fpv->findChild<QLineEdit*>("forcePvName")->setText("gate:pv");
    fpv->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Apply)->click();
    actionNamed(w.get(), "Runtime Overrides...")->trigger();
    auto overrides = w->findChild<QDialog*>("runtimeOverridesDialog"); QVERIFY(overrides);
    auto table = overrides->findChild<QTableWidget*>("runtimeOverridesTable"); QVERIFY(table);
    QTRY_VERIFY(table->rowCount() >= 1);
    int forceRow = -1;
    for (int r = 0; r < table->rowCount(); ++r)
      if (table->item(r, 1)->text() == "Force PV edited") forceRow = r;
    QVERIFY(forceRow >= 0);
    table->selectRow(forceRow);
    overrides->findChild<QPushButton*>("restoreOverrides")->click();
    QTRY_COMPARE(w->document().channels()[0]->option("FORCEPV"), QString());
  }
  void commandRewriteEnvPrefixSubshellAndFontAliases() {
    auto doc = parseConfig("GROUP NULL root\n"
                           "$COMMAND EPICS_DISPLAY_PATH=/tmp medm -x a.adl & (medm -x b.adl)\n"
                           "CHANNEL root pv\n$COMMAND exec /opt/site/bin/medm -x c.adl\n");
    auto o = options(false);
    o.font = "10x20";
    auto w = std::make_unique<Window>(std::move(doc), o, false);
    auto tree = w->findChild<QTreeView*>("alarmTree"); QVERIFY(tree);
    auto rootTip = tree->model()->data(tree->model()->index(0, 5), Qt::ToolTipRole).toString();
    rootTip.replace(QChar(0x00a0), ' ');
    QVERIFY2(rootTip.contains("EPICS_DISPLAY_PATH=/tmp qtedm -x a.adl"), qPrintable(rootTip));
    QVERIFY2(rootTip.contains("(qtedm -x b.adl)"), qPrintable(rootTip));
    auto group = w->findChild<QTreeView*>("groupContents"); QVERIFY(group);
    auto chanTip = group->model()->data(group->model()->index(0, 5), Qt::ToolTipRole).toString();
    chanTip.replace(QChar(0x00a0), ' ');
    QVERIFY2(chanTip.contains("exec /opt/site/bin/medm -x c.adl"), qPrintable(chanTip));
    QWidget* runtimeBtn = nullptr;
    for (auto widget : QApplication::topLevelWidgets())
      if (widget->objectName() == "runtimeWindow")
        runtimeBtn = widget->findChild<QWidget*>("runtimeAlarm");
    QVERIFY(runtimeBtn);
    QCOMPARE(runtimeBtn->font().pixelSize(), 20);
    // Editor mode must not start AlarmSound even when -p is provided.
    auto edOpt = options(true);
    edOpt.sound = QFINDTESTDATA("alarm.ogg");
    auto editor = std::make_unique<Window>(sample(), edOpt, false);
    QVERIFY(!alarmSound(editor.get()));
  }
  void lifecycle() {
    for (int i = 0; i < 20; ++i) {
      auto w = std::make_unique<Window>(sample(), options(false), false);
      w->show();
      w->alarmEngine().event(w->document().channels()[0], {3, 2, 2, 1, "1"});
      QCoreApplication::processEvents();
    }
  }
};
int main(int argc, char** argv) {
  // AlarmSound starts this program again as its player.
  if (isAlarmSoundPlayer(argc, argv)) {
    const auto stuck = qgetenv("QTALH_TEST_STUCK_SOUND");
    if (stuck.isEmpty()) return alarmSoundPlayer(argc, argv);
    if (stuck == "play") { std::puts("ready"); std::fflush(stdout); }
#ifndef Q_OS_WIN
    // Like the player, with a helper process that hangs as well.
    setpgid(0, 0);
    if (fork() == 0) for (;;) pause();
#endif
    while (std::getchar() != EOF) {}
    return 0;
  }
  QApplication app(argc, argv);
  app.setAttribute(Qt::AA_Use96Dpi, true);
  UiTests tests;
  QTEST_SET_MAIN_SOURCE_PATH
  return QTest::qExec(&tests, argc, argv);
}
#include "test_ui.moc"
