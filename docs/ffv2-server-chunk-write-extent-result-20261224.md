<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs server CHUNK_WRITE extent validation

Date: 2026-12-24. Bead: `ds-7i7pv`. This is an ordinary CHUNK_WRITE
server-side follow-up to the client write-plan patch.

The shared payload validator now calculates its chunk count with
division and a remainder bit, avoiding the `uint32_t` addition in its
former ceiling expression. Ordinary CHUNK_WRITE checks that its final
block index fits `uint64_t` and its end-exclusive byte position fits
the signed `int64_t` inode size before trust/store lookup or payload
write. The validated end is reused for the inode size update, so that
update does not recompute a signed product. This configured build uses
`-D_FILE_OFFSET_BITS=64` for `off_t`.

The server fixture sends small payloads with an unrepresentable signed
end and an overflowing block range. Both return `NFS4ERR_INVAL` with
no allocated data block or inode-size change. The fixture's own count
calculation uses the same safe quotient/remainder form. This fixture
does not allocate a maximum-length wire payload, so it does not claim
an observed result for that boundary.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Ordinary `make -j4`: exit 0
  (`server-chunk-write-extent-full-build-20261224.log`).
- `chunk_test`: final 76/76
  (`server-chunk-write-extent-test3-20261224.log`).
- `chunk_repair_test`: 27/27, checking the shared validator's existing
  repair fixtures (`server-chunk-write-extent-repair-test-20261224.log`).
- `git diff --check`: exit 0.

The initial `chunk_test` run failed one fixture because it allocated a
second test client within the same fixture lifetime. Its original
76-check, one-failure log is retained at
`server-chunk-write-extent-test-20261224.log`. Reusing the fixture's
first client context passed; the later fixture-helper calculation change
also passed. The failure did not reach the new production assertion.

No live DS, kernel source, accepted ref, or runtime state changed.
CHUNK_WRITE_REPAIR's result/wire and custody gaps remain held; the
shared count arithmetic change does not qualify or expose repair.
