<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Native NFSD object build of canonical helpers — ds-7dv1s

At clean Linux StGit tip `2aded5e850ced218808ddebcbfe0552f3c726a65`, the existing x86_64 native object slot `/home/loghyr/obj/ffv2-spec-split-kernel-20261224/native` was idle and had 18,455,117,824 bytes free on `/home` before the build. The 6 GiB free-space floor held. Its `.config` SHA-256 was `fa26ae941d9afcb56c4cf122646f1189176fdff8c7965c0f36917bbe3e0954ba` before and after; `CONFIG_NFSD_FFV2=y` and `CONFIG_CRYPTO_LIB_SHA512=y`.

`TMPDIR=/home/loghyr/obj/ffv2-canonical-native-20261225/tmp make O=/home/loghyr/obj/ffv2-spec-split-kernel-20261224/native -j4 fs/nfsd/` passed. It recompiled `ffv2_store.o` and the adjacent NFSD objects, then created `fs/nfsd/built-in.a` (SHA-256 `55c7f654ef89c6f89de41112ad62b4188c572f1055973bcb7eceee50fad382eb`). Build log SHA-256: `6ffcd0e8e278071cb1766bdaed25dc6d7e23a981e026e645b098f6912695e3df`. No `warning:` or `error:` line appeared. Free space afterward: 18,446,630,912 bytes.

This is a native object/archive compile, not a full `vmlinux` link, kernel installation, live NFSD, peer interoperability, or format qualification. The UML KUnit results for the input and digest helpers are recorded separately in their task reports. No source, `.config`, prior logs or STOP records were deleted; regenerable objects in the existing slot were rebuilt.
