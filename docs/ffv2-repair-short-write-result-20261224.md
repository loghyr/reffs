<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs repair-write short backend return

Date: 2026-12-24. Bead: `ds-0fqvc`.

The server's `CHUNK_WRITE_REPAIR` path previously tested only whether
`data_block_write` returned a negative value. A positive short return
therefore advanced inode size and published the proposed chunk record
as if the full payload had landed. The handler now requires the exact
requested byte count and returns `NFS4ERR_IO` before those publications
on any incomplete return.

The synthetic fixture first creates an existing data block, then makes
its write callback return half the requested count on a second repair
write. It verifies `NFS4ERR_IO`, unchanged inode size, and no proposed
new chunk record. The callback is restored before fixture teardown.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Ordinary `make -j4` and focused test binary: exit 0
  (`repair-short-write-build-20261224.log`).
- `chunk_repair_test`: 28/28
  (`repair-short-write-test-20261224.log`).
- `git diff --check`: exit 0.

**Limit:** The refusal does not roll back bytes a real backend may
already have written before returning short. The test proves neither
durability nor end-to-end repair. No live DS or kernel runtime ran.
