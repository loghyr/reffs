<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Canonical CHUNK checksum store namespace and old-reader boundary

Read-only audit, 2026-12-25. Bead `ds-pb4se`. Source tips: Reffs `6e9445d7a0f27bc6e4b2c19c664f3070a12f75bd` and Linux NFSD `2aded5e850ced218808ddebcbfe0552f3c726a65`; Chunks `e597788be5336d9e013981427cf61ff0fec32e61`. These source tips add only pure Linux checksum helpers to the earlier format audits. No store, process, build, format or runtime state changed for this audit.

## Reffs path and lifetime map

| State | Source path derivation | Isolation consequence |
| --- | --- | --- |
| Per-inode CHUNK metadata | `lib/nfs4/server/chunk_store.c:169-176` forms `<state_dir>/chunks/<inode>.meta`; `chunk_store_persist()` replaces that path by synced temporary file and rename. CHUNK handlers pass `c_server_state->ss_state_dir` to `chunk_store_get()` (`chunk.c:900`, and other callers). | A new metadata version at the same path cannot exclude inspected pre-cold-refusal V1/V2/V3 binaries, whose fallback can make a fresh store and later replace the file. An old in-memory `i_chunk_store` also bypasses cold version checking (`chunk_store.c:365-397`). |
| Payload bytes | The POSIX data backend derives `<sb_backend_path>/sb_<sb_id>/ino_<ino>.dat` (`lib/backends/posix_data.c:9-52`). Initial allocation may open the path with `O_TRUNC`, and subsequent operations use the retained data-block file descriptor. `sb_backend_path` is supplied separately to `super_block_alloc()` (`lib/fs/super_block.c:460-485`). | Moving only `chunks/` metadata leaves the old and new programs able to address the same payload inode path. Changing only the payload path leaves competing metadata authority. Open file descriptors can outlive a pathname or configuration switch. |
| Additional identity/state | `chunk_mds_epoch` is under the state directory (`chunk_store.c:212-220`); `dstore.c:1200-1215` copies the configured state path into `ds_state_dir`, and fixed-inventory files also use that root. | A proposed new store must identify which state and backend paths belong to one authority. Their equality is **not** established by these source locations. |

The Reffs exclusion unit is the complete logical store: both state/CHUNK metadata and the backend payload namespace, plus all processes and open handles that can reach them. A private directory name for metadata alone is insufficient. The exact deployed backend combination, configured path values, and old-binary/process inventory are unresolved; this audit does not claim any old binary is running.

## Linux NFSD path and lifetime map

`nfsd_ffv2_reservation_store_root()` pins the reservation's `struct path` and returns its store/export/binding identities (`fs/nfsd/ffv2.c:5677-5710`). `nfsd_ffv2_store_open()` opens four fixed direct children, `super`, `wal`, `payload`, and `custody`, with read/write handles under that root (`ffv2_store.c:6138-6219`). Local inspection/recovery uses the same four names, read-only except for a recovery request (`ffv2_store.c:5979-6050`). The custody check binds file handles and stored identities to that root (`ffv2_store.c:3918-3981`).

The exclusion unit is therefore the pinned root and **all four files together**, including already-open handles and any other host/kernel able to access that storage. A new floor in one super slot does not separate old WAL/payload/custody bytes. The earlier [floor audit](ffv2-linux-canonical-floor-old-reader-audit-20261225.md) shows that some older source revisions could select a legacy alternate slot on decode failure. This is a source-level reason to pair an exclusive new root or external old-reader exclusion with a durable two-slot reader barrier. The exact allowed older kernels, physical image/mount inventory and root handoff authority are unresolved here.

## Reviewable cutover boundary

1. Inventory exact allowed Reffs binaries/processes and Linux kernels/hosts, their configured roots and backend paths, and current open handles. Establish a single owner of each *complete* logical store before any new-format write. A replacement namespace must cover Reffs metadata **and** payload, or Linux's four-file root; preserve old stores byte-for-byte.
2. Define a distinct on-disk checksum representation and accepted-generation metadata, then prove the new reader refuses legacy values without constructing a substitute store. The new representation must not be inferred from algorithm ID alone. The retained predecessor and cold join remain separate design requirements.
3. Validate old-binary refusal or exclusion, new cold readmission, interrupted publication and exact restoration on private disposable copies before writer activation. An already-open old process must be covered by the exclusion proof, not only an old binary's cold open.

This map refines blocked `ds-8a65b`; it selects no Reffs format number, Linux floor, deployment switch, conversion algorithm or live test. The pure encoder/digest commits do not change this gate.
