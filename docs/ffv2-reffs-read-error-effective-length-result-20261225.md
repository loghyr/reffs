<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs CHUNK_READ error effective-length result

Date: 2026-12-25. Bead `ds-6zbei`. Source commit `784255a5c28c7d33087383fc145beb4a96615987` was pushed and read back on private GitHub branch `ffv2-read-error-effective-length-20261225`.

The stored-error flag and read-time checksum-mismatch paths already return `NFS4ERR_PAYLOAD_NOT_ATOMIC` with an empty `cr_chunk`. They now also return `cr_effective_len = 0`, matching the draft's definition of that field as the length of `cr_chunk`. Existing stored checksum bytes, guard and owner behavior are unchanged. Both existing causal fixtures now assert zero effective length alongside empty payload; the checksum-mismatch fixture still checks the retained stored checksum value.

The configured ordinary build and explicitly relinked `chunk_test` passed **91/91**. The configured Clang ASan/UBSan build and `chunk_test` also passed **91/91** with no sanitizer diagnostic. `git diff --check` passed; the source tree was clean after commit. Logs are preserved in `/home/loghyr/obj/ffv2-reffs-read-error-length-20261225/`; ordinary `test.log` SHA-256 is `46ea418cbc21569932f73742a51fc94b7febb29651dbc449867da3550f9dd59f`, and instrumented `asan-test.log` SHA-256 is `195d4ccbee4d3693ca18a8edd8a46efd647f85adb870c729ea87c975c134b9c9`.

This patch does not define the eventual canonical checksum value for a failed entry, migrate retained payload-only checksums, shape aggregate CHUNK_READ replies, or qualify live DS use.
