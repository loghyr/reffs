<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Offline native vmlinux link — ds-c9p0b

Linux private StGit tip `2aded5e850ced218808ddebcbfe0552f3c726a65` and worktree clean before and after. Existing regenerable output slot: `/home/loghyr/obj/ffv2-spec-split-kernel-20261224/native`. Its `.config` SHA-256 remained `fa26ae941d9afcb56c4cf122646f1189176fdff8c7965c0f36917bbe3e0954ba`; `CONFIG_NFSD_FFV2=y` and `CONFIG_CRYPTO_LIB_SHA512=y`. No active owner/build job was observed before starting.

Preflight `/home` free space: 18,450,284,544 bytes, above the 6 GiB floor. One command passed:

`TMPDIR=/home/loghyr/obj/ffv2-canonical-native-link-20261225/tmp timeout --signal=TERM --kill-after=30s 2700s make O=/home/loghyr/obj/ffv2-spec-split-kernel-20261224/native -j4 vmlinux`

Build log: `/home/loghyr/obj/ffv2-canonical-native-link-20261225/build.log`, SHA-256 `6468aa04492cb05a221cae681f2b05134b995c89b43a08370bd0888b4a73105d`. It ends with `OBJCOPY vmlinux`, `GEN modules.builtin`, and successful make exit; no `warning:` or `error:` line was found. Resulting `vmlinux` SHA-256 `a7567554d48aaecca24cdf73e79bcc822634c5f45b65575f4e8ecd010bee7ad2`. Final free space: 17,354,457,088 bytes. The output slot is 1.1 GiB after the build.

This is an offline native link of the configured private tree. It does not boot or install the kernel, exercise NFS runtime, qualify retained-format changes, or enable successful locks/repair. Prior source, build logs, STOP records and configuration were preserved; generated objects in this reusable slot were rebuilt.
