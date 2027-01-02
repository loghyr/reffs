<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs CHUNK file-incarnation binding: design prerequisite

Date: 2026-12-25. Bead `ds-njj0z`. Read-only design against Reffs source
`f2daaecfc613536fa13e950141b20b4c77603da1`, Chunks draft
`e597788be5336d9e013981427cf61ff0fec32e61`, and the earlier
[identity audit](ffv2-reffs-canonical-file-identity-audit-20261225.md).
No disk format, handle, source behavior or runtime state changes here.

## Source constraints

- `inode_disk` has no immutable incarnation field. POSIX stores a version-1
  header followed by that fixed record in `ino_<ino>.meta`; its loader checks
  the version. RocksDB stores exactly `sizeof(inode_disk)` under an inode key
  and rejects other lengths (`lib/include/reffs/inode.h`,
  `lib/backends/posix.c:85-145,425-495`,
  `lib/backends/rocksdb.c:255-295,425-470`). Appending a field to the
  present C struct without an explicit format version would change both
  persistent representations.
- `network_file_handle` version 1 carries superblock ID and inode number,
  with no incarnation (`lib/include/reffs/filehandle.h`). A stale V1 handle
  cannot by itself distinguish a reused inode number. This design does not
  assert that such reuse has been observed.
- The CHUNK V3 header and metadata filename use the inode number, and the
  POSIX payload path is also inode-number derived. RocksDB persists an
  `sb_next_ino` counter in its inode write batch; POSIX recovery derives it
  from currently present metadata files. Neither inspected path alone proves
  a universal no-reuse guarantee across deletion, crash and restore.

## Candidate contracts

| Candidate | What must be durable | Remaining issue |
| --- | --- | --- |
| Never reuse inode numbers | A monotonic high-water allocation authority must survive every successful file creation, deletion, restart, backup restore and backend transition. Allocation/persistence order must make a published file and every retained CHUNK object unambiguous. | This is not established for POSIX today. A restored older snapshot can also roll the counter back unless store incarnation and restore policy exclude it. V1 handles remain safe from alias only if this invariant is proved globally. |
| Explicit per-file incarnation | A fresh nonzero file token must be persisted in a *versioned* authoritative inode record before any CHUNK manifest/payload publication. The manifest, each immutable generation and cold reader bind `(store incarnation, superblock UUID, inode number, file token)` and reject any mismatch. | A V1 handle still lacks the token. Canonical requests need a handle/version or a separately proved no-reuse rule that prevents stale V1 aliasing. Both backends need versioned decode and write-order contracts; a loose sidecar named only by inode is insufficient. |

**Recommendation for an isolated prototype design:** use an explicit file
incarnation in a new, empty, exclusively owned namespace, with versioned
inode and CHUNK records. Treat a missing, zero, duplicated or mismatched
token as a cold-admission refusal. Require either a token-bearing handle
version for canonical access or a separately proved no-reuse handle policy;
do not silently accept V1 handles as incarnation evidence. The token source,
width and wire representation are proposals to settle before code, not
claims about the current implementation. Existing V1 inode metadata and V3
CHUNK stores stay on their old path and are not relabeled.

## Required ordering and failure cases

1. Mint the token once for a new file, persist it with the authoritative
   inode record, and confirm durable publication before creating any
   manifest that names it. A partial inode write, sync failure or uncertain
   directory publication cannot be reported as a safely bound file.
   `posix_inode_sync` currently has a `void` interface, so error propagation
   is a prerequisite for a proof of this ordering.
2. On POSIX, the inode record, immutable payload object and manifest live
   in distinct files/directories; each required file and directory sync must
   be checked before publishing success. On RocksDB, a write batch can group
   inode metadata with its counter, but separately stored payload bytes and
   any CHUNK manifest still need a cross-resource publication rule.
3. Cold admission reads the authoritative inode record and checks its token
   before accepting a manifest or payload reference. Missing inode with
   surviving CHUNK bytes, same inode number with different token, invalid
   format, or uncertain publication is a refusal, never an empty substitute.
   An old binary must be excluded from the *whole* store namespace; a new
   version header alone is not an old-process barrier.
4. Deletion and garbage collection must not erase an object still named by
   a durable manifest or live custody. Recreating the same inode number, if
   permitted, mints a different token; a stale handle/reference must not
   attach to the new file. Backup/restore must preserve or deliberately
   change the store incarnation and never combine metadata from different
   snapshots without verified identity joins.

The first bounded source slice should be **pure, test-only versioned inode
record encode/decode** with explicit token and old-version refusal, plus
literal cold vectors. It should not replace `inode_disk`, change allocation,
issue a new file handle or publish a CHUNK writer. Later backend-specific
sync/error work needs separate checkpoints and crash evidence. The canonical
checksum cutover `ds-8a65b` remains blocked by this identity decision,
old-reader exclusion, exact retained format and result-shape choices.
