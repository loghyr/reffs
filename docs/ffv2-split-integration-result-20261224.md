<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 split-audit branch integration (2026-12-24)

The Reffs branch `ffv2-split-integrated-20261224` starts at
`052e681d9b6a773eb7b16884369951836b8a7f87` and preserves the
original topic branches as merge parents. All three exact topic tips
below are ancestors of the integration tip:

| Topic tip | Included work |
| --- | --- |
| `9e9651573c0405537f1e0154476bdce95137b8a0` | Short projection CHUNK_READ EOF fixture and two read-only Mojette/unavailable-position audits. |
| `45bade2b5f98c4f09f596191939adf4e0df4dc07` | Dedicated Proxy session-role negotiation, tests, and registration-migration design. |
| `4ca99827bb072044f4d9387b977f291a09f21a96` | RS/Linux-md draft vectors and short-shard Linux-md wrapper repair. |

The merges reported no conflicts. The combined tree now requests and
checks `USE_PROXY_SERVER` for the Proxy session; the older audit matrix
remains a source-pinned description of its pre-integration baseline.
The current Proxy registration wire format and persisted owner format
still need the separately designed migration. The Mojette direction
compatibility issue remains open; no codec behavior changed. The
Linux-md instrumented 17/17 result belongs to its isolated topic tip;
this integration run used the ordinary build.

Validation in the configured separate build directory
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build`:

| Check | Result |
| --- | --- |
| `env PYTHONPATH=/home/loghyr/reply make -j4` | PASS; `split-integrated-build-20261224.log` |
| RS vectors | 11/11 |
| Linux-md vectors and short shards | 17/17 |
| XOR vectors | 11/11 |
| CHUNK data-server fixture | 75/75 |
| Proxy registration | 38/38 |
| Proxy registration client statuses | 9/9 |
| Trusted-stateid fixture | 71/71 |
| MDS compound client | 14/14 |
| `git diff --check 052e681d..HEAD` | PASS before this report |

The eight test logs use the `split-integrated-*-test.log` names in that
build directory. The combined result is 246/246 focused assertions.
One attempted build command named `mds_compound_test` in the server
test directory and returned `No rule to make target`; the corrected
client-directory target built and passed. The first build-attempt log
is preserved as `split-integrated-session-tests-build.log`.

This is host build and fixture evidence. It does not qualify live NFS,
cross-peer FFv2 behavior, Proxy registration wire migration, trusted
control, successful repair, or runtime promotion.
