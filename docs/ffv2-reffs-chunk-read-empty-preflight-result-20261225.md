<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# CHUNK_READ empty-reply session preflight

Bead `ds-h0et5`. Source commit `fac5205d4b81dea8f3f6592d477cd8e6c7edc4fa`, read back at the exact hash from private GitHub branch `ffv2-chunk-read-empty-preflight-20261225`.

After the existing file, range, and trust checks, Reffs now measures an empty successful CHUNK_READ result as part of the current COMPOUND prefix. A negotiated session response limit below that size returns `NFS4ERR_REP_TOO_BIG` before cold store loading or payload allocation. The trial shallow-copies preceding result slots and leaves the live result and their ownership untouched. A session with exactly enough room proceeds. This implements the specified session-status choice for the empty-reply minimum; it does not yet select a size-bounded nonempty prefix.

The focused fixture includes a preceding variable-length READ result. Before the source change it failed as expected: 94/95 checks passed and one byte below the measured success size still returned success. After the change, the configured ordinary CHUNK suite passed 95/95. The separate ASan/UBSan CHUNK suite passed 95/95 with leak detection and halt on sanitizer error. The fixture also checks the exact-size positive twin and that no chunk store was created on refusal. Builds, explicit relinks, and the original failure record are preserved in `/home/loghyr/obj/ffv2-reffs-read-empty-preflight-20261225/evidence/`. `git diff --check` passed.

The aggregate 4 MiB payload limit, per-entry session-prefix selection, and retained V3 oversized nominal-stride policy remain open in `ds-pmi4f`. No live NFS or cross-peer qualification is claimed.
