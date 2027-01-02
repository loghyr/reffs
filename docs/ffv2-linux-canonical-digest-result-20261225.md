<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Linux FFv2 canonical digest helper — ds-oiyaa

Status: complete for the pure-helper scope. Production checksum callers and retained format are unchanged.

- Source: `/home/loghyr/work/ffv2-ds-concurrent-writers-src`, StGit patch `ffv2-canonical-digest`, commit `2aded5e850ced218808ddebcbfe0552f3c726a65`; clean worktree. Private GitLab branch `ffv2-vm-single-repair-20261220` read back at that exact commit.
- Reference: Chunks `e597788be5336d9e013981427cf61ff0fec32e61`; independent Reffs corpus `docs/ffv2-canonical-checksum-vectors-20261224.json` SHA-256 `80faa9583b7733351a102649762e40ff87cd8260cde29720c9093284ce231a52`.
- Implementation: pure digest over caller-supplied canonical bytes for NONE, CRC32, CRC32C, Fletcher4, SHA256 and SHA512. Private NFSD_FFV2 Kconfig selects SHA512. BLAKE3 returns `-EOPNOTSUPP`; no kernel implementation was identified in this tree. No production caller uses the helper.
- Validation: final-commit UML `make ... linux` passed with config SHA-256 `3ca5b9c66d2261775755dd5990cdedde6c65cf01b3caaa881dccfeb368e7669b`; build log SHA-256 `6b29608828e05d25acc29af3a7c9339a071e4346c7606fbff93a3581b2fece81`. Selected `nfsd-ffv2-store.ffv2_canonical_digest_vectors_test` passed 1/1 against eight literal corpus digests; KUnit log SHA-256 `1d904041b3d23bbf642743360bd4001024110692b451c33dd93b62f9303ab8c6`. BLAKE3, unaligned Fletcher4, and short-output refusals were exercised. `git show --check` passed. Checkpatch reported 0 errors, 0 warnings, 210 lines; log SHA-256 `7ede4a4b6cae4c624c2c0cf5705219a315334a9c62563b8bfa5be713b263aa1b`.
- The pre-commit passing build and KUnit logs are retained as `build.log` and `kunit.log` in this report directory. No failed attempt occurred in this slice.

The helper does not qualify digest use at production call sites, BLAKE3 support, format migration, old-reader exclusion, native build, peer interoperability, or runtime.
