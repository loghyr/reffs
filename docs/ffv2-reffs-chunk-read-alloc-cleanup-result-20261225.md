<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# CHUNK_READ payload allocation cleanup

Bead `ds-82erz`. Source commit `66618df5ed1099dc8dabc82e05fe3ce26c6a3d1b`, read back at the exact hash from private GitHub branch `ffv2-chunk-read-alloc-cleanup-20261225`.

A stored entry's checksum was allocated before its payload buffer. On payload allocation failure, the handler shortened the success array before the failed entry, so response cleanup would skip that checksum. Failure at the first entry also produced an empty non-EOF success. The handler now releases the failed entry's allocations. If no entry completed, it discards the result and returns `NFS4ERR_DELAY`; after a completed entry, it returns only the valid short prefix.

A bounded test-only countdown selects the first or second stored-payload allocation without affecting normal reads. The pre-fix ordinary suite reported the expected failure: 93/94 passed, with the first allocation failure returning success instead of DELAY. After the repair, the configured ordinary CHUNK suite passed 94/94. The separate ASan/UBSan CHUNK suite passed 94/94 with leak detection and halt on sanitizer error. The fixture verifies the first-entry refusal and empty cleanup, the later one-entry prefix and non-EOF result, and a subsequent complete read of the same payload bytes. Both builds and explicit test relinks are recorded in `/home/loghyr/obj/ffv2-reffs-read-alloc-20261225/evidence/`; the pre-fix failure log is preserved. `git diff --check` passed.

This is an offline host result. It does not implement the aggregate CHUNK_READ reply budget, settle retained oversized V3 geometry, or qualify a live DS.
