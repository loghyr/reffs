<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Checked FFv2 stripe rounding

Date: 2026-12-24. Bead: `ds-5xeib`. Parent assessment:
`docs/ffv2-pipeline-arithmetic-audit-20261224.md`.

`ec_stripe_round_up` computes a stripe count using quotient and remainder.
For a requested padded byte length, it checks multiplication against
`SIZE_MAX` before publishing either output. Whole-file write uses it
after codec construction and before LAYOUTGET; an unrepresentable padded
length returns `-EOVERFLOW` through codec cleanup. Whole-file read and
repair use its count-only form, replacing addition-based ceiling formulas.
Ordinary lengths retain their previous stripe counts and padding.

The existing stripe-math test now calls the production helper instead of
copying its formula. A new case checks an exact large boundary, the next
unrepresentable round-up, the `stripe_size=1` maximum, and a zero stripe
size. A separate read/write fixture confirms that an unrepresentable
whole-file write returns `-EOVERFLOW` with no mocked LAYOUTGET send.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Ordinary `make -j4`: exit 0 (`stripe-rounding-full-build-20261224.log`).
- Relinked `ec_pipeline_stripe_test`: 12 checks, 0 failures or errors
  (`stripe-rounding-test-build-20261224.log`,
  `stripe-rounding-test-20261224.log`).
- Relinked `ps_proxy_creds_forward_test`: 28 checks, 0 failures or errors
  (`stripe-rounding-dispatch-build-20261224.log`,
  `stripe-rounding-dispatch-test-20261224.log`).
- `git diff --check`: exit 0.

This patch does not establish maximum file size, bound later block-count
narrowing, or qualify runtime I/O. No kernel source, live DS, or accepted
ref changed.
