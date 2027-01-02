<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Split Proxy progress and terminal-operation boundary

Date: 2026-12-24. Bead: `ds-ms90a`. Read-only comparison of the Proxy
Server draft at `375e6188a2f56fbf778b27bd5114983a8431d5ab` with
Reffs at `521bf9f46c0ad9d9c5d2aaea5e916cc30b647dc6`. The
[registration migration design](ffv2-proxy-registration-migration-design-20261224.md)
covers Operation 96 separately. No source, build, test, queue, or
runtime state changed here.

## XDR shape

`PROXY_PROGRESS4args` retains its reserved `ppa_flags` word, and the
assignment fields and success result field order are the same in the
draft and Reffs. Reffs names the success union member `ppr_resok`
where the draft names it `ppr_resok4`; that C identifier alone does not
change wire order. The draft bounds `pa_descriptor` at 4096 bytes and
`ppr_assignments` at 64. Reffs XDR leaves both arrays unbounded. Its
current handler emits empty descriptors and at most eight assignments,
but the XDR decoder/encoder schema itself does not enforce the draft
bounds. `PROXY_DONE4args/res` and `PROXY_CANCEL4args/res` have the same
wire field shapes in this comparison; this says nothing about their
authorization or recovery semantics.

## Delivery and lease contract

| Draft | Current Reffs source | Consequence |
| --- | --- | --- |
| A PROXY_PROGRESS heartbeat extends the registration lease and rejects an expired/revoked registration before assignment. | `lib/nfs4/server/proxy_registration.c:nfs4_op_proxy_progress()` reads `nc_ps_lease_expire_ns` and floors remaining time to zero. The inspected writes to this field occur in registration, not PROXY_PROGRESS; the handler can continue to queue handling with zero remaining. | The current PS lease heartbeat is not the draft lease renewal/expiry gate. |
| The reply must fit `ca_maxresponsesize` before assignment is taken; omitted work is offered later. | The handler calls `proxy_assignment_queue_pop()` before allocating result entries or sizing the reply. `proxy_assignment_queue.c` removes and frees those nodes. No requeue is present on result allocation failure, per-item skip, or an oversized reply later rejected by general COMPOUND dispatch. | Queue work can cease to be offered without a successful reply. The current eight-item cap is not a response-size proof. |
| An unacknowledged MOVE/REPAIR assignment is redelivered unchanged, with the same proxy stateid, until `OPEN(CLAIM_PROXY)`, cancellation, or lease expiry. | The handler mints a new stateid and migration record while building a one-time reply from popped queue items. This audit found no redelivery loop in that path. | A lost reply or no `OPEN(CLAIM_PROXY)` does not have the draft's at-least-once delivery witness. |

The old Operation 96 registration result and identity format also
remain wire-incompatible with the split draft, as documented in the
registration design. A bounded implementation sequence therefore
starts with a coordinated schema/cutover decision and retained
migration-record disposition. Then implement one serialized
registration/lease authority and an assignment ledger that retains
each immutable assignment until acknowledgment, cancellation, or
expiry. Size a proposed reply before taking queued work, preserve
omitted entries, and test loss/retry and failure cleanup with offline
fixtures. Only after these stages should delivery be announced or
used at runtime.

No Proxy registration, work migration, successful repair, or live
client/server behavior is qualified by this report.
