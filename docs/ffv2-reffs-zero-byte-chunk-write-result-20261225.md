<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Zero-byte CHUNK_WRITE result

Bead `ds-5puww`. Source commit `3e3b552c58446b1e5ca8d2f198f7175036e307ee`, with exact private GitHub readback at branch `ffv2-zero-byte-chunk-write-20261225`.

A later comment-only source commit `5fd23e40c9a12eb1d8a957d3c0697f4dd3e99c77` corrects the shared validator's rule summary and was backed up separately. It changes no executable statement; the test results below are from the functional source commit.

The current split Chunks draft states that a zero-byte CHUNK_WRITE succeeds with `cwr_count=0`. Reffs now accepts that shape only for ordinary CHUNK_WRITE. It requires a valid file, nonzero nominal chunk size, nonreserved client identity, empty owner/checksum arrays, trusted stateid and a fitting session response. The no-op result has three empty arrays, `FILE_SYNC4` committed level, and the server verifier. It does not allocate a chunk store, allocate a data block, change inode size, or enter the write path. CHUNK_WRITE_REPAIR's existing nonempty requirement remains.

The new fixture verifies success/no mutation; rejects extra owner or checksum entries and a special stateid; and checks one byte below and exactly at the measured session reply size. The configured ordinary build and explicit test relink passed: `chunk_test` 92/92. The separate ASan/UBSan build and explicit relink passed the same 92/92 with leak detection and halt on sanitizer error. The adjacent `chunk_repair_test` passed 34/34 in both configured builds after explicit relink. `git diff --check` passed. Final evidence is in `/home/loghyr/obj/ffv2-reffs-zero-write-20261225/evidence/`, specifically `ordinary-final3-chunk-test.log`, `asan-final3-chunk-test.log`, `ordinary-repair-test.log`, and `asan-repair-test.log`.

No live NFS, cross-peer, or CHUNK_WRITE_REPAIR qualification is claimed. Canonical checksum migration and aggregate CHUNK_READ reply shaping remain separate.
