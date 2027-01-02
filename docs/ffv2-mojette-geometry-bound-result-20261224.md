<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Mojette constructor geometry bound

Date: 2026-12-24. Bead: `ds-kgqsq`. `mojette_create` used to add `int k+m`
before checking either operand. It now rejects nonpositive operands and
widths beyond `MOJ_MAX_STRIPE_WIDTH` through a subtraction comparison,
then computes the sum. The existing 64-shard cap and direction-generation
behavior for valid inputs are unchanged.

One focused fixture exercises large positive operands for systematic and
non-systematic constructors, the first width above the cap, and the
boundary-valid `k=1,m=63` constructor. It destroys constructed codecs.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Ordinary `make -j4`: exit 0 (`mojette-bound-full-build-20261224.log`).
- Relinked `mojette_encoding_test`: 21 checks, 0 failures or errors
  (`mojette-bound-test-build-20261224.log`,
  `mojette-bound-test-20261224.log`).
- `git diff --check`: exit 0.

This is local constructor validation. It does not change Mojette
directions, establish split-draft parity for retained data, or claim
runtime qualification. No kernel source, live DS, or accepted ref changed.
