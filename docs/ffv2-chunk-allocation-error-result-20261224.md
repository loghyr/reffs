<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Initial CHUNK data-block allocation error result

Date: 2026-12-24. Bead: `ds-1zgys`.

`data_block_alloc()` previously returned only a pointer and dropped
the backend's negative errno. The first-data-block branches of
CHUNK_WRITE and CHUNK_WRITE_REPAIR consequently reported `NFS4ERR_NOSPC`
for every allocation failure, including I/O or memory failures.

The new `data_block_alloc_with_error()` preserves the existing pointer
API for other callers and reports `0` on success or a negative errno
on failure to the two CHUNK handlers. They map `ENOSPC`/`EDQUOT` to
`NFS4ERR_NOSPC`, `ENOMEM`/`EAGAIN` to `NFS4ERR_DELAY`, and other failures
to `NFS4ERR_IO`. All three statuses occur in the split Chunks draft's
CHUNK_WRITE and CHUNK_WRITE_REPAIR error sets.

Both focused suites inject each of those five backend failures at the
initial data-block allocation boundary and check the operation status,
absence of an inode data block, and unchanged inode length. The ordinary
Reffs build passed; explicit test builds and direct runs passed
`chunk_test` **86/86** and `chunk_repair_test` **33/33**, with zero
failures or errors. `git diff --check` passed. Logs are retained in
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build/` with the
`chunk-alloc-error-` prefix.

The existing `data_block_alloc()` entry point remains a wrapper around
the new error-reporting form. An explicitly rebuilt `compose_test`
passed **8/8** checks, including its POSIX data-block composition
cases; its build and run logs share the same prefix.

This patch does not make allocation atomic. The POSIX backend may have
created or truncated a file before returning an error, and an existing
block write can still leave partial bytes. The retained-generation and
durable publication work in the
[recovery boundary](ffv2-partial-backend-write-recovery-boundary-20261224.md)
remains required. No live DS, Linux NFSD, or cold-recovery claim follows.
