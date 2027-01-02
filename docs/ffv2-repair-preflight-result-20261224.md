<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs CHUNK_WRITE_REPAIR resource preflight

Date: 2026-12-24. Bead: `ds-4fu8j`.

The repair write handler now reserves its target chunk-store slots and
allocates the per-chunk status array under the inode mutex before
writing the payload. It checks an existing per-file checksum policy
first, then establishes a new policy and nominal chunk size only after
resource preflight. Later data-block allocation, write, or store errors
release the preallocated result array.

The focused fixture exercises a target index beyond the store slot
limit and verifies `NFS4ERR_DELAY`, no data block or inode-size
change, and no high-water, dirty, nominal-size, or result-array
publication. Existing successful repair fixtures remain in the suite.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Ordinary `make -j4` and focused binary build: exit 0
  (`repair-preflight-build-20261224.log`).
- `chunk_repair_test`: 30/30 (`repair-preflight-test-20261224.log`).
- `git diff --check`: exit 0.

**Limit:** This narrows resource failure windows only. It does not
undo bytes written before a backend error, make multi-chunk metadata
publication atomic, establish durable recovery, or qualify live repair.
