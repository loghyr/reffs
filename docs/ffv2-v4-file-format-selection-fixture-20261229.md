<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Private V4 file-format selection fixture

`scripts/chunk_v4_format_model.py` adds a pure cold-selection seam around
the existing generation/snapshot fixtures. It models the previously chosen
three-state contract: a V1 legacy inode, a V4 `PREPARING` inode with a
durable identity but no canonical I/O admission, and a V4 `ENABLED` inode.
The first version of this fixture skipped `PREPARING`; this follow-up fixes
that mismatch with the Reffs admission-state decision register.

Only `ENABLED` may select a V4 snapshot. Its inode number, store and
superblock identities, and nonzero file-birth identity must match the
supplied root and selected snapshot. Missing, damaged or ambiguous snapshots
refuse selection. A V3
sidecar or legacy payload with a V4 marker also refuses selection.
`PREPARING` may have no root or an incomplete staged root but never returns
a canonical snapshot. A staged root under a V1 inode remains unselected;
it is not the proposed publication order.

The test represents a zero-truncated V4 file as an empty selected snapshot
with the **same** file birth identity while retaining the earlier slot and
referenced generation. Reusing an inode number with a new birth identity
cannot select the old root. These are selection rules over caller-supplied
values, not a production Reffs inode encoding or publication sequence.

The abstract `transition_images` table models an uncertain `PREPARING`
rename, a durable preparation point, root staging and sync, then an
uncertain `ENABLED` rename and durable admission point. The selected state
may be V1 or `PREPARING` after the first unsynced rename, and `PREPARING`
or `ENABLED` after the second. No earlier image may return a V4 snapshot.
The function requires a valid candidate root before enumerating images;
it does not claim the root was durably published by a real backend.

The marker and root have no production writer or reader. The fixture does
not prove old-binary refusal, atomic marker/root publication, old-process
exclusion, backend persistence, production superblock custody, or safe
deletion and
inode reuse. The existing V3 store and production CHUNK handlers remain
unchanged. A V4 production route still requires a versioned inode record,
exclusive format transition and cold tests on both POSIX and RocksDB.

These choices do not predict a filesystem's power-loss image or establish
that the root or inode marker really reached stable media.
