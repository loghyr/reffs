<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 block offset and count representability plan

Date: 2026-12-24. Bead: `ds-n66yj`. Read-only assessment of Reffs
`01379f4f`, after checked stripe rounding and loss-mask indexing.
No source, build, or runtime state changed for this assessment.

## Observed type boundaries

`ds_chunk_write`, `ds_chunk_write_repair`, `ds_chunk_finalize`, and
`ds_chunk_commit` accept a `uint64_t` block offset, a `uint32_t` count
where applicable, and a `uint32_t` owner ID. The XDR uses `offset4`
and `count4` for CHUNK FINALIZE/COMMIT. The pipeline currently derives
the owner ID from a stripe's base block, then casts it to `uint32_t`.
Whole-file write and repair also cast `nstripes * blocks_per_stripe` to
`uint32_t` for the final range. These casts have no preceding
representability check in the inspected paths.

Let `B = ceil(ds_stride / chunk_size)`, after the nonzero chunk-size
fallback. `B` is the per-stripe block stride. Derive it as a quotient
plus a nonzero-remainder bit, not by an unchecked `a+b-1` expression.
For each path, the admission checks should use the actual layout's
chunk size and the maximum encoded shard's `ds_stride`:

| Path | Required pre-dispatch check | Location and cleanup |
| --- | --- | --- |
| Whole-file write | `B>=1` and `nstripes <= UINT32_MAX / B`. This bounds the final count and each stripe base used as a 32-bit owner ID. | After codec/layout and stride discovery, before the first CHUNK_WRITE; use the existing allocation/connection cleanup path. A check only at FINALIZE would be too late after payload writes. |
| Whole-file repair | Same bound with `file_len`'s stripe count; require the selected repair mask to have an encodable target. | After codec/layout and stride discovery, before the first CHUNK_READ or WRITE_REPAIR; use `rc_conns`/layout cleanup. |
| One-stripe write and range write | `stripe_no <= UINT32_MAX / B` before the first CHUNK_WRITE, because the base block is copied to the owner ID. The range caller should reject an unrepresentable last stripe before making the first range mutation. | Shared context or private context uses the same stripe check and its existing cleanup labels. |
| Reads and local short circuit | Check multiplication before forming a 64-bit block base, and check `block_offset <= UINT64_MAX / chunk_size` before converting a block offset to local byte offset. | Before the relevant CHUNK_READ/local callback; preserve the existing read cleanup. |

The current range path computes `last_stripe` from a byte offset and
length before acquiring a layout, but `B` depends on that layout.
A whole-range precheck therefore belongs after layout discovery and
before the first per-stripe read/write. Checking each stripe only as
it is reached would allow a partial range mutation before a later
representability refusal.

## Validation and limits for a later patch

Use a pure checked block-plan helper with fixed expected results at
the `UINT32_MAX/B` boundary, one past it, and non-dividing strides.
Then use mocked layout/CHUNK call counters to show refusal occurs
before the first payload operation, alongside a valid small twin.
Verify cleanup of the acquired layout and connections on refusal.
The tests should not require allocating a huge file or running a DS.

The draft and current local source do not establish a single maximum
file size or chunk size for every layout. This plan uses the actual
wire/API integer widths, not an invented byte cap. It does not settle
the larger `DIV_CEIL` call-site audit, zero-length write semantics,
on-disk format, or runtime qualification. No source activation is
implied by the plan.
