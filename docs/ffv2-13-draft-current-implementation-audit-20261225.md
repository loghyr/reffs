<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 13-draft implementation audit at current private tips

Read-only source/spec audit, 2026-12-25. Bead `ds-mbo5f`. Reffs is clean at `44beaef3ec507634dd1f0a84dcdddb41fb9d4ef1` (last source change `71327a01aaea5827a8bdf9bd2130575b66f47aa8`). Linux NFSD is clean at StGit `2aded5e850ced218808ddebcbfe0552f3c726a65`. All 13 local draft checkouts are clean. This updates the historical [13-draft matrix](ffv2-split-implementation-matrix-20261224.md) and [checkpoint4](ffv2-13-draft-implementation-checkpoint4-20261224.md); it does not overwrite their source-pinned observations.

## Draft identity and current delta

| Document | Local tip | Change since the original matrix; implementation state now |
| --- | --- | --- |
| Requirements | `1817d8852f39` | Commit `1817d88` records implementation-driven checksum clarifications in regeneration inputs; informational rationale, no new wire handler. |
| Trusted Stateids | `c8468fa0671a` | Commit `c8468fa` scopes the zero client-tag rule to the RFC 8435/v1 binding. FFv2 CHUNK uses its nonzero binding tag; Reffs and Linux production trust/control custody remain held. |
| Encoding Registry | `35fc77bde50d` | No draft-tip change. Seven numeric encodings and local Reffs dispatch remain; no cross-peer profile negotiation proof. |
| RS Vandermonde | `b8ad882877d3` | No draft-tip change. Selected literal vectors and geometry checks are in Reffs; no all-geometry claim. |
| Mojette | `3f818f914f98` | No draft-tip change. Selected non-systematic/EOF fixtures exist; systematic direction and retained-input migration remain unresolved. |
| Passthrough | `250b0566651b` | No draft-tip change. Local range/round-trip checks only. |
| Replicated | `d77728a3f71f` | No draft-tip change. Local mirror and divergence-refusal checks do not establish retained version authority. |
| XOR Parity | `53667748fbf7` | No draft-tip change. Selected Reffs vectors only. |
| Linux md RAID | `4989be838de5` | No draft-tip change. Selected P+Q and short/unaligned host tests are recorded; no end-to-end DS claim. |
| Base FFv2 | `1737533d9a50` | No draft-tip change. Reffs tuple/data-token guards and Linux private DS substrate exist; multi-tuple/degraded admission, loose-coupling fence and full layout service remain held. |
| Chunks | `e597788be533` | Commit `e597788` now defines separate canonical request, stored-generation and response checksum input bytes, including synthetic NOENT and whole-word Fletcher4. Reffs and Linux have pure input/digest helpers and independent vectors, but production checksum paths still cover payload bytes only. CHUNK_READ result shape and retained-generation publication remain open. |
| Proxy Server | `375e6188a2f5` | No draft-tip change. Reffs now requests and checks the dedicated Proxy role and bounds progress XDR arrays; registration wire/retained-owner migration and lossless assignment redelivery remain open. Linux does not implement proxy ops. |
| Delta Writes | `3e8de71edfd8` | No draft-tip change. Optional op 100 remains absent from both peers; Linux status names alone are not support. |

Only Requirements (`40703f7` to `1817d88`), Trusted Stateids (`a3e6e8f` to `c8468fa`), and Chunks (`ee0214b` to `e597788`) advanced from the original matrix's listed draft tips. The other ten local tips match that matrix. No later remote update or deployed-binary inventory is asserted by this local-tip audit.

## Current implementation evidence and limits

- Reffs changed after checkpoint4 through cold CHUNK record/stride checks and pure canonical checksum helpers. The latest source change `71327a01` corrects Fletcher4 whole-word refusal. Its focused checksum suite passed **8/8 ordinary and 8/8 ASan/UBSan** at that source tip; see [alignment result](ffv2-canonical-fletcher-alignment-correction-20261224.md). The earlier **455 checks across 20 host suites** ran at `6dac8f67`, not this latest tip. Cold geometry and nearby repair suites have their own later [result](ffv2-chunk-cold-actual-size-bound-result-20261224.md).
- Linux changed after checkpoint4 through dual-guard read snapshot `9c74f984`, pure canonical input `9433f060`, and pure digest `2aded5e8`. The dual-guard offline UML result was **1/1 focused plus 203/203 adjacent lifecycle** at its tip ([report](/home/loghyr/obj/ffv2-dual-guard-20261224/report.md)). Each canonical helper passed its own selected **1/1** UML KUnit test against eight independent corpus vectors ([input](ffv2-linux-canonical-input-result-20261225.md), [digest](ffv2-linux-canonical-digest-result-20261225.md)). A later native NFSD object/archive compile passed at `2aded5e8` ([native result](ffv2-linux-canonical-native-result-20261225.md)); no full native `vmlinux` link was claimed.
- The canonical checksum [Reffs old-reader audit](ffv2-reffs-canonical-old-reader-exclusion-audit-20261225.md), [Linux floor audit](ffv2-linux-canonical-floor-old-reader-audit-20261225.md), and [namespace map](ffv2-canonical-store-namespace-audit-20261225.md) show why old bytes cannot be relabeled or protected by a metadata version bump alone. Reffs state metadata and backend payload paths must be excluded together; Linux's pinned root has four coupled files. The exact old-binary/host inventory, new representation, cold join and retained predecessor remain unresolved in `ds-8a65b`.
- Chunks' failure-array/short-read/single-entry result choices remain the spec-author gate `ds-bqpbd`. The independent first part of `ds-pmi4f` guards cold actual-size/stride metadata, but aggregate CHUNK_READ reply shaping and PS continuation remain held. A local suite result does not resolve that wire ambiguity.

## Gates

Do not infer all-13 interoperation from declaration presence, local unit tests or these selected builds. Canonical retained-format cutover, old-reader exclusion, trusted control/custody, Proxy delivery migration, systematic Mojette retained-data choice, successful Linux LOCK/UNLOCK and repair activation, full native link, live runtime and promotion remain separate. No source, build, guest, service, private image or runtime action was performed for this audit itself.
