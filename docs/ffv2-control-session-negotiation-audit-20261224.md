<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 trusted-stateid control-session negotiation audit

Date: 2026-12-24. Scope: read-only comparison of the split trusted-stateids draft, Reffs, and Linux NFSD. Source reviewed at Reffs `55146c6095f3` and Linux `cc7b60d2c5c1`. No wire activation, runtime test, or kernel source change is implied.

## Draft contract

`/home/loghyr/Documents/ietf/trusted-stateids/draft-haynes-nfsv4-trusted-stateids.md` sections `sec-control-session` and `sec-feature-negotiation` require a distinct control clientid whose EXCHANGE_ID requests and receives `USE_PNFS_CONTROL` and `USE_TRUST_STATEID`. Its ordinary server-role request is `USE_PNFS_DS`, not `USE_PNFS_MDS`. A control request must include `USE_PNFS_DS` and exclude `USE_PNFS_MDS` and `USE_NON_PNFS`; invalid combinations are refused after normal identity and security checks. Requested and acknowledged properties stay fixed for a confirmed clientid. The DS must authenticate and authorize the issuer for affected files; the self-declared control bit alone is insufficient. Control-purpose/authority refusal precedes the trusted-feature `NOTSUPP` check.

## Current source points and guarantees

| Surface | Observation | Consequence for this draft |
| --- | --- | --- |
| Reffs outbound DS session | `lib/nfs4/dstore/ds_session.c:99` requests only `USE_PNFS_MDS`. `lib/nfs4/client/ec_client.h:196-205` requires both requested and acknowledged `USE_PNFS_DS`, `USE_PNFS_CONTROL`, and `USE_TRUST_STATEID`. `lib/nfs4/dstore/dstore_ops_nfsv4.c:886-897` returns `ENOTSUP` before its probe when that predicate fails. | The current MDS-to-DS session cannot pass the new trusted-control readiness check. This is a local fail-closed capability gate, not evidence of successful remote control. |
| Reffs inbound EXCHANGE_ID | `lib/nfs4/server/session.c:420-433` excludes the two new bits from its valid-request mask. At `:466-469` it stores the raw request flags and returns server flags; this code does not implement separate requested/acknowledged feature properties or confirmed-client immutability for them. | A new-bit request is refused today. Simply permitting the bits would not complete negotiation or confirmed-client handling. |
| Reffs inbound control operations | `lib/nfs4/server/trust_stateid_ops.c:80-98` requires a client record and its stored `USE_PNFS_MDS` request bit. The adjacent comment describes that role bit as the sole access control. | The legacy role gate is not the draft's negotiated control-purpose and authenticated issuer/file-scope gate. Existing operation reachability depends on server configuration and session context; this audit does not claim live acceptance. |
| Linux NFSD EXCHANGE_ID | `include/uapi/linux/nfs4.h:147-159` names both new bits but excludes them from `EXCHGID4_FLAG_MASK_A`. `fs/nfsd/nfs4state.c:4376` returns `INVAL` for out-of-mask bits. `nfsd4_ffv2_roles()` at `:4278-4288` returns existing server roles, not the two feature acknowledgements. | A request for either new property is rejected; a conforming control clientid cannot be negotiated with this source. |
| Linux NFSD prototype control | `fs/nfsd/ffv2.c:2288-2301` qualifies an authority using the legacy `USE_PNFS_MDS` role plus machine credential, protected GSS credential, and principal. `:3177` uses that qualifier during registration. `:5399-5421` checks the exact registered session, authority, and matching credential before a control operation. | These are meaningful prototype authorization gates, but they are not the draft's new negotiated control/trust properties or its full stated issuer/file-scope contract. The registered-session path must remain held while negotiation changes. |

## Bounded implementation sequence

1. Add server-side feature parsing and response policy in isolation. Test illegal role combinations, unrequested acknowledgements, unsupported-bit refusal, and unchanged confirmed-client requested/acknowledged values. Do not acknowledge a feature before its corresponding operation support and authorization contract are ready.
2. Specify and enforce authenticated issuer policy, affected-file scope, control-purpose ordering, and absent-trust `NOTSUPP` on each control operation. Preserve the existing NFSD exact-session and credential checks. Test refusals and allowed policy decisions with offline fixtures.
3. Give Reffs a distinct MDS control client owner/clientid; request the DS role and both feature bits, verify all acknowledgements and role, and retain those properties across reconnection/session replacement. Keep the probe and operations disabled unless all checks pass. Update legacy comments and tests with the changed role semantics.
4. Only after both peers satisfy the contract, separately qualify integration and runtime. This audit authorizes none of those implementation or activation steps.

Unresolved: this audit did not prove all configured Reffs or NFSD deployment paths, TLS issuer support, or per-file policy persistence. Those need their own scoped source review and validation before any wire exposure.
