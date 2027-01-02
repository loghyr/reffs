<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Linux FFV2 checksum-value status slice

Bead `ds-lg8em`. Signed-off StGit patch `ffv2-write-checksum-status` at `68482f5c8d68e170d696f669a6d8738f0e5d1093`; the exact private GitLab branch `ffv2-write-checksum-status-20261225` was read back at that hash. Source is clean.

`fs/nfsd/ffv2_store.c` now distinguishes malformed checksum metadata (algorithm, registered length, unused tail bytes, or unaligned Fletcher4 input) from a valid-shape checksum value mismatch. The former remains `-EINVAL`; the latter returns `-EBADMSG`. The existing prototype mutation mapping converts `-EBADMSG` to per-item `NFS4ERR_IO`. A new KUnit fixture checks that bad values leave WAL, payload and transaction cursors unchanged, malformed length and tail refuse as `-EINVAL`, and a correct value succeeds. The checksum calculation itself still uses the older payload-only input; this slice is **not** the canonical checksum migration.

The existing UML configuration SHA-256 is `3ca5b9c66d2261775755dd5990cdedde6c65cf01b3caaa881dccfeb368e7669b`. UML build/link passed after correcting an initial fixture symbol typo; the first compile failure is retained. The selected KUnit ran **1/1** and the adjacent `ffv2_proto_*` group ran **24/24**, no skips or unexpected diagnostics, with `kunit_shutdown=halt`. An earlier selected run passed KUnit but exited after a root-mount panic because that shutdown argument was omitted; its log is retained and is not counted as a clean execution. The existing native configuration SHA-256 is `fa26ae941d9afcb56c4cf122646f1189176fdff8c7965c0f36917bbe3e0954ba`; `fs/nfsd/ffv2_store.o` compiled and a fresh native `vmlinux` linked at this StGit tip, SHA-256 `685a603082591c4f8d0c7d699d1dc9aa5f6c798a91fcbdfaa09a732dea16d67e`. `git diff --check` and patch-scoped `checkpatch.pl` passed. Evidence is under `/home/loghyr/obj/ffv2-linux-write-checksum-status-20261225/`.

This does not qualify new stored checksum bytes, old-format migration, wire repair, successful locks, live runtime or promotion.
