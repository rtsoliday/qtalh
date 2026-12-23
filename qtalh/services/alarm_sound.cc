#include "alarm_sound.h"
#include "process_limits.h"
#include <QCoreApplication>
#include <QFileInfo>
#include <QMediaPlayer>
#include <QPointer>
#include <QTimer>
#include <QUrl>
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
#include <QAudioOutput>
#endif
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#ifndef Q_OS_WIN
#include <csignal>
#include <unistd.h>
#endif
namespace alh {
namespace {
constexpr char PlayerOption[] = "--alarm-sound";
bool parseReplyId(const QString& text, quint64* id) {
  if (text.isEmpty()) return false;
  bool ok = false;
  const quint64 value = text.toULongLong(&ok);
  if (ok) *id = value;
  return ok;
}
} // namespace
AlarmSound::AlarmSound(const QString& f, QObject* parent)
    : QObject(parent), file(f), player(nullptr) {
  setObjectName("alarmSound");
  createPlayer();
  // Defer startup to the next turn so callers can wire bell/error callbacks
  // before a synchronous FailedToStart signal is emitted.
  QTimer::singleShot(0, this, [this] {
    if (player && player->state() == QProcess::NotRunning) start();
  });
}
AlarmSound::~AlarmSound() {
  if (!player) return;
  player->disconnect(this);
  if (player->state() != QProcess::NotRunning) {
    kill();
    // A process stuck in the kernel outlives even this. Do not wait for it.
    if (!player->waitForFinished(1000)) return;
  }
  delete player;
}
void AlarmSound::createPlayer() {
  player = new ChildProcess;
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
}
void AlarmSound::abandonPlayer() {
  if (!player) return;
  auto* old = player;
  old->disconnect(this);
  if (old->state() != QProcess::NotRunning) {
    kill(); // kill() targets player, which must still point to old here.
    if (!old->waitForFinished(100)) {
      // Do not block or keep reusing a process wedged in the kernel; clean it up
      // if it eventually exits and start a fresh ChildProcess instead.
      old->setParent(nullptr);
      connect(old, qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
              old, &QObject::deleteLater);
      reset();
      createPlayer();
      return;
    }
  }
  delete old;
  reset();
  createPlayer();
}
void AlarmSound::start() {
  reset();
#if defined(Q_OS_LINUX) && QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
  // A cold GStreamer scan can hang in unrelated plugins before Qt creates
  // its player. Retry once with a private audio registry, confined to this
  // child. Leave normal playback and explicitly configured plugin sets alone.
  if (audioRegistry && audioRegistry->isValid()) {
    auto env = QProcessEnvironment::systemEnvironment();
    env.insert("GST_REGISTRY", audioRegistry->filePath("audio.bin"));
    env.insert("GST_REGISTRY_1_0", audioRegistry->filePath("audio.bin"));
    env.insert("GST_REGISTRY_UPDATE", "yes");
    env.insert("GST_PLUGIN_LOADING_WHITELIST",
               "coreelements,playback,audioconvert,audioresample,pulseaudio,alsa,autodetect,"
               "ogg,vorbis,wavparse,audioparsers,typefindfunctions,volume,app,gio,audiorate,"
               "mpg123,flac,pipewire,oss4,ossaudio,auparse,alaw,mulaw,opus,wavpack");
    player->setProcessEnvironment(env);
  } else if (!audioRegistry && !qEnvironmentVariableIsSet("GST_PLUGIN_LOADING_WHITELIST")) {
    QTimer::singleShot(2500, this, [this, process = QPointer<QProcess>(player)] {
      if (ready || !process || process != player || process->state() != QProcess::Running) return;
      audioRegistry = std::make_unique<QTemporaryDir>();
      if (!audioRegistry->isValid()) return;
      const bool pending = waiting, test = testing;
      abandonPlayer();
      start();
      if (pending) requestPlay(test); // The original request already rang the bell.
    });
  }
#endif
  player->start(QCoreApplication::applicationFilePath(), {PlayerOption, file});
}
void AlarmSound::kill() {
  if (!player) return;
#ifndef Q_OS_WIN
  // GStreamer looks for plugins in a process of its own, which can hang too.
  // It belongs to the player's process group; see alarmSoundPlayer().
  if (const auto id = pid_t(player->processId())) ::kill(-id, SIGKILL);
#endif
  player->kill();
}
void AlarmSound::reset() {
  input.clear();
  ready = waiting = playing = testing = false;
  requestId = 0;
}
void AlarmSound::play(bool test) {
  const qint64 elapsed = since.isValid() ? since.elapsed() : 0;
  if (playing && elapsed < (length > 0 ? length : 60000) + answerLimit / 6) {
    testing = testing && test; // An alarm takes over a test in progress.
    return;
  }
  bool rang = false;
  if (waiting || playing) {
    testing = testing && test; // An alarm also takes over a pending test beep.
    // The previous request is unanswered, or its clip never ended. Ring now:
    // an alarm must not stay silent while the sound system is stuck.
    if (bell) { bell(); rang = true; }
    if (elapsed >= qMin(5000, answerLimit)) fail("the sound system does not respond");
    if (elapsed < answerLimit) return;
    // Give a recovered sound system a fresh player, even if the old one is
    // still wedged in the kernel.
    abandonPlayer();
  }
  if (player->state() == QProcess::NotRunning) start();
  // Also ask a failed player again, so that the file returns when it can play.
  if ((!ready || failed) && !rang)
    if (bell) bell();
  requestPlay(test);
}
void AlarmSound::requestPlay(bool test) {
  testing = test;
  waiting = true;
  requestId = ++nextRequest;
  since.start();
  player->write(QString("play %1\n").arg(requestId).toUtf8());
}
void AlarmSound::stop() {
  if (testing || (!playing && !waiting)) return;
  const quint64 id = requestId;
  waiting = playing = false;
  requestId = 0;
  player->write(QString("stop %1\n").arg(id).toUtf8());
}
void AlarmSound::fail(QString reason) {
  if (failed) return;
  failed = true;
  if (reason.endsWith('.')) reason.chop(1);
  if (error)
    error(QString("Cannot play alarm sound %1: %2. Using the system bell until it plays.").arg(file, reason));
}
void AlarmSound::read() {
  if (!player) return;
  input += player->readAllStandardOutput();
  for (int end; (end = input.indexOf('\n')) >= 0;) {
    const auto line = QString::fromUtf8(input.left(end)).trimmed();
    input.remove(0, end + 1);
    if (line == "ready") ready = true;
    else if (line.startsWith("length ")) length = line.mid(7).toLongLong();
    else if (line == "playing" || line.startsWith("playing ")) {
      quint64 id = 0;
      if (parseReplyId(line.mid(7).trimmed(), &id) && id != requestId) continue;
      // After stop(), this answers a request that has been withdrawn.
      playing = waiting;
      waiting = failed = false;
      since.start();
    } else if (line == "stopped" || line.startsWith("stopped ")) {
      quint64 id = 0;
      if (parseReplyId(line.mid(7).trimmed(), &id) && id != requestId) continue;
      playing = testing = false;
      requestId = 0;
    } else if (line.startsWith("error ")) {
      auto rest = line.mid(6);
      const int space = rest.indexOf(' ');
      quint64 id = 0;
      if (space > 0 && parseReplyId(rest.left(space), &id)) {
        if (id != 0 && requestId != 0 && id != requestId) continue;
        rest = rest.mid(space + 1);
      }
      waiting = playing = testing = false;
      requestId = 0;
      fail(rest);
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
#ifdef Q_OS_MACOS
  // Only the main thread, whose loop now exists. Qt applies this to every new
  // thread, and the FFmpeg backend's playback threads stall under it: a clip
  // reports that it is playing, but is never heard and never ends.
  qunsetenv("QT_EVENT_DISPATCHER_CORE_FOUNDATION");
#endif
  struct StdinState {
    std::atomic<bool> exiting{false};
    std::function<void(const std::string&)> command;
    std::vector<std::string> pending;
  };
  auto state = std::make_shared<StdinState>();
  // Commands are read in a thread of their own. The end of the input means
  // that QtALH has gone: exit then, even if the sound system has blocked this
  // process, which can already happen while the player is being created.
  std::thread([state] {
    for (std::string line; std::getline(std::cin, line);) {
      if (state->exiting.load()) break;
      if (auto* instance = QCoreApplication::instance())
        QMetaObject::invokeMethod(instance, [state, line] {
          if (state->exiting.load()) return;
          if (state->command) state->command(line);
          else state->pending.push_back(line);
        }, Qt::QueuedConnection);
    }
    if (!state->exiting.load()) {
      if (auto* instance = QCoreApplication::instance())
        QMetaObject::invokeMethod(instance, &QCoreApplication::quit, Qt::QueuedConnection);
      std::this_thread::sleep_for(std::chrono::seconds(5));
#ifndef Q_OS_WIN
      ::kill(0, SIGKILL);
#endif
      std::_Exit(1);
    }
  }).detach();
  auto answer = [](const QString& line) {
    const auto bytes = line.simplified().toUtf8() + '\n';
    std::fwrite(bytes.constData(), 1, std::size_t(bytes.size()), stdout);
    std::fflush(stdout);
  };
  const auto source = QUrl::fromLocalFile(QFileInfo(app.arguments().at(2)).absoluteFilePath());
  const bool muted = qEnvironmentVariableIsSet("QTALH_TEST_MUTE_SOUND");
  quint64 activeId = 0;
  QMediaPlayer player;
  auto failed = [&] {
    answer(activeId ? QString("error %1 %2").arg(activeId).arg(player.errorString())
                    : "error " + player.errorString());
  };
  auto changed = [&](auto playbackState) {
    const QString verb = playbackState == QMediaPlayer::PlayingState ? "playing" : "stopped";
    answer(activeId ? QString("%1 %2").arg(verb).arg(activeId) : verb);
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
  state->command = [&](const std::string& raw) {
    const auto line = QString::fromUtf8(raw.data(), int(raw.size())).trimmed();
    if (line == "stop" || line.startsWith("stop ")) {
      quint64 id = 0;
      if (parseReplyId(line.mid(4).trimmed(), &id) && activeId && id != activeId) return;
      player.stop();
      return;
    }
    if (line != "play" && !line.startsWith("play ")) return;
    quint64 id = 0;
    parseReplyId(line.mid(4).trimmed(), &id);
    activeId = id;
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
  auto queued = std::move(state->pending);
  state->pending.clear();
  for (const auto& line : queued) state->command(line);
  answer("ready");
  const int code = app.exec();
  state->exiting.store(true);
  state->command = {};
  return code;
}
} // namespace alh
