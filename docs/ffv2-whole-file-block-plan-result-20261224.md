<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 whole-file block-count plan

Date: 2026-12-24. Bead: `ds-qd6jm`. Parent design:
`docs/ffv2-block-offset-boundary-design-20261224.md`.

`ec_checked_block_plan` derives the per-stripe block count with
quotient/remainder and refuses a per-stripe or total count that cannot
fit the `uint32_t` CHUNK count/owner-ID fields. It publishes outputs
only after all checks pass.

Whole-file write calls the helper after discovering the actual layout
chunk size and maximum encoded-shard stride, before its first
CHUNK_WRITE. An unrepresentable plan leaves via the existing nonsystematic
buffer, parity, connection, layout, and codec cleanup sequence. Its
CHUNK_WRITE base offsets and FINALIZE/COMMIT count use the checked
values. Whole-file repair calls the helper after buffer allocation and
stride discovery, before its first CHUNK_READ or WRITE_REPAIR; refusal
frees all shard buffers before the existing connection/layout cleanup.
Its read/write base offsets and final count use the same plan.

The production helper's focused test checks a non-dividing stride,
the last representable two-block-per-stripe total, the next count,
invalid chunk size, and a per-stripe count above `UINT32_MAX` on
platforms whose `size_t` can represent it. Failure leaves the prior
outputs unchanged.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Ordinary `make -j4`: exit 0 (`whole-block-plan-full-build-20261224.log`).
- Relinked `ec_pipeline_stripe_test`: 14 checks, 0 failures or errors
  (`whole-block-plan-test-build-20261224.log`,
  `whole-block-plan-test-20261224.log`).
- Relinked `ps_proxy_creds_forward_test`: 28 checks, 0 failures or errors
  (`whole-block-plan-dispatch-build-20261224.log`,
  `whole-block-plan-dispatch-test-20261224.log`).
- `git diff --check`: exit 0.

The focused tests prove the helper's arithmetic and retain existing
layout-mock behavior. They do not drive an over-limit plan through an
acquired layout, nor qualify CHUNK runtime. Per-stripe/range offsets,
local byte-offset multiplication, and other `DIV_CEIL` sites remain
separate follow-up work. No kernel source, live DS, or accepted ref
changed.
