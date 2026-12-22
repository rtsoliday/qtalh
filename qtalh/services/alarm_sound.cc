#include "alarm_sound.h"
#include <QCoreApplication>
#include <QFileInfo>
#include <QMediaPlayer>
#include <QUrl>
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
#include <QAudioOutput>
#endif
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#ifndef Q_OS_WIN
#include <csignal>
#include <unistd.h>
#endif
namespace alh {
namespace {
constexpr char PlayerOption[] = "--alarm-sound";
} // namespace
AlarmSound::AlarmSound(const QString& f, QObject* parent)
    : QObject(parent), file(f), player(new QProcess) {
  setObjectName("alarmSound");
  player->setProcessChannelMode(QProcess::ForwardedErrorChannel);
  connect(player, &QProcess::readyReadStandardOutput, this, [this] { read(); });
  connect(player, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
    if (e == QProcess::FailedToStart) fail(player->errorString());
  });
  connect(player, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), this, [this] {
    read();
    reset();
    fail("the sound player stopped");
  });
  start(); // Load the file now, so that the first alarm is not delayed.
}
AlarmSound::~AlarmSound() {
  player->disconnect(this);
  if (player->state() != QProcess::NotRunning) {
    kill();
    // A process stuck in the kernel outlives even this. Do not wait for it.
    if (!player->waitForFinished(1000)) return;
  }
  delete player;
}
void AlarmSound::start() {
  reset();
  player->start(QCoreApplication::applicationFilePath(), {PlayerOption, file});
}
void AlarmSound::kill() {
#ifndef Q_OS_WIN
  // GStreamer looks for plugins in a process of its own, which can hang too.
  // It belongs to the player's process group; see alarmSoundPlayer().
  if (const auto id = pid_t(player->processId())) ::kill(-id, SIGKILL);
#endif
  player->kill();
}
void AlarmSound::reset() {
  input.clear();
  ready = waiting = playing = false;
}
void AlarmSound::play(bool test) {
  const qint64 elapsed = since.isValid() ? since.elapsed() : 0;
  if (playing && elapsed < (length > 0 ? length : 60000) + answerLimit / 6) {
    testing = testing && test; // An alarm takes over a test in progress.
    return;
  }
  if (waiting || playing) {
    // The previous request is unanswered, or its clip never ended. Ring now:
    // an alarm must not stay silent while the sound system is stuck.
    if (bell) bell();
    if (elapsed >= qMin(5000, answerLimit)) fail("the sound system does not respond");
    if (elapsed < answerLimit) return;
    // Give a recovered sound system a fresh player. While this one is still
    // ending, later beeps ring the bell and try again.
    const QSignalBlocker quiet(player);
    kill();
    player->waitForFinished(100);
    reset();
  }
  if (player->state() == QProcess::NotRunning) start();
  // Also ask a failed player again, so that the file returns when it can play.
  if (!ready || failed)
    if (bell) bell();
  testing = test;
  waiting = true;
  since.start();
  player->write("play\n");
}
void AlarmSound::stop() {
  if (testing || (!playing && !waiting)) return;
  waiting = playing = false;
  player->write("stop\n");
}
void AlarmSound::fail(QString reason) {
  if (failed) return;
  failed = true;
  if (reason.endsWith('.')) reason.chop(1);
  if (error)
    error(QString("Cannot play alarm sound %1: %2. Using the system bell until it plays.").arg(file, reason));
}
void AlarmSound::read() {
  input += player->readAllStandardOutput();
  for (int end; (end = input.indexOf('\n')) >= 0;) {
    const auto line = QString::fromUtf8(input.left(end)).trimmed();
    input.remove(0, end + 1);
    if (line == "ready") ready = true;
    else if (line.startsWith("length ")) length = line.mid(7).toLongLong();
    else if (line == "playing") {
      // After stop(), this answers a request that has been withdrawn.
      playing = waiting;
      waiting = failed = false;
      since.start();
    } else if (line == "stopped") playing = testing = false;
    else if (line.startsWith("error ")) {
      waiting = playing = testing = false;
      fail(line.mid(6));
    }
  }
}
bool isAlarmSoundPlayer(int argc, char** argv) {
  return argc == 3 && std::strcmp(argv[1], PlayerOption) == 0;
}
int alarmSoundPlayer(int argc, char** argv) {
#ifdef Q_OS_MACOS
  // The native media backend needs a Core Foundation event loop.
  qputenv("QT_EVENT_DISPATCHER_CORE_FOUNDATION", "1");
#endif
#ifndef Q_OS_WIN
  setpgid(0, 0); // So that everything started here can be ended together.
#endif
  QCoreApplication app(argc, argv);
  std::function<void(const std::string&)> command;
  // Commands are read in a thread of their own. The end of the input means
  // that QtALH has gone: exit then, even if the sound system has blocked this
  // process, which can already happen while the player is being created.
  std::thread([&app, &command] {
    for (std::string line; std::getline(std::cin, line);)
      QMetaObject::invokeMethod(&app, [&command, line] { command(line); }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(&app, &QCoreApplication::quit, Qt::QueuedConnection);
    std::this_thread::sleep_for(std::chrono::seconds(5));
#ifndef Q_OS_WIN
    ::kill(0, SIGKILL);
#endif
    std::_Exit(1);
  }).detach();
  auto answer = [](const QString& line) {
    const auto bytes = line.simplified().toUtf8() + '\n';
    std::fwrite(bytes.constData(), 1, std::size_t(bytes.size()), stdout);
    std::fflush(stdout);
  };
  const auto source = QUrl::fromLocalFile(QFileInfo(app.arguments().at(2)).absoluteFilePath());
  const bool muted = qEnvironmentVariableIsSet("QTALH_TEST_MUTE_SOUND");
  QMediaPlayer player;
  auto failed = [&] { answer("error " + player.errorString()); };
  auto changed = [&](auto state) {
    answer(state == QMediaPlayer::PlayingState ? "playing" : "stopped");
  };
  QObject::connect(&player, &QMediaPlayer::durationChanged, &app, [&](qint64 duration) {
    if (duration > 0) answer("length " + QString::number(duration));
  });
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
  QAudioOutput output;
  output.setMuted(muted);
  player.setAudioOutput(&output);
  QObject::connect(&player, &QMediaPlayer::errorOccurred, &app, failed);
  QObject::connect(&player, &QMediaPlayer::playbackStateChanged, &app, changed);
  auto load = [&] { player.setSource(QUrl()); player.setSource(source); };
#else
  player.setMuted(muted);
  QObject::connect(&player, qOverload<QMediaPlayer::Error>(&QMediaPlayer::error), &app, failed);
  QObject::connect(&player, &QMediaPlayer::stateChanged, &app, changed);
  auto load = [&] { player.setMedia(source); };
#endif
  load();
  command = [&](const std::string& line) {
    if (line == "stop") player.stop();
    if (line != "play") return;
#if defined(Q_OS_LINUX) && QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    // Qt 5's GStreamer backend can truncate short Ogg sounds when seeking
    // after EndOfMedia. Reload so every beep plays the full clip, as ALH's
    // fresh `play` process does.
    load();
#else
    if (player.error() != QMediaPlayer::NoError) load();
    else player.setPosition(0);
#endif
    player.play();
  };
  answer("ready");
  return app.exec();
}
} // namespace alh
