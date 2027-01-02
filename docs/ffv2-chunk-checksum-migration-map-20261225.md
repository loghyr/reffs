<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Split CHUNK checksum migration map

Read-only audit for `ds-vwwz6`, 2026-12-25. Source pins: split Chunks draft `e597788be5336d9e013981427cf61ff0fec32e61`, Reffs `aea087d082b640ecb9a9b88683a28d5916e67fdd`, Linux NFSD `bdfb3f6b60652a681fa300d760cf631114003489`. No source, build, or runtime change belongs to this audit.

## Published contract

The Chunks draft's `sec-checksum4` (around lines 4146-4220) defines distinct canonical XDR headers for a WRITE/REPAIR request and a stored generation. Both append exactly `effective_len` payload bytes. A supplied request checksum is checked before acceptance; after assigning the new guard, the server computes and persists a *different* stored checksum. CHUNK_READ validates that stored checksum before constructing a successful response, then computes a checksum over the transmitted response fields. The client verifies the response representation. Empty request-checksum arrays still require a stored checksum. A valid request with a bad checksum value reports `NFS4ERR_IO` in that chunk's status slot (around lines 6968-6985). These are separate inputs; the request guard cannot stand in for the newly assigned guard.

## Current implementation boundaries

| Boundary | Reffs | Linux NFSD prototype |
|---|---|---|
| Request checksum construction | `lib/nfs4/ps/chunk_io.c` around 235 and 466 uses `chunk_checksum_pack_data()` over payload bytes only for WRITE and REPAIR. | `fs/nfsd/ffv2_store.c:1475-1605` has pure canonical request/generation input and digest helpers, but the prototype write path still calls the older payload-only `nfsd_ffv2_store_checksum_valid()` at `:5134-5137`. |
| Request validation/status | Reffs `lib/nfs4/server/chunk.c:654-695` validates checksum shape then checks payload-only values; a mismatch returns top-level INVAL before result arrays. Linux `ffv2_store.c:5134-5137` combines checksum mismatch with geometry and admission refusal as `-EINVAL`; `ffv2_prototype.c:1224-1235` maps that shared result to a per-item refusal, without a distinct checksum-value IO status. |
| Stored checksum | Reffs `chunk.c:1119-1191` and `:3207-3270` copy client checksum bytes to the stored block, or retain NONE/zero length when none supplied. V3 block format is fixed by `lib/nfs4/include/nfs4/chunk_store.h:136` and checked by `lib/nfs4/server/chunk_store.c:755`. | Linux `ffv2_store.c:5217-5228` copies request checksum bytes into WAL result and payload records. The older checker in `:1428-1472` covers payload only. |
| Read validation/response | Reffs `chunk.c:1507-1510` returns stored checksum, `:1590-1614` verifies it over payload bytes; synthetic holes get payload-only checksums at `:1494`. PS checks returned bytes with payload-only `chunk_checksum_verify()` at `lib/nfs4/ps/chunk_io.c:785`. | Linux `ffv2_prototype.c:825-850` validates visible content with the older payload-only checker and emits a fresh payload-only CRC32 for the response. Its integrity-error branch preserves an empty payload, but does not prove canonical stored-header verification. |
| Wire shape | Reffs supports multi-chunk arrays, but the current checksum precheck can reject the entire operation. | `fs/nfsd/nfs4xdr.c:2799-2855` accepts one WRITE/REPAIR item and requires one checksum entry, so it does not yet implement empty checksum arrays or multi-item continuation. |

## Dependency order for source work

1. Keep old persisted bytes identifiable. Current stored values were calculated over payload-only inputs or copied from request values. Interpreting them as new canonical stored checksums would reject retained data. Define a compatible format/version or explicit migration boundary before replacing read verification. This is a compatibility requirement inferred from the different input definitions, not evidence that any migration has been tested.
2. Wire request-side canonical construction in clients and validation in servers together, with independent fixed vectors for guarded and unguarded WRITE and REPAIR, malformed checksum shape, and bad value. Preserve the distinction between top-level malformed request and per-chunk valid-shape checksum failure.
3. After a new guard is assigned, calculate the stored-generation checksum from the accepted guard, owner, payload identifier, length and payload; publish it atomically with the matching metadata and payload. For empty request arrays, choose the layout's algorithm and still persist that stored checksum. Version-aware readers must validate the matching old or new format.
4. Recompute the response checksum from the fields actually returned, including current `cr_guard` even when it differs from the stored generation's guard. Client verification must use the same representation. Synthetic holes need the response representation, without a persisted generation.
5. Validate both formats and their boundary cases before any live interoperability claim; the existing UML/store and Reffs host suite results do not qualify this migration.

The earlier result-shape audit is `docs/ffv2-chunk-checksum-result-semantics-audit-20261224.md`. This map does not resolve the separate CHUNK_READ aggregate reply budget or nominal-stride policy, and does not authorize wire repair or live runtime.
