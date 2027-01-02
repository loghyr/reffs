<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 repair mask geometry bound

Date: 2026-12-24. Bead: `ds-nrz2o`. `ec_repair_encoding` now checks
positive `k,m` and the 255-shard ceiling with subtraction before it
adds them to form a loss mask. Invalid geometry returns `-EINVAL`
before the file-open path. The existing loss count and repair logic
remain unchanged for valid geometry.

The focused fixture passes an absent session and large invalid geometry;
all cases return `-EINVAL` before attempting file I/O. The fixture does
not run a repair and does not change the held runtime state.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Ordinary `make -j4`: exit 0 (`repair-mask-bound-full-build-20261224.log`).
- Relinked `ps_proxy_creds_forward_test`: 27 checks, 0 failures or errors
  (`repair-mask-bound-test-build-20261224.log`,
  `repair-mask-bound-test-20261224.log`).
- `git diff --check`: exit 0.

No kernel source, live DS, or accepted ref changed. This is input
validation, not repair qualification.
