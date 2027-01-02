<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Experimental V4 manifest high-water correction

`ds-ats7h` changes the isolated 96-byte-header/128-byte-row manifest model's field at `[84,92)` from `logical_size` to `high_water`: a count of chunk positions, not a logical byte length. It bounds that count at 1,048,576 and requires every sparse row index to be less than it. A zero-row manifest may have high-water zero for a new empty file or a positive high-water for retained trailing holes. The Python encoder/decoder and C decoder enforce the same rule. The literal C fixture has high-water 4096 and a row at index zero; its bytes did not change.

The earlier [format reconciliation](ffv2-v4-model-format-reconciliation-20261229.md) accurately describes the model at its pinned source, but its `logical_size` difference is now closed for this **experimental** fixture. The other gaps remain: missing manifest UUID and `CURRENT` selector, different row/object shape and digest domains, incomplete origin/receipt custody, and no production caller. This patch does not assign a retained format, establish logical file size, or admit V4 I/O.

Focused validation: 41 Python model/publication/format tests, 5 ordinary C decoder tests and 5 ASan/UBSan C decoder tests passed. Controls include valid one-chunk high-water, zero-row/zero-high-water, a row at EOF and high-water beyond the cap, with resealed malformed inputs. No service or stored image was used.
