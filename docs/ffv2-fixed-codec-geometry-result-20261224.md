<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 fixed-codec geometry guard

Date: 2026-12-24. Bead: `ds-kvjxb`. Parent audit:
`docs/ffv2-simple-encoding-profile-audit-20261224.md`.

The pipeline now compares the constructed codec's `ec_k` and `ec_m` with the
caller geometry immediately after construction and before LAYOUTGET. This
applies to whole-file read/write, the internal stripe read/write helpers,
range read/write, and repair. A mismatch returns `-EINVAL` through each
entry's codec cleanup path. No encoding implementation, wire value, layout
format or DS dispatch logic changed.

The focused `ps_proxy_creds_forward_test` fixture checks both read and write
for mismatched `m` on PASSTHROUGH, REPLICATED, XOR and LINUX_MD. Each case
must return `-EINVAL` with zero mocked LAYOUTGET sends. Matching geometry
for the same four codecs must reach the mocked LAYOUTGET once, where the
existing stub returns `-EIO`. These paired observations distinguish the new
geometry refusal from a constructor failure or generic layout failure.

Validation in the configured Reffs build directory:

- `make -j4`: exit 0; log `fixed-codec-geometry-full-build-20261224.log`.
- Focused test binary: 25 checks, 0 failures or errors; log
  `fixed-codec-geometry-test-20261224.log`. The binary was relinked after
  the library build; build log `fixed-codec-geometry-test-build-20261224.log`.
- `git diff --check`: exit 0.

Logs are under `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`.
No live MDS/DS, kernel, runtime or interoperability test was run. The tests
exercise the pre-LAYOUTGET gate and do not establish a complete layout or
payload round trip.
