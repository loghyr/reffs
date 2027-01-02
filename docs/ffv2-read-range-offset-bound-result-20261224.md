<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 read-range offset bounds

Date: 2026-12-24. Bead: `ds-qg9hi`. Parent design:
`docs/ffv2-block-offset-boundary-design-20261224.md`.

`ec_checked_read_block_offset` derives a v2 read block base with a
quotient/remainder stride and checks both the stripe-to-block product
and its later block-to-byte product against `UINT64_MAX`. The direct
per-stripe reader calls it after layout/stride discovery and before
CHUNK_READ. The whole read-range path checks its last stripe after
layout discovery and before the first range read; all earlier stripes
then satisfy the same monotone bound. Refusal follows existing cleanup.

`ec_chunk_read` also checks its local short-circuit block-to-byte
conversion immediately before calling the local read hook, covering
other callers of that helper. Remote CHUNK wire offsets remain 64-bit.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Ordinary `make -j4`: exit 0 (`read-offset-bound-full-build-20261224.log`).
- Relinked stripe suite: 16 checks, 0 failures or errors
  (`read-offset-bound-stripe-test-20261224.log`). Its new pure-helper
  case covers valid, block-product, byte-product, and invalid-size
  results without changing an output on refusal.
- Relinked range suite: 14 checks, 0 failures or errors
  (`read-offset-bound-range-test-20261224.log`).
- Relinked dispatch suite: 15 checks, 0 failures or errors
  (`read-offset-bound-dispatch-test-20261224.log`). Its new synthetic
  local-read case confirms an unrepresentable byte offset is refused
  before the local hook and counter advance.
- `git diff --check`: exit 0.

The same inspection found a distinct profile-binding gap:
`ec_write_stripe_with_file` and `ec_read_stripe_with_file` currently
reject `m=0`. PASSTHROUGH and REPLICATED construct `m=0` codecs, so
their range paths cannot be treated as qualified by the whole-file
tests. That requires a separate fix and checks for zero-parity
allocation/cleanup. No such change is included here.

No live MDS/DS, kernel, runtime, or peer interoperability test was
run. Accepted refs remain unchanged.
