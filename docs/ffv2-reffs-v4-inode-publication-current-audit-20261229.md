<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs V4 inode publication: current checked seam

Read-only source audit for `ds-02d4t`, at Reffs
`5a05248618942f6a662f7f5d17134744142206a5`. This updates the older
[publication seam](ffv2-canonical-reffs-identity-publication-seam-20261225.md)
and [decision register](ffv2-canonical-format-decision-register-20261225.md).
No V4 bytes, writer, reader, root, service, or accepted ref changed here.

## What exists now

`inode_sync_to_disk_checked()` returns a backend error or `-EOPNOTSUPP` if
there is no checked callback (`lib/fs/inode.c`). The ordinary
`inode_sync_to_disk()` remains `void`; its callers cannot use that result
as V4 publication evidence. Both persistent metadata backends provide a
checked callback for **regular files** only.

| Backend | Checked result and publication limit |
| --- | --- |
| POSIX | `posix_inode_sync_checked()` runs the V1 inode-meta sync, then the layout sync. The meta path writes a temporary file, calls `fdatasync`, renames it, and syncs both the inode directory and its parent. It returns errors and sets `renamed` if either rename happened. A later error can therefore mean metadata was already renamed; the result is uncertain, not a clean rollback. The meta and layout files are two separate publications. |
| RocksDB | `rocksdb_inode_sync_checked()` uses `rocksdb_inode_sync_common()`, whose writebatch carries the V1 inode value, layout data when present, and next-inode counter. Its metadata write options have `sync=true`, and an error becomes `-EIO`. `renamed` is always false because this path has no POSIX rename. The result reports the batch call, not V4 identity or a manifest join. |

The current V1 readers have exact-length refusal boundaries. POSIX checks
the V1 header and requires exactly one native `inode_disk` record before
publishing inode fields. RocksDB requires exactly `sizeof(inode_disk)` for
its raw value. The focused POSIX recovery suite passed 9/9 ordinary and
9/9 ASan/UBSan after the exact-length change (`2a36f4d7`). The RocksDB
suite passed 18/18 ordinary and 18/18 ASan/UBSan for an extended child
value (`5a052486`); descendant recovery maps its loader refusal to `-EIO`.
Logs are under `/home/loghyr/obj/reffs-posix-inode-v1-length-20261229/`
and `/home/loghyr/obj/reffs-rocksdb-inode-refusal-20261229/`. These are
earlier test results, not fresh executions for this audit.

## Still required before canonical admission

- A versioned, exact-length V4 inode codec and checked writer in both
  backends must durably bind store, superblock, inode, and nonzero file-birth
  identities, plus the selected `PREPARING`/`ENABLED` state. The current
  checked path still writes V1 bytes and cannot be used as that writer.
- A transition must serialize against ordinary V1 inode syncs and preserve
  the birth identity through later metadata writes. The POSIX source's
  last-writer-wins comment does not prove identical snapshots for a state
  transition. A post-rename failure must hold admission closed until cold
  revalidation resolves the durable state.
- The V4 root/manifest/selector publication and verified `ENABLED` cut
  remain separate from inode sync. The existing 24-byte filehandle lacks
  the birth identity; token-bearing handles or a complete no-reuse rule are
  still needed. Exclusive new-root ownership and old-process exclusion must
  cover both metadata and payload bytes.
- The private successor record still lacks a complete originating
  authorization context and restart custody. A checked inode API alone
  does not resolve retry results or activate repair, locks, or runtime I/O.

The checked API removes one interface gap described by the 2026-12-25
snapshot. It does not close the format and authority gates above.
