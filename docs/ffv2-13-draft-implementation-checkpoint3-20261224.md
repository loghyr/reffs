<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 split implementation checkpoint after repair transport and response work

Date: 2026-12-24. Bead: `ds-szjs6`. This extends the
[first](ffv2-13-draft-implementation-checkpoint-20261224.md) and
[second](ffv2-13-draft-implementation-checkpoint2-20261224.md)
checkpoints. The 13 local draft identities are listed in the
[implementation delta](ffv2-split-implementation-delta-20261224.md).
The current Reffs source and reports are clean at
`8912138ec0795510de94e69c0af595eb25c176c2`; Linux NFSD remains
clean and unchanged in this block at
`cc7b60d2c5c183bdf4e59e89087d755993b553ab`.
The earlier [document matrix](ffv2-split-implementation-matrix-20261224.md)
is a source snapshot at `34003d0a`; later fixes in this checkpoint
supersede its stale implementation-status cells.

## Source and focused validation now available

| Area | Bounded result | Evidence |
| --- | --- | --- |
| RS and Linux-md vectors | The published vector bytes match the current host implementations, including short/unaligned Linux-md fallback and aligned RAID6 path. | [RS/Linux-md result](ffv2-rs-md-vector-result-20261224.md): ordinary Linux-md 17/17, ASan/UBSan Linux-md 17/17, instrumented RS 11/11. |
| CHUNK_WRITE_REPAIR transport | The trusted repair carrier selects a paired data token, checks geometry and result arrays, and returns the owner array in the success XDR. Server preflights extent, result/store capacity, and short backend write success. | [Integrated source review](ffv2-repair-patch-chain-review-20261224.md) and its linked focused reports. No cold-recovery claim. |
| CHUNK_WRITE request maxima | Server shared validator and PS planner enforce 4096 chunks, 4 MiB payload, and 4096 checksums. | [Maxima result](ffv2-chunk-write-request-maxima-result-20261224.md): CHUNK 81/81, repair 31/31, PS dispatch 22/22 after explicit rebuild. |
| Mutating CHUNK reply size | WRITE/WRITE_REPAIR, FINALIZE/COMMIT/ROLLBACK, ERROR/REPAIRED, LOCK/UNLOCK, and ESCROW_INSTALL/RELEASE preflight the measured successful COMPOUND reply against the session cap before their selected state transition. | [Write](ffv2-chunk-write-response-preflight-result-20261224.md), [lifecycle](ffv2-chunk-lifecycle-response-preflight-result-20261224.md), [repair status](ffv2-repair-status-response-preflight-result-20261224.md), and [lock/escrow](ffv2-lock-escrow-response-preflight-result-20261224.md) reports. The [two-op fixture](ffv2-chunk-compound-prefix-preflight-result-20261224.md) passed CHUNK 85/85 and proves one preceding fixed-width result is counted. |
| CHUNK_READ static request bounds | Server rejects more than 4096 requested chunks; PS caller rejects over-limit count and expected aggregate payload before RPC. | [Read bounds result](ffv2-chunk-read-static-bounds-result-20261224.md): CHUNK 84/84 and PS dispatch 23/23 after explicit rebuild. |
| Terminal read status | An explicit `PAYLOAD_LOST` now remains distinct from ordinary shard `-EIO` through the Reffs EC and proxy NFS boundaries. This does not create a durable tombstone. | [Status result](ffv2-terminal-payload-status-result-20261224.md) and [synthetic proxy READ fixture](ffv2-proxy-terminal-read-fixture-result-20261224.md), whose focused run passed 2/2. |

These are separate focused host executions, not a cumulative complete
NFSD, Reffs, or mixed-peer qualification run. Earlier assertion and
fixture STOP logs are preserved alongside the passing logs. The Linux
kernel source was not edited or built for this checkpoint.

## Remaining specification and implementation gates

1. The author must define exact canonical request-checksum and
   stored-checksum bytes. The [cross-repo call map](ffv2-checksum-migration-call-map-20261224.md)
   locates all payload-only writer, store, and reader paths and the
   retained formats that need a version/compatibility decision. No
   one-sided checksum migration has been made.
2. The Chunks bounds and operation sections conflict on failure-array
   cardinality, short CHUNK_READ results, and `TOOSMALL` in the
   operation-error table; the `NOENT` payload wording also conflicts
   with its synthetic-hole rule. `ds-bqpbd` remains open. The
   [Reffs/Linux read comparison](ffv2-chunk-read-cross-peer-audit-20261224.md)
   records the differing server behavior. Reffs still lacks an
   aggregate 4 MiB CHUNK_READ output gate before allocation.
3. The in-place payload and one-current-record store still cannot
   restore a predecessor after a partial backend write or make a
   multi-chunk write atomic. The [recovery boundary](ffv2-partial-backend-write-recovery-boundary-20261224.md)
   requires a retained generation and durable publication design.
   Repair failure slots and cold recovery remain unqualified.
4. Trusted control-session negotiation, authenticated issuer/file
   scope, and custody are not established on both peers. The
   [control audit](ffv2-control-session-negotiation-audit-20261224.md)
   keeps the probe and operations gated. Successful locks and loose
   CHUNK admission are not enabled by the response preflights.
5. The [Proxy registration migration](ffv2-proxy-registration-migration-design-20261224.md)
   needs a wire cutover and persisted-work reconciliation. Delta
   Writes remains an optional, unimplemented extension. Systematic
   Mojette direction migration and degraded/unavailable position use
   still need retained-data and profile decisions.

No live data server, guest, kernel test, full client/server suite,
source promotion, or runtime activation is claimed by this checkpoint.
