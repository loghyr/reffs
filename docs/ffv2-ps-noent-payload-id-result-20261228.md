<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 PS synthetic NOENT payload-ID check

Bead `ds-sunfe`, 2026-12-28. The split Chunks draft at local SHA-256 `84c6d1651971cfce8987cd30edcb64304076858ff702e7c8a764ed567c51dcd1` requires a synthetic NOENT CHUNK_READ entry to carry zero payload ID. The Reffs PS `ds_chunk_read()` already checked its full zero-filled payload and zero owner/guard values, but omitted that ID. The bounded patch adds the missing check before copying bytes or publishing `nread`; the existing valid zero-ID case remains accepted.

Repository visibility correction: the GitHub repository `loghyr/reffs` and the feature branch holding this report are public. An earlier status message described that push as private; that was incorrect.

The dispatch fixture now supplies a nonzero payload ID only on its synthetic NOENT case and verifies refusal, zero published count and unchanged output. It retains the valid NOENT control. The ordinary configured library and dispatch-test relink passed; `ec_pipeline_dispatch_test` passed **31/31**, failures 0, errors 0. The existing Clang ASan/UBSan configuration rebuilt the library and fixture and passed the same **31/31** without sanitizer diagnostics. `git diff --check` passed. No live EC read or peer interoperability was run; production checksum verification remains payload-only pending the separate canonical-format cutover.

Retained logs: [ordinary library build](ffv2-ps-noent-payload-id-20261228-logs/ordinary-lib-build.log.gz), [ordinary test build](ffv2-ps-noent-payload-id-20261228-logs/ordinary-test-build.log.gz), [ordinary test](ffv2-ps-noent-payload-id-20261228-logs/ordinary-test.log.gz), [sanitizer library build](ffv2-ps-noent-payload-id-20261228-logs/asan-lib-build.log.gz), [sanitizer test build](ffv2-ps-noent-payload-id-20261228-logs/asan-test-build.log.gz), [sanitizer test](ffv2-ps-noent-payload-id-20261228-logs/asan-test.log.gz).
