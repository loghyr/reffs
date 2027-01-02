<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Proxy assignment delivery and lease lifecycle: source-grounded design

Date: 2026-12-24. Bead: `ds-2kvc8`. Inputs: the split Proxy Server
draft at `375e6188a2f56fbf778b27bd5114983a8431d5ab`, Reffs at
`a74823ff36d79713bebefb7effa8de0cffbc7821`, and the earlier
[registration migration design](ffv2-proxy-registration-migration-design-20261224.md).
This is an offline design, not an implementation or runtime result.

## Observed source boundaries

| Boundary | Current behavior | Consequence for the split contract |
| --- | --- | --- |
| Queue ownership | `proxy_assignment_queue_pop()` removes and frees nodes. `nfs4_op_proxy_progress()` calls it before allocating the response or minting stateids. | Allocation, mint, or record-create failure can consume work without an offered assignment. The global queue has no per-PS delivery owner. |
| Reply construction | Progress caps its batch at eight, but `dispatch.c` measures the whole COMPOUND only after an op succeeds and can replace its status with `REP_TOO_BIG`. | A queued item may be consumed and a record created even when its assignment cannot be sent. The new XDR limits (64 entries, 4096 descriptor bytes) do not solve this response-cap problem. |
| Record identity | `migration_record_create()` stores stateid, inode, owner bytes, phase, and progress time. The progress caller passes `sb=NULL`, so the record's stored `mr_sb_id` is zero even though its reply filehandle contains the queue item's `paq_sb_id`. | A record created this way cannot establish the documented `(sb_id, ino)` match when `PROXY_DONE` or `PROXY_CANCEL` arrives with a resolved superblock. File identity and restart lookup need one verified source of truth. |
| Persistence | `migration_record_save_one()` is `void`; a save error is logged and record creation still returns success. | An offered record is not known durable. A restart disposition must be chosen and enforced before claiming persistent delivery or safe recovery. |
| Acknowledgment | No `CLAIM_PROXY` or `PROXY_ACTIVE` implementation occurs under `lib/nfs4` or its current XDR. Record phases are PENDING, IN_PROGRESS, COMMITTED, ABANDONED. | The draft's OPEN-based acknowledgment and end of redelivery have no production hook. The current one-time pop cannot be treated as acknowledgment. |
| Lease | `PROXY_PROGRESS` reads `nc_ps_lease_expire_ns` but does not write it; the only source writes are in registration. `migration_record_renew()` has no progress caller. | A successful progress poll does not renew the separate PS lease or its records as the draft states. Registration expiry and per-record silence currently use different state and rules. |
| Revocation | Registration privilege is an atomic client flag; progress checks it, but no common revoked/expired transition closes new assignment and retires all owned work. | A source-level revocation and expiry boundary is needed before work delivery. |

The file-identity observation above is limited to the shown progress
call and validation path. It is not a claim about an executed PROXY_DONE
or about every possible migration-record creator.

## Required ownership and state model

Use an MDS-owned registration object keyed by the assigned nonzero
registration ID and authenticated identity, as proposed in the earlier
registration design. It owns its lease, capability set, and assignment
index. Each assignment must keep the original queue work descriptor,
the exact `(sb_id, ino)` file identity, stable `proxy_stateid`, target
PS registration, and an explicit state. Proposed states are:

| State | Owned representation | Permitted transition |
| --- | --- | --- |
| QUEUED | Scheduler owns the work item. | Reserve for one eligible PS without removing other work. |
| PREPARED | MDS owns a stable assignment and record; it has not been included in a reply. | Offer only after identity, durable/restart disposition, and whole-COMPOUND size checks pass; otherwise return work to QUEUED. |
| OFFERED | MDS retains exact assignment bytes and stateid for that PS. | Repeat unchanged on every eligible poll; move to ACKED only on the specified OPEN(CLAIM_PROXY) with matching file and stateid, or to RETIRED on rescind/expiry. |
| ACKED | MDS retains record and owner but stops redelivery. | DONE/CANCEL or lease/revocation disposition. |
| RETIRED | No further offer or completion authority. | Remove only after the layout and persistent record disposition is established. |

This is a proposed implementation model, not a claim that the current
draft names a PREPARED state. The draft's acknowledgment rule requires
at least the OFFERED/ACKED distinction.

## Ordering and failure contract for a future patch

1. Serialize per-registration selection, offer, acknowledgment, and
   expiry/revocation with one ownership boundary. Do not hold a queue
   mutex across XDR encoding or storage I/O. Make queue reservation
   reversible; remove a new work item only when an assignment with a
   stable owner exists. Retain already OFFERED assignments independently
   of the scheduler queue.
2. Before adding each new assignment to a PROXY_PROGRESS result,
   measure the full current COMPOUND prefix and prospective result
   against `ns_maxresponsesize`. Include XDR padding and the prior ops'
   results. If the next assignment would exceed the cap, leave that
   assignment and subsequent ones eligible for a later poll. The
   post-dispatch size guard remains a safety check, not the delivery
   commit point.
3. Keep an OFFERED assignment on an unknown send outcome. Retrying a
   poll returns the same stateid and fields; it must not create a new
   migration record. An allocation, mint, filehandle, persistence, or
   encoding failure before OFFERED leaves the queue item available and
   grants no completion authority.
4. Determine the record's superblock identity from the same resolved
   source as the filehandle. Persist it and check both `sb_id` and inode
   on completion and after reload. Do not use zero as an implicit
   wildcard. The current `migration_record_create(..., NULL, ...)`
   call needs a revised interface or verified identity argument.
5. Install OPEN(CLAIM_PROXY) acknowledgment only with an exact owner,
   file, and stateid match. A duplicate acknowledgment is idempotent;
   a wrong identity cannot consume the offer. DONE/CANCEL authorization
   must use the same registration and record lifetime.
6. A valid PROXY_PROGRESS renews the registration lease and owned
   records under the serialized owner boundary. Expiry/revocation
   closes assignment admission first, then retires or rolls back
   affected records and layouts. Polls after closure receive the
   draft's stale-client result, and cannot revive the registration by
   racing with cleanup.
7. Define restart behavior before offering durable work. The draft
   permits loss of the registration table on MDS reboot, while Reffs
   reloads migration records. Either persist enough registration and
   offer state to resume exactly, or close old registrations and
   reconcile their records/layouts before new offers. Record-save and
   removal failures must be visible to the transition decision, not
   silently treated as successful durable transitions.

## Focused validation sequence before activation

- Queue tests: reservation/commit/return ordering, concurrent producer
  and poll, allocation and record-create refusal without item loss.
- Reply tests: exact fit and one-byte short cap with a preceding
  COMPOUND result, omitted-work preservation, and no new record for an
  omitted item.
- Delivery tests: repeated poll preserves every assignment field and
  stateid, unknown send outcome retains OFFERED, exact OPEN acknowledgment
  stops repetition, duplicate OPEN is stable, wrong owner/file/stateid
  cannot acknowledge.
- Lease tests: accepted progress renews the correct registration and
  records; expired or revoked poll is refused; expiry racing with poll
  or acknowledgment does not leave work executable without custody.
- Recovery tests: persisted file identity round trip, save/remove
  failure disposition, restart reconciliation, and old-format record
  handling under the approved wire cutover.

These are validation targets, not claims of executed tests. Keep new
assignment delivery disabled while the registration wire cutover,
OPEN acknowledgment, persistence/recovery policy, and common lease
boundary are unresolved. The current patch only applies XDR bounds;
no Proxy runtime, mixed-peer, or Linux NFSD qualification follows from
it.
