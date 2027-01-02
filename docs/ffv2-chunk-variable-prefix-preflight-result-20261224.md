<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# CHUNK reply preflight with a variable preceding result

Date: 2026-12-24. Bead: `ds-p0wkt`. Test-only Reffs change on top of
`d19060a5dcb1d83b202c223bb5208577f67d17ff`. The earlier
[fixed-prefix fixture](ffv2-chunk-compound-prefix-preflight-result-20261224.md)
is retained. Its second pass now places a successful READ result with
96 data bytes before CHUNK_WRITE in a two-operation COMPOUND.

The fixture measures the full reply and CHUNK-only reply separately.
At one byte below the full size, while still above the CHUNK-only
size, CHUNK_WRITE returns `NFS4ERR_TOOSMALL` and does not publish the
target block. At the exact full size, it succeeds and publishes the
block; the final encoded size equals the measured value. This checks
that the preflight's shallow copy still sizes live variable-length
preceding data without taking its ownership.

The explicit `chunk_test` target rebuilt and the ordinary suite passed
**85/85**, zero failures or errors. Build and test logs are retained in
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build/` as
`chunk-variable-prefix-{build,test}-20261224.log`. `git diff --check`
passed. No production code, kernel build, live DS, or mixed-peer run
changed in this slice. Other preceding XDR result shapes remain outside
this focused fixture.
