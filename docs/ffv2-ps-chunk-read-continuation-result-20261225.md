<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 PS CHUNK_READ continuation result (2026-12-25)

Bead: `ds-2dt3r`. Source commits: `39f2260421bbd91445e0347b88c06520105ce63a` and `637f39ab02d0d624150f72ecb5db4fa3c9e71c74`. Both are backed up on private GitHub branch `ffv2-ps-chunk-read-continuation-20261225`; the latter is the read-back tip.

The PS EC reader now continues a successful CHUNK_READ prefix from the returned count, including a zero-count response without EOF. It advances the block offset, byte position, and owner/guard slots only for validated returned entries. A bounded no-progress loop stops after five stalls; an incomplete shard is not reported as a successful read. Premature EOF is terminal (`-ENODATA`) for the requested complete shard, including zero-count EOF.

The focused dispatch fixture covers a positive prefix with a final physical short chunk, zero then progress, bounded zero progress, partial progress followed by stalls, short EOF, and zero-count EOF. It checks request offsets and counts, payload placement, owner/guard placement where applicable, and published `nread`. The underlying CHUNK_READ decoder still validates per-entry status and checksum before the PS continuation acts.

At the final tip, the configured ordinary build passed. The dispatch suite passed 29/29. Four adjacent PS suites passed 14/14, 17/17, 13/13, and 21/21, for 94/94 ordinary focused checks. The configured Clang ASan/UBSan build and dispatch suite passed 29/29 without sanitizer diagnostics. `git diff --check` passed and the source tree was clean after the commits. Logs remain in `/home/loghyr/obj/ffv2-ps-short-read-continuation-20261225/`.

The first sanitizer command used a nonexistent output path and stopped before building. Its `eof-asan-build.log` is preserved; the corrected-path build and test passed in separate `*-corrected.log` files. This was a command-path error, not a source or test failure.

This slice does not shape server replies, change XDR, define canonical request/stored checksum bytes, or qualify live EC reads. The split draft's top-level error-arm and response-size wording remain specification work.
