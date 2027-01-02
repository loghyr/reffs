<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Canonical checksum cutover: current record inventory

Read-only input to `ds-8a65b`. Sources: Reffs `e25f098f7d8992c1de273b67dcf752b131ec84b7`, Linux NFSD StGit `af551f77546e743d3da0e46ce530cb9913723911`, Chunks `e597788be5336d9e013981427cf61ff0fec32e61`. This inventories the existing private formats; it assigns no new disk bytes or format authority.

## Reffs V3

| Object | Current representation and cold check | Canonical cutover consequence |
| --- | --- | --- |
| Inode | `lib/include/reffs/inode.h` has `struct inode_disk` with inode metadata but no immutable file-incarnation or CHUNK coverage field. POSIX and RocksDB persist this native struct through their own backends. | A proposed per-file UUID requires an inode-format and cold-binding rule. Reusing inode number or pathname alone is not a proved binding. |
| CHUNK metadata header | `lib/nfs4/include/nfs4/chunk_store.h` sets `CHUNK_STORE_VERSION` to 3. `struct chunk_store_header` stores magic, version, block count, inode number, nominal stride, per-file checksum algorithm and escrow geometry. `chunk_store_persist()` writes the native struct to `<state_dir>/chunks/<inode>.meta.tmp`, then fixed block and escrow records, syncs, renames and syncs the directory. `chunk_store_load_checked()` requires the exact current version and inode number. | The header has no store/file UUID, checksum-coverage tag, accepted-generation manifest pointer or independent predecessor reference. A header bump at the same path does not by itself exclude old writers. |
| Block metadata | `struct chunk_block_disk` is pinned by `static_assert` to 184 bytes. It carries state, guard generation/client, owner/cohort, payload ID, algorithm/value, effective chunk length, writer client ID and lock/escrow fields. `block_to_disk()` copies those values; the file is written/read as native structs. | The current checksum field has only algorithm/value, not a tag distinguishing request from stored canonical coverage. The record does not identify an immutable payload object or retain an accepted-generation checksum independently of later guard changes. A future V4 layout must define byte order, padding, record length and unknown-field refusal explicitly rather than inheriting the host C layout. |
| Payload | `lib/backends/posix_data.c` derives a separate per-inode data path; CHUNK_WRITE modifies bytes through `data_block_write()` before per-block metadata is written. The metadata file does not contain the payload itself. | Metadata and payload need one publication/identity boundary. Merely replacing the checksum in V3 metadata would relabel bytes with different coverage and would not make overwritten predecessor data available for cold validation. |

These are format properties, not a claim that every configured Reffs deployment uses the POSIX backend. The current `chunk_store_load_checked()` validates header fields and bounded block records; this audit did not find a V3 whole-metadata-file digest in its inspected writer/reader. It does not assert absence of all integrity checks elsewhere.

## Linux current floor

| Object | Current representation and cold check | Canonical cutover consequence |
| --- | --- | --- |
| Super | `NFSD_FFV2_SUPER_RECORD_SIZE` is 360 inside a 4096-byte slot; two slots make the 8192-byte super file. The record includes store/WAL/payload UUIDs, root/export binding, durable byte/LSN boundaries, state and `format_floor`. Production readmission is floor 4; floor 5 is a private syntax-only test value. | Both slots and all four root files must form a reader barrier before a proposed floor 6 writer. The number 6 remains a proposal, not an assigned format. |
| WAL ENTRY | `NFSD_FFV2_ENTRY_RECORD_SIZE` is 540. `ffv2_entry_encode()` writes explicit cursor fields and a record CRC. The entry includes file key, chunk index, transaction/replay identity, admission, owner, generation/predecessor, payload object ID/offset/content length, visible result, checksum algorithm/value and result guard. | A new accepted-generation representation must distinguish checksum coverage and join it to exact guard, owner, payload ID and effective length. Existing result checksum fields alone do not declare canonical coverage. |
| Payload DATA | `NFSD_FFV2_PAYLOAD_DATA_HEADER_SIZE` is 136, followed by content and record CRC, padded to 4096. Explicit fields include store UUID, object ID, content CRC32C, checksum algorithm/value, content length and object size. The frame CRC covers the fixed header; content CRC32C and the current payload checksum are checked separately. The WAL/payload join checks equal result checksum fields. | The content CRC is an independent byte-integrity check, not a canonical CHUNK stored checksum. A new tag and a verified join to accepted-generation metadata are required before interpreting canonical stored bytes. |
| Custody | `nfsd_ffv2_store_open()` opens `super`, `wal`, `payload` and `custody` together under the pinned root. | A proposed new floor cannot be isolated by changing one file while other files or open handles remain under an older owner. |

The current Linux codec uses explicit byte writes/reads and CRC domains; this note does not assert a new record's exact offsets or available spare bytes. It also does not claim that an older kernel or already-open process will reject a new floor. Those exclusions require an allowed-binary/host inventory and complete-root ownership proof.

## Design inputs still missing

Before a format implementation: specify the complete new byte layouts and CRC coverage; durable Reffs store/file incarnation binding; accepted-generation and predecessor publication; Linux record/floor discriminators and complete two-slot barrier; old-process and root exclusion; and a cold refusal or verified conversion policy for V3/floor-4 bytes. The [candidate](ffv2-canonical-empty-store-format-candidate-20261225.md) lists these as gates. No source, format, build, test, service or accepted ref changed for this inventory.
