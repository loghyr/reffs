<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 pipeline length-arithmetic audit

Date: 2026-12-24. Bead: `ds-tg0mg`. Read-only inspection of Reffs
`1038dbf4`, primarily `lib/nfs4/ps/ec_pipeline.c`. No source, runtime or
build state was changed for this assessment. The new read/repair entry
guards already bound `k+m` before constructing their initial masks.

## Confirmed source gaps

1. The whole-file write pads by `(data_len + stripe_data - 1) /
   stripe_data * stripe_data` after the layout and DS connections are
   established. It has no check that the addition and resulting product
   fit `size_t` before allocating and copying `data_len` bytes. A checked
   division/remainder round-up is needed. `ec_pipeline_stripe_test`
   currently copies this expression into the test instead of exercising
   the production calculation.
2. Whole-file read and repair compute stripe counts with
   `(buf_len + stripe_data - 1) / stripe_data` and
   `(file_len + stripe_data - 1) / stripe_data`. Neither addition has a
   preceding length bound. A quotient/remainder ceiling calculation
   avoids that addition without altering ordinary cases.
3. Whole-file read evaluates `1ULL << i` while looping over `k+m`
   shards. Repair does the same in four loops. The codecs and v2
   geometry permit more than 64 shard positions, whereas both masks
   are `uint64_t`. The initial mask count truncates to 64 bits, but
   the later per-position shifts have no `i<64` guard. Selection of
   positions >=64 should be explicitly false; it cannot be encoded
   in these masks. This is a source-level bound gap, not evidence of
   an observed runtime failure.
4. Whole-file write and repair narrow the product of stripe count and
   blocks per stride to `uint32_t` for FINALIZE/COMMIT. The code does
   not check that product before narrowing. No measured file-size
   limit or live truncation outcome is inferred here.

## Existing bounds and unresolved assumptions

- `shard_size` is bounded to 1 MiB in the public read/write/repair
  entries. Standard codec constructors bound total shards to at most
  255 (Mojette to 64), and the new fixed-codec guard compares the
  constructed geometry before DS resolution. Those facts bound
  ordinary `k * shard_size` on a 32-bit `size_t`, but do not bound
  `data_len`, `buf_len`, or `file_len` to a safe stripe round-up.
- `DIV_CEIL(a,b)` expands to `(a+b-1)/b` in several per-shard and
  block calculations. Some operands derive from bounded shard sizes;
  some use layout chunk size or caller lengths. Whether every call is
  safe on each supported word size needs a call-site proof before a
  blanket replacement. This report does not assert that every use can
  overflow.
- `ec_chunk_read` multiplies block offset by chunk size for local
  short-circuit I/O. There is no explicit product check at that local
  conversion. A complete file-offset bound needs the layout and
  operation limits; they were not established in this assessment.
- The masks' 64-bit width is an API limit, not a claim that all larger
  layouts are unusable. A protocol or caller may use a layout with
  more than 64 positions and no selected high-index loss. Narrowing
  the layout ceiling would require a separate policy decision.

## Bounded follow-up sequence

1. Add a single checked stripe count/round-up helper used by the
   whole-file write, read, and repair paths. Test exact, partial,
   zero-length, and arithmetic-boundary results through the real
   helper. Refuse an unrepresentable padded length before allocation
   and copy; preserve the existing cleanup path after DS resolution.
2. Use one bounds-aware mask membership helper in all read/repair
   loops and test indices below, at, and above the 64-bit boundary.
   Keep mask semantics for low indices unchanged.
3. Separately prove and guard block-count and byte-offset products
   before narrowing or dispatch. That work needs the intended maximum
   file and chunk geometry; do not substitute an invented limit.

Each patch needs focused source review and local tests. This audit does
not authorize live DS operations or claim runtime qualification.
