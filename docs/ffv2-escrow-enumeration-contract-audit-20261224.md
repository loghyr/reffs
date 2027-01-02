<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Split escrow enumeration contract: source audit

Date: 2026-12-24. Bead: `ds-pzhxx`. Read-only comparison of the Chunks
draft at `ee0214b7c80b`, section `CHUNK_ESCROW_ENUMERATE`, with Reffs at
`dd03943a372a68f829aca22d4c81aedabb2e0f0b`. No source, store,
test, or runtime state changed for this audit.

| Draft requirement | Current Reffs source | Result |
| --- | --- | --- |
| `ceea_maxcount = 0` is a capability probe returning empty success and EOF after authorization. | `lib/nfs4/server/chunk.c:nfs4_op_chunk_escrow_enumerate()` checks the current role and MDS epoch, then returns empty success and EOF before store access. | Narrow probe behavior is present, subject to the old role check below. |
| A control-purpose clientid and authorized issuer may enumerate, including durable unassigned custody whose ID is all zero, even over EMPTY chunks beyond data EOF. | `chunk_mds_control_session()` tests the legacy `USE_PNFS_MDS` request bit. `chunk_store_refresh_escrows()` scans only blocks below `cs_high_water`, selects `CHUNK_BLOCK_ESCROW`, and rejects a zero escrow ID. | The current inventory is not the draft's control-purpose or unassigned-custody inventory. It cannot be used as proof of complete restart custody. |
| Pagination returns a verifier-consistent snapshot: later installs do not appear and later releases do not vanish. | The handler recomputes a verifier from the **current** range index on each call and returns `BAD_COOKIE` when it differs. It does not retain the first page's range set. | A changed set can terminate the walk rather than return the required stable snapshot. The handler has no snapshot ownership/lifetime contract. |
| Malformed cookie uses `BADXDR`; an unavailable snapshot uses `INVAL`. | Wrong cookie length, verifier mismatch, and out-of-range cursor all return `BAD_COOKIE`. | Error mapping differs from the draft's specified cases. |
| Response pages fit the negotiated session cap. | `ceea_maxcount` is bounded at 256, and the handler allocates up to that many fixed-width entries. It does not size the page against remaining COMPOUND room before building it; the general dispatch size check runs afterward. | No durable state change is apparent from this read path, but a requested page can be replaced by a size error rather than a smaller continuation page. |

`chunk_store_get()` may load or create an in-memory store, and
`chunk_store_refresh_escrows()` rebuilds its in-memory range index. The
inspected path does not call `chunk_store_persist()`. This is a cache
effect, not evidence of durable escrow mutation. The audit did not
qualify the full INSTALL/RELEASE/TAKEOVER lifecycle, concurrent callers,
or actual restart behavior.

The implementation prerequisite is a durable custody model that can
represent named and zero-ID unassigned ranges beyond data EOF. After
that, define snapshot creation, pagination ownership, expiry and
reclamation, plus exact cookie error mapping. Migrate the role and
authenticated issuer check with the trusted-control session contract,
then test snapshot stability and page sizing in isolated fixtures.
The present handler should not be advertised as the draft's custody
inventory. Successful locks, escrow adoption, live runtime, and
promotion remain gated.
