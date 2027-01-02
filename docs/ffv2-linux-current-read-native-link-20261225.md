<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Current Linux FFv2 native link after CHUNK_READ changes

Date: 2026-12-25. Bead `ds-zq7en`. The clean private Linux StGit tip was `bdfb3f6b60652a681fa300d760cf631114003489`, already read back on the private GitLab branch `ffv2-read-integrity-per-chunk-20261225`. This includes the bounded short-prefix and per-chunk integrity patches.

The existing native output slot `/home/loghyr/obj/ffv2-spec-split-kernel-20261224/native` had `.config` SHA-256 `fa26ae941d9afcb56c4cf122646f1189176fdff8c7965c0f36917bbe3e0954ba`, with `CONFIG_NFSD_FFV2=y`, `CONFIG_NFSD_FFV2_PROTOTYPE_AUTH=y`, and `CONFIG_FRAME_WARN=2048`. It has no KUnit. No build or test process was active, and `/home` free space was above the 6 GiB floor. A task-owned `TMPDIR` was used to avoid the existing `/tmp` quota pressure.

One native `make O=... -j4 vmlinux` run exited zero. The resulting `vmlinux` SHA-256 is `f1814074b38264cf8c93691135850126affb925b86e1f2d22651487a7ee99aef`; the build log SHA-256 is `a2bbca2a425865db5d55e9d0576593f0344e7bc10bf62909d7539d3f5858fbee`. The log has no warning or error diagnostic. It is preserved at `/home/loghyr/obj/ffv2-current-native-link-20261225/native-build.log`. The source remained clean and `.config` unchanged. `/home` had 17,298,395,136 bytes free after the link; no cleanup occurred.

This is native compile/link evidence only. The earlier UML KUnit results cover selected offline behavior; this native output did not boot, run KUnit, serve NFS, use a guest image, activate locks/repair, or qualify a live data server.
