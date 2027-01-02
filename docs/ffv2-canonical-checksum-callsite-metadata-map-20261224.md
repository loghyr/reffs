<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Canonical CHUNK checksum callsite and metadata map

Date: 2026-12-24. Bead: `ds-wbju3`. Published Chunks draft
`e597788be5336d9e013981427cf61ff0fec32e61`; Reffs source
`5b902c1253cfb0b87b96b52f182e1e28d4d621b4`; Linux NFSD source
`cc7b60d2c5c183bdf4e59e89087d755993b553ab`. Both source trees
were clean at inspection. This is a read-only source map; it did not
qualify operational behavior.

The draft's request checksum covers the request condition, full owner
triple, payload ID, effective length and bytes. Its stored checksum
covers the *assigned* generation guard and the generation's owner,
payload ID, length and bytes. A read response separately covers the
transmitted current guard and response fields. These values are not
interchangeable when a guard changes.

## Reffs

| Stage | Current data and call | Integration constraint |
|---|---|---|
| PS WRITE/REPAIR construction | `lib/nfs4/ps/chunk_io.c:205-242,445-473` has owner IDs, payload ID, chunk size, last-chunk length and bytes while filling checksum array; `chunk_checksum_pack_data()` sees only payload bytes. | The caller can assemble the request owner and guard from its request object, including REPAIR's unchecked guard. The helper interface must use the fields actually sent, and compute the last chunk's effective length before hashing. |
| DS WRITE/REPAIR validation | `lib/nfs4/server/chunk.c:597-699` validates checksum array algorithm/length and hashes each payload slice. Its helper arguments omit cohort ID, per-chunk `co_ids`, payload ID and guard. Both handlers call it before `chunk_validate_co_ids()` (`:848-856`, `:3043-3060`). | Canonical validation requires more input and a deliberate validation order: owner-array shape and guard syntax must be valid before using them to construct a checksum header. Merely replacing the hash call in this helper cannot supply the missing fields. Preserve the specified refusal precedence when moving checks. |
| Accepted/stored generation | `chunk.c:1110-1191,3224-3270` assigns the server generation and builds a block with owner triple, payload ID, actual length and algorithm. It currently copies the request checksum into the block. V3 `chunk_store.c:290-350` persists those fields and the copied value. | This is a possible point to calculate a *new* checksum after assigning the guard, but V3 has no coverage-version tag. Replacing the copied value in place would cause old payload-only records to be interpreted under new semantics. The format/cold-read policy in `ds-8a65b` remains required. |
| Read and synthetic hole | `chunk.c:1450-1520,1586-1605` has block metadata and bytes, verifies stored payload-only checksum, and returns the stored checksum value. A hole has zeroed owner/guard metadata, zero payload ID and a zero-filled chunk, but hashes only the zero payload. PS `chunk_io.c:776-792` verifies the returned payload only. | A successful read must validate the stored representation before computing a distinct response checksum over the transmitted guard and response fields. A synthetic NOENT has no persisted generation; it needs only response-input computation. The PS must verify response fields and bytes together. The unresolved CHUNK_READ short-prefix/result-shape gate remains separate. |

## Linux NFSD prototype

| Stage | Current data and call | Integration constraint |
|---|---|---|
| NFSD request and store entry | `fs/nfsd/nfs4proc.c:4250-4302` forms a write request with owner, prior-guard condition, payload ID, checksum and payload. `ffv2_prototype.c:1190-1228` transfers those fields to `nfsd_ffv2_store_write`. `ffv2_store.c:4985-4988` validates only content bytes via `nfsd_ffv2_store_checksum_valid()`. | The full request inputs are present across this boundary, but the current checker signature receives only algorithm, checksum, content and length. A canonical checker must encode the validated request fields, including unchecked guard form and per-chunk effective length. |
| Retained payload and WAL/result | `ffv2_store.c:5040-5082` assigns `entry.generation` and result guard, then copies request checksum to the result entry and payload record. `ffv2_store.h:371-382` payload record contains content, its CRC32C and request checksum, but no generation guard or owner. The visible chunk (`:430-452`) carries owner, payload ID and current guard; a WAL entry also carries metadata. | The payload record alone cannot independently reconstruct the stored canonical header. A cold validator needs a proven link to the matching accepted-generation metadata. A later current guard is not automatically the accepted guard of an older payload. The metadata join, atomic publication and on-disk coverage/version transition must be specified before changing the stored check. |
| Cold check and read result | `ffv2_store.c:1428-1495` checks the payload-only checksum; `ffv2_prototype.c:795-845` checks visible bytes against that checksum and a separate content CRC32C, then writes a new payload-only CRC32 to `cr_checksum`. The same loop creates a zero-filled NOENT payload with zero metadata. | The response loop has owner, current guard, payload ID and effective length, so it can construct a response-input checksum after validating the matching stored generation. The stored validation prerequisite cannot be replaced by recomputing a response CRC. Synthetic NOENT has no stored check and uses its zero response fields. |

## Scope and next proof

The new pure Reffs encoder/digest and eight-case JSON corpus provide
byte-level reference values, including the separate stored and NOENT
contexts. They are not called by production handlers. The Linux
source still admits floor 4 (`ffv2_store.h:70-71`); floor 5 appears as
inactive private syntax (`:997-998`), not an authorized format cutover.
An exact retained-record schema and old-reader refusal proof are
still needed before either implementation treats existing bytes as
canonical. Cross-peer tests must compare the same request, stored and
response inputs and prove a guard change cannot cause an old
generation to be validated against the wrong metadata. This report
selects no on-disk format or migration policy.
