<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# CHUNK cold-open and durability delta: focused review

Date: 2026-12-24. Bead: `ds-0gy34`. Read-only source review at Reffs
`b56a35cb6ef51cac34d527003d90edfdd35c977e`. I inspected the
checked-load/SETATTR patch `691e16a9`, escrow reply patch `e8299b83`,
initial allocation mapping `93683959`, and metadata/epoch directory-sync
patches `7018965e` and `f9c87406`, with their retained reports. No source,
build output or runtime state changed for this review.

## Actionable finding: loaded block records are not validated

`chunk_store_load_checked()` validates the metadata header, record counts,
full fixed-size reads and escrow-range shape, then calls `disk_to_block()`
for each block without checking its persisted lifecycle state or checksum
length. `disk_to_block()` silently clamps an oversized checksum length to
the value-buffer size. A record can therefore be accepted as a successful
checked load even when those two fields do not match the defined V3 record
contract. The existing cold-open fixture only truncates the header, so its
88/88 suite does not cover this gap.

This narrows the [cold-open refusal result](ffv2-chunk-cold-open-refusal-result-20261224.md):
it proves refusal of the tested malformed header and short records, not
refusal of every malformed block. In the current read path, a state other
than `EMPTY` is not classified as a hole, so an unrecognized state can
reach ordinary per-block processing. That is a source-level correctness
risk; this review did not observe a particular cold read or runtime result.

A bounded follow-up should reject out-of-range persisted states and
checksum lengths before `disk_to_block()` publishes a block, retain the
original metadata, and test that a cold checked load and callers refuse
without creating an empty store or changing the inode. Defining broader
V3 semantic validation, including every flag and cross-field invariant,
requires a separate format decision; this finding does not claim it.

## Other inspected boundaries

- Escrow enumeration measures the current COMPOUND prefix, entry count and
  continuation cookie before allocating the result; its binary search
  reduces a too-large successful page while keeping a forward cursor.
  This review found no new defect in that narrow reply-sizing delta. It
  does not add a stable custody snapshot or new role authorization.
- `chunk_store_persist()` syncs the state directory after ensuring
  `chunks/`, checks the temporary file close, then syncs `chunks/` after
  rename before clearing `cs_dirty`. A directory-sync failure leaves
  `cs_dirty` set. The epoch helper similarly syncs its parent after
  rename, but currently has no production caller. These source checks
  do not establish a retained predecessor or complete rollback sweep.
- The new allocation API keeps negative backend errors for CHUNK_WRITE and
  CHUNK_WRITE_REPAIR while its old pointer API remains for other callers.
  The mapping is a status correction; it does not undo backend side effects
  after a failed initial allocation.

The [current-tip host check](ffv2-split-current-tip-integration-result-20261224.md)
passed selected existing suites, but it did not add the missing per-record
validation witness. No live NFS, kernel, guest, or recovery qualification
was run for this review.
