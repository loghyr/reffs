<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 range-writer block-base check

Date: 2026-12-24. Bead: `ds-j0lt1`. Parent design:
`docs/ffv2-block-offset-boundary-design-20261224.md`.

`ec_checked_block_base` derives the v2 blocks per stripe from the
actual encoded stride and layout chunk size. It refuses a stripe
number whose base cannot fit the `uint32_t` owner ID, before publishing
the block base or owner ID. The direct stripe writer calls this after
layout/stride discovery and before its first CHUNK_WRITE. Its CHUNK
payload and FINALIZE/COMMIT calls then use the checked base and owner.

The range writer checks its **last** stripe after obtaining the shared
layout and before its first RMW read or write. Since the per-stripe
block count is positive, passing that last-stripe check also bounds
every earlier stripe in the range. A refusal takes the existing
connection, layout, codec, scratch-buffer and file cleanup path.
The NFSv3 branch and wire format remain unchanged.

The production helper's focused control checks a non-dividing stride,
the last representable two-block-per-stripe base, the next base, and
invalid chunk size. Failure preserves the previously published base
and owner outputs.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Ordinary `make -j4`: exit 0 (`range-block-base-full-build-20261224.log`).
- Relinked `ec_pipeline_stripe_test`: 15 checks, 0 failures or errors
  (`range-block-base-stripe-test-20261224.log`).
- Relinked `ec_pipeline_range_test`: 14 checks, 0 failures or errors
  (`range-block-base-range-test-20261224.log`). The common build log is
  `range-block-base-test-build-20261224.log`.
- `git diff --check`: exit 0.

The focused tests prove the helper arithmetic and existing range math.
They do not drive an acquired layout with an over-limit stripe through
the entire range writer, nor qualify live CHUNK I/O. Read-only range
offsets and other per-chunk length bounds remain separate work. No
kernel source, live DS, or accepted ref changed.
