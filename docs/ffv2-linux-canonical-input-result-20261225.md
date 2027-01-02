<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Linux FFv2 canonical input encoder — ds-s48yd

Status: complete for the pure-input scope; production checksum and retained format unchanged.

- Source: `/home/loghyr/work/ffv2-ds-concurrent-writers-src`, StGit patch `ffv2-canonical-input`, commit `9433f0603d902e416c4138f3ffc5217dd7ed5aea`; worktree clean. Private GitLab branch `ffv2-vm-single-repair-20261220` read back at the same commit.
- Reference: published Chunks `e597788be5336d9e013981427cf61ff0fec32e61` and independent Reffs corpus `docs/ffv2-canonical-checksum-vectors-20261224.json` (SHA-256 `80faa9583b7733351a102649762e40ff87cd8260cde29720c9093284ce231a52`). Eight source byte arrays were compared byte-for-byte with the corpus.
- Build: `make O=/home/loghyr/obj/ffv2-dual-guard-20261224/uml ARCH=um -j4 linux` passed on the final commit. Config SHA-256 `3ca5b9c66d2261775755dd5990cdedde6c65cf01b3caaa881dccfeb368e7669b`. Final build log SHA-256 `8196cca89b6f987b633121e0818b50dd52e31abf2846a0db0fa3c7fc91c8851d`.
- Focused KUnit: `nfsd-ffv2-store.ffv2_canonical_input_vectors_test` passed, 1/1 selected. Final log SHA-256 `faf1f7a43b779259697a4735e641c90acf6d5f610cf3582b74ae86195b99e62c`.
- `git show --check` passed. Final checkpatch: 0 errors, 0 warnings, 327 lines checked; log SHA-256 `0e1666250ac011b39a025fc3611f63cfdb60bd67b48d4181a52a47b2781d4f61`.
- Earlier first build failed because a test local named `current` collided with a kernel macro. Preserved as `build.log` (SHA-256 `6b3693be4fdf7a70c0872d5ef61a1326a888dc3d083f827158d77ca6e1484a71`); the fixture name was corrected before the final build.

The new functions are called only by the KUnit fixture. This result does not validate a production checksum caller, digest algorithm selection, retained format migration, old-reader exclusion, wire behavior, native build, or runtime. Existing checksum paths remain payload-only.
