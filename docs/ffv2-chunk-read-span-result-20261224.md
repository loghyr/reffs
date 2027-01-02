<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 CHUNK read span bounds

Date: 2026-12-24. Bead: `ds-rx3s4`. Parent:
`docs/ffv2-chunk-read-rounding-bounds-result-20261224.md`.

`ec_chunk_read` now refuses a block range whose last block would exceed
`uint64_t` before either local or RPC dispatch. Its local short-circuit
path also checks that the last requested byte fits the `uint64_t` byte
offset representation before recording a short circuit or calling the
local reader. The one-block, 10-byte synthetic edge is accepted when
the full byte span fits and refused when only the starting offset fits.
The two-block wire edge is refused before an RPC send. These are
representation checks; no maximum file length or layout chunk-size
policy was inferred.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Ordinary `make -j4`: exit 0 (`chunk-read-span-full-build-20261224.log`).
- Focused test relink: exit 0
  (`chunk-read-span-test-relink-20261224.log`).
- `ec_pipeline_dispatch_test`: 16/16
  (`chunk-read-span-test-20261224.log`).
- `git diff --check`: exit 0.

The first test invocation linked the previous library object because
only the test target was rebuilt: 15/16 passed, and the new span
assertion failed. The corrected command rebuilt the library and relinked
the test before the 16/16 result. The initial output was observed in
the tool transcript; its log path was reused for the final run. No
live DS, kernel source, accepted ref, or runtime state changed.
