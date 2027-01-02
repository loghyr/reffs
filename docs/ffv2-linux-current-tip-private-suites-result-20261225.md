<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Linux FFv2 current-tip private UML suites

Date: 2026-12-25. Bead `ds-d7ytf`. Clean Linux private StGit tip
`2aded5e850ced218808ddebcbfe0552f3c726a65`. Reused the current-tip
UML image SHA-256
`37209003d7a6dfedc55c1ad4148b6af0e365095d3771065c4c5815f6efc7360f`
and `.config` SHA-256
`3ca5b9c66d2261775755dd5990cdedde6c65cf01b3caaa881dccfeb368e7669b`.
The image build passed in the immediately preceding lifecycle checkpoint;
source and configuration did not change afterward.

Each suite used its own UML runtime directory, core dumps disabled and a
600-second process timeout. All four exited zero and halted normally:

| Suite | Pass | Fail | Skip | Log SHA-256 |
| --- | ---: | ---: | ---: | --- |
| `nfsd-ffv2-custody` | 13 | 0 | 0 | `fc956ff781332072f0cfdbd2536f6db13611b5be3227296dabbdcbf480cc02b6` |
| `nfsd-ffv2-custody-io` | 73 | 0 | 0 | `e47a099f56b9b998e8c4c53202e164af2180045e80b863a788efa41b6e6287f4` |
| `nfsd-ffv2-private-admission` | 9 | 0 | 0 | `a02fa57fe60f977beeb2f0be47b179a63986c5fade08c54a45dca8ae808dca1b` |
| `nfsd-ffv2-grant-observation` | 12 | 0 | 0 | `80be28f993240173e95ac6a4e3fb0328eef5ab2d06a5db31f4585ac261055070` |
| **Total** | **107** | **0** | **0** | |

No `not ok`, `BUG:`, `WARNING:` or panic line appears in the four raw
logs. The run script SHA-256 is
`776c7d8d3052121178163fc1ad7ae30b97d0dba8e2df332493a635c64a5e0094`;
its status log SHA-256 is
`4a8baed1e2fc36b372014729ba4236c8b8b5d7d3dd27d5ffa07cda5edd8c1fa6`.
All logs/runtime outputs were preserved; no cleanup occurred. Observed
`/home` free space afterward was 17,335,447,552 bytes, above the 6 GiB
floor.

These are offline private KUnit checks. They do not demonstrate live
NFSD custody, successful LOCK/UNLOCK or REPAIR, canonical checksum
migration, cross-peer operation, or promotion.
