<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 data-grant publication transaction

Design packet for `ds-sncmy`, source pin Reffs `8accece87f7a4e4ab9a03d5c24322342dbeb8d81`. No source or wire behavior changed. It refines the [layout/trust boundary](ffv2-layout-trust-grant-boundary-20261229.md); the isolated `ffv2_grant_stateid_next()` allocator is available but has no production caller.

## Current ordering that must change

`layoutget_build_v2()` currently places a configured prototype token or the common layout stateid in each tight member's file info (`lib/nfs4/server/layout.c:2151-2164`). `nfs4_op_layoutget()` then constructs a response, publishes the fixed-layout barrier and requested mode bit, and only afterward launches the TRUST_STATEID fan-out (`:3098-3260`, `:3269-3374`). Its fan-out registers the common layout stateid, and `nfs4_op_layoutget_trust_resume()` returns success despite a failed fan-out (`:2272-2292`). Thus neither the body token nor the registration is guaranteed to be an independently retained data grant. This source observation does not establish that a layout was actually used by a client.

## Candidate transaction

One common layout-control stateid remains associated with the client, file and layout type. For each independently usable data-access grant, create a separate, reference-counted record with a distinct `other`, immutable issuer/client/principal, iomode, file identity, expiry, mapping generation and exact member set. The record owns a reference to its layout-control state and to every member/handle identity required during registration and retirement. Different iomodes or changed immutable identities require distinct records. A process-local token alone does not establish issuer incarnation across restart; that must be qualified before use.

1. Under a serialized per-file grant boundary, select a stable layout view and determine the complete set of members that can be returned. Do not encode an unregistrable tight member or substitute a zero token. The prototype member mapping must have an explicit owner; a configured token cannot silently replace the new grant's token.
2. Reserve a new data-grant record in `PREPARED`, with its exact member/handle list and an immutable binding to the common layout state. Keep it invisible to response, LAYOUTERROR recovery and renewal lookups. Build the response body using that record's token, but do not publish a success result or mode bit yet.
3. Register the **same** token, identity, iomode and expiry on every returned tight member. The existing fan-out has per-slot `fs_result`; retain those outcomes and pins until disposition. A merely aggregate first error is insufficient to identify which members need withdrawal. Every registration must finish before a success response can be sent.
4. If any registration or setup fails, withhold success, revoke all members that may have accepted this token, and keep the record closed. A revoke failure or uncertain registration result must become an explicit retained/fenced condition; a response error alone does not prove no DS still holds a credential. Do not publish the layout mode or fixed barrier for this attempt. If the complete eligible mirror set cannot be returned under policy, report a retryable layout refusal.
5. Only after complete registration, atomically publish the record as `ACTIVE` with its selected member set and response association, then publish the common layout result and mode. The exact ordering of a local ACTIVE record versus wire transmission needs a defined compensation path if reply serialization or transport fails; successful DS registration alone is not a client-visible grant.

`LAYOUTRETURN` by common layout stateid must retire all affected data grants for the returned mode and mapping. Lease loss, recall and explicit revoke must also traverse the complete associated grant set. `LAYOUTERROR` must look up the exact grant/member that produced the error; current arbitrary common-stateid selection and RW re-registration (`layout.c:4369-4440`) cannot be reused for a READ grant. Renewal may extend expiry only for the same immutable binding; a changed principal, iomode or member set needs a new grant. A failed revoke or loss report keeps the member fenced until custody is resolved.

## Offline qualification boundaries

Use an isolated state-machine fixture before touching production LAYOUTGET: two grants on one common layout state, different iomodes, exact token/body/registration equality, partial registration with per-member withdrawal, uncertain withdrawal fence, reply failure after registration, return of one mode without retiring the other, and restart/expiry classification. Then wire an implementation with pinned object lifetimes through the async pause/resume path, including a response-discard path, and run native and protocol qualification separately. No successful FFv2 tight CHUNK grant is claimed by the current source. This packet does not choose a durable grant-record format or activate runtime behavior.
