# Read alarm logs

Use historical browsers to find alarm transitions and operator changes across current and dated files.

## Search a time interval

1. Open the alarm-log or operator-log browser from **View**.
2. Set **From** and **To** using local time. The entire final minute is included.
3. Enter optional **With** text. Matching is a case-sensitive substring search.
4. Click **Search** (**ShowSelected** in the classic appearance). Use **Stop** to cancel a long-running search.
5. Review results in chronological order and read any search warnings.

The browser searches the selected current log and its `.yyyy-MM-dd` siblings. It recognizes modern ALH, legacy ctime, and XML-like timestamps. The With filter searches complete records, including continuation lines in older multiline logs. Results stop at **100,000 records or 10 MiB**, with an explicit message when truncated. Unreadable files and unrecognized timestamps are reported.

## Choose the right record

| View | Use it for |
| --- | --- |
| Alarm log | Alarm status/severity transitions and global acknowledgement changes. Value changes without an alarm change create no records. If the disk is full, the failure is reported once; when writing works again, the operation log states how many records were not saved. |
| Operator log | Operator changes, actions, and runtime errors. This file appends independently of the bounded alarm ring. |
| Current alarm history | The 100 most recent in-memory history entries, separate from the files. |
| Live log-file viewer | Viewing the current file separately from a historical search. |

Choose **View → Alarm Log File** or **Operation Log File** for a live tail of up to
**10,000 records or 2.5 MiB**. The viewer follows changes to the log destination
and daily rollover with `-T`. A valid alarm checkpoint preserves insertion order
after the ring wraps, including records with identical timestamps. A log that only
grows is read from its end, so a large file opens at once. For a wrapped file without a
matching checkpoint, the viewer scans the file and retains the newest timestamps
before applying its limits; equal timestamps retain physical order. Use the
historical browser to search older records.

## Read current history

Choose **View → Current Alarm History** for the most recent in-memory entries.
The newest entry is listed first by default. Click a column heading to sort by
that column, and click it again to reverse the order. **Time** sorts
chronologically, so ascending order matches legacy ALH's oldest-first list;
**Severity** sorts by rank, and numeric values sort as numbers. The chosen order
lasts until the runtime exits.
Every appearance shows an aligned, scrollable table with Time, Process Variable,
Status, Severity and Value columns, with severity cells in the alarm colors.
Outside Motif mode, the
[font-size shortcuts](/operate/appearance#adjust-the-font-while-running)
also work while this dialog has focus.

![Modern current alarm history showing a synthetic HIHI/MAJOR transition](/images/modern-history.png)

## Choose log files

A runtime's log files are chosen when it starts: `-a` names the alarm log and
`-o` the operation log (see the [command-line reference](/reference/command-line)).
With `-T`, QtALH appends the local date to each name and continues in a new file
each day. To log to different files, restart the runtime with new options.
QtALH does not provide ALH's **Setup → New Alarm Log File Name…** or
**New Oper. Log File Name…** commands.

## Understand circular files

The default alarm file holds 2000 records unless `-L` is used, which defaults to unlimited retention as in ALH. An explicit `-m count` overrides either default (`0` means unlimited). Without `-T` or `-L`, starting QtALH empties the alarm file, as ALH does; with `-T` or `-L`, an existing alarm file is reopened without being emptied. If such a file is bounded (`-T`, or `-L` with an explicit `-m`) and already holds more records than the limit, the first alarm keeps only its newest records; ALH appends instead. Copy the file first or use `-m 0` to keep every record. Text records are padded with trailing spaces to one width. After wrapping, physical line order is not chronological. The historical browser sorts recognized timestamps; events sharing one-second timestamps may still have ambiguous relative order.

PV values and descriptions containing line breaks appear as `\n` and `\r` in text logs, or `&#10;` and `&#13;` in XML logs. Each new alarm remains one physical line. Bounded-log recovery also repairs older multiline records when their record boundaries can be recognized.

XML operation logs escape special characters in facility labels, names, and
messages, so text such as `RF & vacuum` remains valid XML. Alarm records retain
their structured XML fields; plain text logs keep the original text.

For retention limits, dated files, checkpoints, destination changes, and multiple writers, see [Logging & shared operation](/configure/logging).
