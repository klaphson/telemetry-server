# Reader and file storage

[Reader](../Reader/src/Reader.cpp) is the only writer. It validates each
[TLRY frame](protocol.md) from the ring and copies its original bytes into a
64 KiB batch (2,048 frames). It writes full batches immediately and flushes
any remainder before waiting for more data. A record can appear in the log
while its bytes are still in memory.

## Choosing a data file

Set `--data-file` to a dedicated path in a trusted directory. Use one writer
per path. The directory must already exist and allow the Reader to list,
traverse, create and rename files. The Reader must be able to append to
the active file.

[FileStore](../Storage/src/FileStore.cpp) creates files with mode `0640`,
subject to the process umask. Before recovery it checks the open descriptor.
The active file must be regular, owned by the effective user, have exactly
one hard link and deny group and other write access. FileStore refuses
a symlink at the final path component. It leaves existing read permissions
unchanged. See the [security model](security.md) for directory risks.

## Rotation and sync

The [configuration reference](configuration.md#command-line-options) lists
the byte limits. FileStore splits batches at whole-frame boundaries.

- **Rotation** occurs before the next append when the active file reaches
  `--segment-bytes`. An oversized file from an earlier configuration rotates
  intact. FileStore syncs and closes the file, renames it in the same directory
  and creates a new active file. It calls `fsync()` on the directory after
  the rename and after file creation.
- **File sync** uses `fdatasync()` when the bytes appended since the previous
  sync reach `--sync-bytes`. A threshold of 33 bytes triggers after two
  frames (64 bytes). There is no timer, so a quiet stream can leave bytes
  unsynced indefinitely. Set `--sync-bytes 0` to disable the threshold.
  Rotation and clean shutdown always sync.

Archives use `<filename>.<seconds>.<nanoseconds>.<sequence>.segment` with
wall-clock time and a sequence starting at zero for each FileStore instance.
**Archives accumulate indefinitely.** Monitor free space and manage retention
separately. The segment limit applies to each file.

## Restart and failures

On open, FileStore truncates any incomplete tail to the last 32-byte boundary,
logs the removed byte count and syncs the change. It preserves complete
frames without decoding them and leaves archives untouched. It cannot
detect corruption within a complete frame or recover data lost from memory.

FileStore retries interrupted writes and continues after short writes. If an
open, recovery, append, rotation or sync fails, Reader reports failure and
the service exits. Check [Reader metrics](operations.md#monitoring) and the
storage error log before restarting. The [recovery tests](development.md#failure-and-recovery-tests)
cover partial writes, filesystem exhaustion and restart.

## FileStore API

Library callers can set `FileStoreConfig::maxSegmentBytes` and
`syncEveryBytes` in the [constructor](../Storage/include/FileStore.hpp).
Check the result of `openFile()`, `appendFrame()` or `appendFrames()`, and
`sync()`. Pass a nonempty sequence of complete frames to `appendFrames()`.
The caller validates the protocol. Call `sync()` explicitly before successful
shutdown because the destructor only closes the descriptors.
