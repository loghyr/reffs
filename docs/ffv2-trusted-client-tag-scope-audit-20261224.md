<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 client tag and Trusted Stateids scope audit

Date: 2026-12-24. Bead: `ds-o0vye`. Draft tips: Trusted Stateids
`c8468fa0671a39f54926d755fb174f29781f3cf6`, FFv2 Core
`1737533d9a50aa93e539ff8378ddd9b49a3ba217`.
Source tips: Reffs `bd2f183da9dfa74dfb8399b4eac15bdd8c1c5a3f`;
Linux NFSD `cc7b60d2c5c183bdf4e59e89087d755993b553ab`.
This is a read-only scope check.

The revised Trusted Stateids text says the **RFC 8435 flexible-file v1
binding** and capability probe use a zero `tsa_client_id`; a consuming
binding may require a nonzero tag. FFv2 Core expressly requires the
nonzero layout `ffv2m_client_id` as the CHUNK binding's
`tsa_client_id` (Core around lines 1251 and 2399). There is therefore
no protocol conflict between the two rules.

Reffs assigns the FFv2 writer tag from a persistent client slot
(`lib/nfs4/include/nfs4/client.h:379-405`) and places it in
`ffv2m_client_id` (`lib/nfs4/server/layout.c:1936-1944`). Its
NFSv4 data-store registration uses the same function for
`tsa_client_id` (`lib/nfs4/dstore/dstore_ops_nfsv4.c:999-1010`), as
does the combined local registration
(`lib/nfs4/dstore/dstore_ops_local.c:365-379`). The capability probe
sets `tsa_client_id` to zero
(`dstore_ops_nfsv4.c:905-925`). The client copies the layout field
(`lib/nfs4/client/mds_layout.c:255-266`); the PS writer uses it when
valid (`lib/nfs4/ps/chunk_io.c:55-90`). The data server's CHUNK
validation compares a presented nonzero writer ID with a registered
nonzero tag (`lib/nfs4/server/chunk.c:405-502`), and WRITE rejects
reserved writer IDs earlier (`:597-629`). These locations support
consistent nonzero FFv2 carriage in the normal assigned-tag path.

The Reffs trust checker intentionally skips the comparison if the
registered or presented tag is the zero sentinel (`chunk.c:480-502`).
Its own comment calls a zero registration legacy permissiveness rather
than FFv2 conformance. The writer operations' separate reserved-ID
check limits that fallback for WRITE/REPAIR, but this audit does not
claim every CHUNK control path rejects an old zero-tag registration.
Also, `ffv2_writer_id()` maps the reserved top slot to the preceding
value; normal slot allocation treats `UINT32_MAX` as failure
(`lib/utils/server.c:231-252`,
`lib/nfs4/server/client_persist.c:289-294`), so this audit does not
infer an allocated tag collision from the defensive mapping.

The Linux NFSD prototype stores `request->client_id` in its private
trust entry (`fs/nfsd/ffv2.c:5005-5040`) and compares a wire actor's
ID with that entry for writer profiles (`:5278-5300`). It passes the
validated writer to an admission identity (`:5470-5490`). The
production TRUST_STATEID callback remains a terminal NOTSUPP path
(`fs/nfsd/nfs4proc.c:4398-4418,4469-4473`); this is not evidence
that a live FFv2 registration round trip works. The private trust
install path inspected here does not itself show a nonzero-tag
precondition (`ffv2.c:5064-5085`), so nonzero registration and
cross-peer issuance remain separate activation checks.

No draft, source, build, test, runtime or accepted-ref state changed
for this audit. The revised wording resolves the *scope* ambiguity;
it does not qualify live trusted-stateid registration or remove the
remaining checksum and recovery gates.
