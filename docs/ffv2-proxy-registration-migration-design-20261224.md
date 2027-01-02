<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Proxy registration migration design (2026-12-24)

This is a source and draft design comparison, not implementation or
interoperability evidence. Inputs are Proxy Server draft
`375e6188a2f56fbf778b27bd5114983a8431d5ab` (Operation 96/97),
Reffs source `739a9db962bcc3d07f79d6c18554e3d4be0f8dc7` (the
isolated Proxy session-role branch), and the preceding XDR comparison
at `c77e4ec5671f7ac6d4c8314a6c5ac0913ae6317e`.

## Current-to-draft changes

| Area | Current source | Draft requirement and migration consequence |
| --- | --- | --- |
| Registration wire | `lib/xdr/nfsv42_xdr.x` accepts flags plus a client-supplied opaque ID up to 64 bytes and returns status only. | Request has a `uint64_t` ID, up to 32 encoding types, requested lease, and flags. Success returns an MDS-assigned nonzero ID and granted lease. Old and new calls are not wire compatible. |
| Proxy boot/reconnect | `src/reffsd.c` generates a 16-byte ID and stores it even if registration fails. `ps_renewal.c` resends that ID on reconnect. | Boot sends ID 0 and stores only a successful returned ID. Reconnect presents that ID; `STALE_CLIENTID` after MDS restart permits a fresh ID-0 request. Failed registration cannot create a renewal identity. |
| MDS state | `proxy_registration.c` copies the caller's opaque ID into `nfs4_client`, uses a client-table scan for same-identity squatting, and grants the configured server lease. | MDS mints an unpredictable nonzero 64-bit ID, binds it to the authenticated identity, enforces a single live registration per identity, validates renewal and stale/foreign IDs, and returns the actual grant. The check/mint/publish transition needs one serialized registry boundary; the current scan plus release-store does not by itself serialize simultaneous fresh calls. |
| Lease | `nc_ps_lease_expire_ns` is set at registration and on a cross-client matching-ID renewal. `PROXY_PROGRESS` reads it but does not update it; the generic client reaper uses `nc_last_renew_ns`, not the proxy expiry. | PROXY_PROGRESS must extend the registration lease and reject expired or revoked registrations. Expiry must stop assignment and discharge owned migration work. Requested/granted values and the proxy poll schedule must use one clock and an explicit cap. |
| Capabilities | No encoding list is supplied or stored. The current PROXY_PROGRESS pops a global queue. | Validate a nonempty, bounded encoding set and select only compatible work. Until matching is implemented, the MDS must give no new assignment on this new registration path. |
| Migration identity | `nfs4_client_registered_ps_identity()` selects the opaque ID first. `migration_record_create()` copies that byte string; persistent records are loaded by `nfs4_migration_persist_init()`. | Use a canonical representation of the assigned 64-bit ID for new records and exact principal binding for authorization. Existing persisted records use the old identity format; a format/version transition and recovery disposition are required before those records can be interpreted as new registrations. |
| Progress reply bounds | The server's batch cap is eight, but the XDR arrays are unbounded and queue items are popped before the response is sized. | Bound assignments to 64 and descriptor bytes to 4096. Check the negotiated response cap before taking an assignment; preserve omitted work for later delivery. |

The draft permits an MDS to lose the registration table on reboot and
requires stale IDs to fail. Reffs currently reloads persisted migration
records (`lib/nfs4/server/register.c` and `migration_record.c`). The
draft's lost-migration rule therefore needs an explicit reconciliation
step: retire or roll back old in-flight records and their layouts before
a new registration can receive work. Merely changing the owner bytes
would leave records that a new ID cannot discharge.

## Proposed bounded sequence

1. Keep assignment delivery and new wire registration disabled while
   mixed-version peers are possible. The Proxy session-role bit is a
   role signal, not a wire-schema version. Record the deployment
   cutover policy before using Operation 96 with the new layout.
2. Specify a per-MDS registration table with a mutex covering lookup,
   random-ID mint, collision check, principal binding, lease update,
   and publication. On RNG failure, collision exhaustion, or storage
   failure, return an error without granting privilege. Store the
   authenticated identity's mechanism and value together; do not use
   an OR match between distinct identities as an ownership transfer.
3. Change the XDR, generated types, proxy caller, and server handler
   together. First registration sends zero; success returns/stashes
   the assigned ID and granted lease. Renewal sends the assigned ID.
   Preserve the current default-deny allowlist and authenticated
   transport check.
4. Add explicit lease and capability behavior before assignments:
   request/grant policy, PROXY_PROGRESS renewal, expiry/revocation,
   encoding-set matching, bounded response sizing, and no-drop queue
   handling. Keep work delivery held until those checks are covered.
5. Version new migration owner records and reconcile old persisted
   records on restart. Only after that recovery contract is tested
   should the new ID be used to authorize DONE/CANCEL or select work.

## Open policy choices and validation

- The draft does not specify how a zero `pra_lease` request is handled.
  Rejecting it as `INVAL` is a proposed implementation policy, not a
  verified normative rule. The server's maximum grant and the PS's
  renewal margin also need explicit values.
- The draft allows registration-table loss after MDS reboot, while
  Reffs retains migration records. The exact rollback transaction and
  treatment of old-format records need an approved recovery rule.
- A coordinated software cutover is the simplest prototype policy;
  simultaneous old/new Operation 96 wire interoperation has not been
  designed. Do not infer compatibility from the shared opcode or the
  new EXCHANGE_ID role bit.

Validation should include XDR round trips and array bounds; new,
renewal, stale, foreign-identity, duplicate, and concurrent requests;
RNG and lease failure paths; reconnect across a live MDS and an MDS
restart; capability selection; response-size short return without
losing queued work; and persisted migration-record reconciliation.
These are proposed test targets. No build, test, network call, or
source implementation was run in this design slice.
