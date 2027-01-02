<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs PS CHUNK_READ result publication

Bead `ds-3b7kx`, 2026-12-28. `ds_chunk_read()` now validates every entry in one returned CHUNK_READ reply, including its status, geometry, synthetic-hole fields and checksum, and then checks short EOF before copying payload and owner/guard values into caller buffers. The existing test-only wire perturbation acts on the reply bytes before verification; it no longer writes directly into the caller buffer. A failed reply leaves `nread` at zero and its caller buffers unchanged. A valid short prefix can still be published and continued by a later RPC; this patch does not promise all-or-nothing output across the entire multi-RPC continuation.

Repository visibility correction: the GitHub repository `loghyr/reffs` and the feature branch holding this report are public. An earlier status message described that push as private; that was incorrect.

The focused fixture gives a two-entry reply with a failed later integrity check and verifies the caller's full data, owner and guard buffers are unchanged, then checks valid two-entry publication. The existing short-EOF fixture now checks unchanged output. The ordinary configured library and test relink passed; `ec_pipeline_dispatch_test` passed **32/32**, failures 0, errors 0. The existing Clang ASan/UBSan configuration rebuilt the same source and passed **32/32** without sanitizer diagnostics. `git diff --check` passed. No live EC read or peer interoperability was run; production checksums remain payload-only pending canonical-format cutover.

Retained logs: [ordinary library build](ffv2-ps-read-publication-20261228-logs/ordinary-lib-build.log.gz), [ordinary test build](ffv2-ps-read-publication-20261228-logs/ordinary-test-build.log.gz), [ordinary test](ffv2-ps-read-publication-20261228-logs/ordinary-test.log.gz), [sanitizer library build](ffv2-ps-read-publication-20261228-logs/asan-lib-build.log.gz), [sanitizer test build](ffv2-ps-read-publication-20261228-logs/asan-test-build.log.gz), [sanitizer test](ffv2-ps-read-publication-20261228-logs/asan-test.log.gz).
