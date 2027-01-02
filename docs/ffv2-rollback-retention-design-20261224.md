<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs CHUNK_ROLLBACK retention prerequisite (2026-12-24)

Bead `ds-8fjvs`. Inputs: Chunks draft `ee0214b7c80b`, especially
`CHUNK_ROLLBACK` Results, Deletion Atomicity, and Retained Predecessor;
integrated Reffs source `240e282c755ea6e0582250dc7e7439c7f22bcdb6`.
This is read-only source/design assessment, not a source or runtime
qualification.

## Current boundary

Reffs' `chunk_store_header` and `chunk_block_disk` use format version
3 and one block record indexed by current chunk offset. The payload
is stored in the inode data block at that offset. The ordinary and
repair write handlers write payload bytes at the chunk offset, then
replace the block's current metadata. The inspected format has no
separate retained predecessor payload or owner-to-index association.

`chunk_store_rollback()` scans the requested range for one matching
owner triple. For PENDING or FINALIZED it changes the matched current
record to EMPTY; for COMMITTED it returns `-ENOTSUP`. The server
handler iterates requested owners, stops on the first failure, and
returns a top-level error. Its successful XDR result has a verifier
only. No focused `chunk_test` assertion for a CHUNK_ROLLBACK reply or
retained predecessor was found in the inspected test source.

The draft requires one co-indexed `crr_chunk_status` per requested
owner, with the top-level status successful when each entry was
evaluated. It defines owner-to-index association, atomic deletion of
payload and association, and restoration of a retained COMMITTED
predecessor under its original triple. The current in-place payload
write and single current metadata record cannot support that
restoration by adding a result array alone. The draft also separates
`INVAL` from `NO_PREDECESSOR` according to the observable release
scope; a simple lookup miss is insufficient to prove which applies.

## Bounded implementation sequence

1. Specify a versioned payload-and-owner record model. A retained
   generation must keep both its payload and full owner-to-index
   association until the chosen release rule permits both to go.
   Account for current, pending, finalized, displaced COMMITTED, and
   explicit invalidation states. Decide how the inode data block and
   any new generation storage become one durable publication unit.
2. Define upgrade/refusal behavior for format-v3 files. The source
   does not show enough retained bytes to reconstruct an older
   predecessor after an in-place overwrite. Do not infer one from
   metadata alone. Require an explicit version transition and a
   cold-open rule before new rollback semantics can be advertised.
3. Implement owner-scoped lookup and per-entry evaluation before
   changing the successful reply. Preserve original chunk indices,
   return one status per requested owner, and keep global admission
   failures distinct from evaluable per-entry outcomes. Tie deletion
   and restored-current publication to one durable transition.
4. Add the `crr_chunk_status<>` XDR arm and update generated types,
   result allocation/freeing, callers, and tests together. A
   coordinated prototype cutover can refuse old peers; no mixed-wire
   compatibility was established by this assessment.
5. Validate retained and absent predecessor cases, multiple owners
   in one request, released-triple repeat calls, lock/escrow custody,
   persistence errors, and cold recovery after each publication
   boundary. Preserve the original owner triple on a restored
   generation and verify that discarded successors do not reappear.

The exact persistence mechanism, release authority, and old-file
migration policy still require a design decision. No estimate of
storage cost or crash window is made here. Until these are specified
and qualified, a result-field patch cannot establish the split
draft's rollback guarantee. CHUNK_WRITE_REPAIR's separate owner-array
and partial-result gaps remain open as recorded in the XDR audit.
