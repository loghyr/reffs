<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# CHUNK result-shape and capacity-status questions for the spec author

Date: 2026-12-24. Open decision Bead: `ds-bqpbd`. This is a read-only
comparison of the Chunks draft `ee0214b7c80be9b2d1f8e67e47655c2b3d7fa4cc`
with its own XDR figures and operation-error table. It does not amend the
draft or choose a new wire contract.

| Draft location | Stated rule | Incompatible statement or shape |
| --- | --- | --- |
| `sec-chunk-op-bounds`, paragraph after the maxima | Co-indexed result arrays “MUST be present with the requested cardinality on failures.” | `CHUNK_READ4res`, `CHUNK_WRITE4res`, `CHUNK_FINALIZE4res` and the other shown operation unions carry their result arrays only in the `NFS4_OK` arm; the default error arm is `void`. The current XDR cannot carry arrays on a top-level operation failure. |
| `sec-chunk-op-bounds`, “Short processing” | The listed lifecycle set includes CHUNK_READ and prohibits returning fewer chunks than requested. | `sec-CHUNK_READ` expressly permits a short successful read in all situations, permits count zero, and returns an empty success at or beyond EOF. The [cross-peer audit](ffv2-chunk-read-cross-peer-audit-20261224.md) observes different Reffs and Linux short-prefix policies. |
| `sec-chunk-op-bounds`, capacity rejection | An oversized request array yields `NFS4ERR_INVAL`; an unencodable response yields `NFS4ERR_TOOSMALL`; transient resource refusal may yield `NFS4ERR_DELAY`. | `tbl-ops-and-errors` omits `NFS4ERR_TOOSMALL` from every CHUNK row. It also omits `NFS4ERR_INVAL` from CHUNK_READ, CHUNK_WRITE and CHUNK_WRITE_REPAIR, despite naming those operations in the maxima rule. CHUNK_HEADER_READ alone lists `NFS4ERR_REP_TOO_BIG`, a different error. |
| `sec-CHUNK_READ` entry description | `cr_chunk` is described as empty for non-OK per-chunk status. | The same operation requires a synthetic `NOENT` chunk with full-size zero-filled payload. The exception needs to be explicit. |

The operation-wide versus per-chunk distinction is material. A top-level
error uses the union's `void` arm. A successful operation can carry a
positional `NFS4_OK`-arm array whose elements have individual errors.
Those are different wire results, and the current prose does not say which
kind of “failure” its full-cardinality sentence intends. The draft's
`NFS4ERR_PARTIAL` discussion elsewhere already distinguishes an
operation-wide error with an empty per-range array from per-range errors,
but it does not resolve the CHUNK result text or XDR by itself.

Decisions required before a conformance claim or unilateral read-path
change:

1. Define whether the cardinality rule applies only to successful
   top-level operations with per-item error entries. If top-level errors
   must carry arrays, the result unions require an explicit wire change.
2. Define the CHUNK_READ EOF and non-EOF short-result rule separately
   from mutating lifecycle operations, including the meaning of
   `crr_eof` and the client's next offset after a short prefix.
3. Reconcile the capacity statuses with every affected row of
   `tbl-ops-and-errors`, including the distinct HEADER_READ status.
   In particular, define the result when one otherwise valid CHUNK_READ
   chunk cannot fit the aggregate payload or compound-response limit.
   The [read-bound audit](ffv2-chunk-read-reply-bound-audit-20261224.md)
   records the current Reffs gap without choosing that result.
4. State the synthetic `NOENT` payload exception and the required
   checksum value for that case; the latter is separately tracked in the
   [canonical-byte packet](ffv2-checksum-canonical-byte-questions-20261224.md).

Implementation-side limit: Reffs' `lib/nfs4/server/errors.c` allowed-error
table also lacks `TOOSMALL` for its CHUNK entries, but the inspected
`nfs4_error_valid_for_op()` use is inside `nfs4_error()` while translating
local errno values. The CHUNK preflight handlers return their NFS status
directly. This source check does **not** show that those direct preflight
statuses are rewritten or lost; the discrepancy remains a draft/table
maintenance and future mapping concern.

This packet proposes no answer to those decisions. No draft, Reffs,
Linux, build, test, or runtime state changed for the analysis.

## Published Chunks addendum

Chunks `e597788be5336d9e013981427cf61ff0fec32e61` (fetched on
2026-12-24) explicitly exempts synthetic `NOENT` from the general
empty-payload-on-error sentence. It defines the synthetic response
header and checksum input; the fourth row and decision 4 above are
therefore **resolved in the published draft**. The earlier table
remains a record of what `ee0214b7` said. The failure-array XDR,
CHUNK_READ short-result conflict, and `TOOSMALL`/`INVAL` error-table
questions remain open in `ds-bqpbd`; the new checksum clarification
did not settle them.
