<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 data-token and CHUNK coupling audit

Date: 2026-12-24. Read-only comparison at Reffs `e1aec4bd4c2c` and Linux NFSD `cc7b60d2c5c1`. No loose CHUNK path, control operation, or runtime behavior was enabled or tested.

## Contract in the split drafts

The core draft (`/home/loghyr/Documents/ietf/flexfiles-v2/draft-haynes-nfsv4-flexfiles-v2.md`, `sec-coupling`, `sec-ffv2_layout`, `sec-Fencing-Clients`) defines `ffv2fi_stateid` as the **data authorization stateid** paired with a data-file handle. The common LAYOUTGET stateid manages the layout; under trusted coupling the data stateid is independently registered and distinct. A loose entry carries the anonymous stateid and synthetic credentials. CHUNK support and encoding do not imply tight coupling. A loose chunk-file credential fence rotates owner and group together, serializes with every CHUNK admission for that file, advances a persistent fencing generation, and drains previously admitted operations before success.

The Chunks draft (`/home/loghyr/Documents/ietf/flexfiles-v2-chunks/draft-haynes-nfsv4-flexfiles-v2-chunks.md`, CHUNK admission and `sec-system-model-retention-scope`) requires the selected filehandle/data-stateid pair for CHUNK operations. The DS selects the configured authorization model from the file/access context. A failed trusted or backend grant cannot fall back to anonymous access. Loose CHUNK admission checks the configured synthetic credential and file permissions. Private successors retain an originating context: for loose coupling, confirmed DS clientid and incarnation, effective credential identity, and file fencing generation. Numeric equality of anonymous stateid or synthetic UID across clients is insufficient for private visibility or lifecycle authority.

## Source comparison

| Surface | Current source fact | Gap or existing hold |
| --- | --- | --- |
| Reffs client layout/data pair | `lib/nfs4/client/mds_layout.c:156` saves the LAYOUTGET common stateid as `el_stateid`. `:527-540` derives a boolean `ed_tight_coupled` from a v2 device's trusted-coupling bit. `lib/nfs4/ps/ec_pipeline.c:371-373,443-445` passes `el_stateid` to CHUNK I/O when that boolean is true, otherwise `NULL`; `lib/nfs4/ps/chunk_io.c:142-150` translates `NULL` to the anonymous stateid. | This does not select the per-file `ffv2fi_stateid` from the layout. The trusted path therefore conflates common layout control and independent data authorization. Anonymous selection alone does not establish a valid loose-coupling grant. |
| Reffs DS CHUNK admission | `lib/nfs4/server/chunk.c:116-130` rejects special/anonymous stateids and requires a trust-table entry for the file. CHUNK_WRITE calls it at `:512`. Other CHUNK handlers call the same helper. | This is a trusted-entry-only gate. A draft-compliant loose CHUNK path with synthetic credential, file permission, origin and whole-file fencing checks is absent here. The rejection is a current fail-closed boundary, not evidence of loose CHUNK support. |
| Reffs DS coupling advertisement | `lib/nfs4/dstore/dstore.c:986-1012` derives `ds_tight_coupled` from configuration and local/combined mode; remote NFSv4 uses a capability probe. | A local/combined-mode shortcut is not proof of the split draft's independent wire data-token binding. The newer probe gate separately holds current remote trusted discovery. |
| Linux NFSD prototype admission | `fs/nfsd/ffv2.c:2069-2120` classifies CHUNK readers/writers; `:5330-5460` checks the configured prototype binding and authority, rejects anonymous data stateids, looks up a trust entry, then validates its policy before execution admission. `fs/nfsd/ffv2.c:3987-4030` admits only a current registered prototype binding. | The prototype has a trust-based, registered-binding gate, not a general loose-coupling CHUNK policy. The current anonymous refusal is the relevant hold; this audit does not infer a reachable loose route. |

## Independent implementation slices, all gated

1. Change Reffs layout parsing and EC call sites to retain and use each paired `ffv2fi_stateid`, keeping the common `el_stateid` for LAYOUTRETURN/COMMIT. Add synthetic layout tests for trusted, loose, backend-only, and unavailable entries, including handle/stateid pairing and model-specific refusal. Do not infer coupling from the encoding.
2. Define a configured per-file loose access context and its identity record, including confirmed client incarnation, normalized effective credential, and persistent fencing generation. Prove private successor visibility and lifecycle checks against that context in offline tests. Do not reuse a trusted-entry miss as the loose-model selector.
3. Implement serialized whole-file owner/group rotation, persistent generation advance, and admission drain as one bounded protocol; test refusal and failure preservation. Keep it independent of the trusted control path.
4. Only after both peers implement matching admission and recovery rules, separately qualify wire and runtime behavior. None is authorized by this audit.

Unresolved assumptions: this review did not prove whether the MDS currently emits distinct `ffv2fi_stateid` values, whether a configured Reffs loose DS file context exists elsewhere, or whether a particular deployment uses a backend-only model. Those require separate source/config and fixture evidence. The current evidence cannot support a loose CHUNK conformance claim.
