<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Split CHUNK draft: geometry and result-shape author packet

Read-only author packet for `ds-bqpbd`, from published Chunks `e597788be5336d9e013981427cf61ff0fec32e61` and Tom's choices in this session. It does not edit the draft. The Reffs implementation and focused evidence are in the [reply-budget result](ffv2-chunk-read-budget-geometry-result-20261225.md) and [cold V3 addendum](ffv2-chunk-read-cold-v3-preservation-addendum-20261225.md).

## Decisions to encode

| Draft location | Current conflict or omission | Author-selected correction |
| --- | --- | --- |
| `sec-chunk-op-bounds` around the `CHUNK_MAX_PAYLOAD_BYTES` paragraph | Bounds opaque payload but does not expressly bound nominal `cwa_chunk_size` or `cwra_chunk_size`. | State that new WRITE/REPAIR requests require `0 < nominal chunk size <= 4194304`; violation returns top-level `NFS4ERR_INVAL` before mutation, even if actual payload is shorter. The aggregate payload bound remains separate. |
| Same section, result-cardinality paragraph | Says matching arrays are present even on whole-operation failure, contrary to the current XDR `default: void` arms. | Require full cardinality for co-indexed arrays and per-block failures **within an `NFS4_OK` reply**. A top-level error carries only its selected XDR error arm; keep expressly defined exceptions such as CHUNK_LOCK's owner payload. Do not encode empty success arrays in a void error arm. |
| Same section, capacity paragraphs | Uses `NFS4ERR_TOOSMALL` for session `ca_maxresponsesize` overflow. | Use `NFS4ERR_REP_TOO_BIG` for a successful response that cannot fit the negotiated session reply ceiling. Treat any separate use of `TOOSMALL` in the draft on its own merits. |
| Same section, no-short paragraph | Includes CHUNK_READ in the blanket prohibition, contrary to its operation section and Tom's decision. | Permit successful CHUNK_READ to return an ordered short prefix before EOF, including zero when no chunk is ready; require the client to continue from the returned count with bounded zero-progress handling. Keep `crr_eof` tied to the returned prefix reaching the data server's high-water mark. Do not silently extend this decision to mutating lifecycle operations. |
| `sec-CHUNK_READ` synthetic hole and capacity text | A retained nominal stride may make one legacy synthetic zero chunk exceed the fixed 4 MiB payload ceiling. | Preserve the retained store without resizing/reinterpreting its stride. Return a fitting earlier prefix if one exists. If the next required chunk is the unrepresentable first entry, return operation-wide `NFS4ERR_REP_TOO_BIG` through the void error arm. State that increasing `ca_maxresponsesize` cannot overcome this fixed protocol ceiling. |
| `tbl-ops-and-errors` | CHUNK_READ lacks `REP_TOO_BIG` and `INVAL`; WRITE/REPAIR lack `INVAL` despite input maxima, and their session-capacity status is absent. | Add the statuses required by the corrected bounds/result rules to the affected operation rows; check every other operation named by the generic session-capacity paragraph against its own XDR and error row. |

The following is that error-row cross-check against the published draft's seven operations named by `CHUNK_MAX_CHUNKS_PER_OP`. It lists gaps implied by the generic array-size rule and Tom's selected session-limit status; it does not assign a status to every possible operation failure. Each listed result union has a `default: void` error arm, except that CHUNK_LOCK also has its expressly defined owner arm for `NFS4ERR_CHUNK_LOCKED`.

| Operation | Missing from current error row under those rules |
| --- | --- |
| CHUNK_WRITE | `NFS4ERR_INVAL`, `NFS4ERR_REP_TOO_BIG` |
| CHUNK_WRITE_REPAIR | `NFS4ERR_INVAL`, `NFS4ERR_REP_TOO_BIG` |
| CHUNK_READ | `NFS4ERR_INVAL`, `NFS4ERR_REP_TOO_BIG` |
| CHUNK_FINALIZE | `NFS4ERR_REP_TOO_BIG` |
| CHUNK_COMMIT | `NFS4ERR_REP_TOO_BIG` |
| CHUNK_ROLLBACK | `NFS4ERR_REP_TOO_BIG` |
| CHUNK_LOCK | `NFS4ERR_REP_TOO_BIG` |

The generic transient-resource paragraph also names `NFS4ERR_DELAY`, but the present CHUNK_ROLLBACK and CHUNK_LOCK rows omit it. The author needs to decide whether that paragraph covers those two operations or narrow its scope; this packet does not silently add DELAY to either row. CHUNK_HEADER_READ already lists `NFS4ERR_REP_TOO_BIG` and is outside the seven-operation array maximum. Other operation rows require their own prose/XDR review.

## Suggested narrow wording for the fixed payload ceiling

> The nominal chunk size supplied in CHUNK_WRITE or CHUNK_WRITE_REPAIR MUST be nonzero and MUST NOT exceed CHUNK_MAX_PAYLOAD_BYTES. A data server MUST return NFS4ERR_INVAL before mutation when this bound is exceeded, regardless of the length of the supplied payload. This rule does not resize or reinterpret a previously retained chunk store. If a synthetic zero-filled CHUNK_READ entry from such a retained store cannot fit the fixed CHUNK_MAX_PAYLOAD_BYTES reply-payload ceiling, the data server MAY first return any fitting ordered prefix. When no entry can be returned, it MUST return operation-wide NFS4ERR_REP_TOO_BIG. Increasing a session reply limit cannot remove this fixed protocol limit.

## CHUNK_WRITE result rule settled after this packet

The CHUNK_WRITE operation section near `cwa_offset` says the data server MAY write fewer chunks than requested, while `sec-chunk-op-bounds` prohibits discretionary short processing. Tom subsequently chose **full evaluation of every requested chunk and one status position per chunk in `NFS4_OK`**. Remove the discretionary short-write sentence. Keep the per-block `continue and report` rule: `cwr_count` counts successful chunks and can be smaller than the request count when reported per-block failures occur, while the co-indexed status, activation and owner arrays retain the requested cardinality. A top-level error uses its selected XDR error arm. See the [cross-peer audit](ffv2-chunk-write-partial-result-cross-peer-audit-20261225.md) for current implementation limits.

Limit the generic no-op promise to a whole-request refusal made before mutation. It must not erase CHUNK_WRITE's expressly permitted mixture of successful and failed per-block results, or imply rollback on a failure after mutation has started.

This packet makes no conformance claim for the current peers. Canonical checksum cutover, retained-generation publication, successful locks, runtime and promotion remain separate gates.
