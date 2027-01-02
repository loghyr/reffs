<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 Proxy progress XDR bounds, 2026-12-24

Bead: `ds-czf9l`.

The split Proxy Server draft declares `PROXY_MAX_ASSIGNMENTS_PER_OP = 64`
and `PROXY_MAX_DESCRIPTOR_BYTES = 4096`. The Reffs
`PROXY_PROGRESS4resok.ppr_assignments` and
`proxy_assignment4.pa_descriptor` XDR declarations now use those limits.
No registration schema, queue delivery, lease handling, or runtime behavior
was changed.

The focused test encodes and decodes each maximum, rejects an over-limit
value during encoding, and rejects an over-limit count or length during
decoding. The generated XDR code passes the named limits to `xdr_array`
and `xdr_bytes`.

Validation: ordinary Reffs build passed; explicitly rebuilt
`proxy_registration_test`; the test passed 40/40 checks, zero failures and
errors. Build and test logs are retained in
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build/` as
`proxy-xdr-bounds-build-20261224.log`,
`proxy-xdr-bounds-test-build-20261224.log`, and
`proxy-xdr-bounds-test-20261224.log`. `git diff --check` passed.

This patch does not address assignment redelivery or registration wire
compatibility. No live Proxy Server or Linux NFSD qualification was run.
