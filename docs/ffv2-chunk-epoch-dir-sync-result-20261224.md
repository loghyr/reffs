<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# CHUNK MDS epoch directory-sync result

Date: 2026-12-24. Bead: `ds-nkh7v`. Source parent:
`1571e07a69855030413ff8667f34b4c108a90811`.

`chunk_mds_epoch_persist()` now syncs `state_dir` after syncing and closing
the temporary epoch record and renaming it into place. It returns the
directory-sync error rather than reporting a durable success. As with any
error after rename, the new record may already be visible; callers must
not infer that a failed return preserves the prior epoch.

The ordinary host build and focused `chunk_test` passed **88/88** with zero
failures or errors. A traced rerun also passed **88/88** and showed the
`chunk_mds_epoch.tmp` rename followed by `fsync` of its containing state
directory. Logs are under
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build/` with the
`chunk-epoch-dir-sync-*` names. The error return is source-checked; no
directory-sync failure was injected.

This is one metadata durability boundary. It does not establish that an
epoch and all lock/escrow decisions publish atomically, implement Linux
NFSD lock activation, or qualify live recovery. No guest, kernel, or
production service ran.
The current production tree has no call to `chunk_mds_epoch_persist()`
outside this implementation and test fixtures, so this patch does not by
itself put an epoch-persist transition into a live control path.
