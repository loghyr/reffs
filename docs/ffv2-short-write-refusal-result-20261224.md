<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs existing-block short-write refusal

Date: 2026-12-24. Bead: `ds-sjxi7`.

The ordinary server CHUNK_WRITE handler and the PS local short-circuit
writer now require `data_block_write` to return the full requested byte
count. A negative error or positive short count no longer publishes a
successful write. The server returns `NFS4ERR_IO` before new CHUNK
metadata or inode-size publication; the local callback returns `-EIO`
without extending inode size.

Both focused fixtures replace only an already allocated RAM data
block's `db_write` callback with a synthetic positive short return and
restore the original callback before teardown. The server fixture
checks refusal, unchanged inode size and absence of the proposed new
chunk record. The local fixture checks refusal and unchanged file size.
These fixtures discriminate the previous `wret < 0` success condition.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Ordinary `make -j4`: exit 0
  (`short-write-refusal-full-build-20261224.log`).
- `chunk_test`: 78/78 (`short-write-refusal-server-test-20261224.log`).
- `ps_shortcircuit_test`: 14/14
  (`short-write-refusal-local-test-20261224.log`).
- `git diff --check`: exit 0.

**Limit:** The result does not roll back bytes a real backend may have
written before returning short. The retained predecessor/atomic write
and recovery work remains necessary before claiming repairing-DS
semantics. No live DS, kernel source, accepted ref, or runtime state
changed.
