<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Canonical Fletcher4 length correction

Date: 2026-12-24 Pacific / 2026-12-25 UTC. Beads `ds-kwfgt` (audit)
and `ds-iip66` (correction). Published Chunks draft
`e597788be5336d9e013981427cf61ff0fec32e61`, section
`CHECKSUM_ALG_FLETCHER4`, requires the complete canonical header plus
raw payload to have a length divisible by four. It says a padded
variant would need a separate registration. The inspected draft
registry names only algorithm 3 for Fletcher4; it does not assign a
padded variant.

The prior pure `chunk_checksum_compute_canonical()` accepted a
71-byte request representation and zero-padded the partial final
word internally under algorithm 3. The focused test and independent
corpus asserted that value. This conflicted with the published draft's
length rule. Existing production checksum callers were not connected
to this pure helper, so no deployed protocol or retained-store impact
is inferred from this finding.

The helper now refuses non-multiple-of-four canonical Fletcher4 input
with `-EINVAL`. The independent corpus and C known-answer test use an
aligned 72-byte input for their positive algorithm-3 vector. Both
also check that the former 71-byte input is refused. No variant was
registered and no checksum source, stored image, wire caller or
runtime path changed. The previous committed corpus and test evidence
remain in Git history; the failed command and compiler output from
this correction are preserved in the result directory.

Focused validation at Reffs source after the correction:

- Ordinary configured host build: pass. The first test-build command
  was run from the build root, which has no `chunk_checksum_test`
  target; its failure log is preserved. A subsequent test compile
  failed because the new payload fixture was declared in a different
  test function; that compiler log is also preserved. The declaration
  was moved to the intended test function.
- Corrected ordinary `chunk_checksum_test`: **8/8**, zero failures and
  errors. Clang ASan/UBSan build and focused test: **8/8**, zero
  failures and errors, no sanitizer diagnostic in the test log.
- The independent Python generator completed, its JSON parsed, and
  its built-in unaligned-refusal control passed. The generated JSON
  SHA-256 is
  `80faa9583b7733351a102649762e40ff87cd8260cde29720c9093284ce231a52`.
- `git diff --check`: pass. Logs are under
  `/home/loghyr/obj/ffv2-checksum-fletcher-alignment-20261224/`.
  Final ordinary build log SHA-256:
  `ba32636b8f278089256c64b9968df52d9746d96dd48f1b4488ee33315b8103c5`;
  final ordinary and instrumented test logs each:
  `c358c981d04b06baf543a6db873f553da776edf3c6777f42ff264b799375bad8`;
  instrumented build:
  `e83dd507a3d7ec65220bdea92d59a84166626732b734a2480d7c74a2a5823072`.

This is a pure offline helper and vector correction. Request/stored/
response checksum cutover, format-version and old-reader exclusion,
cross-peer behavior, and runtime qualification remain open.
