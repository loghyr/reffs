<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# RS constructor geometry bound

Date: 2026-12-24. Bead: `ds-7xp63`. The split RS draft caps `k+m` at
255. The constructor now validates positive operands and compares `k` to
`255-m` after bounding `m`, so invalid positive `int` values are refused
without evaluating an overflowing `k+m` expression. Valid matrix and
encoding paths are unchanged.

The focused invalid-input fixture now checks `INT_MAX` on each operand,
both operands together, and the first invalid `m=255` case. It also
constructs and destroys the boundary-valid `k=1,m=254` codec. The
existing draft expected-byte vectors remain in the same suite.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Ordinary `make -j4`: exit 0 (`rs-bound-full-build-20261224.log`).
- Relinked `rs_test`: 11 checks, 0 failures or errors
  (`rs-bound-test-build-20261224.log`, `rs-bound-test-20261224.log`).
- `git diff --check`: exit 0.

This is local constructor validation, not a full `k,m` conformance or
wire/runtime claim. No kernel source, live DS, or accepted ref changed.
