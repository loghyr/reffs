<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 read mask geometry bound

Date: 2026-12-24. Bead: `ds-dn8ju`. `ec_read_encoding_with_file` now
validates `k>=1`, `m>=0` and `k+m<=255` using subtraction before adding
the operands or constructing the shard-mask shift. Invalid geometry
returns `-EINVAL` before LAYOUTGET. Valid mask calculation and read
behavior remain unchanged.

The focused fixture checks a large positive `k`, a negative `m`, and
`m=255` at `k=1`; each must refuse with no mocked LAYOUTGET send. The
existing same-suite positive geometry cases reach one mocked layout
request. This validates the refusal boundary without a live server.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Ordinary `make -j4`: exit 0 (`read-mask-bound-full-build-20261224.log`).
- Relinked `ps_proxy_creds_forward_test`: 26 checks, 0 failures or errors
  (`read-mask-bound-test-build-20261224.log`,
  `read-mask-bound-test-20261224.log`).
- `git diff --check`: exit 0.

This is local input validation, not end-to-end read, interop, or runtime
qualification. No kernel source, live DS, or accepted ref changed.
