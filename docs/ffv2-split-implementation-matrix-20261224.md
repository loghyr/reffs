<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 13-draft implementation matrix (2026-12-24)

This is a source audit, not a protocol conformance or runtime claim. It
compares the 13 local draft tips from `ffv2-split.txt` with Reffs at
`34003d0a72ea9aab5e336404eb033687bd90c331` and Linux NFSD at
`cc7b60d2c5c183bdf4e59e89087d755993b553ab`. The adjacent
[`ffv2-split-implementation-delta-20261224.md`](ffv2-split-implementation-delta-20261224.md)
records the changes already made, their focused checks, and the older
baselines. No source or runtime behavior was changed for this matrix.

## Method and limits

I read the split rationale, the Git history since the Reffs XDR baseline,
the current draft declarations, and the relevant Reffs/Linux source. The
local `tools/xdr-map.py` completed and reported no numeric collision in
the split assignments. Its report is a declaration ledger, not a test of
handlers. `Present` below means source or a test exists; `held` means the
protocol route is intentionally refused or not advertised; `unverified`
means this audit has not established draft-level behavior. In particular,
an enum, XDR arm, handler, or test name alone does not prove interoperation.

## Document-by-document comparison

| Draft (local Git tip) | New or retained contract | Reffs source state | Linux NFSD source state |
| --- | --- | --- | --- |
| Requirements `40703f7e1497` | Informational rationale, RAID consistency and separation of MDS, PS, DS roles; no standalone wire contract. | MDS/PS/DS components exist; not a direct conformance target. | DS prototype only; not a direct conformance target. |
| Trusted Stateids `a3e6e8fde121` | Ops 89–91; independent control-purpose session, data token, issuer authority, expiry and recovery; `TRUST_REQUIRED` 10112. | XDR/handlers and trust table present. The old DS guard checks `USE_PNFS_MDS`, while the new control contract requires a distinct DS/control-role negotiation and authenticated issuer. The new probe is held by negotiation checks. | Numeric declarations and private trust records exist; wire trust callback remains terminal `NOTSUPP`. |
| Encoding Registry `35fc77bde50d` | Type assignments 1–7 and private range; encoding profiles are independently specified. | XDR enum and `reffs_coding_spec` match 1–7; layout translation has compile-time assertions. This establishes identities, not profile correctness. | DS chunk substrate; does not select an EC encoder. |
| RS Vandermonde `b8ad882877d3` | Type 4, field/matrix/geometry and vectors. | `ec_rs_create` and `rs_test` present; no independent check of every current draft vector in this audit. | No EC encoder. |
| Mojette `3f818f914f98` | Types 2 and 3, projection mapping and EOF/reconstruction behavior. | Both encoder paths and `mojette_encoding_test` present; recent CHUNK_READ EOF correction applied. Full projection-end/recovery matrix unverified. | CHUNK_READ substrate, not Mojette reconstruction. |
| Passthrough `250b0566651b` | Type 1, no parity conversion. | `ec_stripe_create` present; interoperability unverified here. | No EC encoder. |
| Replicated `d77728a3f71f` | Type 5, identical copies and geometry. | `ec_mirror_create` and `mirror_test` present; interoperability unverified here. | No EC encoder. |
| XOR Parity `53667748fbf7` | Type 6, systematic single parity and mapping. | `ec_xor_create` and `xor_test` present; interoperability unverified here. | No EC encoder. |
| Linux md RAID `4989be838de5` | Type 7, fixed P+Q double parity and geometry. | `ec_linux_md_create`, geometry guard and `linux_md_test` present. This audit did not compare independent P/Q vectors. | No EC encoder; its name does not imply NFSD uses Linux md. |
| Base FFv2 `1737533d9a50` | Layout, DS flags, control-purpose role, degraded grants and authority/fencing rules. | Layout/XDR paths present. Unknown/proxy/unavailable DS positions are refused; control-purpose migration and degraded grants held. | Private DS layout/admission model exists. It does not advertise the new feature bits or prove a full FFv2 layout service. |
| Chunks `ee0214b7c80b` | Ops 78–88, header/payload lifecycle, anonymous origin, escrow 92–95, recovery and checksum rules. | XDR and several CHUNK handlers exist. EOF/hole and per-entry status changes applied; checksum is still payload-only. End-to-end repair/escrow semantics unverified. | Ops 78–91 declared; selected read/write lifecycle callbacks are active. LOCK/UNLOCK, REPAIR and trust wire callbacks remain terminal `NOTSUPP`; escrow ops not declared. Store KUnit evidence does not activate them. |
| Proxy Server `375e6188a2f5` | Ops 96–99; dedicated `USE_PROXY_SERVER` flag 0x00200000 and a proxy client session distinct from control; proxy layout semantics. | Ops and handlers exist. `USE_PROXY_SERVER` is absent from XDR, and registration currently requires `USE_NON_PNFS`, contrary to the current draft. This path is not qualified against the split extension. | No proxy ops or proxy role. |
| Delta Writes `3e8de71edfd8` | Optional op 100, statuses 10110/10111, derived encoding/checksum capability and delta-log lifecycle. | Op and statuses absent; no delta write path. | Status names present in local XDR/decoder, but no op 100 or handler. Status names do not imply support. |

### Change history that affects this comparison

The Requirements tip `40703f7` and Chunks tip `ee0214b` correct Mojette
projection EOF after the binding split; the base draft tip follows the
reduced-core split (`2a4794c`, `32be547`). Chunks also gained the
anonymous-origin/recovery and control-purpose rules (`60a7436`,
`1450a3e`). The base history records loose CHUNK encoding (`c36115f`),
control-purpose negotiation (`3476fce`), unavailable/degraded positions
(`2d476da`) and the independent trusted protocol (`2db1ab1`).

Trusted Stateids' `dbb7486` establishes the dedicated purpose role;
earlier history defines `TRUST_REQUIRED` (`2f2b068`), recovery info
(`86d4a6a`) and terminal expiry (`184b9e8`). The seven encoding-repository
tips primarily split the registry/profile text and update cross-document
references; this audit found no later algorithm commit in those tips.
Proxy's `375e618` owns encoding-transition behavior and its earlier
`5d7c37c` addresses loose-coupling fencing. Delta's `3e8de71`
follows the core-owned profiles; `022fd06` addresses loose coupling.
These history pointers explain why older Reffs comments still cite
pre-split role or operation assignments. They are not proof that all
older implementation semantics remain valid.

## XDR and semantic cross-checks

- The split operation ledger assigns 78–88 to Chunks, 89–91 to Trusted
  Stateids, 92–95 to escrow, 96–99 to Proxy, and 100 to optional Delta.
  Reffs names 78–99; Linux currently names 78–91. Reffs lacks Delta's
  op/union arms and two statuses; Linux has the Delta statuses but not
  its op. These are scope differences, not numeric collisions.
- Both implementations name `USE_TRUST_STATEID` (0x00080000) and
  `USE_PNFS_CONTROL` (0x00400000) in some source, but neither has a
  qualified new control session. Reffs XDR lacks Proxy's
  `USE_PROXY_SERVER` (0x00200000); Linux UAPI lacks both that optional
  bit and `USE_ERASURE_DS` (0x00100000). No feature advertisement was
  inferred from declarations.
- Reffs' current Proxy registration guard in
  `lib/nfs4/server/proxy_registration.c` requires `USE_NON_PNFS`, and
  `lib/nfs4/client/mds_session.c` defaults to that bit. The Proxy draft
  requires `USE_PROXY_SERVER` and forbids `USE_NON_PNFS` on the proxy
  session. This is a concrete negotiation mismatch, so a standalone
  Proxy path must be held until both endpoints and tests migrate.
- The author clarified two apparent draft ambiguities. The FFv2
  Trusted Stateids binding uses nonzero `ffv2m_client_id`; the zero-tag
  rule belongs to the RFC 8435/v1 binding and capability probe. A
  CHUNK request checksum covers explicitly canonicalized request
  metadata plus payload; after the DS assigns a new guard, a distinct
  stored checksum covers actual stored header plus payload, and reads
  verify that stored representation. The draft still needs exact field
  selection, order, encoding, length and checksum-field treatment for
  both forms, including repair and synthetic EMPTY. Existing Reffs and
  NFSD payload-only checksums cannot be changed unilaterally or assumed
  compatible with retained stores.
- `PROXY`/`UNAVAILABLE` flags and degraded grants alter position and
  reconstruction semantics; the Reffs client refuses unsupported
  positions. Loose coupling, anonymous CHUNK origin, whole-file
  fencing/drain and escrow need a joint implementation contract before
  admission. Terminal `PAYLOAD_LOST` must remain distinct from ordinary
  shard failure through the caller path; current Reffs error mapping
  collapses it to `-EIO`.
- Delta's XOR-capable encoding and affine-checksum flags are derived
  from the registry pair, not a general property of all encodings.
  Since op 100 is absent on both peers, no delta capability or data
  migration is implied by the two Linux status names.

## Bounded follow-up slices

These are proposed scopes, **not** work completed under this audit.
Each starts from the Reffs/Linux tips above unless a later commit is
explicitly named when the work begins. The current source branches,
private stores, evidence and STOP records remain preserved.

1. **Specification prerequisite: exact checksum bytes.** Author writes
   canonical request and stored representations, repair/EMPTY cases,
   and compatibility policy for retained chunks. Then implement both
   peers in a separately versioned migration, with cross-peer vectors
   and old-store refusal/upgrade checks. The prerequisite is unresolved
   draft text; no checksum-source patch is safe yet.
2. **Trusted control session and issuer.** In Reffs, migrate DS-side
   role negotiation and the MDS control client to the standalone
   purpose/role contract, prove authenticated issuer and expiry, and
   only then assess announcement. Validate negative role/identity
   controls and restart/custody behavior. Linux wire trust remains
   held, requiring a separate NFSD integration slice.
3. **Proxy role migration.** Add the Proxy feature flag to Reffs XDR,
   exchange it on the proxy session, reject `USE_NON_PNFS` on both
   ends, and qualify registration plus downstream dispatch against
   current Proxy semantics with negative/positive role tests. This is
   independent of Delta, but depends on a coordinated client/server
   session change. No proxy runtime claim before that qualification.
4. **Core read/repair semantics.** Verify Mojette projection EOF,
   degraded-position reconstruction, terminal `PAYLOAD_LOST` mapping,
   and anonymous origin/escrow with focused tests. Keep each claim
   separate: EOF handling and refusing unsupported positions do not
   prove degraded recovery or successful repair.
5. **Encoding conformance.** Compare the seven registered profile
   outputs and geometry guards with independent draft vectors in
   small fixtures. Existing unit tests demonstrate local behavior,
   not byte-for-byte interoperation.
6. **Optional Delta.** First decide whether this extension is in scope.
   If so, add Reffs op/status XDR and a bounded design for delta-log
   persistence and capability derivation, then implement and validate
   separately. Merely naming 10110/10111 on Linux is not a feature.

The safest near-term implementation choice remains refusal of
unsupported positions and unadvertised features. Wire LOCK/UNLOCK,
repair, trusted control, live runtime qualification and promotion are
outside this audit.
