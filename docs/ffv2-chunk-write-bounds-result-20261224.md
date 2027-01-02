<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 ordinary CHUNK_WRITE bounds

Date: 2026-12-24. Bead: `ds-8w00v`. This follows the CHUNK read
rounding and span checks.

The ordinary CHUNK_WRITE client now plans its chunk count with division
and a remainder bit. It refuses zero chunk or data length and checks
the final wire block offset and per-chunk owner ID before constructing
an RPC. The EC dispatch path uses the same plan before its local/remote
choice. The local short-circuit path also checks the byte offset
product and the final byte of its payload before recording a local
dispatch or calling the writer. The separate CHUNK_WRITE_REPAIR path is
outside this patch and remains held.

Focused synthetic coverage checks exact and partial counts, the full
`uint32_t` data/chunk boundary without allocating it, invalid inputs,
block/owner range refusal, an accepted local byte-span edge, and
refusal before both local and remote dispatch. Failed planning leaves
its output count unchanged.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Ordinary `make -j4`: exit 0
  (`chunk-write-bounds-full-build-20261224.log`).
- Focused test relink: exit 0
  (`chunk-write-bounds-test-build-20261224.log`).
- `ec_pipeline_dispatch_test`: 18/18
  (`chunk-write-bounds-test-20261224.log`).
- Caller regression suites after the committed patch:
  `ps_proxy_pipeline_write_test` 13/13,
  `ps_proxy_pipeline_commit_test` 11/11,
  `ec_pipeline_range_test` 14/14, and
  `ec_pipeline_stripe_test` 17/17. Their logs use the
  `chunk-write-bounds-<suite>-20261224.log` names.
- `git diff --check`: exit 0.

These are offline representation checks, not live DS or cross-peer
qualification. No kernel source, accepted ref, or runtime state changed.
