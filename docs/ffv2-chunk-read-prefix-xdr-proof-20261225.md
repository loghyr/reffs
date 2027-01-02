<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Offline CHUNK_READ prefix XDR size proof

Bead `ds-rhn6r`. Test source `5eda92c6efe23478206e76a91f65a104655aff41`, read back at that exact hash from private GitHub branch `ffv2-chunk-read-prefix-xdr-20261225`.

Follow-up test commit `989575aba5a49ce452cc510ffee3ec3a5e5ff572`, also read back exactly, adds a status-only third entry to the same prefix proof.

Follow-up test commit `b5b4fc704c49ff3aee547f2a4af6c86984e0080c` pins the retained XDR `default: void` top-level error arm: with an error status, a populated union and an empty union encode to the same shorter size, and decoding yields the operation error without a success array. It was read back exactly from the same private branch.

The host fixture models a CHUNK_READ success after a variable-length READ result. Its three CHUNK entries have a stored success, a synthetic NOENT hole, and a status-only error, with non-word-aligned payload lengths for the first two and separate checksum bytes. It measures the empty-array COMPOUND base and each zero-payload `read_chunk4`, adds the XDR-padded payload lengths, and checks equality with the encoded COMPOUND for each nonempty prefix. A one-byte-short encode buffer fails and an exactly sized buffer succeeds at the predicted byte count.

Configured ordinary and ASan/UBSan CHUNK suites each passed 93/93 after explicit relink at all test commits. `git diff --check` passed. Logs are in `/home/loghyr/obj/ffv2-reffs-prefix-size-20261225/evidence/`, with final results in `ordinary-error-decode-test.log` and `asan-error-decode-test.log`.

This validates the additive measurement model for these XDR shapes. The server handler does not yet use that model to select a reply prefix. The draft-author choice for retained V3 oversized nominal strides and the corresponding first-entry result remains open; no source reply policy, store bytes, or runtime behavior was changed.
