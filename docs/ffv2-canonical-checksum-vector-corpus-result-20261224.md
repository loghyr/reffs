<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Independent FFv2 canonical checksum vector corpus

**Later correction:** the unaligned Fletcher4 vector below was
inconsistent with the published draft's whole-word requirement. The
current corpus uses an aligned vector and refuses unaligned input; see
the [alignment result](ffv2-canonical-fletcher-alignment-correction-20261224.md).

Date: 2026-12-24. Bead: `ds-93x9d`. Chunks draft:
`e597788be5336d9e013981427cf61ff0fec32e61`.

`tools/ffv2_checksum_vectors.py` constructs the published canonical
headers with Python `struct`, then appends exactly the raw payload bytes.
It calculates CRC32 with `zlib`, SHA-256/SHA-512 with `hashlib`, and
CRC32C/Fletcher4 with small independent bitwise/word loops. It does not
import or call a Reffs encoder or checksum implementation. The generated
JSON is `ffv2-canonical-checksum-vectors-20261224.json` in this directory.

The eight cases cover unchecked WRITE, checked WRITE, unchecked REPAIR,
stored generation, read response with a different transmitted CAS guard,
synthetic NOENT with zero metadata and payload, NONE, and Fletcher4 over
a 71-byte unpadded canonical input. Fletcher4 pads the last word only
for digest calculation. The generator asserts five previously
independently calculated known answers, including checked SHA512 and
the response guard change; this makes accidental changes to the
generator visible. The corpus contains each full input and digest in
hex so either peer can compare bytes before integrating a checksum
path.

Validation: two generator executions compared byte-for-byte with
`cmp`; `python3 -m json.tool` parsed the corpus; `git diff --check`
passed. The script SHA-256 is
`062f9cfe0fb7f2644882414fbe235bc6d0e928cbf2b083cb46fc65031603b616`;
the JSON SHA-256 is
`581b2ef97aef7cbb460b5c0cfe01e321dbfccb8d6eb83d03e5ab0201243055ba`.

This is offline reference data. It does not change or qualify the Reffs
V3 retained format, Linux floor-4 storage, production checksum callers,
or cross-peer behavior. BLAKE3 is omitted because no independent
Python reference was available in this work block. A three-byte
synthetic NOENT payload illustrates the specified zero representation;
it is not a layout-sized runtime read. The retained-format cutover and
CHUNK_READ result-shape decisions remain separate gates.
