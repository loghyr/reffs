<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs server CHUNK_WRITE resource preflight

Date: 2026-12-24. Bead: `ds-zn911`.

`nfs4_op_chunk_write` now reserves all target chunk-store slots and
allocates its three result arrays under `i_attr_mutex` before calling
the data-block write path. The store reserve operation grows capacity
without advancing high-water or marking metadata dirty. An out-of-range
slot or allocation failure returns `NFS4ERR_DELAY` before payload or
inode-size modification. Per-file checksum policy and nominal chunk size
are established after this resource preflight. The handler releases the
new arrays on later data-block allocation, write, or store failure.

The focused fixtures verify that reserve alone does not publish a chunk,
and that a slot beyond the store limit is refused with no data block,
inode size, high-water, dirty flag, result array, or chunk-size change.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Ordinary `make -j4` and focused test binaries: exit 0
  (`server-write-preflight-build-20261224.log`).
- `chunk_test`: 80/80
  (`server-write-preflight-chunk-test-20261224.log`).
- `chunk_repair_test`: 27/27
  (`server-write-preflight-repair-test-20261224.log`).
- `git diff --check`: exit 0.

**Limit:** This only removes two resource-failure windows. A backend may
still change some payload bytes before reporting a short write or error;
the handler does not roll those bytes back. Metadata publication across
multiple chunks is not atomic, and this test does not prove durability or
recovery. No live DS or kernel runtime was exercised.
