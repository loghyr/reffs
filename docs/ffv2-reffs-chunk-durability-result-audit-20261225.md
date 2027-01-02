<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs CHUNK write durability-result audit

Read-only audit for `ds-qa64o`, 2026-12-25. Chunks draft `e597788be5336d9e013981427cf61ff0fec32e61`; Reffs source `f13b8819d544bf0ddd99a87259f7cfe8b12721c6`. No build, source, or runtime action belongs to this audit.

The split draft says `cwr_committed` and `cwrr_committed` report the level **actually applied** and must be at least the requested stable level (CHUNK_WRITE around lines 7016-7020, stability around 7074-7104; REPAIR around 7411-7414 and 7470-7472). `FILE_SYNC4` covers payload **and** chunk-store metadata before return; `DATA_SYNC4` covers payload and enough metadata to retrieve it, including the owner-to-index association.

| Current source path | Established observation | Consequence against that contract |
|---|---|---|
| `lib/nfs4/server/chunk.c:1070-1105,1288-1327` | Nonempty CHUNK_WRITE writes the data block, updates block metadata in memory, then returns `FILE_SYNC4` when requested or `UNSTABLE4` for every other request. It contains no call to sync the payload or persist chunk-store metadata before that result. | A `DATA_SYNC4` request is explicitly reported below its requested level. The source does not establish the promised `FILE_SYNC4` durability for nonempty writes. |
| `chunk.c:3180-3215,3299-3320` | REPAIR follows the analogous payload/in-memory metadata sequence and result mapping. | The same status and durability gap applies to its private implementation; wire repair remains gated independently. |
| `lib/backends/posix_data.c:95-132,250-285` | Initial and subsequent POSIX payload writes use `pwrite`; this backend file has no `fdatasync`/`fsync` call in those write functions. `lib/fs/data_block.c:115-124` forwards a write to the backend. | A successful POSIX write alone is not evidence that the requested stable level was applied. This audit does not assert which backend was used in any deployment. |
| `lib/nfs4/server/chunk.c:1771,1924` and `lib/nfs4/server/chunk_store.c:609-715` | Later lifecycle handlers persist chunk metadata through a synced temporary file and rename, with directory sync. | Later persistence cannot justify an earlier CHUNK_WRITE response that claimed a stable level at return time. |

The newly added zero-byte ordinary WRITE path is a separate no-op: it changes no payload or owner association and reports `FILE_SYNC4` for that empty result. This audit's nonempty-write concern does not derive a loss event from that no-op.

The corrective design must bind each accepted payload generation and its owner-to-index association to one durable publication point before a `FILE_SYNC4`/`DATA_SYNC4` response. It needs an explicit per-backend sync capability or a refusal on backends that cannot meet the requested level, exact handling of partial and failed syncs, and retained-predecessor recovery when an in-place payload write fails. The existing [retained-generation publication design](ffv2-retained-generation-publication-design-20261224.md) sketches a versioned immutable-payload/manifest path; it is not implemented. Status-label changes alone would not make the bytes durable. Test that path on private disposable copies with independent cold checks before claiming stable writes.

No observed power-loss failure, deployed-backend inventory, or live DS qualification is claimed. Nonempty CHUNK_WRITE durability remains unqualified, and REPAIR activation remains held.
