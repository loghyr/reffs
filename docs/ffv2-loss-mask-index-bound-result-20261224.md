<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 loss-mask index bound

Date: 2026-12-24. Bead: `ds-67trw`. The whole-file read and repair
paths now use `ec_shard_mask_has` for all five per-position mask checks.
It tests `index < 64` before shifting a `uint64_t`. Positions 0–63 keep
their previous selection meaning; positions above 63 are not selected
by this API's 64-bit mask. No layout ceiling, codec, or wire format
changed.

The production helper is tested at a selected low bit, an unset low
bit, bit 63, indices 64 and 254, `SIZE_MAX`, and an empty mask.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Ordinary `make -j4`: exit 0 (`loss-mask-bound-full-build-20261224.log`).
- Relinked `ec_pipeline_stripe_test`: 13 checks, 0 failures or errors
  (`loss-mask-bound-test-build-20261224.log`,
  `loss-mask-bound-test-20261224.log`).
- `git diff --check`: exit 0.

The focused suite verifies mask membership and source call-site use. It
does not establish a full >64-shard layout, degraded read, repair, or
runtime result. No kernel source, live DS, or accepted ref changed.
