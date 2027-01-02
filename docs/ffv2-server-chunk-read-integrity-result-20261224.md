<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs server CHUNK_READ integrity result

Date: 2026-12-24. Bead: `ds-q638b`. Compared the server handler with
the split Chunks draft at local tip `ee0214b7c80b`, especially the
per-chunk `cr_status` and empty-payload rule.

For a stored chunk, the server now requires a present data block and an
exact-length backend read. A missing/short/error backend read, or an
unrepresentable signed byte extent in retained metadata, returns the
allowed top-level `NFS4ERR_IO` after discarding the partial response.
The prior handler ignored `data_block_read`'s return and could proceed
with a partly zero-initialized buffer. A read-time checksum mismatch now
returns per-chunk `NFS4ERR_PAYLOAD_NOT_ATOMIC` with no payload while
retaining the stored checksum in the result. It no longer publishes
the mismatched bytes as `NFS4_OK`.

The updated bit-rot fixture verifies status, empty payload and retained
stored checksum. A new synthetic fixture shrinks the RAM backing block
after a successful write/finalize and verifies that read refuses without
publishing chunks. Ordinary successful reads remain covered by the
existing chunk suite. No live data server or persisted image was used.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Ordinary `make -j4`: exit 0
  (`server-chunk-read-integrity-full-build-20261224.log`).
- `chunk_test`: 77/77
  (`server-chunk-read-integrity-test-20261224.log`).
- `chunk_repair_test`: 27/27
  (`server-chunk-read-integrity-repair-test-20261224.log`).
- `git diff --check`: exit 0.

This patch does not assert any result for a live DS, a cold corrupt
store, or a kernel client. CHUNK_WRITE_REPAIR wire/results, custody,
and activation remain held. No kernel source, accepted ref, or runtime
state changed.
