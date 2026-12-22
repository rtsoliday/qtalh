# QtALH logging implementation and performance

## Measured result

The current [CPU comparison](qtalh-performance.md), measured on 2026-10-14,
uses 1,000 channels, nominally 2,000 normal/MAJOR transitions per second, global
mode, X11 rendering, and five alternating 30-second logged trials per application.
Each trial uses a fresh 2,000-record circular alarm log.

| Application | Median process CPU |
| --- | ---: |
| ALH 1.2.35 | 1.3000% |
| QtALH | 0.8000% |

QtALH uses 38.5% less CPU in this workload, a difference of 0.5000 percentage
points of one core. On the same host, the QtALH build before the October 2026
optimizations used 1.5000%. Every logged trial retained both normal and MAJOR
records for all 1,000 channels. The benchmark page provides raw results, host
details, limitations, and reproduction.

## Implemented changes

The shared circular-log writer keeps a 192-byte position file open. After a
flushed alarm record, a 96-byte write updates the alternate checkpoint slot.
Unix uses `pwrite`; Windows uses `QFile::seek`/`write`/`flush`. Log timestamps
are cached within their existing one-second precision, including older event
times and clock reversals.

Each slot contains an eight-byte ALHPOS01 marker, three big-endian 64-bit integers
(sequence, record count, next circular slot), a 32-byte ring fingerprint, and a
32-byte SHA-256 checksum over the preceding 64 bytes. Sequence parity selects
the physical slot. Recovery selects the newest intact checkpoint matching the
log. Torn, truncated, and stale checkpoints are rejected; another valid slot
remains usable. On Unix, short writes and EINTR are retried. Other errors are
reported, and later writes can repair the metadata.

Each ring slot's fingerprint hash is kept in memory, so a write hashes only the
new record and the checkpoint's first 64 bytes, rather than also re-hashing the
record it replaces. SHA-256 uses x86 SHA extensions when the CPU provides them
and a portable implementation otherwise; both produce the same digests as
`QCryptographicHash`, which processes input a byte at a time. Recovery and the
live log browser use the same implementation for their scans.

The metadata preserves the exact ring position when several records have the
same timestamp. A stale fingerprint detects changes such as an external writer
or truncation. Plain ALH logs remain supported; equal timestamps alone cannot
reconstruct an exact cursor when no matching checkpoint exists. The experimental
JSON metadata format is unsupported.

Legacy [`filePrintf`](../alh/alLog.c) keeps a fixed-length circular cursor in
memory and writes and flushes alarm records directly. A PV name longer than its
28-character column makes a longer record, which ALH writes over the start of the
next one. QtALH pads every text record in the ring with trailing spaces to the
width of the longest, so replacing a record never moves the others. A record
wider than any before it rewrites the file once. XML records and records over
512 bytes keep their own length; replacing one with a record of another length
still rewrites the file. Until 2026-12-22 QtALH did that for text records too.
With srps, where 1,020 of 11,994 names are too long, an extreme load of
2,400 alarms per second then wrote 118 MB/s and used 3.0% of a core. Padding
reduced that to 0.6 MB/s and 1.5%; ALH wrote 0.6 MB/s and used 1.7%.

QtALH also maintains recovery metadata. Before the
October 2026 optimizations, profiling attributed about a third of QtALH's
logged-update CPU to SHA-256 hashing for that metadata.

Flushing does not add a per-record `fsync` or promise stronger power-loss
durability. Log and checkpoint writes are separate operations, not an atomic
transaction across both files. Recovery and failure handling are covered by
[`test_helpers.cc`](../qtalh/tests/test_helpers.cc), including checkpoint
corruption, stale metadata, equal timestamps, and failed writes. See the
[logging guide](qtalh-user-guide.md#logging-and-shared-operation) for retention,
recovery, shared operation, and helper behavior.

## Disabled destinations

`Logging::alarm` skips record formatting when file logging is disabled and
neither printer nor database output is configured. `-D` alone does not disable
helper output. Engine history and alarm observers remain active; configured
outputs use the existing formatting and delivery paths.
