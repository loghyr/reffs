<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# POSIX initial data-block write completion

Date: 2026-12-24. Bead: `ds-na35j`. Follow-up to
`ffv2-partial-backend-write-recovery-boundary-20261224.md`.

`posix_data_db_alloc()` now advances through positive partial `pwrite`
results until the initial buffer is complete. It retries `EINTR`,
returns `-EIO` for zero progress, and returns the real negative error
for other failures after closing the descriptor and releasing the path,
mutex and private state. A positive short result can no longer fall
through `return -errno` with a stale or zero `errno` value and be
mistaken for completed allocation.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Ordinary `make -j4`: exit 0
  (`posix-initial-write-full-build-20261224.log`).
- `compose_test`: 8/8, including existing POSIX allocation behavior
  (`posix-initial-write-compose-test-20261224.log`).
- `git diff --check`: exit 0.

The ordinary fixture does not inject a short `pwrite`; the positive
short and `EINTR` branches are source-reviewed, not independently
exercised here. A failed initial write may still leave partial bytes in
the `O_TRUNC` backing file. The CHUNK caller still maps a null data
block to `NFS4ERR_NOSPC` without distinguishing other allocation
errors. Durable staging, rollback and cold recovery remain open.
No live DS, kernel source, accepted ref or runtime state changed.
