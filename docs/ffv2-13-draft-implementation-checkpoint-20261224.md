<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 13-draft implementation checkpoint

Date: 2026-12-24. Bead: `ds-8a4c3`. This updates the historical
[`13-draft matrix`](ffv2-split-implementation-matrix-20261224.md)
with the focused Reffs patches and assessments committed afterward.
The 13 local draft Git tips still match the identities in the
[`implementation delta`](ffv2-split-implementation-delta-20261224.md).
Reffs source before this report is clean at
`d026460c9f037a236432854ceeadbfc17aab336e`; Linux NFSD source is
clean and unchanged during this audit block at
`cc7b60d2c5c183bdf4e59e89087d755993b553ab`. Neither source tip
is an accepted or deployed FFv2 release.

## Current source and evidence by document

| Draft | Current bounded result | Remaining boundary |
| --- | --- | --- |
| Requirements | Informational rationale read in the split comparison. | No standalone wire conformance claim. |
| Trusted Stateids | Reffs and Linux name the feature bits/status; Reffs' probe holds when requested/acknowledged roles are absent. | Neither peer has the split draft's complete negotiated control-purpose clientid and authenticated issuer/file-scope path. Wire trusted control remains held. |
| Encoding Registry | Reffs maps the seven public encoding values into its layout/codec selection; compile-time numeric checks exist at the layout boundary. | Registry alignment does not establish each profile's wire interoperability. |
| RS Vandermonde | Selected published vectors passed 11/11; constructor geometry was bounded before integer addition. | Only selected host rows/geometry were qualified. |
| Mojette | Projection EOF and exact read lengths were corrected; constructor geometry was bounded. | Systematic direction selection differs from the split draft. Retained-shard inventory and a version/migration rule are missing; a silent codec switch is held. |
| PASSTHROUGH | Zero-parity stripe admission and a synthetic `k=2,m=0` successful layout/DS range write/read were tested, including distinct shard slices and a boundary read. | No live DS or proxy NFS READ/WRITE selection claim. |
| REPLICATED | Local mirror transform and synthetic `k=2,m=0` same-offset range copies/read collapse passed. A v2 partial RMW refuses missing guard capture; independent degraded read can use one intact replica. | Conflicting-copy integrity selection, NFSv3 concurrency, live DS, and proxy selection remain unqualified. |
| XOR Parity | Selected split-draft parity vectors passed 11/11. | No cross-peer or all-geometry claim. |
| Linux md RAID | Selected vectors and short/nonaligned fallback passed 17/17 ordinary and 17/17 instrumented tests; the original failing record is retained. | No end-to-end client/DS interoperation or all-geometry claim. |
| Base FFv2 | Reffs checks exact layout encoding/geometry before DS resolution and pairs per-file data stateids with filehandles. Unsupported proxy/unavailable positions and unchosen device tuples are refused. | Degraded grants, loose CHUNK admission, control-purpose authority, and live FFv2 layout qualification remain held. |
| Chunks | Reffs EOF/hole handling, exact projection-byte checks, explicit terminal `PAYLOAD_LOST` propagation, fixed-codec guards, and checked range/block arithmetic have focused offline evidence. | Request/stored checksum bytes await exact draft rules. ROLLBACK and WRITE_REPAIR successful results and per-entry behavior differ from the split draft; retained predecessor storage is absent. Repair/escrow and runtime remain held. |
| Proxy Server | Reffs requests/checks the dedicated Proxy session role with focused role tests. | Registration's wire schema, MDS-assigned identity, lease/capability behavior, and persisted migration-owner transition remain unimplemented. Proxy NFS READ/WRITE/COMMIT/CLOSE still select RS 4+2 and require a stable per-file profile binding before other encodings. |
| Delta Writes | Optional operation 100 and its data lifecycle are absent. | No capability or implementation claim follows from the status names in Linux source. |

The focused integrated Reffs merge at `d025ea55` passed 246/246
checks across eight suites with an ordinary build. Later topic reports
record their own focused checks and original failures. The most recent
REPLICATED range patch passed 19/19 in the synthetic layout fixture,
14/14 range math, 16/16 stripe math, and 29/29 proxy credential/layout
checks, plus an ordinary build. These counts overlap earlier runs;
they are not one full-suite or runtime qualification.

Linux NFSD's current prototype retains private CHUNK/store and lock
preparation work, but the split control bits are not accepted by its
EXCHANGE_ID mask, and wire LOCK/UNLOCK, repair, trusted control,
operational runtime, and promotion remain held. This checkpoint did
not rebuild or run the kernel.

## Remaining decisions before wider integration

1. The Chunks draft must define exact canonical request-checksum and
   stored-checksum byte inputs, including repair, synthetic EMPTY,
   retained-format compatibility, and coordinated Reffs/NFSD migration.
2. Systematic Mojette needs a retained-input inventory and explicit
   representation boundary or verified migration before draft direction
   bytes replace the older Reffs form.
3. Proxy registration needs coordinated XDR/client/server and persisted
   owner migration. A role bit does not version Operation 96. Proxy
   profile selection needs an authoritative per-file snapshot before
   dirty bytes are indexed and checked across every flush/read path.
4. Trusted control needs the distinct negotiated control clientid,
   issuer/file policy, and recovery/custody qualification on both peers.
5. ROLLBACK/WRITE_REPAIR need versioned retained-generation storage,
   per-entry result behavior, and cold-recovery evidence. Degraded and
   loose-coupling paths need their own fencing/escrow work.

Source details and limits are in the focused reports linked from the
historical matrix and the newer
[`Proxy profile audit`](ffv2-proxy-profile-selection-audit-20261224.md),
[`REPLICATED result`](ffv2-replicated-range-mapping-result-20261224.md),
[`CHUNK XDR audit`](ffv2-chunk-xdr-field-audit-20261224.md), and
[`Mojette compatibility audit`](ffv2-mojette-direction-compatibility-audit-20261224.md).
This checkpoint is read-only; it changes no source, build output,
kernel, accepted ref, or runtime state.
