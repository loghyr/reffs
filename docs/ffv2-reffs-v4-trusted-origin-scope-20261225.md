<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs V4 private successor: trusted-origin first scope

Design option for blocked `ds-8a65b`, 2026-12-25. Source pins: Reffs `e25f098f7d8992c1de273b67dcf752b131ec84b7`, Chunks `e597788be5336d9e013981427cf61ff0fec32e61`. This assigns no bytes, enables no writer, and does not claim that the current handler already retains private authority.

## Why a narrow first scope fits the inspected code

The current Reffs CHUNK helper `chunk_check_trusted_stateid()` rejects special stateids, looks up a registered `trust_entry` for the selected file, checks active/expiry state, principal and writer tag, and checks iomode when its caller requests that condition. It releases the entry and returns only an NFS status. The entry carries stateid `other`, issuer and target client IDs, principal and registered writer tag; the request carries the presented stateid. Current V3 `chunk_block` retains the separate server-known writer client ID for lease cleanup. The [V4 record proposal](ffv2-reffs-v4-empty-store-layout-proposal-20261225.md) currently retains that cleanup ID but lacks a complete originating authorization context.

For an initial **trusted-coupling-only** V4 prototype, capture a validated origin snapshot while the trust entry is pinned. The durable context must identify the exact grant stateid, issuer, target client, principal constraint, registered writer tag and file incarnation, with an explicit validity/length bound for every variable field. The server-known lease client ID stays separate. A future cold reader must not infer private authority from an equal numeric client ID, stateid bytes or principal alone after restart; in-flight successors remain held until the original authority is provably recovered or a separately authorized custody transfer settles them. This is a proposed refusal policy, not a current behavior claim.

The inspected helper deliberately skips the writer-tag comparison when the registered tag is `CHUNK_GUARD_CLIENT_ID_NONE`, for legacy interoperability. A canonical V4 trusted admission must resolve that permissive branch against the draft's assigned-client-tag requirement before accepting a private successor; an unbound tag cannot be recorded as proof of the originating writer.

The admission and publication contracts must specify the point at which a live grant snapshot becomes immutable for a new successor, what a concurrent revoke or expiry does to an in-flight publication, and how the selected manifest binds the context to that exact successor. FINALIZE, COMMIT, ROLLBACK and private CHUNK_READ must validate the same origin or an explicit transfer before acting. Global CHUNK_READ continues to select only a COMMITTED predecessor, or EMPTY when none exists. A context record whose issuer, target or file binding conflicts with its selected object is a cold refusal.

Loose coupling and backend-only coupling are outside this **first** option. They require their own mode-specific persistent context; the split draft's loose context includes confirmed DS client identity and incarnation, normalized credential identity and synthetic-credential fence generation. The current trusted helper cannot stand in for those records. Likewise, this option does not enable LOCK/UNLOCK, repair, a new wire handle, runtime or promotion. The selected coupling mode, exact context codec, revocation ordering and restart/transfer authority still require review before the partial V4 object header can be finalized.
