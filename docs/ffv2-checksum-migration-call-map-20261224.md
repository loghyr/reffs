<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 split checksum migration: implementation call map

Date: 2026-12-24. Bead: `ds-jr3c2`. Read-only source audit at Reffs
`d93e736d4fae9b6214cdded6e5a40dfbf0d7df5c` and Linux NFSD
`cc7b60d2c5c183bdf4e59e89087d755993b553ab`, compared with the
local Chunks draft at `ee0214b7c80b`. No format migration, build, test,
runtime, or stored-data operation was performed.

The draft's `checksum4` section says a stored checksum covers the chunk
header, with its checksum bytes zeroed, followed by payload. The author
has clarified that CHUNK_WRITE's client checksum is a separate request
checksum because the client does not know the guard assigned by the data
server. The draft does not yet define the canonical request fields and
bytes, or the complete stored-header serialization, precisely enough to
make those two inputs interoperable. The map below identifies current
payload-only behavior; it does not invent the missing encoding.

## Current writer, store, and reader path

| Stage | Reffs | Linux NFSD prototype |
| --- | --- | --- |
| Request construction | `lib/nfs4/ps/chunk_io.c` calls `chunk_checksum_pack_data()` for each ordinary and repair write, passing only the chunk payload. | `fs/nfsd/nfs4proc.c` copies the request checksum into `nfsd_ffv2_write_request`. The prototype callback passes its algorithm, length, and bytes to the store. |
| Request verification | `lib/nfs4/server/chunk.c:chunk_write_validate_payload()` validates checksum tags and compares each supplied checksum against payload bytes alone. It permits no checksum array; the caller separately enforces per-file algorithm consistency when one is present. | `fs/nfsd/ffv2_store.c:nfsd_ffv2_store_checksum_valid()` recomputes over `content` alone. The write path calls it before recording the candidate. |
| Persistence | Reffs `chunk_store.c` stores algorithm, length, and checksum value in each `chunk_block_disk` within the version-3 metadata file. Payload bytes reside in the data block. No coverage-version tag distinguishes old payload-only checksums from a future header-plus-payload value. | The store writes algorithm, length, and checksum bytes to its payload/transaction records and carries them into visible versions. It also stores a separate content CRC32C. The current readmission floor is 4; a changed checksum meaning must have an explicit floor/format compatibility decision. |
| Read verification | Reffs `chunk.c` packs the stored checksum into `cr_checksum` and calls `chunk_checksum_verify()` on the data-block payload only; its synthetic zero hole uses `chunk_checksum_pack_data()` on zero bytes. The PS caller in `chunk_io.c` verifies returned payload only. | `ffv2_prototype.c` checks the visible checksum against payload and checks the separate CRC32C. Its wire reply currently computes CRC32 from the read payload and labels it CRC32; `ffv2.c` accepts CRC32 read-result tags. Its synthetic zero hole is also checked over payload. |

The two Linux checks are not equivalent to the draft's stored-header
coverage. Linux's wire `cr_checksum` is synthesized from read bytes,
not copied from the retained checksum tag. The current prototype can
store checksum algorithms supported by the store while its read-result
validator accepts only CRC32. This audit does not establish which
layouts or stored algorithms are reachable in a running deployment.

## Required decisions before source migration

1. Specify exact request and stored checksum inputs: field set, order,
   integer byte order, lengths, checksum-field treatment, and how an
   absent/unchecked guard is represented. Include CHUNK_WRITE_REPAIR,
   short final chunks, and synthetic `NOENT` zero chunks.
2. Decide how a data server validates the client-computable request
   checksum, assigns a guard, computes the stored checksum, and publishes
   both payload and metadata. A payload-only value cannot silently be
   reinterpreted as a stored-header value.
3. Choose retained-format versioning and recovery behavior for both
   stores. Reffs version-3 metadata and Linux's existing payload/WAL
   records persist checksums with the current meaning. Merely changing
   the calculation risks either false corruption reports or missed
   integrity coverage. Define refusal or verified migration for those
   records and for mixed-version peers before a writer uses the new
   value.
4. Update writer, store validator, read verifier, and client together.
   Prove one canonical byte vector per supported algorithm and compare
   two independent implementations. Then check ordinary, repair,
   synthetic-hole, short-final-chunk, and restart paths on private
   fixtures. These are future validation targets, not tests run here.

Successful locks, repair activation, operational DS use, and promotion
remain separate gates. No checksum conformance claim follows from this
call map.
