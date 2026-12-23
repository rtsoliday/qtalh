# EPICS Alarm Handler and QtALH

The repository contains the original Motif programs in `alh/` and a C++17 Qt
port in `qtalh/`. Both use GNU Make and shared EPICS discovery in
`Makefile.rules`; neither requires an EPICS extensions tree or MEDM checkout.

QtALH starts with a modern appearance that keeps ALH's layout, menus, shortcuts,
alarm colors and notation, so ALH operators can work without relearning it.
Add `-style motif` for the classic Motif look, for example
`qtalh -style motif -mainwindow facility.alhConfig`. See the
[appearance guide](docs/qtalh-appearance.md) for screenshots and details.

Beyond ALH, the runtime offers an Active Alarms table, Find Alarm, Alarm Details
(including the record's alarm limits read from the IOC), Runtime Overrides, an
Alarm Summary panel, and Phoebus alarm XML import/export (`--to-phoebus` and
`--from-phoebus`, and File menu commands shown when `QTALH_PHOEBUS_MENU` is set).
These work in every appearance, including `-style motif`.
QtALH also adds timed shelving (shown when `USE_SHELVING=1`), opt-in personal
notifications and escalation, and session alarm analytics.
PV names prefixed with `pva://` are monitored over pvAccess; all other names
use Channel Access as in ALH (see
[pvAccess channels](docs/qtalh-user-guide.md#pvaccess-channels)).

## Feature tour

These screenshots show the modern Qt 6 interface with an isolated accelerator
demo. PVs, alarm events, operator names, and notification destinations are demo
data; no live facility connections or notification deliveries were used.

### See the facility at a glance

Navigate the alarm hierarchy while keeping subsystem severity, outstanding
acknowledgements, and shelved-channel counts in view. Select a group to inspect
its channels, with guidance one click away.

![QtALH facility overview with subsystem alarm colors and vacuum channel status](docs/screenshots/qtalh-overview.png)

### Work from one active alarm queue

The sortable, filterable Active Alarms table brings channels from across the
configuration into one place. Select alarms to acknowledge them, read guidance
and details, or jump to their location in the tree. Recovered alarms that still
need acknowledgement remain visible.

![Active Alarms table showing major, minor, acknowledged, and recovered alarms](docs/screenshots/qtalh-active-alarms.png)

### Find noisy channels with session analytics

Identify frequent offenders, chattering channels, standing alarms, and
acknowledgement response times. Filter by time range or subsystem, then export
tables and charts as CSV for further analysis.

![Alarm Analytics showing frequent offenders, activation counts, and a session trend](docs/screenshots/qtalh-analytics.png)

### Manage maintenance with timed shelving

With `USE_SHELVING=1` in the environment, shelve alarms with an operator name, a
reason, and an expiry time. The shelf
browser shows remaining time and current alarm state, with controls to change a
shelf or end it early. Shelves expire automatically and apply only to the current
runtime session.

![Shelved Alarms browser showing maintenance reasons, expiry times, and operator names](docs/screenshots/qtalh-shelving.png)

### Escalate alarms to the right people

Opt-in personal notifications support email and webhook destinations. Match
alarms by scope, PV wildcard, and severity; add delivery stages, repeat
suppression, and optional resolution messages. This example sets stages at 60
and 600 seconds, adding the shift lead at the second stage while an alarm remains
eligible and unacknowledged.

![Notification subscription with severity filtering and two escalation stages](docs/screenshots/qtalh-notifications.png)

## Documentation

The [modern documentation site](https://qtalh-documentation.rtsoliday123.chatgpt.site)
provides searchable tutorials, operator guides, and technical reference.
The Sites mirror is publicly accessible. Run `make docs` to generate it in `docs/html`, then
serve it with `python3 -m http.server 8000 --directory docs/html --bind 127.0.0.1`.
Open `http://127.0.0.1:8000/`. For the APS server, build with
`make docs DOCS_BASE=/manuals/QtALH/` and copy all contents of `docs/html/`
into the server directory served at `/manuals/QtALH/`. Website builds need Node.js 22+ with npm and Python 3.9 or newer;
they do not require Qt or EPICS. See the
[documentation workflow](docs/site/develop/documentation.md) for details.

- [QtALH user guide](docs/qtalh-user-guide.md): first run, all command-line
  options, configuration syntax, logging, and troubleshooting.
- [Release notes](CHANGELOG.md): QtALH versions and their user-visible changes.
- [Test guide](qtalh/tests/README.md): prerequisites, suite commands, artifacts,
  and the audio fixture.
- [Compatibility inventory](docs/qtalh-compatibility.md): implementation evidence
  and remaining acceptance work.
- [Appearance comparison](docs/qtalh-appearance.md): Motif/Qt workflow and visual differences.
- [CPU benchmarks](docs/qtalh-performance.md) and
  [logging implementation](docs/qtalh-logging-analysis.md): current ALH/QtALH
  results, reproducible workloads, and checkpoint behavior.
- [Original ALH manual](alh/documentation/ALH.html): legacy operator reference;
  consult the QtALH guide and inventory for port-specific behavior.

## Build and run

### Windows

QtALH builds as a native x64 Windows application using MSVC, following the
QtEDM build setup. Install Visual Studio 2022 with the x64 C++ tools, GNU Make
(Strawberry Perl or Cygwin), Cygwin shell utilities, Qt for MSVC including
**Multimedia**, and a built EPICS 7 Base for `windows-x64` (including pvAccess).
The `clean` and `rebuild` targets also need Python 3 as `python` on `PATH`
(or the `PYTHON` environment variable set to its path) to remove generated
documentation; the launcher does not check for it, and without it `clean`
stops before removing any objects.

From PowerShell or Command Prompt:

```powershell
.\build-windows.bat build 4
.\build-windows.bat test 4
.\build-windows.bat rebuild 4
```

The launcher discovers Visual Studio and defaults to Qt 6.12.0 LTS at
`C:\Qt\6.12.0\msvc2022_64`, Cygwin `C:\cygwin64`, and the sibling
`..\epics-base` checkout. Override `QT_DIR`, `QT_VERSION` (5 or 6), `EPICS_BASE`,
`EPICS_HOST_ARCH`, `QTALH_CYGWIN_ROOT`, or `QTALH_MAKE_EXE` through environment
variables. Qt 5 requires 5.15 or newer. `QT_MULTIMEDIA_DIR` can point to a
separate matching Qt Multimedia SDK (same Qt version, MSVC kit and architecture).
For an already configured MSVC/Cygwin shell, use
`make -j4 OS=Windows ARCH=x86_64 QT_DIR=C:/Qt/6.12.0/msvc2022_64`.
Use dependency paths without spaces for EPICS Base and the repository.

The output is `bin/Windows-x86_64/qtalh.exe`. To run it, add the Qt, Multimedia
and EPICS `bin` directories to `PATH`; add the Qt and Multimedia `plugins`
directories to `QT_PLUGIN_PATH` when using a split SDK. The launcher sets these
for its test processes. For distribution, use Qt's `windeployqt` and include the
EPICS `ca.dll`, `Com.dll`, `pvAccess.dll`, and `pvData.dll` runtime libraries.
A build that found an SDDS installation, such as a sibling `SDDS` checkout, does
not start without `SDDS1.dll`, `rpnlib.dll`, `mdbmth.dll`, `mdblib.dll` and
`lzma.dll`: add the SDDS `bin/Windows-x86_64` directory to `PATH`, ahead of any
installed SDDS toolkit, whose older DLLs can end the program. The launcher does so
for its tests. Include these files, with the Visual C++ OpenMP runtime
`VCOMP140.DLL`, in a distribution.

`windows-utf8.manifest` is embedded in every program. It makes UTF-8 the code page
of the process, so configurations, logs and PV names with non-ASCII text are
read and written as on Linux and macOS. It needs Windows 10 version 1903 or later.

Windows supports the main Qt application, Channel Access, pvAccess, alarm audio, file
logging, master/slave locks and file broadcasts. Configured shell commands use
`cmd.exe /d /s /c` and must use Windows syntax and paths. The Motif programs and
the System V/Sun RPC helpers `qtalh_printer` and `qtalh_DB` remain Linux/macOS
only; `-P` and `-O` report an explicit unsupported-option error on Windows.
Windows file locks coordinate native QtALH processes; they do not provide
POSIX lock interoperability with legacy ALH.

Verified on 2026-10-18 with MSVC 2022, Qt 6.11.2
(including its installed Multimedia module) and EPICS Base 7.0.10.1-DEV on
Windows x64, at the content of commit 0b047bf: a clean application build and
1,390 checks passed, with 17 skips. The 1.0.0 audit corrections F-901 to F-933
that followed were verified only on Linux x86-64 with Qt 5.15.9 (code at
3664e13). The 1.1.0 changes since v1.0.0 were built and tested only on Linux
x86-64 with GCC 11.3.0, Qt 5.15.9 and EPICS Base 7.0.8. The 1.2.0
changes were tested on Linux x86-64 with Qt 5.15.9. Their core, IOC, pvAccess,
notification and analytics suites also passed with Qt 6.7.3 on 2026-12-22; that
Qt had no Multimedia module, so the Qt 6 application was not built. A complete
1.2.0 build with MSVC 2022, Qt 6.12.0 and EPICS Base 7.0.10.1-DEV passed
`build-windows.bat test` on Windows x64 on 2026-12-22: 1,740 checks, with 30 skips.
No macOS results for 1.1.0 or 1.2.0 are recorded here. See the
[test guide](qtalh/tests/README.md) for results and limitations.
The Windows flags explicitly enable
`/Zc:lambda` so older MSVC 2022 versions can compile Qt 6.11's generated moc
code in C++17 mode. Keep `/permissive-` for Qt; only the pvAccess implementation
and its test use `/Zc:twoPhase-` for EPICS header compatibility. The build defines
`EPICS_CALL_DLL` to import EPICS DLL functions and static data.

The Windows test target runs the core, notification, analytics, pvAccess,
offscreen modern and classic UI/audio, loopback IOC and portable helper tests,
including logging rotation/recovery, broadcasts and
native lock lifetime. The IOC suite requires `softIocPVA.exe` in Base's selected
`bin/<EPICS_HOST_ARCH>` directory and tests both CA and PVA on loopback.
Unix-only queue/RPC, POSIX locking, symlink and resource
limit cases are excluded. Motif/X11 visual comparisons require Linux/macOS.
Test reports are saved under `qtalh/O.Windows-x86_64-qt6/test-artifacts/`
(or the corresponding Qt 5 directory) and printed after each suite.
`build-windows.bat clean` removes Windows objects and generated documentation
without requiring Qt, EPICS or Visual Studio; it does require Python 3.

### Linux and macOS

```sh
make -j4                         # build available Motif and Qt variants
make alh                        # explicitly build the three legacy programs
make qtalh QT_VERSION=5          # explicitly build the three Qt programs
make -C qtalh -j4                # standalone Qt build
make -C qtalh QT_VERSION=6 -j4   # when Qt 6 development packages are installed

bin/Linux-x86_64/qtalh -c examples/minimal.alhConfig
bin/Linux-x86_64/qtalh -S -D -s -mainwindow examples/minimal.alhConfig
bin/Linux-x86_64/qtalh --validate alh/test.alhConfig
bin/Linux-x86_64/qtalh --help
```

The example uses placeholder PV names; replace them with your IOC records to
monitor live values. The second command opens a passive, silent preview with
file logging disabled. Use `--validate` to check syntax without CA connections.

Standalone outputs are `bin/<uname -s>-<uname -m>/{alh,alh_printer,alh_DB,qtalh,qtalh_printer,qtalh_DB}`
(for example, `bin/Darwin-arm64/qtalh` on Apple Silicon).
Qt objects and generated resources are separated into
`qtalh/O.<OS>-<architecture>-qt5/` and `qtalh/O.<OS>-<architecture>-qt6/`.
Building a different Qt major copies that variant into the common binary directory.
Legacy objects live in `alh/O.<OS>-<architecture>/`.

When the repository is in an EPICS extensions tree at `extensions/src/qtalh`,
with `extensions/configure/CONFIG` and `RELEASE` present, the same build commands
also install into `extensions/bin/<EPICS_HOST_ARCH>/` (for example,
`extensions/bin/linux-x86_64/qtalh`). Base is selected by the extensions
`configure/RELEASE`, including its local includes and host-specific overrides.
The extensions `CONFIG_SITE` files can redirect installation with
`INSTALL_LOCATION` or `INSTALL_LOCATION_EXTENSIONS`. Explicit `EPICS_BASE`,
`EPICS_HOST_ARCH`, and command-line `BIN_DIR` settings still take precedence.
`make install` is also supported, including when invoked by the extensions parent.
Outside a configured extensions tree, discovery and output paths are unchanged.

Requirements common to the builds: Linux or macOS, GNU Make, C/C++ compilers, Perl,
pkg-config, built EPICS Base with Channel Access/Com headers and libraries,
and RPC development files (TI-RPC on Linux, the system SDK on macOS).
QtALH additionally needs EPICS 7 Base's pvAccess and pvData libraries, and Qt **5.15 or newer**, or
Qt **6**, including Widgets, Network, PrintSupport, Multimedia, `moc`, and `rcc`.
Qt Test is needed for tests. Motif ALH needs Motif, X11, Xt and Xmu development
files. Explicit Qt builds do not include or link Motif/Xt.

SDDS export is optional. QtALH automatically enables binary SDDS snapshots and
analytics exports when a quiet compile/link check finds compatible headers and
libraries. When `SDDS_INCLUDE_DIR` or `SDDS_LIB_DIR` is set, only those
directories are tried. Otherwise it checks the sibling `SDDS` checkout
(`SDDS_REPO` overrides its root), configured EPICS extensions directories, and
`/usr/local/epics/extensions`. Headers and
core libraries must belong to the same installation; supporting SDDS libraries,
compression libraries and their link dependencies must also be usable. Missing
or incomplete installations silently omit the export controls. Availability is
rechecked on subsequent builds without requiring `make clean`. Set both explicit
directory overrides to nonexistent paths to build without SDDS. The detection is
designed for Linux, macOS and Windows and has been verified on Linux and Windows. SDDS
is never required for normal operation, but an SDDS-enabled executable needs
the shared libraries it was linked with at run time, such as GSL
(`libgsl`, `libgslcblas`) for the sibling SDDS build; on Linux, check with `ldd`.
The [Windows](#windows) section lists the DLLs of a Windows build.

On RHEL-family systems the Qt 5 packages include `qt5-qtbase-devel`,
`qt5-qtmultimedia-devel` and `libtirpc-devel`. On Debian-family systems they
include `qtbase5-dev`, `qtmultimedia5-dev`, and `libtirpc-dev`. Qt 6 equivalents
are `qt6-base-dev`, `qt6-base-dev-tools` and `qt6-multimedia-dev` on Debian-family
systems. Package names depend on the distribution.

On macOS, install the Xcode Command Line Tools and make the Qt pkg-config
modules available on `PKG_CONFIG_PATH`. MacPorts Qt installations are supported;
include the Multimedia module for the Qt major being used. For example, with
Qt 6 installed under `/opt/local/libexec/qt6`:

```sh
export PKG_CONFIG_PATH=/opt/local/libexec/qt6/lib/pkgconfig:$PKG_CONFIG_PATH
make -j4
bin/Darwin-arm64/qtalh --validate alh/test.alhConfig
```

Motif and X11 headers/libraries are discovered in standard locations, including
MacPorts, Homebrew, and XQuartz prefixes. Static Motif dependencies are linked
explicitly. Running legacy ALH requires an X server; QtALH uses native Qt windows.
The macOS build selects EPICS's `compiler/clang` and `os/Darwin` headers and
supports both static EPICS archives and shared `.dylib` libraries.

Qt 6 is preferred when its required modules are available; otherwise
Qt 5 is selected. Discovery normally uses pkg-config. On Linux, Qt 6 installations
without `.pc` files (including Ubuntu 22.04's Qt 6.2 packages) are also discovered
through `/usr/bin/qmake6`, using its header, shared-library, and build-tool paths. Set
`QMAKE6=/path/to/qmake6` for a custom installation; a `qmake6` elsewhere on `PATH`
is not used automatically. The fallback also supplies
the build flags for QtALH, its helpers, and its tests; reinstalling the same Qt
packages or changing `PKG_CONFIG_PATH` is unnecessary when `.pc` files are absent.
`QT_VERSION=5` or `6` forces the choice. When it is given on the `make` command
line and that Qt is not installed, the top-level build fails instead of skipping
QtALH. `MOC` and `RCC` can be
overridden for unusual installations and must match the selected Qt libraries.

On Linux, the build prefers `/usr/bin/pkg-config` and `/usr/bin/qmake6`.
The build stops if the Qt modules found through `PKG_CONFIG_PATH` come from
more than one installation.
This also applies inside `rhel8-shell`, where `/usr` refers to the container.
To select another installation, set `PKG_CONFIG` and, if needed,
`PKG_CONFIG_PATH` explicitly, for example `make -j4 PKG_CONFIG=/path/to/pkg-config`.
Run `make clean` before switching between host and container builds or Qt
installations, then rebuild in the selected shell.

Standalone EPICS Base discovery prefers `/usr/local/oag/base`, followed by nearby
`epics-base` checkouts, the old extensions-relative location, and
`$HOME/epics/base` or `$HOME/epics/base-7.0`. A sibling checkout can be shared
with MEDM/QtEDM. From the qtalh repository root, clone and build Base once:

```sh
git clone --recursive -b 7.0 https://github.com/epics-base/epics-base.git ../epics-base
make -C ../epics-base -j4
make -j4
```

Both the root build and `make -C qtalh` automatically use that checkout.
A missing Base produces the clone instructions; an unbuilt checkout produces
instructions to build it. Base is not cloned or built automatically.
The default build prints dependency notices and installation suggestions for
missing Motif or Qt development files before starting the available variants.
Motif requires both `Xm/Xm.h` and `libXm`; if neither variant is available,
the build fails after the notices. Explicit overrides take precedence:

```sh
make -j4 EPICS_BASE=/path/to/base EPICS_HOST_ARCH=linux-x86_64
```

`EPICS_HOST_ARCH` defaults to Base's installed `lib/perl/EpicsHostArch.pl`,
with fallbacks to `src/tools/EpicsHostArch.pl` in a source checkout and
`startup/EpicsHostArch.pl` for older layouts. Detection runs once per make
process; an explicit `EPICS_HOST_ARCH` bypasses it. Static EPICS
libraries are preferred, following MEDM; shared-only installations use an
embedded library search path. `CC`, `CXX`, `CPPFLAGS`, `CFLAGS`, `CXXFLAGS`,
`LDFLAGS`, `LDLIBS`, `PKG_CONFIG`, `EPICS_COMPILER`, `RPC_CFLAGS`, and `RPC_LIBS`
can be overridden. Legacy
`MOTIF_INC`, `MOTIF_LIB`, `X11_INC`, and `X11_LIB` overrides remain available.
Run `make clean` when changing dependency locations or compiler flags.
`make distclean` also removes the six binaries copied to `bin/<OS>-<ARCH>/` (only
`qtalh.exe` on Windows); copies installed in an extensions tree are left in
place. Cleanup needs no
installed EPICS or Qt development packages. At the repository root, cleanup also
uses Python 3 to remove generated documentation; `distclean` additionally removes
`docs/site/node_modules`. Authored documentation is preserved. Use `make docs-clean`
or `make docs-distclean` to clean only the documentation.
Windows cleanup uses `python` (other platforms use `python3`); override with
`PYTHON=/path/to/python` if needed.

The historical EPICS build is available with
`make -C alh LEGACY_EPICS_BUILD=1`. The default build also supports the
extensions layout and installs both local and shared executables.
CDEV and CMLOG are outside the Qt port's scope.

## Validation

```sh
make -j4 test-qtalh              # core, offscreen UI, IOC, PVA, helper, notification, analytics
make -C qtalh test-core
make -C qtalh test-ui            # offscreen UI; native macOS child for audio
make -C qtalh test-ui-motif      # the same UI suite with the classic appearance
make -C qtalh test-ioc           # starts its own softIocPVA on loopback
make -C qtalh test-pva           # pvAccess callbacks with a test provider, no IOC
make -C qtalh test-helpers       # requires legacy binaries and local rpcbind
make -C qtalh test-visual        # requires built legacy ALH, X11, xwininfo, softIoc
```

See [CPU benchmarks](docs/qtalh-performance.md) for the current ALH comparison and
reproducible engine/UI and local IOC workloads.

IOC tests use repository-owned databases under `qtalh/tests/`, distinct CA
ports and PV prefixes, and an explicit loopback-only address list. Helper tests
use isolated System V queues, a local TCP capture server, and a temporary RPC
program registered with the local rpcbind. They do not contact production IOCs,
printers, or database services. They remove their own queues and RPC registration.
On Linux/macOS the full helper suite needs the legacy helper executables even
for a Qt-only installation; `make -C qtalh test` does not build them. See the
[test guide](qtalh/tests/README.md) for preparation and individual suites.
An unavailable prerequisite is a test failure, not a silently passing test.
The UI suite uses a bundled Ogg/Vorbis sound and tests muted playback twice.
On macOS, that case runs in a Cocoa child process because the offscreen plugin
does not drive the native media event loop reliably.

Screenshots and IOC logs are written to the selected Qt object directory's
`test-artifacts/`. The visual test captures matching Motif and Qt windows;
these are review artifacts, not an automated pixel-equivalence assertion. The
visual test also compares a short ordered alarm-log sequence against Motif.

Optional memory checks (from `qtalh/`, after building the tests):

```sh
valgrind --error-exitcode=99 --leak-check=full O.Linux-x86_64-qt5/test_core
QT_QPA_PLATFORM=offscreen valgrind --error-exitcode=99 --leak-check=full \
  O.Linux-x86_64-qt5/test_ui runtimeModels editorUndoSave copyBetweenWindows dialogs lifecycle
```

Verified build environments include Qt 5.15.3 with EPICS Base 7.0.8 on Linux
x86_64, and Qt 5.15.19 and Qt 6.11.2 with Apple Clang on macOS arm64.
On 2026-10-15, before pvAccess support was added, the Qt 6 core, UI, IOC, and
helper suites passed on macOS, including Ogg alarm playback, and the Qt 5 core
and UI regression tests also passed. No macOS pvAccess build or test results are
recorded; see the [test guide](qtalh/tests/README.md) for dated platform results.
See [the compatibility inventory](docs/qtalh-compatibility.md) for implemented
features, evidence, protocol details, and outstanding parity validation.

## Architecture and compatibility

`qtalh/core/` owns configuration and alarm state. It has no widget or Channel
Access dependency; `PvService` and clock/log/command callbacks allow deterministic
tests. `qtalh/services/` implements Channel Access, pvAccess (for `pva://`
names), logging, locking and helper protocols. `qtalh/ui/` contains item models, delegates, windows and dialogs.
Channel Access uses a shared non-preemptive context, socket notifiers and a
100 ms fallback poll, with serialized callbacks and explicit subscription cleanup.

Existing `.alhConfig` files are supported. Saves use the legacy textual syntax.
The configuration editor preserves comments, formatting and INCLUDE lines,
rewriting only changed lines; runtime Save As expands includes into one file.
Open/insert failures leave the current document intact. `ALARMHANDLER` and `ALHMAINFONT`
are supported. `-S` is passive mode; `-D` disables file logging and does **not**
prevent CA writes. Unsupported Xt resource overrides produce a diagnostic.
QtALH rejects the whole file for lines that ALH skips with an input error or
silently tolerates, so check existing files with `--validate`
([details](docs/qtalh-compatibility.md#configuration-errors-and-migration)).

The editor's **File → Activate ALH** opens a runtime copy of the current edits.
Properties and action dialogs follow the selected group/channel. Properties
Apply keeps the dialog open; Cancel restores the applied values. Historical
alarm and operator-log browsers search current and dated files by time and text,
with cancellable background searches and explicit result-limit messages.
Use `-debug` for timestamped diagnostics on stderr.

The helper command lines retain the original positional arguments:

```text
qtalh_printer TCPName TCPport Key ColorModel
qtalh_DB      TCPName TCPport Key
```

For `qtalh_DB`, the historically named `TCPport` argument is the **RPC program
number**, not a TCP port. Version and procedure are both 1. Printer color modes
are `bw`, `bw_bold`, `oki_bold`, and `hp_color`. Queue keys match `qtalh -P` and
`qtalh -O`. Mixed legacy/Qt helpers use the same native System V queue format.
On macOS the database helpers use TCP with the system Sun RPC implementation;
Linux retains TI-RPC's `netpath` transport selection.
Qt senders reject messages exceeding the legacy receive-buffer capacity
(242 text bytes on 64-bit Linux), reporting the failure rather than overflowing.

## Authors and acknowledgements

**Robert Soliday** develops and maintains the QtALH port. QtALH builds on the
work of the original ALH authors and the SNS and PSI contributors. See
[AUTHORS.md](AUTHORS.md) for the complete credits and contribution roles.

The original license is in [LICENSE](LICENSE). The Qt files are modified works
based on the original ALH parsing, alarm algorithms, workflows and protocols;
source comments and the inventory identify their provenance.

Builds always retain repository-local executables in `bin/<OS>-<architecture>/`,
including when using the extensions configuration. The shared destination uses
`INSTALL_LOCATION_EXTENSIONS` when set, otherwise `INSTALL_LOCATION`.

### Makefile organization

The top-level `Makefile` dispatches application, test, and documentation builds.
`Makefile.rules` provides platform settings and EPICS, Motif, and Qt discovery.
`Makefile.build` supplies common compilation, installation, and cleanup recipes.
Each application has one `Makefile` containing its sources, link recipes, and
application-specific tests, with Windows and Unix branches where needed.

The shared `Makefile.build` is kept identical to MEDM’s. Both projects use
the same platform and extensions-installation setup in `Makefile.rules`.
QtALH uses `PROD`, `FULLPROD`, `OBJEXT`, `CCC`, and `CCFLAGS` for the common
build recipes. `EPICS_BASE_LIB_DIR` selects Base libraries; `EPICS_LIB_DIR`
is the extensions library installation directory.
