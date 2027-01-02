<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs CHUNK_WRITE per-block acceptance boundary

Read-only design for Bead `ds-3baa5`, source Reffs
`4b24bf86fa78c5bb027a5aeb62da77f0a208e163`, Chunks draft
`b1cb243d389a98de09e425f8410907d8044e915a`. No wire handler or
retained format is changed here.

## Current behavior and the required difference

The draft's **Per-Block Acceptance Semantics** says a structurally valid
CHUNK_WRITE that the server can evaluate has top-level `NFS4_OK`, one status,
activation flag and echoed owner per requested chunk, and `cwr_count` equal
to the number accepted. A guard or other local failure rejects its own chunk
without persisting that chunk's payload. The server evaluates chunks
independently; it does not hold a file-wide lock across their evaluation
(`draft-haynes-nfsv4-flexfiles-v2-chunks.md:7280-7330`). A guard-loss
recovery can roll back accepted positions across the transaction
(`:3438-3458`). Whole-operation errors remain appropriate when the request
cannot be evaluated at all, such as structural, authorization or response
capacity rejection (`:4435-4510`).

Reffs' V3 handler validates the whole request, checks every target for a
foreign lock, stale guard or foreign PENDING block, and returns an
operation-wide `CHUNK_LOCKED`/`DELAY` before any payload write if one check
fails (`lib/nfs4/server/chunk.c:882-1110`). It reserves all metadata and
result slots, writes the *entire* payload through one `data_block_write`,
then fills the in-memory chunk store one entry at a time, and reports
`cwr_count=nchunks` (`:1112-1156,1160-1371`). It holds `i_attr_mutex`
across that work. The later-block conflict fixture proves this current
no-op behavior, not conformity to the newer continue-and-report rule.

Pre-reserving the store means its later `chunk_store_write()` call should
not need another allocation for any offset in the requested range; that is
an inference from `chunk_store_reserve()` and `chunk_store_write()` in
`lib/nfs4/server/chunk_store.c:466-487`, not a durable-success guarantee.
The POSIX backend may have written a prefix before `pwrite` reports a
short/error result (`lib/backends/posix_data.c:251-291`). Therefore,
splitting the current bulk write into smaller in-place writes and filling
per-block status arrays would not by itself ensure rejected chunks retain
their old visible payload or permit an exact cold result after interruption.

## Implementation boundary

1. Before mutation, check the whole request, trusted origin, nominal
   geometry, complete response bound and available result storage. A
   whole-operation refusal at this stage encodes only its selected XDR
   error arm and leaves data and metadata unchanged.
2. Evaluate each position under its own serialization boundary. Preserve
   the requested cohort/client/co-id in every result slot. A failed
   position reports its status with activation `FALSE` and no newly
   selected generation. An accepted position must have a complete payload
   and owner-to-index association before it is counted. Avoid a file-wide
   lock across per-block evaluation; serialize only the exact chunk state
   and any short shared publication step.
3. Stage each accepted payload away from the old visible bytes. A short
   backend write or checksum/metadata failure must leave the old selected
   generation readable and the failed slot unaccepted. Persist and verify
   the generation and its owner association at the requested durability
   level before publishing it. A shared manifest/selector publication must
   make the accepted subset and its result receipt agree. A failure or
   uncertain outcome after selector publication requires cold
   reconciliation; it cannot be reported as an ordinary no-op merely
   because a local call returned an error.
4. Only after the selected result and required durability are known may
   the server return `NFS4_OK` with full arrays and the counted successes.
   The client already validates full cardinality and non-prefix accepted
   indices in `lib/nfs4/ps/chunk_result.c:13-60`, but production result
   replay across restart remains a separate requirement.

The provisional V4 manifest/object/`CURRENT` design in
`docs/ffv2-reffs-v4-empty-store-layout-proposal-20261225.md` provides a
possible copy-on-write direction, but its exact record bytes, originating
authority, result receipt, selector recovery and old-reader exclusion are
still unresolved. The experimental Python result-shape checker
(`scripts/chunk_v4_result_model.py`) tests array and manifest joins; it is
not a production writer. Do not retrofit mixed success into the current V3
in-place payload path or admit V4 on the strength of this note.

## Focused qualification when those prerequisites exist

Use an offline two-position fixture with one accepted and one locally
rejected position, then the inverse order. Check full arrays, echoed
owners, activation flags, `cwr_count`, old visible bytes at the rejected
position, and the selected generation at the accepted position. Repeat
with a backend short write, a metadata-publication refusal, and a cold
reopen of each durable publication boundary; each observation must agree
with the returned result or remain explicitly uncertain and fenced. A
same-owner retry must find the same accepted result without minting a new
guard. These are qualification requirements, not claims that those tests
or persistence mechanisms exist today.
