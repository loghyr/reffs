<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Split CHUNK lifecycle response preflight: host result

Date: 2026-12-24. Bead: `ds-zw3gh`.

CHUNK_FINALIZE, CHUNK_COMMIT, and CHUNK_ROLLBACK now measure a provisional
successful COMPOUND response with `xdr_sizeof` before changing chunk state.
The measurement includes preceding results and the tag. FINALIZE and COMMIT
use a provisional status array with the requested owner cardinality;
ROLLBACK has only its fixed-width verifier. A response larger than the
attached session's `ns_maxresponsesize` returns `NFS4ERR_TOOSMALL` before
transition. The live reply is not modified by the measurement.

One focused test prepares six pending chunks, then exercises each operation
with a successful baseline, a one-byte-short negotiated limit, and the exact
measured XDR size. It verifies PENDING remains PENDING on FINALIZE refusal,
FINALIZED remains FINALIZED on COMMIT refusal, and PENDING remains PENDING on
ROLLBACK refusal. Exact-size calls succeed and reach the expected states.
After explicit test binary rebuild, `chunk_test` passes 83/83. Logs:

- `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/chunk-lifecycle-response-preflight-build-20261224.log`
- `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/chunk-lifecycle-response-preflight-test-20261224.log`

This patch does not change the existing per-owner transition semantics,
partial persistence behavior, or the draft/XDR failure-array mismatch
recorded in `ffv2-chunk-write-response-preflight-result-20261224.md`. No
kernel, guest, or live-service validation ran.
