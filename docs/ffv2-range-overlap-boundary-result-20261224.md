<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 range overlap at the address limit

Date: 2026-12-24. Bead: `ds-2bj1a`. The range overlap helper now
caps a mathematical stripe end above `UINT64_MAX` at `UINT64_MAX`
before intersecting it with a validated request end. A valid request
end is at most `UINT64_MAX`, so this cap preserves the intersection
while avoiding wraparound. Ordinary stripe intersections are unchanged.

The range-math fixture now calls the production helper instead of
copying its overlap formula. A new case places a partial final stripe
at the representable address limit and checks the stripe index,
in-stripe offset, caller-data offset, byte count, and RMW classification.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Ordinary `make -j4`: exit 0 (`range-overlap-full-build-20261224.log`).
- Relinked `ec_pipeline_range_test`: 14 checks, 0 failures or errors
  (`range-overlap-test-build-20261224.log`,
  `range-overlap-test-20261224.log`).
- `git diff --check`: exit 0.

This is a pure arithmetic and local-build result. It does not prove
that a remote DS can service a file at that offset. Layout-dependent
block-base representability and actual range I/O remain separate
qualification work. No kernel source, live DS, or accepted ref changed.
