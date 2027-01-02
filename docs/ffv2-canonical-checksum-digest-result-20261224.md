<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Offline canonical CHUNK checksum digest qualification

**Later correction:** the unaligned Fletcher4 case below was inconsistent
with the published draft's whole-word requirement. The pure helper and
vectors were corrected in the [alignment result](ffv2-canonical-fletcher-alignment-correction-20261224.md).

Date: 2026-12-24. Bead: `ds-2xq4l`. Source baseline: Reffs
`77737391b5f75e9c37697e141f5144c4152e3395`, clean before this
patch. Specification: Chunks
`e597788be5336d9e013981427cf61ff0fec32e61`.

`chunk_checksum_compute_canonical()` applies an existing registered
algorithm to already encoded canonical input bytes. For Fletcher4
only, it treats a partial final word as zero-padded for the checksum
calculation. The canonical input byte sequence itself stays unpadded.
The existing `chunk_checksum_compute()` continues to reject an
unaligned Fletcher4 input, so existing payload-only callers retain
their behavior. The canonical helper has no production caller.

The focused test compares literal known-answer values, calculated
independently from RFC 4506 words and a three-byte raw payload, for
CRC32, CRC32C, Fletcher4, SHA256, and a checked-guard SHA512 request
representation. The SHA512 case exercises the largest registered
checksum field: a 108-byte canonical header and 111-byte total input.
The test also
checks that a changed transmitted response guard yields a distinct
CRC32 value, and that `CHECKSUM_ALG_NONE` yields an empty value.
The Fletcher4 vector's canonical input is 71 bytes; its checksum
calculation processes a zero-padded 72nd byte, while the old API still
rejects the unaligned 71-byte input.

The first command attempt combined `git diff --check` with the build
from the configured build directory. The Git check failed there
because that directory is not a Git checkout; **the build did not
start**. The source-tree `git diff --check` then passed, followed by
one configured build and the focused test below. No failure was
attributed to source or tests.

Configured Fedora host verification at
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build`:

- `make -j4`: pass; `checksum.lo` rebuilt. Log
  `chunk-canonical-digest-build.log` SHA-256
  `fff86a17fc038b372ec10f500693f0119ef1591ebb956d3d41eb1b70cc0c962f`.
- Explicit `make chunk_checksum_test`: pass; test object and binary
  relinked. Log `chunk-canonical-digest-test-build.log` SHA-256
  `7dfd748fbd44cc35f44cdf37c6b17f9af7444bfca252754949ff1aff3b9814dd`.
- `./chunk_checksum_test`: **7 checks, 0 failures, 0 errors**. Log
  `chunk-canonical-digest-test.log` SHA-256
  `01869f191faf041d7baa8721f0e8bc6cdd897800ab3c564c59c2f3aef1059c01`.

A focused test-only extension added the independent checked-guard
SHA512 value. Its explicit relink and **7/7** suite pass are retained
as `chunk-canonical-sha512-build.log` SHA-256
`7dfd748fbd44cc35f44cdf37c6b17f9af7444bfca252754949ff1aff3b9814dd`
and `chunk-canonical-sha512-test.log` SHA-256
`01869f191faf041d7baa8721f0e8bc6cdd897800ab3c564c59c2f3aef1059c01`.

The existing separate ASan/UBSan Clang configuration at
`/home/loghyr/obj/reffs-rs-md-vector-asan-20261224` then rebuilt the
current checksum object and relinked the focused test. The instrumented
suite passed **7/7** with no sanitizer diagnostic in its log. Preserved
SHA-256s: `chunk-canonical-asan-build.log`
`f46e16c9c230c0721d01e7441df4e05d62037ee971eca2eb1a47f15438f726bc`,
`chunk-canonical-asan-test-build.log`
`7dfd748fbd44cc35f44cdf37c6b17f9af7444bfca252754949ff1aff3b9814dd`,
and `chunk-canonical-asan-test.log`
`01869f191faf041d7baa8721f0e8bc6cdd897800ab3c564c59c2f3aef1059c01`.

This is a pure offline checksum helper and test result. It does not
change request validation, stored-generation checksums, read responses,
the V3 Reffs format, the Linux floor-4 format, runtime, accepted refs
or peer interoperability. The cutover boundary remains in `ds-8a65b`.
