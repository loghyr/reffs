<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# PASSTHROUGH zero-parity stripe admission

Date: 2026-12-24. Bead: `ds-btvwt`. Parent assessment:
`docs/ffv2-simple-profile-range-design-20261224.md`.

The direct per-stripe read/write gate now accepts `m=0` only for
PASSTHROUGH (`EC_ENCODING_STRIPE`). Whole-file and direct per-stripe
writers no longer require a non-NULL parity-pointer allocation when
`m=0`; they skip that allocation and retain the existing zero-iteration
parity loops and cleanup. `EC_ENCODING_REPLICATED` remains refused by
the direct per-stripe gate because its one-block logical range mapping
still needs a separate patch.

The focused layout-mock fixture sends zero-parity PASSTHROUGH read and
write through their direct stripe entries and sees one LAYOUTGET send
for each. The mock then returns `-EIO`. The paired REPLICATED calls
return `-EINVAL` before any send. These observations prove admission
and the retained refusal, not a successful layout or data round trip.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Ordinary `make -j4`: exit 0
  (`passthrough-zero-parity-full-build-20261224.log`).
- Relinked `ps_proxy_creds_forward_test`: 29 checks, 0 failures or errors
  (`passthrough-zero-parity-test-build-20261224.log`,
  `passthrough-zero-parity-test-20261224.log`).
- `git diff --check`: exit 0.

No successful zero-parity range I/O or REPLICATED range behavior is
claimed. A synthetic successful-layout/DS fixture remains needed for
PASSTHROUGH range qualification. No kernel source, live DS, or accepted
ref changed.
