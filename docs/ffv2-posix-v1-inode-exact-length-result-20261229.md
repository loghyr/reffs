<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# POSIX V1 inode exact-length refusal

The POSIX inode loader now checks the opened V1 metadata file's length
before publishing any `inode_disk` fields. An exact V1 record continues to
load. A short record returns `-EIO`; trailing bytes return `-EINVAL`.
The existing non-V1 header refusal remains `-EOPNOTSUPP`. The V1 writer
and RocksDB reader are unchanged.

`posix_recovery_17` adds temporary-file controls for the trailing, short,
and non-V1 cases. The existing exact V1 recovery control remains in the
same suite. Focused ordinary and ASan/UBSan builds passed, followed by
**9/9 tests in each build**. The sanitizer run used leak detection and
halt-on-error. Logs are under
`/home/loghyr/obj/reffs-posix-inode-v1-length-20261229`.

This checks the current POSIX loader and recovery propagation. It does
not prove refusal by a deployed older binary, define V4 inode bytes,
change RocksDB, or establish a durable V4 admission transition. A new
format still needs a distinct inode version and whole-root old-process
exclusion; the current V1 parser check cannot retrofit an older process.
