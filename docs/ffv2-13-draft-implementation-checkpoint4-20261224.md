<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 split implementation audit: current branch checkpoint

Date: 2026-12-24. Bead: `ds-yqewq`. This reconciles the original
[13-draft matrix](ffv2-split-implementation-matrix-20261224.md) and its
[third checkpoint](ffv2-13-draft-implementation-checkpoint3-20261224.md)
with later Reffs work. The Reffs tree was clean at
`7495712ce642d4f5f592208eb69201721e26c3c6`; the Linux NFSD tree
was clean and unchanged for this block at
`cc7b60d2c5c183bdf4e59e89087d755993b553ab`. The 13 local draft
tips and source comparison method remain recorded in the original
matrix and [implementation delta](ffv2-split-implementation-delta-20261224.md).
This checkpoint is a source and host-fixture assessment, not a protocol
conformance or live-service result.

| Split document | Reffs implementation and focused evidence at this checkpoint | Remaining boundary |
| --- | --- | --- |
| Requirements | Its rationale informed the MDS/PS/DS comparison; there is no standalone wire operation to implement. | System-wide recovery and availability are not proved by component fixtures. |
| Trusted Stateids | XDR/handlers and a local trust fixture exist; the cumulative host run passed its trust suite 71/71. Data-stateid pairing was corrected in a [bounded client patch](ffv2-data-stateid-pairing-result-20261224.md). | Dedicated control-purpose negotiation, authenticated issuer, retained custody and Linux wire trust callback are still held; see the [control audit](ffv2-control-session-negotiation-audit-20261224.md). |
| Encoding Registry | The seven type numbers and local dispatch are present; a local [geometry guard](ffv2-fixed-codec-geometry-result-20261224.md) checks selected codec/layout combinations. | Type identity and local dispatch do not establish cross-peer profile negotiation. |
| RS Vandermonde | Literal published bytes are asserted by the host RS suite, which passed 11/11 at the current tip; constructor geometry has a [bounded guard](ffv2-rs-geometry-bound-result-20261224.md). | Only selected draft vectors and host geometries were checked. |
| Mojette | The split non-systematic direction/size/byte vector passed 22/22 in the current host suite; the [projection EOF fixture](ffv2-mojette-projection-eof-result-20261224.md) and [geometry audit](ffv2-mojette-split-geometry-audit-20261224.md) are separate evidence. | Systematic direction order differs from the draft and needs a retained-input/version decision. [Input inventory](ffv2-mojette-retained-input-inventory-20261224.md) and [reconstruction audit](ffv2-mojette-reconstruction-boundary-audit-20261224.md) do not prove migration or every loss pattern. |
| Passthrough | Local stripe mapping and [range/round-trip fixtures](ffv2-passthrough-range-roundtrip-fixture-result-20261224.md) are present. | No live DS or mixed-peer passthrough claim. |
| Replicated | Local mirror suite passed 9/9; [range mapping](ffv2-replicated-range-mapping-result-20261224.md) and [divergent RMW refusal](ffv2-replicated-divergent-rmw-refusal-20261224.md) are bounded results. | An intact copy can serve a local degraded read, but conflicting-copy selection and retained version authority are not qualified. |
| XOR Parity | All selected literal split vectors remain in the suite, 11/11 at the current tip. | No full geometry or cross-peer result. |
| Linux md RAID | Selected P+Q bytes and short/unaligned fallback passed 17/17 at the current tip; an earlier instrumented 17/17 is recorded in the [vector report](ffv2-rs-md-vector-result-20261224.md). | No end-to-end FFv2 client/DS or all-geometry result. |
| Base FFv2 | Local tuple selection and data-token checks have [guards](ffv2-single-tuple-guard-result-20261224.md); unsupported unavailable/proxy positions are refused. | Valid multi-tuple/degraded admission, loose-coupling file fence, trusted control, and full layout service remain unqualified. The [coupling audit](ffv2-coupling-tuple-selection-audit-20261224.md) names the scope. |
| Chunks | Selected WRITE/REPAIR/READ bounds, measured reply preflights, cold invalid-metadata refusal, and metadata directory sync are present. Current-tip CHUNK 88/88 and repair 33/33 passed; the [integration result](ffv2-split-current-tip-integration-result-20261224.md) records 455/455 across 20 host suites. The [escrow page bound](ffv2-escrow-enumerate-reply-bound-result-20261224.md) is only a reply-sizing result. | Exact request/stored checksum bytes remain with the spec author; the [question packet](ffv2-checksum-canonical-byte-questions-20261224.md) lists missing choices. [Retained-generation publication](ffv2-retained-generation-publication-design-20261224.md), complete lease rollback custody, escrow snapshots and durable repair are not implemented. The [rollback audit](ffv2-lease-rollback-custody-audit-20261224.md) and [escrow audit](ffv2-escrow-enumeration-contract-audit-20261224.md) keep those claims held. |
| Proxy Server | The dedicated Proxy role bit is now requested and checked by the local session path; progress XDR arrays have [draft bounds](ffv2-proxy-progress-xdr-bounds-20261224.md). Registration host suite passed 40/40, and the separately repaired COMMIT fixture passed [11/11](ffv2-proxy-commit-fixture-build-result-20261224.md). | Registration wire/retained-owner migration and [lossless assignment redelivery](ffv2-proxy-progress-wire-delivery-audit-20261224.md) remain unresolved. Local Proxy operations are not a qualified split Proxy service. |
| Delta Writes | The optional op 100 is absent from both peers; Linux merely names its two statuses. | No Delta capability, log lifecycle or runtime path is claimed. |

## Integrated host result and STOPs

The accumulated Reffs branch passed a configured ordinary build and 20
selected host suites with **455 checks, zero failures and zero errors** at
source `6dac8f67e9a6d8903358ae2835adea8a41ae4e76`. A separately
attempted Proxy COMMIT fixture build stopped on an unused capture variable;
its log was preserved. After a test-only correction, that fixture built
under the original flags and passed **11/11**. No production source changed
between the 455-check tip and this checkpoint. These are two recorded
executions, not a claim of one 466-check run at this exact commit. The
current tree and `git diff --check` are clean. The build configuration
identities and per-suite logs are in the [current-tip result](ffv2-split-current-tip-integration-result-20261224.md).

## Release gates retained

1. The split Chunks draft must define both canonical checksum byte streams,
   failed-read checksum values and a retained-format policy before either
   peer changes its payload-only checksum. Its failure-array and short-read
   wording also need resolution; `ds-bqpbd` remains a spec-author task.
2. Reffs' current in-place payload plus one-current-record metadata cannot
   provide an old committed generation after a partial new write. The
   versioned publication design is not an implementation. Its narrow
   cold-open refusal and directory-sync repairs do not supply the missing
   predecessor or a complete lease-expiry sweep.
3. Proxy registration, lease renewal and assignment redelivery need a
   coordinated wire/retained-state cutover. Control-purpose issuer/custody,
   loose-coupling fencing, degraded positions and systematic Mojette
   retained-data migration are separate open contracts.
4. Linux NFSD was not edited, built or run for this audit. Its successful
   LOCK/UNLOCK, REPAIR and trust wire paths remain held; a local Reffs
   fixture cannot activate them. The [Linux read-integrity audit](ffv2-linux-read-integrity-boundary-20261224.md)
   remains blocked on the draft's failed-read checksum rule.

No guest, live NFS client/server, runtime repair, promotion, or all-draft
interoperability test ran in this block. The older matrix and reports are
retained as source-pinned historical evidence rather than rewritten.
