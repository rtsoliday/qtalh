# QtALH release notes

`qtalh --version` and Help → About report the QtALH version (`QTALH_VERSION`
in `qtalh/core/version.h`) and the Motif ALH release it is based on. Each
release is tagged `v<version>`.

## 1.2.0

Changes since 1.1.0:

- QtALH combines active Force PV mask bits from a channel and its ancestor
  groups. For example, group `---T-` and channel `-D---` produce `-D-T-`
  in either order. Resetting one rule leaves the others in effect. The
  configured mask returns when the last rule resets. Legacy ALH applied
  whichever force or reset arrived last.
- Loading and `--validate` warn about overlapping and duplicate Force PVs,
  unexpected mask and numeric fields, and startup differences from legacy
  ALH. Warnings explain misplaced masks and `NE` values and identify which
  duplicate rule takes effect. The editor preserves ignored Force PV lines
  and their comments when editing the controlling rule. QtALH continues to
  act on the first calculated zero and to interpret complete numeric inputs,
  including `0`, as constants.
- A slow start no longer raises false `NOT_CONNECTED` alarms. Missing PVs are
  reported once no other PV has connected for one second, as in ALH, instead of
  one second after each PV was requested. This also applies to reloads,
  File > Open, Force PV inputs, `$SEVRPV` outputs and `pva://` PVs.
- After an IOC reboot, a Force PV that comes back released no longer logs,
  sounds or latches the finished outage of the channels it had masked. They
  wait for their current alarms; the alarm log still records their recovery.
- Error messages no longer block the program. The main window can be opened,
  and alarms acknowledged or silenced, while a message is open.
- The compact window comes to the front with every alarm beep, as in ALH. On
  Windows it stays behind the window in use.
- An invalid configuration or command-line option at startup is shown in a
  window as well as on standard error, so a failed start from a desktop icon is
  not overlooked.
- `-p` sound files are played by a separate `qtalh --alarm-sound` process, so a
  stuck sound server can no longer freeze the alarm handler. The bell rings while
  the sound cannot be played. **Setup → Test Beep Sound** is back.
- Channel Access channels are monitored for alarm changes only, as in ALH, which
  removes most of the load on IOCs and gateways. Lists and logs show the value at
  the last alarm change; Alarm Details reads the current value.
- `$ALARMCOUNTFILTER` compares whole clock seconds, as in ALH. Some alarms that
  repeat quickly were missed.
- A Force PV whose value becomes NaN releases an `NE` mask, as in ALH.
- The live log viewer opens large and busy logs at once, and keeps following new
  records when the scroll range changes.
- On Windows, opening the live log viewer could use several gigabytes of memory
  and end the program. This affected 1.1.0 built with Qt 6.9 or later.
- On Windows, configurations and logs are UTF-8 whatever the system code page, as
  on Linux and macOS, so names such as `café` are shown correctly. Text in the
  system code page is read as ISO-8859-1 in a configuration, and is shown with
  replacement characters in an existing log.
- A full disk is reported once per outage instead of at every alarm. The operation
  log then states how many alarm records were not saved.
- INVALID and ERROR indicators have a dark frame, so they stand out on a white
  window.
- The compact window's title begins with the facility name. **File → Close** hides
  the main window, as in ALH, instead of offering to exit.
- QtALH no longer cancels a desktop logout, unless an editor has unsaved changes.
- Every `medm` in a command line becomes `qtedm`, not only the first.
- An `$ALIAS` without text is a warning, not an error.
- Many simultaneous errors are collected in one message window without freezing
  the program. It shows the last 100 lines.
- Operation-log lines without a group or channel have one space after `: :`, as
  in ALH.
- Alarm Details shows dates and values on one line instead of cutting them off.
- QtALH no longer loads the OpenGL driver, which it never used. Each process on
  Linux uses about 25 MiB less memory.
- A PV name too long for its log column no longer makes later alarms rewrite the
  whole circular alarm log. Text records in a circular log are padded with
  trailing spaces to one width.
- A custom sound stops as soon as no alarm is audible, instead of playing to its
  end after a silence or acknowledgement.
- Changes to the facility beep threshold are recorded in the operation log.
- `$SEVRCOMMAND DOWN_ALARM`, which never runs, is reported when a file is loaded.
- In global active mode, a group's `$SEVRPV` output is also published at startup
  when a Force PV has masked one of its channels.
- A disconnected channel no longer holds up the other alarms of a notification,
  and a lost connection pauses delivery even while a filter delays the ERROR.
- Passive mode (`-S`) no longer runs `$SEVRCOMMAND` and `$STATCOMMAND` commands,
  so a passive copy beside the active alarm handler does not repeat them.
- `$SEVRPV` outputs are written again after their IOC restarts, even when the
  alarm has not changed. Releasing Disable while a channel reconnects no longer
  writes a brief 0 first.
- Reloading a configuration keeps outstanding local alarms, including cleared
  ones, for channels whose path is unchanged and unique. A message states how many
  could not be kept.
- **NoAck for One Hour** stays in effect when a Force PV acts. When it ends, the
  channel takes the NoAck setting of the last force or reset. A manual NoAck
  change takes that channel out of the timer.
- Acknowledging a communication error no longer acknowledges an IOC alarm with
  it; acknowledge that alarm separately. A repeated outage after a NoAck release
  needs acknowledgement again.
- Acknowledging selected rows skips channels that show nothing to acknowledge.
- An alarm filter whose delay has just ended is applied before a Force PV change.
- `$BEEPSEVERITY NO_ALARM` is ignored, as in ALH. Calculation inputs named `nan` or
  `inf` are read as PV names.
- `pva://` PVs resume after a monitor fails, treat the prefix alike in upper and
  lower case, and no longer open a write channel for cancelled alarms. Up to
  16,384 updates are buffered, instead of 4,096.
- Notification subscriptions for ERROR also report lost connections in global mode.
  A webhook reply cut off after an HTTP 2xx status is retried. A mail program that
  hangs no longer freezes the window.
- Workstations sharing a log directory over NFS use one saved position for a
  circular alarm log, so its order survives a change of workstation. File locks
  also work on file systems without open file description locks.
- Log searches read dated files in date order, so a search that reaches its limit
  has no gap in the middle.
- Runtime Overrides lists edited Force PVs and can restore them. Restoring a mask
  there also ends its NoAck timer.
- A branch that reappears under a display filter is expanded, so a new alarm is
  not hidden in it. The arrow keys work after clicking a mask or beep cell.
- The Properties window and Save refuse node names that are empty or contain spaces.
- Analytics and notification scope lists show only groups when a configuration has
  more than 500 channels. Analytics resumes quiet channels after a clock change.
- SDDS alarm snapshots contain the displayed unacknowledged severity, not zero.
- `medm` is also replaced by `qtedm` after variable assignments and `(`.
- `-fn` and `ALHMAINFONT` accept names such as `9x15` and X fonts given in points.
- `qtalh_printer` prints INVALID alarms in their own color on `hp_color` printers.
  On Linux, `qtalh_DB` stops waiting for an unreachable server after 10 seconds.
- Without a display (`-platform offscreen` or `minimal`), a missing configuration
  ends QtALH with an error instead of waiting for a file to be chosen.
- Builds with some Qt 6 installations on Linux no longer lose Channel Access error
  messages. This affected 1.1.0. Qt outside the system directories is found at run
  time without `LD_LIBRARY_PATH`.

## 1.1.0

Changes since 1.0.0:

- Optional binary SDDS alarm snapshots and analytics table/chart exports.
  Compatible SDDS headers and libraries are detected at build time; normal
  operation does not require SDDS. Embedded Help includes the snapshot workflow.
- The configuration tool's Save preserves comments, blank lines, formatting and
  INCLUDE lines, rewriting only changed lines. Edited INCLUDE files are listed
  for confirmation before saving; View → Configuration File shows source text
  with runtime changes in place. Renaming groups updates INCLUDE parents, and
  saves reject conflicting copies of one included file reached through aliases.
  A save replaces none of its files when one of them cannot be written.
- Force PV calculations support twelve inputs (A–L), shared PV inputs, complete
  numeric constants and expressions containing spaces. Inputs G–L warn about
  legacy ALH compatibility. Late numeric subscribers receive the current cached
  sample, and cancelled inputs discard queued replays.
- Notification destinations and subscriptions can be declared in `.alhConfig`
  with `$NOTIFY_EMAIL`, `$NOTIFY_WEBHOOK` and `$NOTIFY`. `-notifications` enables
  them at startup; the compact window also shows the runtime's notification
  state. Email bodies group channels by hierarchy with readable alarm names.
  Invalid PV wildcard ranges, and webhook URLs that deliveries would refuse
  (HTTP to a host other than loopback, credentials or a fragment), are rejected
  with a diagnostic.
- Editor Clear, Cut, Copy and Paste preserve notification references and carry
  required destinations between windows, rejecting unresolved references and
  conflicting definitions.
- Shelving is hidden unless `USE_SHELVING=1`. When enabled, shelves can end at a
  selected date and time, and name backgrounds mark shelved channels and groups.
  Shelf deadlines reject timestamp arithmetic overflow.
- Phoebus File menu commands are hidden unless `QTALH_PHOEBUS_MENU` is set to a
  value other than empty or `0`; command-line conversions remain available.
- Native configuration and Phoebus XML imports each have a 32 MiB input limit
  that includes referenced files. Saves and exports exceeding the limit leave
  the destination intact. Broadcasts are limited to 64 KiB.
- Runtime names mark changed settings with a pencil and explanatory tooltip.
  Bars below either alarm pane count alarms scrolled out of view and can reveal
  the nearest one. They leave room for the final row and update after font changes.
  Fixed a crash when clicking an alarm-pane arrow to reveal an alarm outside the view.
- Silence colors the status area and, unless `-maskcolor` is set, the alarm panes
  blue. Persistent footer indicators identify Silence Forever, a nondefault
  facility beep threshold, a display filter, and disabled Force PVs.
- The compact Alarm Handler indicator uses ALH's neutral blue-gray between
  flashes, so white INVALID/ERROR alarms remain visible in the modern appearance.
  The Alarm legend disclosure keeps readable text when expanded or hovered on
  the blue silence background.
- Selection, middle-click copy/drag, guidance and command previews, tree expansion,
  dialog layouts and default font size have been updated from operator feedback.
  Configuration-disabled or cancelled channels are excluded from analytics.
- **Action → NoAck for One Hour…** (Ctrl+N) opens ALH's Modify NoAck Mask dialog
  instead of toggling NoAck at once. **Setup → New Alarm Log File…** and
  **New Operation Modification Log File…** were removed; choose log files with
  `-a` and `-o` at startup.
- Editor **Insert → Group…** and **Insert → Channel…** place the new node right
  after the selection, or first in a group selected in the tree, instead of at
  the end of the group.
- Current Alarm History keeps 100 entries and sorts by any column. Live log
  views show up to 10,000 records or 2.5 MiB. Audible alarms repeat every two
  seconds, and a custom sound that is still playing is not restarted. Alarm
  Analytics opens on unsuppressed activity.
- On Linux with Qt 5, repeated custom alarm sounds play their full duration.
  Reloading the clip avoids GStreamer truncating short Ogg sounds after the
  first beep, matching ALH's playback of the same sound file.
- A missing configuration file is named on standard error, and the file chooser
  preselects a file whose name differs only in case. `-aCM`, `-oCM` and Xt
  resource switches report specific errors.
- Legacy extra tokens are ignored on `GROUP`, `CHANNEL`, `INCLUDE`,
  `$HEARTBEATPV` and `$ALARMCOUNTFILTER` lines. Groups may repeat ancestor names;
  edits or saves that would reload the hierarchy differently are refused with
  the group to rename. Documentation now explains these rules and preserving saves.
- Paths attached to `-a`, `-o`, `-f`, `-l` or `-p` are accepted when they start
  with `/` or `.`, for example `-p/usr/share/sounds/freedesktop/stereo/bell.oga`.
- On Linux and macOS, startup raises the soft open-file limit to the hard limit
  and reports when usage reaches 80%; commands and notification mailers it
  starts retain the original limit.
- The local feature lab honors its selected client and IOC ports even when
  inherited `EPICS_CAS_*` server port settings differ.

QtALH 1.0.0 rejects a whole configuration file that uses `$NOTIFY_EMAIL`,
`$NOTIFY_WEBHOOK`, `$NOTIFY` or `$FORCEPV_CALC_G` through `$FORCEPV_CALC_L`.
Upgrade every QtALH that reads a shared configuration or INCLUDE file before
adding these lines to it.

Requirements remain EPICS 7 Base with pvAccess/pvData and Qt 5.15 or newer or
Qt 6 with Widgets, Network, PrintSupport and Multimedia. The documentation
website requires Node.js 22+ with npm and Python 3.9 or newer.

## 1.0.0

First QtALH release: a C++17 Qt port of EPICS ALH 1.2.35 that reads the same
`.alhConfig` files and accepts the legacy command-line switches. See the
[compatibility inventory](docs/qtalh-compatibility.md) for the parity evidence
and the remaining differences.

Changes that operators and site maintainers should review before deployment:

- The modern appearance is the default. `-style motif` selects the classic
  Motif look; `-style fusion` or another Qt style is also accepted.
- PV names prefixed with `pva://` are monitored over pvAccess; all other names
  use Channel Access as in ALH.
- New View menu tools: Active Alarms, Find Alarm, Alarm Details, Runtime
  Overrides and the Alarm Summary Panel.
- Phoebus alarm XML import and export (File menu, `--to-phoebus`,
  `--from-phoebus`).
- Timed shelving of channels and groups with automatic re-enable. Shelving
  requires a username, and the operation log records it.
- Personal notification subscriptions with escalation, and session alarm
  analytics.
- Commands starting with `medm` launch `qtedm` from `PATH` instead.
- New `--help`, `--version` and `--validate` conveniences. Unknown switches
  and Xt resource overrides are errors.
- A directive before an INCLUDE file's first `GROUP` or `CHANNEL` is an error.
  ALH ignored it with "Logic error: glink is NULL"; `$BEEPSEVERITY` and
  `$HEARTBEATPV` are still accepted there.
- Configuration files that are not valid in the locale encoding are read as
  ISO-8859-1 and saved without changing their non-ASCII text.
- As in ALH, runtime File → Open replaces the monitored configuration, and with
  `-B` SIGINT (Ctrl-C) exits without confirmation once this instance's
  broadcast has been delivered.
- The build ignores a `qmake6` found only through `PATH` and refuses Qt
  modules mixed from different installations.

Additional 1.0.0 audit decisions and corrections:

- Phoebus XML remains an interchange format with documented conversion limits.
  Keep the original `.alhConfig` as the authoritative configuration.
- Phoebus imports keep every line within legacy ALH's 498-byte line limit:
  long descriptions are truncated, long commands and display URLs are kept
  as guidance text, and long guidance lines are wrapped, each with a note.
  Display URLs containing shell quoting characters are also kept as guidance
  text, because ALH opens guidance URLs through the shell. An import fails if
  a group or channel line would still be too long, if an XInclude target is
  not a regular file, or if a file cannot be read completely.
- Shared Channel Access wakeups remain active when closing one of several windows.
- A rejected ACKPV submission after ACKS is submitted now reports partial
  submission. Runtime Overrides offers explicit **Retry ACKPV**, without
  repeating ACKS or retrying automatically when the connection recovers.
- Rapid opposite NoAckT requests through duplicate rows use the latest accepted
  record setting, so a stale row cannot discard the newer request. Only a
  request that changes NoAckT (Modify Mask NoAckT, the T box in Force Mask, or a
  Force PV) does this; Add, Disable, NoAck, NoLog, the NoAck timer and Reset
  never write a stale row's NoAckT to ACKT. A later change confirmed by a row,
  such as another client or an IOC reboot, takes precedence over an earlier
  accepted request.
- FORCEPV rejects NaN, infinity and numeric overflow in force/reset values.
  Finite values, legacy parsing defaults and `NE` remain supported.
- Enabling local NoAckT leaves an existing cleared transient awaiting
  acknowledgement until it is acknowledged or a later alarm transition, which
  uses the new setting, replaces it.
- A failed Channel Access alarm monitor update raises `READ`/`ERROR`, or the
  more specific connection/access status when that loss is known, until fresh
  data arrives. Like a disconnection, it writes an alarm-log record, runs
  `ERROR` `$SEVRCOMMAND` commands and any `$STATCOMMAND READ` command, and in
  global active mode writes `$SEVRPV` 4. ALH reported the error but kept the
  previous alarm state.
- Send Message rejects reserved reload/stop-logging control prefixes,
  including the looser forms legacy ALH receivers act on. Explicit controls and
  the legacy broadcast wire format remain supported. Broadcast text is sent as
  one line: pasted line breaks and other control characters become spaces.
- Unavailable `pva://` outputs are reported once per outage, as Channel Access
  outputs are. A `$SEVRPV` written before its output first connects after a
  load is written on connection and reported only if the output does not
  connect within one second or connects without write access.
- As in ALH, a NUL byte in a configuration file ends only its own line.
- With `-T`, or `-L` with an explicit `-m`, an existing alarm log holding more
  records than the limit is rewritten at the first alarm to keep only its
  newest records (ALH appends). Copy the file first, or use `-m 0`, when
  switching from ALH.
- With `-xml`, operation records escape `&`, `<`, `>` and `"` in facility
  labels, names and messages, in the operation log and in database queue
  records. ALH wrote this text unchanged; text-format logs are unchanged.

Requirements: EPICS 7 Base with its pvAccess and pvData libraries, and Qt 5.15
or newer or Qt 6 with Widgets, Network, PrintSupport and Multimedia.
