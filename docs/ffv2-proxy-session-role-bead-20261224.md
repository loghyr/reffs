<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Migrate Reffs proxy registration to the split Proxy session role

The current Proxy draft at `/home/loghyr/Documents/ietf/flexfiles-v2-proxy-server`
tip `375e6188a2f5` requires a proxy session to present
`EXCHGID4_FLAG_USE_PROXY_SERVER` (0x00200000) and forbids
`EXCHGID4_FLAG_USE_NON_PNFS` on that session. Reffs at
`d00187d1116aa26d537249eb364c2f84e3a7b0e3`, branch
`ffv2-spec-split-sync-20261224`, has Proxy ops 96–99 but no proxy
feature bit in `lib/xdr/nfsv42_xdr.x`.
`lib/nfs4/server/proxy_registration.c` currently requires
`USE_NON_PNFS`, and `lib/nfs4/client/mds_session.c` defaults to that
bit. See `docs/ffv2-split-implementation-matrix-20261224.md`.

Implement a coordinated Reffs client/server role migration only:
declare the bit, send it on proxy sessions, accept it in EXCHANGE_ID,
require it at registration, reject conflicting roles, and update
focused tests. EXCHANGE_ID replies report the server role, so this
draft does not require an echo of the proxy request bit.
Preserve ordinary client and separate MDS-to-DS control session roles.
Do not infer full Proxy semantics, enable new runtime paths, or promote
source from this change alone.

Acceptance: XDR parse/build; positive proxy-role registration; negative
non-proxy, `USE_NON_PNFS`, and role-conflict cases; existing ordinary
and control-session tests; report the exact commit, tests and limits.
