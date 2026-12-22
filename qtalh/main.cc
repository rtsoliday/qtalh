#include "core/diagnostics.h"
#include "core/phoebus.h"
#include "core/version.h"
#include "services/alarm_sound.h"
#include "services/options.h"
#include "services/process_limits.h"
#include "ui/window.h"
#include "ui/dialogs.h"
#include <QApplication>
#include <QDir>
#include <QFileDialog>
#include <QStyleFactory>
#include <QTextStream>
#include <QWindow>
#include <epicsVersion.h>
#include <clocale>
namespace {
// Conversion, validation and information commands never open a display.
bool commandLineOnly(const QStringList& args) {
  for (const char* option : {"--validate", "--to-phoebus", "--from-phoebus", "--help", "-help", "-h",
                             "--version", "-version", "-v"})
    if (args.contains(QLatin1String(option)))
      return true;
  return false;
}
// Qt aborts if it cannot open a display, so check before creating one only to
// show an error.
bool displayAvailable() {
#if defined(Q_OS_UNIX) && !defined(Q_OS_MACOS)
  return !qEnvironmentVariableIsEmpty("DISPLAY") || !qEnvironmentVariableIsEmpty("WAYLAND_DISPLAY");
#else
  return true;
#endif
}
bool isHeadlessPlatform(const QString& platform) {
  return platform == "offscreen" || platform == "minimal";
}
QString requestedOptionValue(const QStringList& args, const QString& flag) {
  const QString prefix = flag + '=';
  for (int i = 1; i < args.size(); ++i) {
    if (args[i] == flag && i + 1 < args.size())
      return args[i + 1];
    if (args[i].startsWith(prefix))
      return args[i].mid(prefix.size());
  }
  return {};
}
QString requestedPlatform(const QStringList& args) {
  const auto fromArg = requestedOptionValue(args, "-platform");
  return fromArg.isEmpty() ? qEnvironmentVariable("QT_QPA_PLATFORM") : fromArg;
}
// QtALH draws nothing with OpenGL, but Qt's X11 plugin loads the OpenGL driver
// with the first widget window: about 25 MB per process with Mesa. Create this
// before QApplication and call finish() after it. Qt then decides at once, on a
// window that is never shown, and the variable is gone before QtALH can start
// another program. A value set by the user is left alone and passed on.
class SkipOpenGL {
public:
  SkipOpenGL() {
#if defined(Q_OS_UNIX) && !defined(Q_OS_MACOS)
    ours = !qEnvironmentVariableIsSet(Variable) && qputenv(Variable, "none");
#endif
  }
  void finish() {
    if (!ours) return;
    if (QGuiApplication::platformName() == "xcb") {
      QWindow window;
      window.setSurfaceType(QSurface::RasterGLSurface); // As every widget window.
      window.create();
    }
    qunsetenv(Variable);
    ours = false;
  }

private:
  static constexpr const char* Variable = "QT_XCB_GL_INTEGRATION";
  bool ours = false;
};
// A desktop launcher discards stderr, and a missing alarm handler is easily
// overlooked. ALH reports the same mistakes in a window. Requires QApplication.
void showStartupFailure(const char* reason, bool editor, const QString& config = {}) {
  // Nobody can see or close a window on Qt's displayless platforms.
  if (!isHeadlessPlatform(QGuiApplication::platformName()))
    alh::showStartupError(QString::fromUtf8(reason) +
                              (config.isEmpty() ? QString() : "\n\nConfiguration file: " + config),
                          editor);
}
} // namespace
int main(int argc, char** argv) {
  // QtALH's own helper process for -p; see AlarmSound.
  if (alh::isAlarmSoundPlayer(argc, argv)) return alh::alarmSoundPlayer(argc, argv);
  // Before any thread starts: large configurations can exceed a 1024-file limit.
  alh::raiseOpenFileLimit();
  try {
    QStringList args;
    for (int i = 0; i < argc; ++i)
      args << QString::fromLocal8Bit(argv[i]);
    alh::Options options;
    try {
      options = alh::parseOptions(args);
    } catch (const std::exception& e) {
      const auto platformName = requestedPlatform(args);
      const auto displayName = requestedOptionValue(args, "-display");
      if (!displayName.isEmpty())
        qputenv("DISPLAY", displayName.toLocal8Bit());
      if (commandLineOnly(args) || isHeadlessPlatform(platformName) || !displayAvailable()) throw;
      QTextStream(stderr) << "qtalh: " << e.what() << '\n';
      QByteArray program = args.front().toLocal8Bit(), platformFlag("-platform"),
                 platform = platformName.toLocal8Bit();
      int qtArgc = platform.isEmpty() ? 1 : 3;
      char* qtArgv[] = {program.data(), platformFlag.data(), platform.data(), nullptr};
      qtArgv[qtArgc] = nullptr;
      QApplication app(qtArgc, qtArgv);
      showStartupFailure(e.what(), args.contains("-c"));
      return 1;
    }
    alh::debugLog(options.debug, "startup", QString("mode=%1 config=%2 global=%3 passive=%4")
        .arg(options.editor ? "editor" : "runtime", options.config)
        .arg(options.engine.global).arg(options.engine.passive));
    if (options.help) {
      QTextStream(stdout) << alh::usage();
      return 0;
    }
    if (options.version) {
      QTextStream(stdout) << "QtALH " QTALH_VERSION " (based on ALH " ALH_BASE_VERSION ") Qt "
                          << qVersion() << " " << EPICS_VERSION_STRING << '\n';
      return 0;
    }
    if (options.validate) {
      auto doc = alh::loadConfig(options.config, options.configDir);
      for (const auto& warning : doc.warnings)
        QTextStream(stderr) << "qtalh: warning: " << warning << '\n';
      alh::debugLog(options.debug, "config", QString("validated %1 channels").arg(doc.channels().size()));
      QTextStream(stdout) << "Valid configuration: " << doc.channels().size() << " channels, "
                          << doc.nodes().size() - doc.channels().size() << " groups\n";
      return 0;
    }
    if (!options.toPhoebus.isEmpty() || !options.fromPhoebus.isEmpty()) {
      if (!options.toPhoebus.isEmpty() && !options.fromPhoebus.isEmpty())
        throw alh::ParseError("Choose one of --to-phoebus and --from-phoebus");
      QStringList notes;
      alh::Document doc;
      QString output;
      if (!options.toPhoebus.isEmpty()) {
        doc = alh::loadConfig(options.config, options.configDir);
        alh::savePhoebusXml(doc, output = options.toPhoebus, &notes);
      } else {
        doc = alh::loadPhoebusXml(options.config, &notes);
        alh::saveConfig(doc, output = options.fromPhoebus);
      }
      for (const auto& note : notes)
        QTextStream(stderr) << "qtalh: conversion note: " << note << '\n';
      QTextStream(stdout) << "Wrote " << output << ": " << doc.channels().size() << " channels, "
                          << doc.nodes().size() - doc.channels().size() << " groups\n";
      return 0;
    }
    if (!options.display.isEmpty())
      qputenv("DISPLAY", options.display.toLocal8Bit());
    // Qt only receives its platform switch. Application options (including the
    // runtime-only font and the motif alias) have already been parsed above.
    QByteArray program = args.front().toLocal8Bit(), platformFlag("-platform"),
               platform = options.platform.toLocal8Bit();
    int qtArgc = platform.isEmpty() ? 1 : 3;
    char* qtArgv[] = {program.data(), platformFlag.data(), platform.data(), nullptr};
    qtArgv[qtArgc] = nullptr;
    SkipOpenGL skipOpenGL;
    QApplication app(qtArgc, qtArgv);
    skipOpenGL.finish();
    // QApplication adopts the user's locale on Unix. Keep C numeric parsing so
    // FORCEPV values, CALC literals and EPICS settings use '.' decimals, as in
    // legacy ALH and the headless modes above.
    std::setlocale(LC_NUMERIC, "C");
    QApplication::setApplicationName("qtalh");
    QApplication::setOrganizationName("EPICS");
    alh::Window* window = nullptr;
    try {
      alh::initializeAppearance(options.style);
      const bool modern = options.style.isEmpty() || options.style.compare("modern", Qt::CaseInsensitive) == 0;
      alh::debugLog(options.debug, "appearance", alh::legacyAppearance() ? "style=motif" :
                    modern ? "style=modern" : "style=" + QApplication::style()->objectName());
      alh::Document doc;
      if (options.editor && options.config.isEmpty())
        doc = alh::parseConfig("GROUP NULL NewGroup\n");
      else {
        if (!QFileInfo::exists(options.config)) {
          // ALH opens a file selection box here. Name the missing path (a relative
          // name resolves against -f or ALARMHANDLER) and preselect a file whose
          // name differs only in case, such as Booster.alhconfig.
          const QFileInfo missing(options.config);
          const QString missingPath = options.config.isEmpty()
              ? QStringLiteral("(none)") : missing.absoluteFilePath();
          if (isHeadlessPlatform(QGuiApplication::platformName()))
            throw alh::ParseError("Configuration not found: " + missingPath);
          QTextStream(stderr) << "qtalh: Configuration not found: " << missingPath << '\n';
          QString initial = missing.dir().exists() ? missing.absolutePath() : options.configDir;
          for (const auto& name : missing.dir().entryList(QDir::Files))
            if (name.compare(missing.fileName(), Qt::CaseInsensitive) == 0)
              initial = missing.dir().filePath(name);
          options.config =
              alh::chooseFile(nullptr, "Alarm Configuration File (not found: " + missing.fileName() + ")",
                              initial, "Alarm configurations (*.alhConfig)");
          if (options.config.isEmpty())
            return 0;
        }
        doc = alh::loadConfig(options.config, options.configDir);
        // The editor saves and reloads the text on every edit; refuse a file
        // that would not reload with the same hierarchy.
        if (options.editor)
          alh::writeCheckedConfig(doc);
      }
      window = new alh::Window(std::move(doc), options);
      if (!options.editor && options.broadcast) alh::handleInterrupt(window);
      window->showInitial();
    } catch (const std::exception& e) {
      QTextStream(stderr) << "qtalh: " << e.what() << '\n';
      showStartupFailure(e.what(), options.editor, options.config);
      return 1;
    }
    return app.exec();
  } catch (const std::exception& e) {
    QTextStream(stderr) << "qtalh: " << e.what() << '\n';
    return 1;
  }
}
