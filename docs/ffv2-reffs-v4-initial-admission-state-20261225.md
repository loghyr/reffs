<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs V4 initial file-admission state

Design-only refinement of the [V4 empty-store proposal](ffv2-reffs-v4-empty-store-layout-proposal-20261225.md) for blocked `ds-8a65b`. Source pin for the original audit: Reffs `e25f098f7d8992c1de273b67dcf752b131ec84b7`. The byte encoding and production API below are not assigned or implemented.

**Decision confirmed 2026-12-29:** retain the durable `PREPARING` → root validation → `ENABLED` admission path. `PREPARING` admits no production I/O and recovery never promotes it automatically. Validate the selected root, durable file identities and required metadata before durably recording `ENABLED`; validate the root again on cold recovery even when the marker says `ENABLED`. V1-root staging remains a separate alternative and must not be combined with this path. The isolated Python fixture exercises this order, but its provisional bytes are not a production disk format. This decision does not clear the old-reader, backend, format or custody gates below.

## Gap in the current proposal

The V4 proposal requires a durable file UUID before a manifest can bind to it, but also says an interruption before initial publication leaves the file unadmitted while a missing selector for an already CHUNK-enabled inode fences it. Those outcomes require a durable distinction between *identity prepared* and *CHUNK enabled*. A UUID by itself cannot express that distinction. The current `inode_disk` has neither a file UUID nor such an admission state; POSIX and RocksDB currently use different persistence envelopes and `void` sync callbacks, as detailed in the [inode-publication seam](ffv2-canonical-reffs-identity-publication-seam-20261225.md).

## Candidate state contract

| Durable inode state | Allowed interpretation on cold load |
| --- | --- |
| No V4 binding | Legacy/non-CHUNK inode only. Never infer V4 from a manifest filename. |
| `PREPARING` with a nonzero file UUID and complete store/super/inode binding | No canonical layout, WRITE or READ admission. A matching staged manifest and selector may exist, but are not authority. An interrupted preparation needs explicit recovery or abandonment; do not mint a replacement UUID or silently construct an empty store. |
| `ENABLED` with the same binding | Admit only after exact selector, manifest and referenced-object validation. A missing, corrupt or mismatched component fences the file; it does not revert to `PREPARING` or legacy behavior. |
| Unknown state or conflicting binding | Refuse admission. |

The **selected state order** is: durably publish `PREPARING` and its UUID through a checked V2 inode operation; durably publish and verify an immutable empty manifest; durably publish its matching `CURRENT` selector; then durably publish `ENABLED` using a checked transition that preserves the original UUID. The last inode transition is the CHUNK admission point only when the complete root has validated. An uncertain result at any step grants no layout and no stable success. Cold code must never choose a staged manifest by filename or create an empty substitute. This order is a design contract, not proof that current backend APIs provide the required durability.

Ordinary inode updates must retain the UUID and admission state. The POSIX backend currently writes a temporary inode file and renames it, with last-writer-wins behavior documented in its sync comment; a future checked transition must serialize against such writes. RocksDB's inode value is likewise replaced through its writebatch. The design needs an explicit transition authority and stale-snapshot rule so a later metadata sync cannot regress `ENABLED`, replace the UUID or make a prior selector point at a different incarnation. Deletion and inode-number reuse require a fresh UUID and a separate ordering rule.

## Inspected inode cold paths

| Backend | Current source path | V2 obligation |
| --- | --- | --- |
| POSIX | `posix_inode_sync()` writes a version-1 `reffs_disk_header` and native `inode_disk` to `ino_<n>.meta`. `inode_load_from_disk()` checks the header version and reads the native struct; it does not inspect file length after that read. `posix_recover()` locates inode files before recursive directory recovery. | A new-root V2 reader must parse a bounded, exact-length V2 record; retain the UUID and state through every subsequent sync; and refuse a truncated or trailing-byte record. Directory recovery must propagate a V2 child-inode refusal rather than silently presenting an incomplete directory. |
| RocksDB | `rocksdb_inode_sync()` replaces the `inodes` column-family value with native `inode_disk` in a synchronous writebatch. `rocksdb_inode_alloc()` accepts only `sizeof(struct inode_disk)`. `rocksdb_recover()` scans inode keys, then reconstructs directories through `inode_alloc()`. | A new-root V2 value needs an explicit discriminator and exact-length decoder. Checked writebatch status and cold loading must preserve the same binding as POSIX, including refusal of a conflicting or malformed value. |

This table identifies the inspected inode paths; it is not a complete inventory of every backend consumer or deployment. Existing V1 directory and layout records also need a deliberate compatibility rule in a new root. Merely adding a V2 inode decoder does not prove the whole metadata root can be opened safely.

The existing [file-incarnation design](ffv2-reffs-canonical-file-incarnation-design-20261225.md) identifies a separate handle gate. The inspected NFSv4 `PUTFH` path resolves the current 24-byte handle by superblock and inode number; that handle has no file-incarnation token. A durable V4 inode UUID does not by itself make an existing handle identify the same file after inode-number reuse. Canonical admission therefore needs either a token-bearing, validated handle path across its producers and consumers, or a separately proved no-reuse policy for the complete lifetime of every outstanding handle. Neither is established here; this note does not claim an observed stale-handle incident.

## Remaining decisions and offline evidence

The exact V2 inode bytes, state values, backend root switch, UUID minting/collision check, checked POSIX file and directory syncs, checked RocksDB write result, and failure/restart policy for `PREPARING` remain to be specified. An implementation must prove that old binaries cannot reach either the new metadata root or its payload root, including already-open handles. The initial-publication matrix must inspect durable bytes after each boundary and show that only a validated `ENABLED` binding admits canonical CHUNK operations. No format writer, conversion or runtime activation follows from this note.
