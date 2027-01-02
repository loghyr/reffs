<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Linux FFv2 instrumented fixture qualification

Beads `ds-b2npl` and `ds-h2m87`, 2026-12-25. Final Linux StGit tip `af551f77546e743d3da0e46ce530cb9913723911` is clean and was read back at the exact hash from private GitLab branch `ffv2-write-refusal-status-fixture-20261225`. Both new patches change KUnit fixtures only; production source is unchanged by them. The original December 19 native KASAN log is preserved at `/home/loghyr/obj/ffv2-ds-module-replay-20261219/corrected-native-run-nfsd_ffv2_lifecycle.log` (SHA-256 `df8d13f3867319831df338afa432b46e563868ecd6ed5ca313a86dc7ca0466cf`).

The retained KASAN report showed `unhash_session` during mapping-stop fixture cleanup accessing session-table memory already freed by service shutdown. The fixture now unhashes its synthetic session while the mapped file handle still holds the stop thread waiting, marks it unhashed for cleanup, and asserts that shutdown is still pending before dropping the handle. The first focused strict-native run passed; the final focused native and UML mapping-stop selectors each passed and shut down cleanly. This addresses the observed test-lifetime failure; it does not establish a production memory-lifetime defect.

A fresh native store-suite run then passed 359 cases, failed one assertion, and skipped one external-input case. The failing `ffv2_mutation_write_refusal_test` variant supplied a valid CRC32C checksum shape with the wrong digest value. Production deliberately returns `-EBADMSG` for that case after the preceding checksum-status patch, while the old fixture expected `-EINVAL`. The fixture now names CRC32C, expects `-EBADMSG` for that variant, and retains `-EINVAL` for malformed shape and other validation refusals. The original failing suite log is preserved. The corrected focused native and UML selectors each passed and shut down cleanly.

One final built-in native image was linked with generic KASAN including stack instrumentation, lockdep, atomic-sleep checks, `CONFIG_WERROR=y`, and `CONFIG_FRAME_WARN=2048`. Its config SHA-256 is `09033fe1f13c0243996c4043e583d92e7fec6665e00845501599828f2537ecc6`; its `bzImage` SHA-256 is `773e26ecbb6c970cea94d4ff3ee6d73771ca7b324c3ca657c6f8eaa5d9a364f2`. The regenerated native config differs from the saved December 19 config only in its generated `x86_64` versus `x86` header comment. The UML config exactly matches the saved config (`87f762cd3b99edd77393c227145ec6ce6033e3b895bf3f7d5113ab6c53f51d32`).

| Final native suite on that image | Passed | Failed | Skipped |
| --- | ---: | ---: | ---: |
| `nfsd_ffv2_lifecycle` | 206 | 0 | 0 |
| `nfsd-ffv2-store` | 360 | 0 | 1 |
| `nfsd-ffv2-custody` | 13 | 0 | 0 |
| `nfsd-ffv2-custody-io` | 73 | 0 | 0 |
| `nfsd-ffv2-private-admission` | 9 | 0 | 0 |
| **Total** | **661** | **0** | **1** |

All five final guests powered down. No final transcript contains a KASAN report, kernel panic, or failed KUnit assertion. The single skipped `ffv2_host_head_open_test` requires an external host custody observation and remains open in `ds-6nc2f`. The prior intermediate-tip lifecycle pass and initial store failure are retained separately; this table uses only final-image runs.

Complete build, fixture, and suite transcripts are in `/home/loghyr/obj/ffv2-mapping-stop-session-lifetime-20261225/evidence/`. Its `manifest.sha256` was checked successfully and has SHA-256 `b04ad73da646e90298ef520e0d5debff0da0041271090d76eebe55f85a0a1e5c`. A compact [offsite evidence packet](evidence/ffv2-linux-instrumented-fixtures-20261225.tar.gz) includes those transcripts, both configs, and the original failing native log; its SHA-256 is `f2eeef7ee8cabbc711b69bb061c335a360c268731b262f83ff23feb6a35811d9`. The generated kernel images remain in the local build slots and have recorded hashes. Source `git diff --check` passed. These are offline KUnit results, not external-input completion, live NFS qualification, successful lock activation, or repairing-DS promotion.
