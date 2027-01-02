<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs canonical-store file identity: checked publication seam

Current-source update (2026-12-29): both persistent metadata backends now
have a checked regular-file inode-sync callback, and the V1 readers reject
extended inode records. The [dated audit](ffv2-reffs-v4-inode-publication-current-audit-20261229.md)
separates those changes from the still-missing V4 identity and publication
contract. The observations below are from the pinned 2026-12-25 source.

Read-only design input for `ds-8a65b`, at Reffs `e25f098f7d8992c1de273b67dcf752b131ec84b7` and Chunks `e597788be5336d9e013981427cf61ff0fec32e61`. This narrows the first empty-store V4 proposal. It changes no source, format bytes, service or accepted ref.

## Observed source constraint

`struct inode_disk` has no immutable file-incarnation field. Both POSIX and RocksDB persist it as a native C struct. The backend callback is `void (*inode_sync)(struct inode *)`; `inode_sync_to_disk()` is also `void`, and the eviction path ignores any persistence outcome. POSIX `posix_inode_sync()` logs open/write/fdatasync/rename failures without returning them; the inspected inode-meta rename path does not sync its parent directory. RocksDB `rocksdb_inode_sync()` uses synchronous write options but logs a writebatch error without returning it. A caller therefore cannot currently prove that a newly assigned file UUID reached durable inode authority before acknowledging a CHUNK generation.

This is an identified API/lifetime gap, not evidence that any particular existing inode sync failed. The previous [record inventory](ffv2-canonical-store-record-inventory-20261225.md) identifies the other V3 fields and the separate payload backend.

The two backend codecs have different compatibility gates. POSIX writes `reffs_disk_header` version 1 before the native `inode_disk` and rejects another version on load. RocksDB stores the raw `inode_disk` value and rejects a value whose length is not exactly `sizeof(struct inode_disk)`. Appending a UUID to the present C struct is therefore not a safe format migration. A new-root inode codec needs its own explicit version and bounded length in **both** backends, with V1/raw values confined to the preserved legacy root.

## Proposed narrow contract for a new empty root

1. Introduce a versioned **new-root** inode representation with a persisted random file-incarnation UUID and a checked metadata-publication operation for both supported metadata backends. The checked operation must return every open/write/sync/rename/parent-sync failure. For RocksDB it must return the synchronous writebatch outcome. Legacy callers can continue their existing policy, but a canonical CHUNK file cannot advance through a void result.
2. Treat `(store UUID, superblock UUID, file UUID, inode number)` as the file binding. Persist that binding in the authoritative inode record and in an initial, validated empty CHUNK manifest before granting a canonical CHUNK layout or accepting its first write. The manifest's absence or a mismatch after the file is declared CHUNK-capable is a refusal/fence, not permission to create an empty replacement. Define the ordering and failure state explicitly; successful inode sync alone is not successful manifest publication.
3. Stage an immutable accepted-generation payload object and verify it, then publish a manifest snapshot that names the object, its accepted guard, owner, payload ID, effective length, checksum algorithm and **stored canonical** checksum. The request checksum is validated separately and is never copied into that field. A current CAS guard or lock-state update must not mutate the accepted generation's covered fields. Retain a predecessor object until a replacement manifest and any rollback/discharge obligation are durable.
4. Return a stable WRITE/REPAIR success only after the accepted object and binding manifest are durable under the checked operations. An uncertain sync or rename is not success. Cold admission must validate the inode binding, selected manifest and every referenced object; any ambiguity holds the file closed. Unreferenced staging objects may be identified for later lossless cleanup, but a failed operation cannot silently select one as visible.

The proposal does not choose a wire-visible activation switch, an old-store migration, a concrete byte layout, or the exact inode API signature. Before implementation, a design review must pin the new inode and manifest encodings, UUID minting/collision refusal, cross-backend creation/deletion ordering, maximum manifest size, CRC/hash domains, and how an interrupted initial publication is distinguished from a never-enabled file. The complete state-plus-payload root and all old processes/open handles still require exclusive-owner proof. Without these, V4 remains a proposal and the current V3/floor-4 writers stay unchanged.

One narrow API option is a checked inode-publish callback that returns an error and performs a V2 encoding in both persistent backends, while the existing void callback remains for unrelated legacy paths. The canonical caller must also verify the new inode identity on cold load before accepting a manifest. Changing every existing `inode_sync()` caller to return `int` is another option, but it still requires each caller to handle a failed publication rather than merely changing the function type. Neither API option is selected by this note.

## Minimum offline qualification map

On disposable empty roots, verify checked persistence failure propagation in each metadata backend, initial binding publication before CHUNK admission, cold mismatch/absence refusal, immutable object/manifest join, accepted-generation versus current-guard separation, predecessor retention, and restoration after interrupted publication. Compare canonical request, stored and response byte vectors independently for non-NONE algorithms; for `CHECKSUM_ALG_NONE`, verify the same identity and publication rules with an empty digest value. Keep all old V3 roots byte-preserved and outside the new namespace.
