<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 partial backend-write recovery boundary

Date: 2026-12-24. Bead: `ds-qnljj`. Read-only assessment of Reffs at
`531d624f9b02558372fba7dea8662760f19c8a2c` and the split
Chunks draft at local tip `ee0214b7c80b`. No source, build output,
stored data or runtime state changed for this assessment.

## Current publication sequence

In `lib/nfs4/server/chunk.c`, ordinary CHUNK_WRITE validates the payload,
owner list, extent, trust and existing block conflicts before entering
the data-block write. It then creates or overwrites the inode's data
block, advances `i_size`, allocates response arrays, and writes each
PENDING record to the in-memory chunk store. `chunk_store_write()` in
`lib/nfs4/server/chunk_store.c` marks that store dirty; separate
FINALIZE and COMMIT handlers call `chunk_store_persist()`. The inspected
CHUNK_WRITE handler has no one-step durable publication joining the
payload, inode size and all affected block records.

| Failure point | Source-grounded state after refusal |
| --- | --- |
| Initial POSIX data-block allocation | `posix_data_db_alloc()` opens with `O_TRUNC` and makes one `pwrite`. It checks exact length, but on a positive short return uses `-errno`; `errno` need not describe that short return, so an apparent zero return is possible if it is zero. The created file may already contain partial bytes. The caller maps a null data block to `NFS4ERR_NOSPC` regardless of the allocation error. |
| Existing-block backend write | `posix_data_db_write()` can return a positive partial count after an error, with an extended backing size. The new exact-count checks in ordinary CHUNK_WRITE and local short-circuit WRITE refuse success and leave the next metadata/size step undone. They do not restore bytes already written. |
| After a full payload write | CHUNK_WRITE advances `i_size` before allocating the three result arrays and before its per-block `chunk_store_write()` loop. Allocation or a later store-growth failure can therefore leave payload and size changed without a complete matching block-record set. Earlier records in a multi-block loop may already have changed. |
| Later restart/read | The current format has one current block record and in-place payload bytes, with no retained predecessor. The updated CHUNK_READ refuses a short backing read with `NFS4ERR_IO` and a checksum mismatch with empty per-chunk `PAYLOAD_NOT_ATOMIC`. This detects many incomplete states when a stored checksum exists; checksum-free blocks remain permitted by the validator, so it is not a universal rollback or integrity proof. |

The PS local callback writes the data block and inode size directly. It
does not itself append a chunk-store transaction record. Its exact-count
refusal prevents false success on a short backend return, but does not
make it equivalent to a durable CHUNK_WRITE transaction.

## Required next sequence

1. Correct initial POSIX allocation's short-write error handling and
   distinguish allocation failures from `NOSPC` where the caller has
   enough information. Test a positive short return and a real error
   through an injectable backend boundary. Keep the original failure
   evidence. This is a bounded immediate error-reporting repair, not
   rollback.
2. Define a versioned payload-generation record with the full owner
   association and retained predecessor. A staged candidate must not
   replace the last known-good payload before its bytes and checksum
   are durable. The exact staging mechanism and disk format require a
   separate design decision; the current format cannot reconstruct
   overwritten predecessor bytes from metadata alone.
3. Specify one durable publication order for payload, inode length,
   block metadata and CHUNK_WRITE result, including the multi-block
   all-or-partial rule. On an indeterminate transition, fence reads or
   return a persistent recovery-required state rather than infer that
   a successful return or a dirty in-memory record proves durability.
   Align the local shortcut with this same contract or keep it held.
4. Qualify cold-open behavior at each publication boundary using a
   private fixture image. The selected version must be complete, have
   the intended owner and checksum, and never mix predecessor metadata
   with successor bytes. Add retry and cleanup tests that verify
   unreachable staged generations are reclaimed only after the
   authoritative version is known.

The proposed staging and publication rules are design requirements,
not implemented or measured mechanisms. This report does not claim
atomic write rollback, durable repair, cold recovery, working locks,
or live DS qualification. The current result is narrower: obvious
short writes no longer report success, and checked reads refuse
incomplete or mismatched payloads when the corresponding checks apply.
