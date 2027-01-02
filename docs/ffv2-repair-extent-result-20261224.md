<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs CHUNK_WRITE_REPAIR signed extent check

Date: 2026-12-24. Bead: `ds-5h8n5`.

The server repair handler now uses the ordinary CHUNK_WRITE extent
validator before trust lookup, data-block access, or store creation.
It checks both `cwra_offset + nchunks - 1` and the final byte against
the signed backend offset range. The validated `new_end` is used for
inode-size publication instead of recomputing it with signed casts.

The synthetic fixture supplies a signed-end-overflow offset and an
offset-plus-count overflow. Both return `NFS4ERR_INVAL` with no data
block, inode-size change, or chunk store.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Ordinary `make -j4` and focused binary build: exit 0
  (`repair-extent-build-20261224.log`).
- `chunk_repair_test`: 29/29 (`repair-extent-test-20261224.log`).
- `git diff --check`: exit 0.

**Limits:** This is a representation-boundary check. It does not
provide atomic payload replacement, rollback, durability, or live
repair qualification. No live DS or kernel runtime ran.
