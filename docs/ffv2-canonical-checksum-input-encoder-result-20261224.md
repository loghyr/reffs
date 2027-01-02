<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Pure canonical CHUNK checksum-input encoder

Date: 2026-12-24. Bead: `ds-gh6n9`. Source baseline: Reffs
`f16341b7d09983ffe1e916b048aae66b88c66632`, clean before this
patch. Specification: split Chunks
`e597788be5336d9e013981427cf61ff0fec32e61`.

The new helpers in `lib/nfs4/common/checksum.c` encode the draft's
canonical request header or stored-generation/read-response header
using the generated RFC 4506 XDR functions, then append exactly the
raw effective-length payload bytes. The caller provides the output
buffer; a short buffer or invalid argument returns without publishing
partial output. The checksum algorithm determines the registered
`checksum4` value length, and those value bytes are zero in the
canonical input. The request helper includes an expected prior guard
only when `cwg_check` is true. The generation helper accepts the
generation guard for retained data or the actual transmitted guard
for a read response.

These helpers construct **input bytes**; they neither calculate a
digest nor replace current production checksum behavior. In
particular, the existing PS/DS writers, read handlers, V3 metadata
and Linux floor-4 store remain payload-only. Fletcher4's required
algorithm-specific zero padding for a non-word-aligned canonical
input belongs to a later digest-application slice and is not added
to the canonical input bytes here.

The host test uses literal, independently written XDR words and a
three-byte raw payload (no opaque length word or trailing padding).
It compares full bytes for unchecked and checked requests, stored and
response guards, and `CHECKSUM_ALG_NONE`; it also checks a one-byte
short output buffer, invalid inputs, and safe payload/output overlap.

Configured Fedora host verification at
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build`:

- Top-level `make -j4`: pass; `checksum.lo` rebuilt. Log
  `chunk-canonical-input-build.log` SHA-256
  `6b0ad0741bc3d599a6f4eedee84d97b0c08b2f2dfb37b70de64a0427fd74deae`.
- Explicit `make chunk_checksum_test`: pass; object and test binary
  relinked. Log `chunk-canonical-input-alias-build.log` SHA-256
  `7dfd748fbd44cc35f44cdf37c6b17f9af7444bfca252754949ff1aff3b9814dd`.
- `./chunk_checksum_test`: **6 checks, 0 failures, 0 errors**. Log
  `chunk-canonical-input-alias-test.log` SHA-256
  `0e2cf7caecc663260ad1c796907b8f8a347b01e6d143b8f1fd54d80739a07932`.

An earlier focused run before the alias assertion also passed 6/6;
its build and test logs remain in the same output directory. No
guest, live NFS, Linux build, format migration, accepted ref or
runtime qualification changed. The retained-format cutover remains
blocked in `ds-8a65b`.
