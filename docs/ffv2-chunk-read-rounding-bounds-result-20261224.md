<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Checked FFv2 CHUNK read sizing and offsets

Date: 2026-12-24. Bead: `ds-xekl8`. Parent arithmetic assessment:
`docs/ffv2-pipeline-arithmetic-audit-20261224.md`.

The direct-stripe reader, whole-file reader, and repair reader now use
one checked calculation for the number of CHUNK blocks and the rounded
reply buffer size. It divides before adding a remainder bit, checks the
`uint32_t` CHUNK byte/count fields and `size_t` multiplication, and
publishes output values only on success. The old `a+b-1` ceiling macro
is removed. The whole-file reader also checks its last stripe's block
base with the existing byte-offset helper before its first DS read,
and derives each stripe's base through that helper. Failure follows
the existing layout/session/shard cleanup paths.

The pure helper fixture covers exact and partial blocks, a maximum
wire chunk size without allocating it, invalid zero/null inputs, and
word-size-specific overflow while checking that failed calls do not
change output values. A synthetic successful-layout fixture gives the
whole-file reader an unrepresentable last block base and checks that
it refuses before any CHUNK_READ, without allocating a large buffer.
That integration case is compiled on 64-bit `size_t` hosts.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Ordinary `make -j4`: exit 0
  (`chunk-read-rounding-full-build-20261224.log`).
- Focused relink: exit 0
  (`chunk-read-rounding-tests-build-20261224.log`, and
  `chunk-read-rounding-test-relink-20261224.log`).
- `ec_pipeline_stripe_test` 17/17;
  `ps_proxy_terminal_read_test` 21/21;
  `ec_pipeline_dispatch_test` 15/15;
  `ec_pipeline_range_test` 14/14. Their logs use the
  `chunk-read-rounding-*-20261224.log` names.
- `git diff --check`: exit 0.

The preflight proves the last stripe's **base** byte offset fits; it
does not establish every possible full request span or a live DS
result. The layout's chunk size is not given an invented protocol cap.
No kernel source, accepted ref, or runtime state changed.
