# Proxy Server draft XDR delta (2026-12-24)

This read-only comparison uses the Proxy Server draft tip
`375e6188a2f5` and Reffs split-audit source tip
`16e578397270b0aabeeb80561c3bfa15ef732e83`. The isolated
session-role patch at `739a9db962bcc3d07f79d6c18554e3d4be0f8dc7`
only addresses EXCHANGE_ID and registration role selection.
The XDR definitions compared here are the draft's Operation 96 and 97
sections and Reffs `lib/xdr/nfsv42_xdr.x` around lines 4015-4115.

| Item | Current Proxy draft | Reffs XDR/source at the audit tip | Consequence |
| --- | --- | --- | --- |
| `PROXY_REGISTRATION4args` | `uint64_t pra_registration_id`, bounded encoding list of 32, `pra_lease`, then `pra_flags`. Zero ID requests a new registration. | `prr_flags`, then opaque registration ID bounded to 64 bytes. The client and MDS handlers use that shape. | Request byte layout and identity semantics differ. The role patch does not make an old registration call interoperable. |
| `PROXY_REGISTRATION4res` | Status union with an OK arm returning assigned `uint64_t prr_registration_id` and `uint32_t prr_granted_lease`. | Status-only struct, without returned ID or granted lease. | The proxy cannot learn a draft-assigned identity or lease through the old reply. |
| `PROXY_PROGRESS4args` | `uint32_t ppa_flags`. | Same field. | No field-level difference found in this argument. |
| `proxy_assignment4` in `PROXY_PROGRESS4res` | Descriptor bounded to 4096 bytes and assignments bounded to 64 entries per result. | Both arrays are unbounded XDR variables. | A new receiver must enforce the draft limits before allocation and publication. The field order otherwise appears to match in this comparison. |
| `PROXY_PROGRESS4res` | Status union with lease remaining and assignments in the OK arm. | Same field kinds and order. The arm's source name differs. | Source names require migration, while the arm name alone does not change wire bytes. |
| `PROXY_DONE4args/res` and `PROXY_CANCEL4args/res` | Proxy stateid and result status fields. | Same field kinds and order in the inspected XDR. | No field-level change found here. |

The registration change reaches the proxy client in
`lib/nfs4/client/mds_session.c`, its renewal state in
`lib/nfs4/ps/ps_renewal.c`, the MDS handler in
`lib/nfs4/server/proxy_registration.c`, and the client record and
tests. The new lease and encoding list also affect selection and
registration policy. An XDR-only edit would reinterpret existing
requests and replies without those state changes.

The next implementation slice needs an exact old-state compatibility
decision, a coordinated client/server XDR update, bounded decode
checks, and focused first-registration, renewal, restart, and malformed
array tests. Existing Proxy registration tests exercise the earlier
opaque-ID contract. The treatment of registrations persisted under the
old opaque-ID form is unresolved here. This report did not run a build,
network interoperation, or migration test.
