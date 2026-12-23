# QtALH user guide

QtALH monitors EPICS Channel Access and pvAccess alarm records and edits legacy
`.alhConfig` files. See the [README](../README.md#build-and-run) for installation and the
[compatibility inventory](qtalh-compatibility.md) for implementation evidence
and differences from Motif ALH. This guide describes the Qt executable;
[the original manual](../alh/documentation/ALH.html) describes legacy ALH.

## First run

Run commands from the repository root after building. The examples use Linux
x86-64; substitute `bin/Darwin-arm64/qtalh` on Apple Silicon or
`bin/Windows-x86_64/qtalh.exe` on Windows.

```sh
bin/Linux-x86_64/qtalh --help
bin/Linux-x86_64/qtalh --version
bin/Linux-x86_64/qtalh --validate examples/minimal.alhConfig
bin/Linux-x86_64/qtalh -c examples/minimal.alhConfig
```

The [starter configuration](../examples/minimal.alhConfig) contains two
placeholder PV names. Use the editor's Properties dialog to replace them with
records from your IOC, then Save As to a new configuration. `qtalh -c` starts
an empty editor. Editing does not start alarm monitoring. File → Activate ALH
opens a separate runtime copy of the current edits; an unnamed document must
first be saved. Later runtime reloads read that saved file.

For a runtime preview:

```sh
bin/Linux-x86_64/qtalh -S -D -s -mainwindow examples/minimal.alhConfig
```

This connects to the configured PV names using your EPICS CA environment, or
the PVA environment for `pva://` names (see pvAccess channels under
configuration format).
Unresolved names display ERROR. `--validate` checks parsing only, with no GUI
or PV connections; it does not check PV existence, access rights, audio, or log
permissions. Help, version, and successful validation exit with status 0;
option/configuration errors print to stderr and exit with status 1.

**Help → Help Topics** (F1) opens a reusable, modeless guide inside QtALH.
Choose a topic in the grouped sidebar or scroll through the formatted text;
the sidebar follows the section in view. The guide is bundled with the
application and works offline. Dialog **Help** buttons and F1 open the relevant
section. **Help → Keyboard Shortcuts** opens the shortcut reference.

Use **Find in help** (Ctrl+F, or Command+F on macOS) to highlight every match.
Enter or F3 advances, Shift+Enter or Shift+F3 goes back, and the search wraps at
both ends. The counter identifies the current match or reports **No matches**.
Clear the field to remove highlights. **Close** or Esc hides the guide; reopening
it retains the window size and search. **Online manual** opens the full website.
**About QtALH** includes credits, the Qt version, and an **Open help** button.
Robert Soliday's email link opens your mail application. The animated Beeper
robot watches a miniature alarm panel; click it (or focus it and press Space)
to ring its bell, acknowledge an alarm drill, and celebrate the all-clear.

Without `-mainwindow`, runtime starts with a compact facility button. Click it
to open the main tree and group contents. Closing the main runtime window hides
it while monitoring continues, and so does **File → Close**. Closing the compact
window or using **File → Exit** asks for confirmation before stopping that runtime.
With `-mainwindow`, closing the main window asks as well. The compact
window comes to the front with every alarm beep; silencing the alarm stops this.
On Windows it rises above other windows but stays behind the one you are working
in, because Windows does not let a background program cover that window.
Its title begins with the facility name, to tell several systems apart in a task
bar. Logging out of the desktop ends QtALH without a question, except that an
editor with unsaved changes asks whether to save them.

When rows showing an active or unacknowledged alarm are scrolled out of either
pane, a bar along the bottom of that pane shows **▲** with their count and highest
severity for rows above, and **▼** for rows below. Click either to scroll the
nearest such row into view. Shelved channels, rows removed by the display filter,
and rows inside collapsed groups are not counted; a collapsed group's own row
still is.

### Selection and alarm silence

Changing the display filter preserves the selected alarm when it remains visible.
If filtering removes it, the selection clears, selection dialogs close, and
selection-dependent actions stay disabled until you select another visible row.
This also applies when an alarm clears while a filter is active.

**Action → NoAck for One Hour…** (Ctrl+N) opens the Modify NoAck Mask dialog, as in ALH.
It names the selected group or channel and, for a group, shows how many channels
are affected. Turning on **NoAck For One Hour** removes the acknowledgement
requirement from the selected channel, or from every channel in the selected
group, and starts a one-hour timer. Automatic forces and resets leave this
suspension in effect. When the timer ends, each channel returns to the NoAck bit
from the combined mask at the last automatic action, or its configured
setting if no rule acted. A manual NoAck change on one channel takes it out of the group timer.
Other mask changes remain. In global active mode (`-global` without `-S`),
removing NoAck from an enabled channel also acknowledges an alarm that cleared
meanwhile. QtALH writes the IOC ACKS and any `$ACKPV`. The toggle applies at once, and the dialog
follows the selection. The runtime starts with the facility selected, so
turning the toggle on before you select another row affects every channel.
The mask summary shows `H` while the timer runs; clear the toggle, or restore
the NoAck row in **View → Runtime Overrides…**, to end the timer early.

Changing **Setup → Silence Time Interval** to a different duration ends any
active timed silence, matching ALH. Enable the silence checkbox again to start
that duration. Choosing the same interval leaves the countdown unchanged.
While timed silence or Silence Forever is on, the status area at the bottom of the main window
turns blue, as in ALH. Without `-maskcolor` the alarm panes turn blue too; with
it, blue is reserved for masks that silence alarms and the panes keep their
color.
The **Silence Forever: On** label also has an amber background. The facility's
**ALH Beep Severity** label has an amber background whenever its threshold differs
from MINOR, and an amber **Display Filter** label identifies either alarm-only
filter. These indications apply in every appearance.
Timed silence, Silence Current, Silence Forever, interval changes, and timed
silence expiry are recorded in the operation log when file logging is enabled.

### Beep severity

**Action → Beep Severity…** (Ctrl+B) sets the lowest unacknowledged severity
that can sound for the selected group or channel. The change applies as soon
as you choose a severity. **Setup → ALH Beep Severity…** sets the facility-wide
threshold. Both thresholds and the silence settings affect whether an alarm
sounds; changing the threshold does not acknowledge an alarm. Runtime changes
do not modify the configuration file, but runtime **File → Save As…** writes the
current thresholds. **View → Runtime Overrides…** lists and restores them.
With operation logging enabled, QtALH records changes to the facility threshold,
including a restore. Audible alarms repeat at two-second intervals. A custom
sound finishes before it repeats and stops immediately when no alarm is audible.
**Setup → Test Beep Sound** plays the sound once, whatever the silence settings.

### Preview guidance and commands

Hover over a **G** button to read the configured guidance text. A configured URL
or filename is also shown, without fetching its content. Click G or use Ctrl+G
to open the guidance. Hover over **P** to preview the command that clicking it
will launch; menus list each action and command, with `MASTER_ONLY` restrictions
identified. Previews show the effective `qtedm` command when `medm` is
substituted. Hovering never opens guidance or executes commands.
These tooltips work with both the modern and Motif appearances.

## Timed shelving

Shelving is hidden unless QtALH starts with `USE_SHELVING=1` in its environment;
otherwise the commands below are absent from the menus. Select a channel or group and choose **Action → Shelve Alarms…**, or right-click
it and choose **Shelve this channel…** or **Shelve this group…**. Choose 15 or
30 minutes, 1, 4, or 8 hours, or **Custom minutes**, **Custom hours**, or
**Custom days** and enter a whole number in that unit, up to 365 days (525,600
minutes). The default is one hour. Enter your **Username** (1–120 characters,
without spaces or control characters) and a single-line **Reason** (1–240
characters). Both are required; QtALH does not authenticate the username. The
timer starts when you click **Shelve**. A group operation shelves its currently
unshelved channels and retains existing shelves' deadlines and reasons. The
dialog keeps its displayed target even if you select another row in the main
window.

Shelving affects **only this runtime's display, sound, and personal
notifications**, including when running in global or passive mode. Shelved
channels do not contribute to active or unacknowledged alarm counts and are
excluded from those display filters. Unfiltered views mark them **[Shelved]**.
Shelving cancels the channels' pending notification stages and retries without
resolution messages; unshelving or expiry starts a fresh initial delay.
Monitoring, count filtering, alarm logging, command hooks, and severity-output
PVs continue normally. Other ALH or QtALH runtimes are unaffected. Shelving
never acknowledges an alarm or changes its mask, ACKS, or ACKT.

Click **Shelved: N**, or choose **View → Shelved Alarms…**, to see full channel
paths, underlying severity and outstanding acknowledgements, expiration in local
time, remaining duration, reasons, and usernames. **Unshelve Selected** restores
selected channels immediately. **Change Shelf…** replaces one channel's deadline
and reason; enter your username again, because the previous operator's name is
not prefilled. **Action → Unshelve Alarms** clears all shelves beneath the
selected group, including shelves originally applied individually. Unshelve a
channel before acknowledging it; bulk acknowledgement skips shelved channels.

At expiry, current alarm presentation returns automatically. Outstanding
unacknowledged alarms can sound again, subject to beep thresholds, Silence
Forever, and timed silence. An outstanding alarm that can sound ends Silence
Current, as a new alarm does; early unshelving has the same effect. A latched
transient can reappear even if the PV recovered while shelved. Explicit mask
changes and acknowledgement by other clients still apply.
If Disable or Cancel remains set, expiry does not override it. Shelving is
therefore different from **NoAck for One Hour**, which changes acknowledgement
behavior, and **silencing**, which affects sound without removing alarm counts.

Shelves survive successful configuration reloads in the same runtime, retaining
their deadlines and reasons. Matching uses the full hierarchy, not PV names or
row positions alone. Removed, renamed, moved, or ambiguous channels lose their
shelves with an operator-log explanation. Newly added channels start unshelved.
Failed reloads leave shelving unchanged. Local latches for matched shelved
channels survive reload; global acknowledgements are reconciled with fresh IOC
updates.

Shelves are not saved in `.alhConfig` or shared with another runtime. Runtime
Save As leaves existing shelves intact but does not export them. Stopping the
runtime clears them; hiding the main window while its compact window remains
open does not. Deadlines follow the system wall clock, expire on the next engine
tick, and are checked after system suspend. Operator logs record shelving,
changes, early unshelving, expiry, and reload-related removal, unless logging is
disabled.

## Command-line reference

Syntax: `qtalh [OPTIONS] [configfile]`. One configuration is supported per
invocation; the UI can open additional windows. A missing runtime filename
means `ALH-default.alhConfig`. If it does not exist, interactive startup opens
a file chooser. The headless validator instead reports the missing file.
Configuration filenames and `-a`/`-o` arguments beginning with `./` or `../`
resolve against the working directory, overriding `-f`, `-l`, and `ALARMHANDLER`.
Absolute paths also override those directories; bare filenames use them.
INCLUDE paths retain their separate configuration-directory rule.

| Option | Meaning and default |
| --- | --- |
| `-c` | Configuration editor; otherwise runtime monitoring. |
| `-global` | Use IOC ACKS/ACKT fields for global acknowledgement. Default: local acknowledgement. |
| `-S` | Passive mode suppresses CA and pvAccess writes, operator acknowledgement and automatic severity and status commands. |
| `-caputackt` | In global active mode, write each record's configured transient acknowledgement (ACKT) setting once, when a configured channel first becomes writable after startup or reload. This includes an IOC that connects, or grants write access, later. Force PVs can also write ACKT without it; see `$FORCEPV`. |
| `-D` | Disable alarm and operation **file** logging. Does not disable CA writes or configured helper queues. |
| `-s` | Start with Silence Forever enabled, so the status area (and, without `-maskcolor`, the alarm panes) starts blue; it can be changed in Setup. |
| `-p file` | Play a local audio file instead of the system beep. Formats depend on the installed Qt Multimedia backend; the suite exercises Ogg/Vorbis. The file is played by a second process, listed as `qtalh --alarm-sound file`, so that a stuck sound server cannot stop the alarm handler. The system beep is used whenever that process cannot play. |
| `-f dir` | Configuration and INCLUDE directory. Default: `ALARMHANDLER`, or the working directory (`.`). |
| `-l dir` | Log directory. Default: the configuration directory. Create it before starting. |
| `-a file` | Alarm filename, relative to the log directory unless absolute or explicitly prefixed with `./` or `../`. Default: `ALH-default.alhAlarm`. |
| `-o file` | Operation filename, relative to the log directory unless absolute or explicitly prefixed with `./` or `../`. Default: `ALH-default.alhOpmod`. |
| `-m count` | Alarm retention in records; default 2000, or unlimited with `-L`. An explicit `-m` overrides either default; `0` means unlimited. Does not bound the operation log. Without `-T` or `-L`, startup empties an existing alarm file, as in ALH. |
| `-T` | Append `.yyyy-MM-dd` to each log filename, using local dates. The alarm record limit still applies, including to an existing file for the current day: at the first alarm, a file holding more records than the limit keeps only its newest records, while ALH appends to it. Use `-m 0` to keep every record. |
| `-xml` | Write legacy XML-like entry records; these are not a complete XML document. |
| `-L` | Coordinate master/slave alarm logging with a lock. Alarm retention defaults to unlimited unless `-m` is supplied. |
| `-Lfile basename` | Override the lock basename; requires `-L` to enable locking. Default: resolved configuration filename. |
| `-B` | Enable file-based message, reload, and temporary stop-logging broadcasts. |
| `-P key` | Send alarm records to a printer System V queue; positive decimal integer, Linux/macOS only. Unlike ALH, `-L` is not required; without it every instance sends its alarm records. |
| `-O key` | Send database records to a System V queue; positive decimal integer, Linux/macOS only. Unlike ALH, `-L` is not required; without it every instance sends its alarm records. |
| `-filter no\|active\|unack` | Initial display filter; default `no`. Active includes active or unacknowledged alarms. Filtering does not stop monitoring. |
| `-mainwindow` | Open the main runtime window at startup. |
| `-maskcolor` | Show masks with Cancel, Disable or NoAck set in blue; timed silence and Silence Forever then color only the status area. |
| `-noerrorpopup` | Suppress error message boxes while running (they do not block other windows); errors still appear in the window message area, Qt diagnostic output, and operation log when logging is enabled. |
| `-notifications` | Start with notifications enabled: this configuration's saved subscriptions and those declared in the configuration file. Without it, every runtime starts with notifications paused. |
| `-desc_field` | Subscribe to each channel record's `.DESC` field for descriptions. |
| `-debug` | Timestamped startup, alarm, CA, command, logging, and broadcast diagnostics on stderr. Default: off. |
| `-display display`, `--display display` | Set `DISPLAY` before opening the GUI (for X11). |
| `-geometry geometry` | Initial geometry of the compact runtime window, or the main window with `-mainwindow` or `-c`. Accepts dimensions and/or position, such as `1000x600+20+20` or `-20-20`; negative offsets measure from the available screen’s right/bottom edges. |
| `-fn font`, `-font font` | Runtime button font; defaults to `ALHMAINFONT` when set. XLFD fonts are approximated. |
| `-platform platform` | Qt platform selection, for example `offscreen` or `xcb`. |
| `-style name`, `-style=name` | Appearance: `modern` (default), `motif` (classic ALH look), `fusion`, or an installed Qt Widgets style. Names are case-insensitive; the last occurrence wins. |
| `-help`, `--help`, `-h` | Print help without opening a display. |
| `-version`, `--version`, `-v` | Print the QtALH version, the ALH version it is based on, and the Qt and EPICS versions without opening a display. |
| `--validate` | Parse the configuration and includes, report group/channel counts, then exit. |
| `--to-phoebus out.xml` | Convert the configuration to Phoebus alarm XML, report unconverted settings, then exit. |
| `--from-phoebus out.alhConfig` | Convert the Phoebus XML file given as the configuration argument to an ALH configuration, then exit. |
| `--` | End options before the configuration filename. |

Local mode keeps acknowledgements in this runtime. Global active mode can write
ACKS/ACKT and configured acknowledgement, severity, and heartbeat PVs. Passive
mode still monitors alarms and can log them. It suppresses $SEVRCOMMAND and
$STATCOMMAND, including group commands and commands triggered by enabling a
channel. Disabling logging or sound alone leaves those commands enabled.

For a parallel comparison, use separate logs and leave notifications, printer
and database queues, broadcasts and master locking off. Avoid manually starting
related processes. These functions remain independent of passive mode.

On Linux with Qt 5, a sound player that stalls during startup gets one retry
with a private GStreamer registry for common audio formats. An explicitly
configured plugin list takes precedence. Test the selected file and the system
bell on each console.

EPICS Base reads the standard `EPICS_CA_*` environment variables.
`QT_QPA_PLATFORM` selects Qt's display backend; `QT_PLUGIN_PATH` can locate
plugins from a separate SDK. QtALH draws nothing with OpenGL and tells Qt's X11
plugin not to load it, unless `QT_XCB_GL_INTEGRATION` is already set. Programs
started by QtALH do not inherit that choice. On Windows, `COMSPEC` selects the command shell
(default `cmd.exe`). Sound paths and an explicit relative `-Lfile` basename
resolve from the process working directory, rather than `-f` or `-l`.
Unknown switches and arbitrary Xt resource overrides are errors. CDEV and
CMLOG extensions are not supported by QtALH; the legacy `-aCM` and `-oCM`
CMLOG switches are rejected. A path may follow `-a`, `-o`,
`-f`, `-l` or `-p` without a space when it starts with `/` or `.`, as in
`-p/usr/share/sounds/freedesktop/stereo/bell.oga`; ALH rejects that form.
If the configuration file does not exist, QtALH prints the path it looked
for and opens a file selection box, preselecting a file whose name differs
only in case.

### Operator tools

The runtime's **View** menu adds tools that ALH does not have; they work in
every appearance:

- **Active Alarms…** (Ctrl+L): a sortable, filterable table of every channel in
  alarm or awaiting acknowledgement, with Acknowledge, Guidance, Details and
  Show in Tree.
- **Find Alarm…** (Ctrl+F, also in the editor): search names, aliases, PVs and
  paths, and select the match in the tree.
- **Alarm Details…** (Ctrl+D): live state, configured versus runtime settings,
  an explanation of why the channel alarms, and the record's alarm limits read
  from the IOC.
- **Runtime Overrides…**: masks, beep severities, Force PVs, NoAck timers and
  shelves that differ from the configuration, with Restore Selected. Restoring
  a mask, NoAck timer or Force PV acts like the matching Action command, so in
  global active mode it can write ACKT, ACKS, `$ACKPV` and `$SEVRPV`. Restoring
  a mask set by an active Force PV overrides it until the next applicable
  force or reset.
  Failed `$ACKPV` submissions also appear here. **Retry ACKPV** submits one
  failed action per selected row without repeating ACKS; retries are explicit.
- **Alarm Summary Panel…**: a tile per top-level group with alarm counts.

`--to-phoebus`/`--from-phoebus` convert to and from the Phoebus alarm-server
format. **File → Import/Export Phoebus XML…** do the same in the application
when `QTALH_PHOEBUS_MENU` is set (to a value other than empty or `0`); they
are hidden from operator menus otherwise. See
[Active alarms, search & details](site/operate/alarm-tools.md) and
[Phoebus XML import & export](site/configure/phoebus.md).
Phoebus XML imports, including their XInclude files, share a 32 MiB input limit.
Exports that would exceed 32 MiB fail without replacing the destination file.

Other menu commands follow ALH. **View → Configuration File** shows the running
configuration as read-only text with Find, including source comments and blank
lines; runtime changes appear in place. Log files are chosen at startup with
`-a` and `-o`; QtALH omits ALH's Setup commands for changing them while running
(see [Read alarm logs](site/operate/logs.md#choose-log-files)). The editor's
**File → Report…**, **File → Print…**, **File → Close All**, and
**Insert → Configuration File…** are described in
[Create & edit a configuration](site/configure/editor.md#reports-printing-and-inserting-files).

### Choosing an appearance

QtALH starts with its modern appearance. It keeps ALH's two alarm panes, row
layout, menus, keyboard shortcuts, alarm colors and letters, mask and count
notation, and the actions of every dialog it provides, with a cleaner presentation:
flat severity chips, a tinted selection, a frameless status area, an
expandable alarm legend, tabbed Properties, a state-showing Modify Mask
Settings dialog, a tabular Current Alarm History, and a shared find bar in log and
configuration text viewers. Guidance omits search and sizes to its content within
the available screen. The palette follows a dark desktop. Modeless dismiss buttons are
labeled Close; Apply, Cancel, and Reset retain their behavior.

Use `qtalh -style motif -mainwindow facility.alhConfig` (or `qtalh -c -style motif
facility.alhConfig` for the editor) to retain the original Motif-influenced
appearance. `-style fusion` or another installed Qt Widgets style applies that
style's controls and the desktop palette to the modern layouts. Selection
applies to this process, including runtime windows opened from the editor; it
is not saved in the alarm configuration or user preferences.

Other styles depend on the Qt installation and operating system. Unknown names
produce an error listing available styles before any PV connections are made.
Help, version, and configuration validation do not require a display and do not
check style availability. `QT_STYLE_OVERRIDE` does not change the appearance.
`-fn`/`-font` and `ALHMAINFONT` continue to affect only the compact runtime
button.

Outside Motif mode, fonts default to one point smaller than the system font sizes (with a
minimum of 6 points). An explicitly configured runtime-button font keeps its
requested size. **Ctrl+-** decreases the font size,
**Ctrl++** (or **Ctrl+=**) increases it, and **Ctrl+0** restores the startup size.
Use **Command** instead of Ctrl on macOS. Each press changes the size by one
point, with a UI range of 6–72 points. Changes apply throughout the process,
including open dialogs and newly opened windows; monospace text and custom
runtime-button fonts retain their families. Font sizes are not saved between
launches. Bare `+` and `-` continue to expand and collapse the alarm tree.
These font shortcuts are disabled in Motif mode.

![Modern runtime main window](site/public/images/modern-main.png)

See [appearance details and screenshots](qtalh-appearance.md) for the dialog
layouts and legacy comparison.

## Configuration format

Declarations and directive names are case-sensitive. Blank lines and lines
starting with `#` are ignored. Names and declaration filenames are whitespace
separated tokens; quoting does not allow spaces in those fields. Directive
text such as aliases, commands, and guidance can contain spaces.

```text
GROUP NULL Facility
GROUP Facility Vacuum
CHANNEL Vacuum example:pressure -----
$ALIAS Vacuum pressure
$BEEPSEVR MAJOR
$GUIDANCE
Check the vacuum controller before acknowledging this alarm.
$END
```

Exactly one root group is required. A parent must be the current group or one
of its ancestors (for a channel, lookup starts at its parent), so arrange the
file in tree order. A group cannot be named `NULL`. As in ALH, a group may repeat
an ancestor's name; parent names refer to the nearest matching ancestor.
Editor changes and saves that would reload the hierarchy differently are
rejected with the group to rename. Repeated group names in separate branches
are allowed. Group nesting is limited to 50 levels.

`CHANNEL parent pv [mask]` defaults to `-----`. Masks are sets of uppercase
letters and save in canonical `CDATL` positions; short/reordered forms such as
`D` and `DA` are accepted. As in ALH, other characters, including lowercase
letters, are ignored and `--validate` does not report them: `DISABLED` sets `D`,
`A`, and `L`, and `cd` sets nothing.

| Letter | Setting |
| --- | --- |
| `C` | Cancel: stop the channel's alarm subscription. |
| `D` | Disable: exclude the alarm from active group severity, history, commands, and audible indication; monitoring continues unless also cancelled. |
| `A` | NoAck: exclude the channel from acknowledgement requirements. |
| `T` | NoAckT: do not retain cleared transient alarms for acknowledgement. In global mode this corresponds to IOC ACKT being zero. |
| `L` | NoLog: suppress this channel's alarm records. |

Disable alone does not suppress alarm-file records; use NoLog for that. Timed
NoAck is an operator setting and displays `H` in the mask summary.
In local mode, enabling NoAckT does not clear a transient already latched for
acknowledgement. It remains until acknowledged or until a later alarm
transition, which the new NoAckT setting governs, replaces it.

In global active mode, when Disable or NoAck is removed and the channel is left
neither disabled nor cancelled, an alarm that has already cleared but is still
unacknowledged is acknowledged automatically, as in ALH. This writes the IOC
ACKS and any `$ACKPV`, as operator acknowledgement does. It also happens with
nobody choosing Acknowledge: when NoAck for One Hour expires, when a Force PV
force or reset removes the setting, and on Runtime Overrides **Restore Selected**.

`INCLUDE parent filename` attaches another file beneath the named parent.
Every relative include, including nested includes, resolves against `-f` or
`ALARMHANDLER` (default `.`), not the containing include's directory. For example,
use `qtalh -f /path/to/configs main.alhConfig`. Absolute paths are accepted.
Within an included file, each `GROUP NULL` attaches beneath the current group,
matching ALH; after a channel, that means its parent group. Include cycles and
excessive nesting are errors, as are read errors in the configuration or an
include. An include must be a regular file or a symbolic link to one.
A device, FIFO, socket, or directory is rejected with
`Include is not a regular file` before it is opened, so it cannot stall or
exhaust memory at startup or reload. The top-level configuration may still be
a pipe, such as `qtalh <(generator)`. The C++ `loadConfig` API uses
the top-level file's directory when no configuration directory is supplied.
The configuration and all files read through `INCLUDE` share a 32 MiB input
limit. QtALH rejects a larger input, including one supplied through a pipe.
Save checks the encoded output against the same limit before replacing a file.

Configuration files are read in the locale encoding (normally UTF-8, and always
UTF-8 on Windows, whatever the system code page). A file,
or an included file, that is not valid in that encoding is read as ISO-8859-1
instead, so legacy Latin-1 names, aliases, guidance, and command text display
correctly rather than as U+FFFD replacement characters. Such a configuration
is saved in ISO-8859-1 again, byte for byte when unchanged; if edits add
characters that ISO-8859-1 cannot represent, it is saved in the locale encoding.
A save that writes the INCLUDE files into one file uses ISO-8859-1 for the
whole file when any included file was ISO-8859-1 and it can represent every
character.
As in ALH, a NUL byte ends the text of its line; the following lines still load.

Directives normally apply to the preceding group/channel. A file, including an
included file, must declare a GROUP, CHANNEL or INCLUDE before any other
directive; only `$BEEPSEVERITY` and `$HEARTBEATPV` may come first. ALH ignores
such early directives with an input error; QtALH rejects the configuration
rather than applying them to the INCLUDE's parent group.

| Directive | Arguments and behavior |
| --- | --- |
| `$ALIAS` | Display label text; the underlying PV/group name is unchanged. Without text, the name is shown and loading and `--validate` warn. |
| `$GUIDANCE` | URL or filename, opened externally. Relative guidance files resolve from the document directory. With no inline value, read text through `$END` into a guidance dialog; a text line may not begin with `$`. Multiple inline blocks on a node are combined in order. |
| `$COMMAND` | Related command, or `label ! command ! label ! command` menu pairs. `medm` at the start of a command, or after an unquoted `;`, `&` or `\|` (including a quoted or absolute executable path), silently launches `qtedm` from `PATH` instead, preserving arguments. Configuration text is unchanged. This substitution also applies to severity/status commands. |
| `$BEEPSEVERITY` | Facility beep threshold (default MINOR); may occur before the root. |
| `$BEEPSEVR` | Threshold for the current node; ancestor thresholds also apply. The last directive on a node wins. |
| `$HEARTBEATPV` | `pv [interval_seconds [short_integer_value]]`; defaults 1 second and value 1. The first heartbeat in the facility, including includes, wins. Writes require global active mode. |
| `$ACKPV` | `pv short_integer_value`; channel only. Written in global active mode whenever QtALH acknowledges the channel's alarm: on operator acknowledgement, and on the automatic acknowledgement of a cleared transient when Disable or NoAck is removed (see the mask notes above), including NoAck expiry and Force PV resets. An operator can also resubmit a previously refused value with Runtime Overrides **Retry ACKPV**; that retry is not an acknowledgement and does not check the channel's current alarm state. |
| `$SEVRPV` | Output PV for the node's severity (0–4); disabled channels publish -1. Writes require global active mode. `-` leaves the output unset; the first real PV replaces earlier `-` placeholders and takes precedence over later directives. |
| `$FORCEPV` | `pv mask [force_value [reset_value]]`; default force 1, reset 0. A force adds this rule's mask to the active masks on each affected channel. A reset releases only this rule. `NE` or a reset equal to force resets on leaving the force value. Group rules apply to descendant channels. The first value counts as a change, including a reset at startup. In global active mode, a force or reset writes the resulting `T` bit to the IOC's ACKT, even without `-caputackt`: when it differs from the current ACKT, and always before that ACKT has been read. Removing Disable or NoAck can also acknowledge cleared transients (ACKS and `$ACKPV`). |
| `$FORCEPV_CALC` | EPICS CALC expression required when the FORCEPV name is `CALC`. |
| `$FORCEPV_CALC_A` through `$FORCEPV_CALC_L` | Numeric constants or PV inputs for CALC, twelve as in EPICS. Legacy ALH reads only A through F, and its calculation reads undefined values for G through L, so loading and `--validate` warn when G through L are used. An input is a constant only when the whole token is a number (`0`, `-2`, `2e0`); other tokens, including names beginning with a digit such as `1ID:gate`, are PVs. ALH used a token's leading number instead (see the [compatibility inventory](qtalh-compatibility.md)). Unspecified inputs default to zero; all named PV inputs must become available before evaluation. |
| `$SEVRCOMMAND` | `UP_severity command` or `DOWN_severity command`, matching direction and destination severity; `ANY` matches any change in that direction, `UP_ALARM` matches leaving NO_ALARM. QtALH warns on load and during `--validate` that `DOWN_ALARM` never runs. Use `DOWN_NO_ALARM` when an alarm clears or `DOWN_ANY` for any decrease. Channel startup is evaluated from ERROR, matching ALH. Repeat to add commands. |
| `$STATCOMMAND` | `status command`; channel only, runs when entering that status. Repeat to add commands. Status names follow EPICS alarm names and the additional connection/access states in `qtalh/core/model.cc`. |
| `$ALARMCOUNTFILTER` | `count seconds`; channel only. Omitted count and seconds each default to 1. Legacy alarm count/time filtering: count -1 delays alarm onset, 0 also holds clearing transitions, positive counts track repeated alarm edges within the interval, in whole clock seconds as in ALH. Zero seconds disables filtering. Accepted count range: -1 through 1,000,000; seconds must be a nonnegative integer. |
| `$NOTIFY_EMAIL` | `name recipient[,recipient...] [from=address] [program=path]`; a notification destination for the whole file. Without `from=` the sender is `qtalh@` and the host name; without `program=`, the local `sendmail`. QtALH only; see [notifications](site/operate/notifications.md#define-notifications-in-the-configuration-file). |
| `$NOTIFY_WEBHOOK` | `name https-url\|env:VARIABLE [bearer=env:VARIABLE]`; a webhook destination for the whole file. QtALH only. |
| `$NOTIFY` | `severity [delay:]destination[,destination...] [delay:destination...] [pv=wildcard] [cooldown=seconds] [resolution] [name=text]`; a subscription for the node and everything beneath it. The first stage defaults to no delay; each later stage needs a delay in seconds, increasing. QtALH only. |

Before migrating a file, run `qtalh --validate`. QtALH combines the active
`$FORCEPV` masks of a channel and all its ancestor groups. If a group forces
`---T-` and a channel forces `-D---`, the result is `-D-T-` in either order.
Resetting the channel leaves `---T-`. When the last rule resets, the channel
returns to its configured mask. An active `-----` contributes no bits and
can clear a configured mask. It cannot clear another active rule's bits.

An unchanged sample does not reapply a rule. A manual override lasts until
the next applicable force or reset. Legacy ALH replaces the entire mask at
each action, so compare the effects of these overlaps before cutover.
Only the first `$FORCEPV` on the same node applies. The validator also flags
duplicates, unexpected mask or numeric fields, and zero values that can
behave differently at startup. QtALH uses numeric
zero as a constant and acts on the first calculated zero. Legacy ALH can
look for a PV named `0` or skip the first zero result.

Fixed-argument directives accept trailing comments beginning with a
whitespace-separated `#`, for example `$SEVRPV output # severity mirror`.
Hashes within PV names remain part of the name. Commands, aliases, and guidance
retain their complete text. `$FORCEPV_CALC A > 0 # beam inhibit` also accepts a
trailing comment. A valid complete CALC expression takes precedence, preserving
the `#` not-equal operator in expressions such as `A # B`. Legacy ALH reads
only the first whitespace-delimited token of `$FORCEPV_CALC`, which is `A` in
both examples, so omit spaces (for example `A#B`) in files that legacy ALH must
also read.

Force and reset values must be finite numbers; `NaN`, infinity, and numeric
overflow are rejected when loading a configuration or applying editor changes.
The reset value also accepts `NE`, which retains its existing meaning.
A Force PV whose value becomes `NaN` while running releases an `NE` mask; one that
disconnects leaves the mask unchanged.
Scalar Force PV values compare at double precision; CALC force/reset values
compare at float precision. For `NE` (or reset equal to force), Qt consistently
uses float precision to recognize the previous forced CALC value before resetting.
This intentionally fixes an ALH inconsistency that could leave a force mask applied
after a rounded match. For example, force 16777216 with CALC results
16777217 then 16777220 applies and then resets the mask.

With `-global -caputackt`, if a PV occurs more than once with different configured
T bits, ALH's startup order decides the final setting: subgroups first, then direct
channels within each group; the last occurrence in that traversal wins. Cancelled
channels participate. Qt sends the final setting once per PV when writable.

Severities are `NO_ALARM`, `MINOR`, `MAJOR`, `INVALID`, and `ERROR` (0–4).
Severity values also accept numbers and case-insensitive names; command direction
prefixes `UP_` and `DOWN_` are uppercase. Legacy ALH reads only the uppercase
names, so use them in files that ALH must also load (see the
[compatibility inventory](qtalh-compatibility.md)). Heartbeat intervals must be finite,
positive, and no greater than 2147483.647 seconds; scheduling rounds to milliseconds
with a 1 ms minimum. Event-loop delays can delay a beat; missed beats are skipped.
Heartbeat writes and the precise timer pause while the PV is disconnected or
unwritable. One diagnostic is reported per outage. The ordinary refresh checks
availability and resumes the timer within about 200 ms after CA reports recovery.
Other Channel Access writes to an unavailable PV, such as `$SEVRPV` updates on
each alarm change, also report "PV not connected or not writable" once per
outage, until the PV becomes writable or a write to it succeeds. A `pva://`
output reports it once per outage too, until the PV connects or a write to it
completes. After startup, a reload or File > Open, a `$SEVRPV` update made
before its output has connected is written when the output connects with write
access. It is reported if the output is still unconnected one second after the
last first connection of any PV, or when it connects without write access.
After an output IOC reconnects, QtALH republishes the latest requested
`$SEVRPV` value even if the input never changed. A shared output receives
the last requested value across its users. Reload and close discard stored
output values. This replay excludes acknowledgements and heartbeat writes.
A failed Channel Access alarm read displays `READ / ERROR` and marks the
observation unavailable until a fresh valid alarm sample arrives. Like a
disconnection, it is logged and runs ERROR severity commands; it also runs a
`$STATCOMMAND READ` command. ALH reported failed alarm reads but kept the
previous alarm state and ran no commands.
If connection or access loss is already known, its more specific ERROR status
is retained.
In global mode, communication failures have a separate local ERROR acknowledgement.
They remain audible and visible in the unacknowledged filter. Acknowledging that
error clears only the local E. Acknowledge the remaining IOC alarm separately.
An individual row with a blank Ack cell is skipped even in a mixed selection.
Group acknowledgement retains its separate rules for masked children.
The error latch survives recovery when transient acknowledgement is enabled, or
clears on recovery with NoAckT. An IOC acknowledgement that cannot be sent (the PV
is disconnected or not writable, or Channel Access refuses the request) is logged as
a failure and does not write ACKPV or acknowledgement-success records. QtALH does
not wait for the IOC to accept a sent ACKS write. If the IOC rejects it, for example
because the record's `DISP` field is 1 or access security changed, ACKPV is still
written and the acknowledgement is still logged, as in ALH. The alarm stays
unacknowledged, and the rejection is reported asynchronously as a "Channel
Access Exception" (see Troubleshooting). ACKPV
therefore does not confirm that the IOC accepted the acknowledgement.

If ACKS is submitted but the separate `$ACKPV` submission fails, QtALH reports
partial submission and lists the failed action in **View → Runtime Overrides…**.
After correcting the connection or write-access problem, select its row and
click **Retry ACKPV**. This submits only the captured ACKPV value, never ACKS.
The retry is not tied to the channel's current alarm: it writes the captured
value even if the alarm has since cleared, a new alarm is unacknowledged, or the
channel is Disabled or NoAck.
Repeated failures for the same channel share a row with a pending count; each
click retries one action. Recovery alone never retries an ACKPV. This applies
to operator and automatic acknowledgements. Pending actions are runtime only:
Cancel or configuration reload discards them, and passive mode prevents retry.
Only submissions that were refused can be retried; a submitted asynchronous
write with an uncertain IOC outcome is not offered for replay.

Severity and heartbeat outputs use the legacy short-integer CA type; ACKPV uses
the legacy unsigned-enum type. This also preserves integer text on string PVs.

Commands use `/bin/sh -c` on Linux/macOS and `cmd.exe /d /s /c` on Windows.
Use commands appropriate to the host. A leading `MASTER_ONLY` restricts a
command to the logging master. Stop-logging broadcasts also temporarily suppress
commands. The configuration tool connects to no PVs, so severity and status
commands never run there. As in ALH, clicking **P** in the configuration tool
runs the related-process command; hover over **P** to review imported or
untrusted commands without running them.

As in ALH, runtime **File → Open…** replaces the monitored configuration in the
same window: the previous configuration's subscriptions and
heartbeat/severity/acknowledgement outputs stop, and the operation log records
`Setup Config File`. Logs, locks and broadcast files stay those of the startup
configuration. Configuration tool **File → Open…** opens another editor window.
Open/insert failures leave the current document intact. Save replaces each file
atomically, and none when one of them cannot be written. It keeps comments,
blank lines, formatting and INCLUDE lines;
changed lines are written in standard form, and edited INCLUDE files are saved
after a confirmation that lists them (see
[Save comments and INCLUDE files](site/configure/editor.md#save-comments-and-include-files)).
Runtime Save As exports masks to one file, with INCLUDE files written into it,
without changing the original configuration's reload, lock, or broadcast
identity; editor Save As changes the document filename.

QtALH rejects the whole configuration when any line in it or its includes is
invalid. Legacy ALH logs an `Input error` for many such lines, or ignores them,
and loads the rest. A file that ALH accepts can therefore stop QtALH from
starting: it prints the first problem and exits with status 1. Reloads keep the
current configuration. Before migrating, run `qtalh --validate` on each existing
configuration, with the same `-f` directory, and repeat until it passes; each
run reports one problem. The [compatibility inventory](qtalh-compatibility.md#configuration-errors-and-migration)
lists lines that ALH tolerates.

### pvAccess channels

A PV name starting with `pva://` connects through pvAccess; every other name
uses Channel Access, so existing configurations are unchanged. The prefix
works wherever a PV is named: `CHANNEL`, `$SEVRPV`, `$ACKPV`, `$HEARTBEATPV`,
`$FORCEPV`, and CALC inputs. Configure the client with the usual
`EPICS_PVA_ADDR_LIST`, `EPICS_PVA_AUTO_ADDR_LIST`, and related variables.

```text
CHANNEL Vacuum pva://example:pressure
$SEVRPV pva://example:vacuumSeverity
```

An alarm channel reads `value` and `alarm` from a normative-type PV. Severity
is the PVA alarm severity. The status is the alarm condition named in
`alarm.message`, as an IOC's PVA server (QSRV) reports it (for example `HIHI`).
Other messages map to `COMM` for PVA driver alarms, `UDF` for PVA undefined
alarms, and `SOFT` otherwise. When a record sets an alarm message (`AMSG`,
EPICS 7.0.6 and later), QSRV sends that text instead of the condition name, so
only this coarse mapping is available: for example, a failed input link
(`LINK`, `AMSG` `field INP`) shows `SOFT`, and an `mbboDirect` or `getenv`
`UDF` alarm shows `COMM`. `$STATCOMMAND` triggers and logs use the mapped
status; configure the Channel Access name when exact status names matter.
Values display with `display.precision`; enumerated values
display their state names, and writes set the enumeration index. Value text and
alarm messages longer than 4,096 characters are truncated. Descriptions
(`-desc_field`) read `pva://record.DESC`, and the alarm-limit tools read record fields
the same way, so they need an EPICS IOC behind the name.

PVA alarms carry no ACKS or ACKT, and QSRV rejects writes to those record
fields. In global mode, QtALH therefore keeps the acknowledgement state for a
`pva://` channel in the running instance. It applies the IOC's rules: an alarm
change raises the unacknowledged severity unless transient acknowledgement retains
a higher one; acknowledging clears it; and NoAckT lowers it to the current
severity. The configured `T` mask sets the initial transient setting. These
acknowledgements are not shared with other QtALH instances or Channel Access
clients, and the record's own ACKS is unchanged. Configure the bare record name
(Channel Access) where acknowledgements must be shared. PVA reports no access
rights, so `NO_READ_ACCESS` and `NO_WRITE_ACCESS` do not appear; write failures
are reported when the server rejects them. Heartbeat and output writes continue
during a rejection, but a repeated identical failure is reported once until a
write succeeds or the PV reconnects.

QtALH buffers at most 16,384 pvAccess updates (or 16 MiB) that it has not yet
processed. If that buffer overflows, for example when many `pva://` PVs update
quickly while the window is busy, QtALH reports `PVA update buffer overflow:
observations lost` and reconnects every `pva://` PV to obtain its current state.
Until each reconnects, every `pva://` channel is shown as `NOT_CONNECTED` with
severity `ERROR`, as after a disconnect: severity commands run, the change is
logged, `$SEVRPV` outputs can receive `ERROR` in global mode, and queued or
in-flight writes to `pva://` PVs are cancelled and reported. Alarm transitions
that began and ended during the gap are not observed, so they are not logged
and do not reach the acknowledgement state.

## Logging and shared operation

Create a writable log directory and select it explicitly when desired:

```sh
mkdir -p logs
bin/Linux-x86_64/qtalh -l logs -a alarm.log -o operation.log -m 2000 -L my.alhConfig
```

Replace `my.alhConfig` with your configuration. Without `-L`, alarm logs retain the
most recent 2000 records by default using a circular file. With `-L`, they append
without a record limit, matching ALH. An explicit `-m` overrides either default;
the example above opts into 2000 records. Without `-T` or `-L`, QtALH empties an
existing alarm log when it opens it at startup, as ALH does, so earlier alarm
records do not survive a restart. A log
that another window in the same process is already writing is shared, not
emptied. With `-T` or `-L`, QtALH reopens an existing alarm log without emptying
it, and new records continue the file. If a bounded log (`-T`, or `-L` with an
explicit `-m`) already holds more records than the limit, the first alarm
rewrites it with only the newest records and deletes the earlier ones; ALH
appends to these files instead. To keep every existing record, for example when
switching from ALH on a day it has already logged, copy the file first or use
`-m 0`. Records in a circular text log are padded with trailing spaces to one
width. Physical line order after wrapping is not chronological. Operation logs append without a record limit. Mask, Force PV,
and beep-severity operation texts differ from ALH's wording; the
[compatibility inventory](qtalh-compatibility.md) lists them. Their facility prefix uses the
root group's alias, or its name if no alias is set, and follows alias changes on
reload. Database headers retain the underlying facility identifier. Dated logs
route each alarm by its event's local date, so delayed alarms crossing midnight
remain searchable on their original date. Operation logs use the current date.
Earlier daily files are kept; automatic deletion is not implemented. Historical browsers search the current file and dated
siblings, sort by time, and support local From/To times and case-sensitive With
text across complete records, including legacy continuation lines. For circular logs, a checkpoint matching the complete file preserves
insertion order among equal timestamps, including when results are limited.
Without a matching checkpoint, equal timestamps retain physical file order. They report cancellation, unreadable files, and the 100,000-record/10 MiB
result limits. Live viewers and the 100-entry in-memory alarm history are separate.

Runtime errors are appended to the operation log when logging is enabled and
the destination is writable. Failure to audit an error still leaves it visible
in the message area and diagnostic output without recursively logging failures.

Startup log-open failures appear in the message area and error dialog (unless
`-noerrorpopup` is set). Failed destinations are retried on subsequent records
and every two seconds; repeated identical open errors are reported once.
Recovery preserves the other log and resumes recording new events. Events missed
while a destination was unavailable are not replayed.

**View → Alarm Log File** and **Operation Log File** show a live tail limited to
10,000 records or 2.5 MiB. They follow destination changes and the current local
date with `-T`. File reads run in the background; unchanged append-only files are
not reread in full. The alarm viewer uses a valid checkpoint to display wrapped
records in insertion order, including equal timestamps. Without a matching
checkpoint, a snapshot scans all physical slots and retains the newest timestamps
before applying the display limits. Equal timestamps retain physical order. Use
the historical browser for older records.

Bounded alarm logs keep a sibling `.qtalh-position.<identity>` file containing two
binary checkpoints. The identity suffix keeps a renamed log and its replacement
from sharing a checkpoint. A locator stored on the log preserves checkpoint lookup
across renames on filesystems supporting extended attributes or NTFS streams;
keep the checkpoint at that location. Existing `.qtalh-position` files remain
readable and are upgraded on the next write. If it is missing or does not match, recovery
uses timestamps, which cannot reliably order ties or out-of-order records.
Shell globs such as `ALH-default.alhAlarm.*` also match these binary checkpoint
files; exclude `*.qtalh-position*` when concatenating or searching logs.
Records are flushed before checkpoint updates; the two files are separate writes
and are not an atomic transaction or a per-record durable fsync. New alarms arriving
during a large recovery scan are spooled in order. If the snapshot changes or
cannot be read, recovery retries without consuming the pending alarm. An unreadable
or incomplete spool is also retained, with a diagnostic identifying its path and
first unread byte; only fully consumed spools are removed. Closing a window makes a
bounded synchronous retry; if recovery still fails, a diagnostic
identifies the retained temporary spool, the first unread byte, and its target log.
This spool requires manual recovery: from that byte, each entry is an 8-byte header
(two big-endian unsigned 32-bit values: retention limit and record byte length)
followed by the record bytes. See the
[checkpoint details](qtalh-logging-analysis.md#implemented-changes).

`-L` uses `<configuration>.LOCK` by default and checks ownership at startup and
about every 20 seconds. It selects the alarm writer; operation records remain
per-process. Multiple independent processes sharing a circular alarm file should
use the same lock basename and logging settings. `-Lfile /path/to/shared` selects
`/path/to/shared.LOCK`. On Linux/macOS, locks use the legacy POSIX format; Windows
uses native file locks without POSIX interoperability.

`-B` uses `<configuration>.MESS` and `.MESSLOCK`, independently of `-Lfile`.
Participants must use the same configuration identity and have access to those
files. Pending startup messages and reload requests are delivered after the window
installs its handlers. Messages are polled every two seconds, and senders hold delivery ownership
for 60 seconds; another send reports busy during that interval. Broadcast actions
send a message, reload the named configuration, or suppress alarm logging and
commands for 1–10 minutes. Monitoring continues. Reload preserves Silence Forever.

Reloading the same file preserves outstanding local alarms, including cleared
transients, when the complete channel path is unique before and after reload.
QtALH reports how many it could not carry forward because the path changed,
was removed, was ambiguous or now has Cancel, Disable or NoAck set. A fresh
active alarm can require acknowledgement again because it may have recurred
during the gap. Global mode uses fresh IOC observations.

**Send Message** rejects text beginning with the reserved `RELOAD_FACILITY:`
or `<number> MIN  ALH  WILL  NOT  SAVE ALARM LOG!!!!` control prefixes,
including the looser forms legacy ALH receivers also act on (for example
`+5`, a number followed by other characters, or `LOG!!!`).
Change the opening text, or use **Reload Facility** or **Stop Alarm Logging**
for those actions. Explicit controls and broadcasts from legacy ALH retain
their existing wire format. A broadcast is one line: pasted line breaks and
other control characters are sent as spaces.
Broadcasts over 64 KiB are ignored by receivers; QtALH also refuses to send
one that exceeds this limit.
As in ALH, on Linux/macOS a `-B` runtime handles SIGINT (Ctrl-C) as an Exit
without confirmation. A sender refuses, with a warning, until its message has
been delivered; send SIGINT again afterwards. Without `-B`, and for other
signals, the default action applies.
Receivers see the text, including a reload reason, in a Broadcast Message
window that stays open after the reload. A reload closes other tool and viewer
windows, such as Active Alarms, Find Alarm, Runtime Overrides, Shelved Alarms,
Current Alarm History and the log viewers; selection dialogs stay open, and an
open Alarm Summary Panel is rebuilt.
A reload that arrives while a file chooser, editor or warning opened from another
dialog is open waits until that window closes.

Linux/macOS helpers retain these positional arguments:

```text
qtalh_printer host tcp_port queue_key bw|bw_bold|oki_bold|hp_color
qtalh_DB      host rpc_program_number queue_key
```

The printer helper reports connection/write failures on stderr, retains the current
record, and retries after one second. Connections or writes with no progress time
out after ten seconds. Each outage is reported once, followed by a message when
delivery resumes.

Keys must match `-P`/`-O`. The database argument is an RPC program number,
version 1/procedure 1, rather than a TCP port. Native System V queue layout is
ABI-dependent. Mixed legacy/Qt records are limited to `250 - sizeof(long)` text
bytes (242 on 64-bit Linux); oversized queue records report errors without
preventing file logging. Windows does not build these helpers and rejects
`-P`/`-O`.

## Troubleshooting

| Symptom | Check |
| --- | --- |
| EPICS headers/libraries not found | Build Base first; set `EPICS_BASE` and `EPICS_HOST_ARCH` to that installation. See [build discovery](../README.md#linux-and-macos). |
| Qt modules or build tools missing | Install matching Widgets, Network, PrintSupport, and Multimedia development files; tests also need Qt Test. Use `QT_VERSION=5` or `6` consistently and matching `moc`/`rcc`. |
| Cannot open a display | Use the native GUI session or a working X11 display. Use `--validate` for a headless syntax check; test targets supply offscreen mode where appropriate. |
| "Alarm Handler Did Not Start" | The configuration or a command-line option is invalid, and no alarms are monitored. Correct the line or option named in the message; check a configuration with `--validate` before using it. |
| Channels show `<NO_ALARM,ERROR>` after a start or reload | These PVs have not connected yet. QtALH waits until no PV has made its first connection for one second before it reports the rest as `NOT_CONNECTED`, so that a slow start raises no false alarms. A large configuration on a slow network can take many seconds. |
| Channel remains ERROR | Verify the PV name, IOC availability, CA address environment (PVA environment for `pva://` names), and read access. `-debug -noerrorpopup` exposes connection/access diagnostics on stderr. |
| Acknowledgement or output PV does not change | Check local/global/passive mode and IOC write access. Failed acknowledgements remain visible; manual ACKT changes require an explicit retry. A refused `$ACKPV` stays pending in **View → Runtime Overrides…** until a **Retry ACKPV** submission is accepted, or Cancel or a reload discards it. |
| "Channel Access Exception" messages | Asynchronous CA errors, such as an IOC rejecting a write or a lost virtual circuit, are reported in the message area and operation log (and as a popup unless `-noerrorpopup`), as in ALH. After 25 reports one "Too many exceptions" notice is shown; later exceptions are printed only. |
| Cannot open logs or lock files | Create the parent directory and check permissions on the selected files and checkpoint sidecar. A failed log destination change preserves the current destination. `Cannot lock logging lock file` means the lock file opened but its filesystem rejected POSIX locks (for example, NFS without a lock service); the instance stays Slave, so place the `-Lfile` lock on a filesystem with lock support. |
| "Open files are near this process's limit" | On Linux and macOS, QtALH raises its soft open-file limit to the hard limit at startup and warns when 80% of it is in use (again only after use falls below 70%). Commands and notification mailers it starts keep the original limit; programs opened through the desktop, and a `caRepeater` that Channel Access starts, inherit the raised one. Ask the administrator to raise the hard limit (`ulimit -Hn`), or split a very large configuration. |
| The value of a channel is out of date | Lists and logs show the value at the last alarm change, as in ALH. **View → Alarm Details…** reads the current value. |
| Alarm records are missing after a full disk | A failed alarm log write is reported once per outage. When writing works again, the operation log states how many records were not saved. |
| Sound fails | The system beep replaces a sound that cannot be played, and the reason is reported once. **Setup → Test Beep Sound** tries it again. Check the audio path, Qt Multimedia plugins/backend, output device, Silence Forever, and beep threshold. Muted fixture playback verifies decoding, not speaker output. |
| Helper or visual tests fail | Check the [test prerequisites](../qtalh/tests/README.md); missing rpcbind, legacy executables, softIoc, or X11 are failures, not skipped coverage. |

For developer orientation, `qtalh/core/` contains parsing and alarm state,
`qtalh/services/` contains CA/PVA/logging/options/protocols, and `qtalh/ui/` contains
models, dialogs, and windows. Core depends on Qt Core and EPICS calculation
routines, but not Widgets or CA. The service interfaces and clock/command/log
callbacks support deterministic core tests. Preserve the original license and
source provenance when modifying the port.

## Personal notifications and escalation

**Setup → Notifications…** adds personal email/sendmail and generic JSON webhook
subscriptions, scope/PV matching, delayed stages, repeat suppression, optional
resolution messages, preview, explicit synthetic test submission, and delivery
activity. Each runtime starts paused; select **Enable notifications in this runtime**.
Subscriptions operate independently in local/global/passive modes and never write
alarm PVs. Shelving and Cancel/Disable/NoAck suppress notifications; silence does not.
Settings are saved atomically in the per-user Qt configuration directory, separate
from ALH files. See the [notification guide](site/operate/notifications.md) for setup,
reload behavior, delivery guarantees, retry rules, and limits.

## Session alarm analytics

**View → Alarm Analytics…** provides frequent-offender rankings, configurable
chatter detection, standing-alarm durations, confirmed acknowledgement response
times, charts, CSV export, and optional binary SDDS export. Collection starts automatically in each runtime
and remains in memory. Session summaries survive same-configuration reloads;
rolling history is bounded and reports disclose gaps and partial coverage.
See the [analytics guide](site/operate/analytics.md) for metric definitions,
suppression behavior, acknowledgement confirmation, and export details.

## SDDS alarm snapshot

When SDDS support is available, **File → Export Alarm Snapshot (SDDS)…** saves
one binary page with one row per configured channel, including channels hidden
by display filters or shelving. Rows include PV and hierarchy, value text,
description, status and severity, visible and underlying unacknowledged severity,
observation availability, configured/current masks, shelf details and times.
Duplicate PVs in different parts of the hierarchy remain separate rows.

Times are QtALH observation/processing Unix epoch seconds with exact millisecond
companions, not IOC timestamps. Unknown times are NaN with zero milliseconds.
Saving does not acknowledge alarms, change configuration or write PVs. This is a
data snapshot, not an ALH configuration or a restorable runtime checkpoint.
The command is absent in the configuration editor and in builds without SDDS.
