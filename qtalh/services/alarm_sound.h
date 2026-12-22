#pragma once
#include <QElapsedTimer>
#include <QObject>
#include <QProcess>
#include <QTemporaryDir>
#include <memory>
#include <functional>
namespace alh {
// Plays the -p sound file in a child process of this same program, as ALH runs
// `play` in one. Opening a sound device can block for as long as a sound server
// accepts connections without answering, and must never stop alarm monitoring.
class AlarmSound : public QObject {
public:
  explicit AlarmSound(const QString& file, QObject* parent = nullptr);
  ~AlarmSound() override;
  // Rung for each beep whose file cannot be heard, or is not known to be.
  std::function<void()> bell;
  // Called once per failure, until the file has played again.
  std::function<void(const QString&)> error;
  // One beep. A clip still playing is left to finish. stop() does not
  // interrupt a test, which the operator may run with no alarm present.
  void play(bool test = false);
  void stop();
  bool isPlaying() const { return playing; }
  bool isBusy() const { return playing || waiting; }
  qint64 playerId() const { return player->processId(); }
  // Milliseconds without an answer before the player is replaced.
  int answerLimit = 30000;

private:
  QString file;
  QProcess* player;
#if defined(Q_OS_LINUX) && QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
  std::unique_ptr<QTemporaryDir> audioRegistry;
#endif
  QByteArray input;
  bool ready = false, waiting = false, playing = false, testing = false, failed = false;
  qint64 length = 0;     // Of the clip, in ms, once known.
  QElapsedTimer since;   // The unanswered request, or the start of the clip.
  void createPlayer();
  void abandonPlayer();
  void start();
  void requestPlay(bool test);
  void kill();
  void reset();
  void read();
  void fail(QString reason);
  quint64 requestId = 0, nextRequest = 0;
};
// The child: `qtalh --alarm-sound FILE`, controlled through standard input.
bool isAlarmSoundPlayer(int argc, char** argv);
int alarmSoundPlayer(int argc, char** argv);
} // namespace alh
