<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Linux NFSD CHUNK_READ per-chunk integrity result

Date: 2026-12-25. Bead `ds-6z572`. The split Chunks draft at `e597788be533` says checksum and data-header fields in per-chunk error entries do not identify verified data and clients must ignore them. This resolves the earlier fixture-value blocker recorded in [the source audit](ffv2-linux-read-integrity-boundary-20261224.md) without choosing new canonical checksum bytes.

The private Linux prototype now returns an `NFS4_OK` CHUNK_READ containing `NFS4ERR_PAYLOAD_NOT_ATOMIC` for a stored-integrity failure. Its error entry has no payload and zero effective length; its checksum slot keeps a valid CRC32 wire shape but is not asserted as verified data. Verified neighboring chunks remain in the same result. Actual backing I/O errors still fail the whole operation. The change is confined to `fs/nfsd/ffv2_prototype.c` and its KUnit fixture.

Final StGit commit `bdfb3f6b60652a681fa300d760cf631114003489` is clean and was pushed and read back on private GitLab branch `ffv2-read-integrity-per-chunk-20261225`. The configured UML build/link passed with `.config` SHA-256 `3ca5b9c66d2261775755dd5990cdedde6c65cf01b3caaa881dccfeb368e7669b`. The selected causal KUnit test passed **1/1**, then the adjacent `ffv2_proto_*` suite passed **23/23**, no skips or kernel diagnostics. `git diff --check` and `scripts/checkpatch.pl --no-tree --terse` passed. Raw logs and runtime directories are preserved in `/home/loghyr/obj/ffv2-linux-read-integrity-20261225/`; build log SHA-256 `8a323776b5e5d8b9fc7e16833ead4a77083129c58c0e0a012cbc89418b00acb3`, selected log `2a72dc52d1c4f538f8a0eb69516128769f7b2c356a9714d3245a27f33514071d`, adjacent log `fdebc8e10d51867a14db284451abb9bfe3e3a7ad60a2a2f8264035e777d5198e`.

The private source is still payload-only for checksum input. This offline result does not activate repair, locks, live NFSD runtime or source promotion, and does not qualify the eventual canonical retained-format migration. `/home` free space after testing was 17,299,042,304 bytes, above the existing 6 GiB floor; no cleanup was needed.
