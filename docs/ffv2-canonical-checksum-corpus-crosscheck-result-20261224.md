<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs cross-check of stored and synthetic-hole checksum vectors

Date: 2026-12-24. Bead: `ds-f1rv9`. Baseline Reffs:
`9c15b7ecab149b8862458e87d163cc03d420be2a`. Chunks draft:
`e597788be5336d9e013981427cf61ff0fec32e61`.

The focused C test now compares the complete canonical input bytes and
digest against literal values from the independently generated JSON
corpus for two cases omitted from the earlier known-answer suite:
the accepted stored generation (SHA-256) and a synthetic NOENT response
with zero owner, zero guard, zero payload ID, and three zero bytes
(CRC32). Both use the generation-shaped header, but their covered
metadata differs. No production checksum caller or stored format was
changed.

The first focused execution had **7/8** pass. The new test incorrectly
expected 48 bytes for the synthetic input; the corpus and C helper
both have a 44-byte header plus three payload bytes, hence 47. The
original failure log is retained. After correcting the test assertion,
the ordinary configured suite passed **8/8**. The separate Clang
ASan/UBSan configured suite also passed **8/8**, with no sanitizer
diagnostic in its log. This is a fixture expectation correction, not a
production finding.

Preserved output and SHA-256:

| Output | SHA-256 |
|---|---|
| ordinary build `chunk-canonical-corpus-build.log` | `3f16cbe358faec21194d0ba31f5a84d36520ebf12db042ad02cfb578a85ab863` |
| first test `lib/chunk-canonical-corpus-test.log` (7/8) | `d7cc0b2f3dfc368a95fbc723658ab3656055434437ee4f5859efdb939e054ff7` |
| corrected test `lib/chunk-canonical-corpus-corrected-test.log` (8/8) | `c358c981d04b06baf543a6db873f553da776edf3c6777f42ff264b799375bad8` |
| instrumented build `chunk-canonical-corpus-asan-build.log` | `0033c474dca4a59d4ab73a7efc2ad4dde5d92cf66416c11dfd1d9d27a97eaa3b` |
| instrumented test `lib/chunk-canonical-corpus-asan-test.log` (8/8) | `c358c981d04b06baf543a6db873f553da776edf3c6777f42ff264b799375bad8` |

The first `git diff --check` command ran from the build directory and
failed because that is not a Git checkout; the build did not start in
that command. Running the check from the source worktree passed, and
then the ordinary and instrumented builds/tests above ran. The
comparison covers these two offline helper contexts only. It does not
qualify on-disk migration, runtime reads, or peer interoperability.
