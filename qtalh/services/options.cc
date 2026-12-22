// CLI port from ALH file.c. In particular -D affects logging, not CA writes.
#include "options.h"
#include <QDir>
#include <QFileInfo>
namespace alh {
Options parseOptions(const QStringList& arguments) {
  // Workspace scripts sometimes attach a path to its switch, as in
  // "-p/usr/share/sounds/bell.oga". ALH prints its usage and exits; QtALH
  // splits the form for the path switches, where a leading '/' or '.' cannot
  // begin another option name.
  QStringList args;
  for (int i = 0; i < arguments.size(); ++i) {
    const auto& a = arguments[i];
    if (a == "--") {
      args << arguments.mid(i);
      break;
    }
    if (i > 0 && a.size() > 2 && a[0] == '-' && QString("aoflp").contains(a[1]) &&
        (a[2] == '/' || a[2] == '.'))
      args << a.left(2) << a.mid(2);
    else
      args << a;
  }
  Options o;
  bool explicitLogDir = false, explicitMaxRecords = false;
  o.configDir = qEnvironmentVariable("ALARMHANDLER", ".");
  o.font = qEnvironmentVariable("ALHMAINFONT");
  o.shelving = qgetenv("USE_SHELVING") == "1";
  auto need = [&](int& i) -> QString {
    if (i + 1 >= args.size())
      throw ParseError("Missing value for " + args[i]);
    return args[++i];
  };
  auto integer = [&](int& i, int min) -> int {
    QString value = need(i);
    bool ok = false;
    int n = value.toInt(&ok);
    if (!ok || n < min)
      throw ParseError("Invalid integer: " + value);
    return n;
  };
  for (int i = 1; i < args.size(); ++i) {
    auto a = args[i];
    if (a == "-c")
      o.editor = true;
    else if (a == "-global")
      o.engine.global = true;
    else if (a == "-S")
      o.engine.passive = true;
    else if (a == "-D")
      o.noLog = true;
    else if (a == "-s")
      o.silent = true;
    else if (a == "-B")
      o.broadcast = true;
    else if (a == "-L")
      o.lock = true;
    else if (a == "-T")
      o.dated = true;
    else if (a == "-xml")
      o.xml = true;
    else if (a == "-debug")
      o.debug = true;
    else if (a == "-desc_field")
      o.engine.description = true;
    else if (a == "-caputackt")
      o.engine.caputAckT = true;
    else if (a == "-mainwindow")
      o.mainWindow = true;
    else if (a == "-noerrorpopup")
      o.noErrorPopup = true;
    else if (a == "-maskcolor")
      o.maskColor = true;
    else if (a == "-notifications")
      o.notifications = true;
    else if (a == "-help" || a == "--help" || a == "-h")
      o.help = true;
    else if (a == "-v" || a == "-version" || a == "--version")
      o.version = true;
    else if (a == "--validate")
      o.validate = true;
    else if (a == "--to-phoebus")
      o.toPhoebus = QFileInfo(need(i)).absoluteFilePath();
    else if (a == "--from-phoebus")
      o.fromPhoebus = QFileInfo(need(i)).absoluteFilePath();
    else if (a == "-a")
      o.alarmFile = need(i);
    else if (a == "-o")
      o.opmodFile = need(i);
    else if (a == "-f")
      o.configDir = need(i);
    else if (a == "-l") {
      o.logDir = need(i);
      explicitLogDir = true;
    } else if (a == "-Lfile")
      o.lockFile = need(i);
    else if (a == "-p")
      o.sound = need(i);
    else if (a == "-P")
      o.printerKey = integer(i, 1);
    else if (a == "-O")
      o.databaseKey = integer(i, 1);
    else if (a == "-m") {
      o.maxRecords = integer(i, 0);
      explicitMaxRecords = true;
    } else if (a == "-display" || a == "--display")
      o.display = need(i);
    else if (a == "-geometry")
      o.geometry = need(i);
    else if (a == "-fn" || a == "-font")
      o.font = need(i);
    else if (a == "-filter") {
      auto f = need(i);
      if (f.startsWith('n'))
        o.filter = 0;
      else if (f.startsWith('a'))
        o.filter = 1;
      else if (f.startsWith('u'))
        o.filter = 2;
      else
        throw ParseError("Filter must be no, active, or unack");
    } else if (a.compare("-style", Qt::CaseInsensitive) == 0 ||
               a.startsWith("-style=", Qt::CaseInsensitive)) {
      o.style = a.contains('=') ? a.mid(a.indexOf('=') + 1) : need(i);
      if (o.style.trimmed().isEmpty() || o.style.startsWith('-'))
        throw ParseError("Missing or empty value for -style");
    } else if (a == "-platform")
      o.platform = need(i);
    else if (a == "--") {
      if (++i < args.size()) {
        // "a -- b" names two configurations, like "a b" and "-- a b".
        if (!o.config.isEmpty())
          throw ParseError("Only one configuration filename is accepted");
        o.config = args[i];
      }
      if (i + 1 < args.size())
        throw ParseError("Only one configuration filename is accepted");
    } else if (a.startsWith('-')) {
      // Explain the legacy switches QtALH omits; otherwise point to the help.
      static const QStringList xt = {"-xrm", "-bg", "-background", "-fg", "-foreground", "-bd",
                                     "-bordercolor", "-bw", "-borderwidth", "-name", "-title",
                                     "-iconic", "-rv", "-reverse", "-synchronous",
                                     "-selectionTimeout", "-xnllanguage"};
      const QString reason = a == "-aCM" || a == "-oCM" ? "CMLOG logging is not available"
                             : xt.contains(a)          ? "Xt resource options are not available"
                                                       : "see qtalh -help for supported options";
      throw ParseError("Unsupported option: " + a + " (" + reason + ")");
    } else {
      if (!o.config.isEmpty())
        throw ParseError("Only one configuration filename is accepted");
      o.config = a;
    }
  }
  // ALH makes locked logs unlimited. Qt permits an explicit -m override.
  if (o.lock && !explicitMaxRecords)
    o.maxRecords = 0;
  o.engine.debug = o.debug;
#ifdef Q_OS_WIN
  if (o.printerKey || o.databaseKey)
    throw ParseError("-P and -O require System V queues and are unavailable on Windows");
#endif
  if (!explicitLogDir)
    o.logDir = o.configDir;
  if (o.config.isEmpty() && !o.editor)
    o.config = "ALH-default.alhConfig";
  auto resolve = [](const QString& directory, const QString& path) {
    // ALH treats explicit relative paths as overrides of -f/-l and ALARMHANDLER.
    bool explicitPath = QDir::isAbsolutePath(path) || path.startsWith("./") ||
                        path.startsWith("../");
#ifdef Q_OS_WIN
    explicitPath |= path.startsWith(".\\") || path.startsWith("..\\");
#endif
    return QFileInfo(explicitPath ? path : QDir(directory).filePath(path)).absoluteFilePath();
  };
  if (!o.config.isEmpty())
    o.config = resolve(o.configDir, o.config);
  o.alarmFile = resolve(o.logDir, o.alarmFile);
  o.opmodFile = resolve(o.logDir, o.opmodFile);
  return o;
}
QString usage() {
  return R"(Usage: qtalh [OPTIONS] [configfile]
  -c                 Alarm Configuration Tool
  -global            Use IOC ACKS/ACKT fields
  -S                 Passive mode (no CA or pvAccess writes, operator
                     acknowledgement or automatic severity/status commands)
  -D                 Disable alarm and operation log writing
  -caputackt         Write each record's configured ACKT once, when it first
                     becomes writable after startup or reload (global, active)
  -a file -o file    Alarm and operation log filenames
  -f dir -l dir      Configuration and log directories
  -m count           Maximum alarm records (0 unlimited; default 2000, or 0 with -L)
  -T -xml            Dated logs / XML-ish log format
  -L -Lfile file     Master/slave logging lock / alternate lock basename
  -B                 Message broadcast using configuration .MESS files
  -P key -O key      Printer / database System V queue keys (Linux/macOS only)
  -s -p sound        Silent / audio file (formats depend on Qt media backend)
  -filter no|active|unack
  -mainwindow -maskcolor -noerrorpopup -desc_field -debug
  -notifications     Start with notifications enabled, saved and configuration
                     file subscriptions (otherwise every runtime starts paused)
  -style name, -style=name
                     Widget appearance: modern (default), motif (classic ALH),
                     fusion, or an installed Qt style
  -display display, --display display
                     X11 display
  -geometry geometry Initial window size and/or position
  -fn font, -font font
                     Runtime button font (default: ALHMAINFONT when set)
  -platform platform Qt platform plugin, for example offscreen or xcb
  -help, --help, -h  Show help without opening a display
  -version, --version, -v
                     Show version without opening a display
  --validate        Validate the configuration without CA connections or GUI
  --to-phoebus out.xml          Convert the configuration to Phoebus alarm XML
  --from-phoebus out.alhConfig  Convert a Phoebus alarm XML file (given as the
                                configuration) to an ALH configuration
  --                 End options; the next argument is the configuration file
QtALH supports ALH configuration files and Qt 5.15/6 on Linux, macOS and Windows.
)";
}
} // namespace alh
