<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Split CHUNK b1cb243 implementation delta

Read-only source/spec audit, 2026-12-25. The split Chunks draft was fetched and fast-forwarded to `b1cb243d389a98de09e425f8410907d8044e915a`. Reffs is at `76e8bb58a785518aaac84703128930a8482b45e4` and Linux NFSD at StGit `af551f77546e743d3da0e46ce530cb9913723911`. This note runs no service, build, test or format writer. Earlier result documents remain pinned to their own source commits.

## Published draft change

Five commits after `e597788` make Tom's selected rules explicit: whole-operation errors use the XDR-selected arm; CHUNK_READ may return a short ordered prefix, including zero before EOF with bounded client continuation; a new WRITE/REPAIR nominal chunk size above 4 MiB is invalid before mutation while retained geometry is unchanged; session reply overflow and an unrepresentable first entry use `NFS4ERR_REP_TOO_BIG`; and CHUNK_WRITE evaluates every requested chunk with full per-block arrays in `NFS4_OK`. The revised guard-loss pipeline also requires inspection of all results for a cohort across its data servers before advancing it. The draft now says the session reply size includes RPC and COMPOUND overhead.

## Current peer boundary

| Area | Source-backed observation | Consequence |
| --- | --- | --- |
| Reffs CHUNK_READ | `nfs4_op_chunk_read()` selects a contiguous prefix before payload allocation and computes EOF from the selected count and local high-water. The PS read loop consumes positive prefixes and bounds zero progress. The focused [V3 result](ffv2-chunk-read-budget-geometry-result-20261225.md) covers raw payload and COMPOUND-XDR boundaries. | These paths match the new prefix direction for the tested V3 shapes. They do not qualify the proposed V4 reader or a complete RPC wire-size boundary. |
| Reffs WRITE/REPAIR geometry | Shared validation rejects new oversized nominal sizes; the cold V3 path preserves retained oversized metadata, and a first unrepresentable synthetic hole returns `REP_TOO_BIG` in the focused result. | The draft now states the same intended bound. No V3 conversion or canonical checksum cutover follows. |
| Reffs WRITE results | The current success path fills all requested slots as successes, while visible gate refusals return a top-level error. The [partial-result audit](ffv2-chunk-write-partial-result-cross-peer-audit-20261225.md) records that it does not implement mixed per-block `continue and report`; the PS still requires all successes. | The new full-cardinality wording removes discretionary short writes, but does not make the present peers support mixed `NFS4_OK` outcomes or cohort-wide guard-loss recovery. |
| Linux prototype | Its current XDR/provider path is single-item for WRITE/REPAIR; wire repair activation remains held. | One-item results cannot establish multi-chunk cardinality or cohort scheduling. |

## Session reply-size gap to resolve

[RFC 8881 Section 18.36.3](https://www.rfc-editor.org/rfc/rfc8881.html#section-18.36.3) defines `ca_maxresponsesize` for the whole reply including RPC headers. The new CHUNK draft expressly repeats that accounting. Reffs `session.c` stores the negotiated value directly in `ns_maxresponsesize`. `chunk.c` preflights and `dispatch.c` checks `xdr_sizeof(xdr_COMPOUND4res)` against it, without adding the RPC accepted-reply envelope. `lib/rpc/rpc.c` later allocates an accepted header of at least seven 32-bit words plus any GSS verifier bytes, and may wrap the body for RPCSEC_GSS. Thus a COMPOUND-only size at the negotiated limit is not a proof that the actual reply fits. The current focused unit tests choose their exact limit from COMPOUND XDR size, so they do not close this full-wire accounting question. This is a source-level gap; no oversized reply was observed in a live session here.

The correction needs a shared, authentication-aware response budget or a demonstrably conservative bound before a mutating operation is admitted, plus a final actual-wire check. The read prefix selector and generic dispatch check must use the same budget; a mutating operation cannot rely on post-mutation discovery of overflow to claim a no-op. Focused controls should compare exact accepted-reply lengths at the negotiated boundary for supported authentication modes and prove that an insufficient budget leaves mutation unselected. No implementation is authorized by this assessment alone.

## Draft table follow-up

The new operation error table adds `REP_TOO_BIG` to READ, WRITE/REPAIR, FINALIZE, COMMIT and ROLLBACK, and adds `INVAL` to WRITE/REPAIR. It still omits `INVAL` from CHUNK_READ even though the generic array-max rule says an oversized request returns it. It also omits `REP_TOO_BIG` from CHUNK_LOCK, although the generic session-capacity paragraph names CHUNK_LOCK among its bounded operations. The author needs to reconcile those rows with the intended generic scope; this note does not change the draft or infer an implementation defect from the table alone. The earlier [author packet](ffv2-chunk-draft-geometry-result-packet-20261225.md) is historical at `e597788` and should not be read as a list of still-unmade edits.
