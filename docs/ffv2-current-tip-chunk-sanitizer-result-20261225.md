<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs CHUNK current-tip sanitizer result

Date: 2026-12-25. Bead `ds-nlw7u`. Clean source tip before this report:
`e83d05acb72ca524f42d3225068567c2b721fe17`. Reused the
separate Clang ASan/UBSan output slot
`/home/loghyr/obj/reffs-rs-md-vector-asan-20261224`, configured for
`/home/loghyr/work/reffs-spec-split-sync-20261224`. Its `config.status`
SHA-256 is
`02119945db1b037a3f5ed2fcd452c67137fec5e6b3c654a17f738c39413591be`;
`config.h` SHA-256 is
`47fc1463e609fbe61350264617911fe09435a8c4b133f5bd002cb7e2459d2ae8`.

The instrumented `make -j4` and explicit three-binary test build passed.
Each test used a 120-second timeout with ASan leak detection and abort on
error, and UBSan halt on error:

| Suite | Checks | Failures | Errors |
| --- | ---: | ---: | ---: |
| `chunk_checksum_test` | 8 | 0 | 0 |
| `chunk_test` | 91 | 0 | 0 |
| `chunk_repair_test` | 34 | 0 | 0 |
| **Total** | **133** | **0** | **0** |

No sanitizer diagnostic appeared in those test logs. Preserved log
SHA-256 values, in build/test order: main build
`0033c474dca4a59d4ab73a7efc2ad4dde5d92cf66416c11dfd1d9d27a97eaa3b`,
test build
`dc67ca05d9b38ca65778bf720ffc75081a1e4d3bd844a1709e67e795dd5199e5`,
checksum `c358c981d04b06baf543a6db873f553da776edf3c6777f42ff264b799375bad8`,
CHUNK `3cba3564abc43a3669557da4a0daa0128c2bcc48d1aa91597396e1619773b5de`,
repair `df530d94d9fa113f095f9072ab9ca32799aa8f691616eb32004a6fa3bbc7f569`.

The existing output slot was reused; no cleanup occurred. Observed
`/home` free space after this check was 17,342,885,888 bytes, above
the 6 GiB floor. Source remained clean. These instrumented host fixtures
do not prove canonical checksum production migration, a cold retained
format, cross-peer behavior, live DS, or repair/lock activation.
