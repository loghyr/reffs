<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 Reffs current-source host integration result

Bead `ds-cqng8`. The clean Reffs source at the start and end of this run was `ccabc2c8dd0ca01179d506be4e48c530778ea7eb`. The configured ordinary build at `/home/loghyr/obj/reffs-spec-split-sync-20261224-build` had `config.status` SHA-256 `a6795eeec16f5dfb912a80a468de493989450f09ba7e51da667d23f8ef2a60b6` and `config.h` SHA-256 `47fc1463e609fbe61350264617911fe09435a8c4b133f5bd002cb7e2459d2ae8` before and after the run.

The fresh configured build and explicit relinks of seven NFSv4 server, five PS, three client, and five EC host binaries passed. The selected 20 offline suites passed **474 checks, zero failures, zero errors**:

| Group | Suites | Checks |
| --- | ---: | ---: |
| NFSv4 server, including CHUNK, repair, checksum, lock, trust, proxy, coding | 7 | 278 |
| PS pipeline | 5 | 96 |
| Client compound/layout/status | 3 | 30 |
| EC/Linux-md/mirror/Mojette/RS/XOR | 5 | 70 |
| **Total** | **20** | **474** |

Each binary had a 120-second process timeout; none fired. The task-owned evidence directory is `/home/loghyr/obj/ffv2-reffs-current-host-20261225-b/evidence/`. It contains the fresh build/relink logs, all 20 raw test logs, and `status.txt`. `sha256sum -c` passed for `manifest.sha256`, whose own SHA-256 is `34de0efd752ae0d2aa29f8747cd1cdcd57805fb9720d06bbfd036ea2eea832ba`. The script is beside the evidence directory. The previous run and its logs were not overwritten. `/home` had 17,220,808,704 free bytes after this run, above the 6 GiB floor.

This is ordinary host integration evidence for the named source/configuration. Focused ASan/UBSan CHUNK results are in the [allocation cleanup report](ffv2-reffs-chunk-read-alloc-cleanup-result-20261225.md). This run does not establish live NFS, Reffs/Linux interoperation, canonical checksum migration, successful repair or lock activation, or source promotion.
