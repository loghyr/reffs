<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Check Reffs RS and Linux md RAID bytes against draft vectors

The RS draft tip `b8ad882877d3` includes two concrete byte-level
vectors; Linux md RAID tip `4989be838de5` shares the corresponding
P+Q vector. Reffs at `d00187d1116aa26d537249eb364c2f84e3a7b0e3`,
branch `ffv2-spec-split-sync-20261224`, has `ec_rs_create`,
`ec_linux_md_create` and local unit tests, but the split audit did not
establish that the outputs match those independent draft vectors.
See `docs/ffv2-split-implementation-matrix-20261224.md`.

Add focused, read-only-input unit assertions using the draft's exact
published input and expected output bytes. Keep encoding algorithms
unchanged unless a mismatch is confirmed and separately diagnosed.
Check the documented geometry guards and report which vector cases
passed. Do not infer whole-client interoperation or runtime approval.

Acceptance: selected RS/MD tests pass with source-pinned expected
bytes, existing nearby tests pass, and report cites exact draft sections,
Reffs commit, test commands/results and any unresolved coverage.
