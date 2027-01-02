<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Split Proxy session-role result

The Proxy Server draft at `375e6188a2f5` assigns
`EXCHGID4_FLAG_USE_PROXY_SERVER` value `0x00200000`. Its
PROXY_REGISTRATION section requires the proxy session to request that
flag and forbids `USE_NON_PNFS` on the same EXCHANGE_ID. This change
starts from Reffs split-audit commit
`16e578397270b0aabeeb80561c3bfa15ef732e83`.

Reffs XDR now declares the flag. The EXCHANGE_ID request mask accepts
it and stores the request flags on the client record. Both the proxy
startup path in `src/reffsd.c` and the renewal path in
`lib/nfs4/ps/ps_renewal.c` request the dedicated role before creating
the session. The proxy client refuses registration without that role or
with a conflicting role. The server applies the same guard before
granting proxy registration. EXCHANGE_ID replies still report the
server's role. The split Proxy draft does not require the reply to echo
the proxy request bit.

The local XDR parsed with `rpcgen -h` and `rpcgen -c`, then regenerated
with the installed parser using `PYTHONPATH=/home/loghyr/reply`. The
Reffs XDR, client, PS, server and `reffsd` build targets passed.
Focused suites passed with zero failures or errors.

| Suite | Result |
| --- | --- |
| `proxy_registration_test` | 38/38 |
| `trust_stateid_test` | 71/71 |
| `mds_compound_test` | 14/14 |
| `proxy_reg_status_test` | 9/9 |

The output logs are under
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build` with the
`proxy-` prefix. Tests exercise positive registration and negative
ordinary, missing, and conflicting roles. The EXCHANGE_ID request
mask was checked in source and compiled. This slice does not test a
network handshake, layout transition, or the draft's full Proxy XDR
payload and migration semantics.
