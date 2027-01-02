<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs durable file identity for canonical retained CHUNK generations

Read-only audit, 2026-12-25. Bead `ds-gp5tc`. Reffs source tip `de564a8dfbbf5ab0190e5d95f6527719d0925002`; Chunks `e597788be5336d9e013981427cf61ff0fec32e61`. This addresses one prerequisite in the [retained-generation design](ffv2-retained-generation-publication-design-20261224.md) and blocked `ds-8a65b`. No source, build, store or runtime changed.

## What is currently durable

| Identity carrier | Inspected source | Consequence |
| --- | --- | --- |
| Superblock | `struct super_block` has `sb_id` and `sb_uuid` (`lib/include/reffs/super_block.h`); the registry persists its UUID (`lib/fs/sb_registry.c:101,323`). | A stable superblock component exists, but it does not distinguish two file incarnations assigned the same inode number at different times. |
| Inode metadata | `struct inode_disk` in `lib/include/reffs/inode.h:211-237` persists ownership, mode, size, times, changeid, flags and parent inode. It has no explicit immutable file-incarnation UUID or generation. `id_changeid` is a change counter, not an immutable identity field. | A new CHUNK generation object cannot rely on the current inode disk record for a durable per-file incarnation without a separate contract or format addition. |
| Network file handle | V1 `network_file_handle` carries version, reserved words, superblock ID and inode number (`lib/include/reffs/filehandle.h:12-25`). | The wire handle does not supply a persisted file generation. This audit does not propose changing the wire handle. |
| CHUNK metadata and POSIX payload | `chunk_store_header.csh_inode_ino` and `<state_dir>/chunks/<ino>.meta` use inode number (`chunk_store.h:145-154`, `chunk_store.c:169-176`). The POSIX data path uses `<sb_backend_path>/sb_<id>/ino_<ino>.dat` (`lib/backends/posix_data.c:9-52`). | Both paths can name bytes by the same inode number without an incarnation discriminator; a future immutable-payload manifest must not infer file identity from pathname alone. |

`sb_next_ino` increases in memory on allocation (`lib/fs/super_block.c:378`). POSIX recovery scans currently present `ino_*.meta` entries and advances the counter to their maximum plus one (`lib/backends/posix.c:987-1000`); this inspected path does not show a separately persisted high-water mark. RocksDB writes and later reads an `sb_next_ino` counter (`lib/backends/rocksdb.c:395-399,1070-1089`). These differing backend mechanisms do **not** prove a common durable no-reuse rule after file removal, restart, interrupted persistence, or restore. This audit has not executed a reuse schedule or inventoried every backend.

## Design constraint

A new empty, exclusive canonical store should mint and durably bind a file-incarnation identity before publishing any CHUNK generation object. Its manifest and immutable payload references must carry that identity alongside store/superblock identity, chunk index and accepted generation guard, and a cold reader must verify the binding against the authoritative file record. If the binding is absent, inconsistent or cannot survive the relevant backend's restart/removal behavior, refuse readmission rather than attaching a predecessor or checksum to a same-number file. The exact durable field location and ordering relative to inode creation, deletion, metadata publication and directory sync remain **unresolved design choices**.

An alternative is a proved, durable never-reuse allocation rule across every supported backend and restore path. The inspected POSIX and RocksDB code does not establish such a system-wide proof, so it cannot be assumed for canonical cutover. This report selects no new disk layout or migration and does not authorize a writer. It narrows `ds-8a65b`'s required file-identity decision.
