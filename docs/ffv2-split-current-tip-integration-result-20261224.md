<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 split audit: current-tip host integration check

Date: 2026-12-24. Bead: `ds-skc95`. The tested Reffs source was clean at
`6dac8f67e9a6d8903358ae2835adea8a41ae4e76`. The separate configured
build was `/home/loghyr/obj/reffs-spec-split-sync-20261224-build`;
`config.status` SHA-256 was
`a6795eeec16f5dfb912a80a468de493989450f09ba7e51da667d23f8ef2a60b6`
and `config.h` SHA-256 was
`47fc1463e609fbe61350264617911fe09435a8c4b133f5bd002cb7e2459d2ae8`.
No source or configuration changed during this check.

`env PYTHONPATH=/home/loghyr/reply make -j4` passed. Seven server
fixture binaries, five PS fixture binaries, three client fixture binaries,
and five EC fixture binaries were built or confirmed current. All 20
executed suites exited zero: **455 checks, zero failures, zero errors**.
They covered CHUNK and repair, trust, proxy registration, local lock and
checksum helpers, PS dispatch/range/stripe/write/terminal-read, client
compound/status/checksum, and RS/Linux-md/XOR/mirror/Mojette codecs.
The per-suite `split-audit-current-tip-lib-*-20261224.log` files and
`split-audit-current-tip-*-build-20261224.log` files are in the build
directory. Each suite had its own 120-second process timeout; none timed out.

One **separate attempted PS fixture build failed**: compiling
`ps_proxy_pipeline_commit_test.c` under the configured Clang `-Werror`
reported `g_captured_creds` as set but unused. Its original failure log is
`split-audit-current-tip-ps-tests-build-20261224.log`. The other selected PS
fixtures were then built without that target; this report does not count a
commit-fixture execution. This is a test-fixture compilation gap, not an
observed production source failure or a CHUNK/EC test failure.

These are host tests of the accumulated Reffs branch, not cross-peer
conformance, instrumented coverage of this exact tip, a Linux NFSD build,
guest execution, live NFS, successful lock activation, repair runtime
qualification, or promotion. The earlier [13-draft matrix](ffv2-split-implementation-matrix-20261224.md)
is source-pinned at an older tip; its status cells should not be read as a
description of this branch's later patches. Exact request/stored checksum
bytes and retained-format policy remain specification prerequisites.
