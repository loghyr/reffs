<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# CHUNK_WRITE COMPOUND-prefix response preflight fixture

Date: 2026-12-24. Bead: `ds-muq38`. Test-only Reffs change on top of
`b57b428bada166f124d74faf264db78f5e9d6794`. The fixture in
`lib/nfs4/tests/chunk_test.c` constructs a two-operation reply with a
completed status-only PUTFH result preceding CHUNK_WRITE. It measures
the successful full reply and the CHUNK-only reply independently.

With a session cap one byte below the full reply, while still at or
above the CHUNK-only reply, CHUNK_WRITE returns `NFS4ERR_TOOSMALL`
without publishing the target block. At the exact full-reply cap, it
succeeds, has the measured encoded size, and publishes that block. The
existing single-operation cases remain in the suite.

The explicit `chunk_test` target rebuilt successfully using the
current source. Its ordinary run passed **85/85**, with zero failures
and zero errors. Logs are retained at
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build/chunk-prefix-preflight-build-20261224.log`
and `chunk-prefix-preflight-test-20261224.log` in the same directory.
`git diff --check` passed. No instrumented build, live data server,
kernel test, or mixed-peer run was performed for this fixture.

This verifies the selected preflight's treatment of one fixed-width
preceding result. It does not establish every possible preceding
operation shape or resolve the draft's `TOOSMALL` operation-error-table
inconsistency tracked by `ds-bqpbd`.
