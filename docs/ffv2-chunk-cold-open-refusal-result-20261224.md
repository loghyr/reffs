<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# CHUNK metadata cold-open refusal

Date: 2026-12-24. Bead: `ds-4hw60`. Source branch starts from the
reply-room result at `e8299b836ba20e1fe2de64257a5dc2fcdd028a22`.
This is a host-side fail-closed change, not a new on-disk format.

`chunk_store_load_checked()` distinguishes an absent metadata file
(`-ENOENT`) from a present file that cannot be read or validated.
`chunk_store_get()` creates a fresh in-memory store only for `-ENOENT`;
other load failures leave the inode without a new store. Cold CHUNK_READ
returns `NFS4ERR_IO` for a present invalid store instead of a successful
empty EOF. A zero-size SETATTR checks persisted chunk metadata before
changing inode attributes or starting a DS truncate fanout, and its later
clear path uses the same checked load. Nonzero truncation semantics are
unchanged.

An isolated `chunk_test` fixture first verifies missing metadata, writes
valid metadata, truncates that fixture file to a malformed header, and
checks the original malformed byte count remains after the attempted
cold-open, read, write, and zero-size SETATTR. It checks that the read and
SETATTR refuse with `NFS4ERR_IO`, the write refuses with `NFS4ERR_DELAY`,
the inode size is unchanged by the rejected SETATTR, and no fresh store is
attached. Existing positive reload tests remain in the same suite.

The ordinary top-level build passed. After explicit test rebuilds,
`chunk_test` passed **88/88**, `chunk_repair_test` **33/33**, and
`compose_test` **8/8**, with zero failures or errors. Logs are under
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build/` using the
`chunk-cold-open-*` names. `git diff --check` passed.

The pointer-only `chunk_store_load()` compatibility wrapper remains for
best-effort inspection callers; production cold read and zero-truncate
now use the checked form. Write callers of `chunk_store_get()` still receive
the existing generic `DELAY` on a failed load. This patch does not solve
concurrent metadata replacement between preflight and SETATTR, durable
payload publication, post-fanout persistence failure, retained generations,
or live DS recovery. No guest, kernel, or production service ran.
