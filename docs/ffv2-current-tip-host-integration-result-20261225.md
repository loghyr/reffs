<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 current-tip Reffs host integration result

Date: 2026-12-25. Bead `ds-nqu5a`. Source before this report:
`7859a6238cba94e1713545b37bce0e33872a34a0`, clean before and
after the run. The separate configured build is
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build`, whose
`config.status` SHA-256 is
`a6795eeec16f5dfb912a80a468de493989450f09ba7e51da667d23f8ef2a60b6`
and `config.h` SHA-256 is
`47fc1463e609fbe61350264617911fe09435a8c4b133f5bd002cb7e2459d2ae8`.
No source or configuration file changed during this check.

`env PYTHONPATH=/home/loghyr/reply make -j4` passed. Explicit relinks
of seven NFSv4 server, five PS, three client and five EC fixture binaries
passed. The **20 selected host suites passed 463 checks, zero failures,
zero errors**. Their counts were:

| Group | Suites | Checks |
| --- | ---: | ---: |
| NFSv4 server (CHUNK, repair, checksum, lock, trust, proxy, coding) | 7 | 275 |
| Proxy server pipeline | 5 | 88 |
| Client compound/layout/status | 3 | 30 |
| EC/Linux-md/mirror/Mojette/RS/XOR | 5 | 70 |
| **Total** | **20** | **463** |

Each binary had a 120-second process timeout; no timeout fired. The
test status and all 20 individual raw logs remain in the build directory.
`current-tip-host-evidence-20261225.sha256` checks all 20 test logs,
five build logs, the selected-test script and status file. Its own
SHA-256 is
`e01c6847e0352c8465089a493da335e95da6f77f5498665fdf4678b7461e106c`;
`sha256sum -c` passed. The five build logs contained no line matching
`warning:`, `error:` or `failed`. The build output was regenerated in its
existing separate slot; no cleanup was performed. The inspected `/home`
free-space observation after testing was 17,345,650,688 bytes, above the
existing 6 GiB floor.

The prior 20-suite integration result had 455 checks at older source
`6dac8f67`. The eight additional checks here correspond to accumulated
source/test changes; this run is tied to the exact source above. These
are host unit/integration tests, not proof of split checksum production
migration, Reffs/Linux interoperability, a guest or live DS, successful
repair or lock activation, or source promotion.
