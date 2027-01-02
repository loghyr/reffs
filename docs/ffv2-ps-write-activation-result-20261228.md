<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs PS CHUNK_WRITE activation reply check

Bead `ds-kpqa4`, 2026-12-28. Reffs PS sends `cwa_flags = 0`, then
requires a full CHUNK_WRITE result, FILE_SYNC4 durability, successful
per-block statuses and matching owner triples. It previously ignored
`cwr_block_activated` values. The split CHUNK draft permits an
activation shortcut only when requested. The reply check now refuses
an activated entry for this zero-flag request.

The existing two-chunk mock reply fixture has a new case that leaves
the other result fields successful and sets the last activation bit.
The ordinary configured build and `ec_pipeline_dispatch_test` passed
**32/32**, failures 0, errors 0. The existing Clang ASan/UBSan
configuration rebuilt the same source and passed **32/32** without
sanitizer diagnostics. `git diff --check` passed. These are mock RPC
checks; no live data server or full FFv2 interoperation ran. The
production checksum path still awaits the canonical-format cutover.

Repository visibility: `loghyr/reffs` is **public**. This patch is
backed up on a feature branch there; it does not change the accepted
demo or a production deployment.

Logs: [ordinary library build](ffv2-ps-write-activation-20261228-logs/ordinary-lib-build.log.gz),
[ordinary fixture build](ffv2-ps-write-activation-20261228-logs/ordinary-test-build.log.gz),
[ordinary fixture](ffv2-ps-write-activation-20261228-logs/ordinary-test.log.gz),
[ASan/UBSan library build](ffv2-ps-write-activation-20261228-logs/asan-lib-build.log.gz),
[ASan/UBSan fixture build](ffv2-ps-write-activation-20261228-logs/asan-test-build.log.gz),
and [ASan/UBSan fixture](ffv2-ps-write-activation-20261228-logs/asan-test.log.gz).
