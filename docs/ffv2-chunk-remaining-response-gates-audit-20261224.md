<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Remaining CHUNK response-size gates: source audit

Date: 2026-12-24. Bead: `ds-66v5w`. Read-only against the Reffs source at
`54c69b0cbe62956a926f2bcba04238e3bb6941c6` and the local split CHUNK
draft. No source, test, or runtime change is part of this audit.

`lib/nfs4/server/dispatch.c` measures the partial successful COMPOUND reply
with `xdr_sizeof` after an operation returns. If it exceeds the attached
session's `ns_maxresponsesize`, it changes the result to
`NFS4ERR_REP_TOO_BIG`. That protects encoding but does not undo an operation
that already changed and persisted state. CHUNK_WRITE, CHUNK_WRITE_REPAIR,
FINALIZE, COMMIT, and ROLLBACK now have earlier success-response preflights.

| Handler in `lib/nfs4/server/chunk.c` | Success reply in `lib/xdr/nfsv42_xdr.x` | State or allocation point | Current gap |
| --- | --- | --- | --- |
| CHUNK_ERROR | Status word | Sets `CHUNK_BLOCK_ERROR`, then persists the store. | No pre-mutation response-size gate. |
| CHUNK_REPAIRED | Status word | Clears store quarantine flags, persists; then clears layout repair flags and syncs. | No pre-mutation response-size gate. |
| CHUNK_LOCK | Status-only success; conflict arm includes owner | Creates or changes held-lock records, then persists. | No success-response preflight; conflict is a refusal before mutation. |
| CHUNK_UNLOCK | Status word | Clears held-lock records, then persists. | No pre-mutation response-size gate. |
| CHUNK_ESCROW_INSTALL | Status plus fixed escrow ID | Installs escrow records, then persists. | No pre-mutation response-size gate. |
| CHUNK_ESCROW_RELEASE | Status word | Clears escrow records, then persists. | No pre-mutation response-size gate. |
| CHUNK_ESCROW_ENUMERATE | EOF, bounded cookie, up to 256 fixed-width entries | Allocates a response and calls store refresh helpers; their side effects were not audited here. | Post-operation size check can reject a built response; page sizing against remaining COMPOUND room is not preflighted. |
| CHUNK_READ | EOF and variable chunk metadata/payload | Loads/allocates response data; no durable state change intended by this operation. | Request count is now bounded. Aggregate returned payload and reply-size planning remain unresolved; the draft disagrees with itself on short reads. |
| CHUNK_HEADER_READ, CHUNK_ESCROW_TAKEOVER | Error-only `NOTSUPP` | No state change in these handlers. | No success-response path to preflight. |

The status-only replies can still exceed the session cap when preceding
COMPOUND results have nearly filled it. The first bounded implementation
follow-up is CHUNK_ERROR and CHUNK_REPAIRED, because they change repair
state. The lock/escrow handlers need their own focused tests and gate before
their success behavior is treated as protocol-qualified. This audit does
not approve activation.

The draft/XDR failure-array mismatch and the CHUNK_READ short-read conflict
are tracked separately as `ds-bqpbd`. No claim is made here about fault
atomicity or the durability of the existing mutation handlers.
