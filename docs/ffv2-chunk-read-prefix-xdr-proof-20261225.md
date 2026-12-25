# Offline CHUNK_READ prefix XDR size proof

Bead `ds-rhn6r`. Test source `5eda92c6efe23478206e76a91f65a104655aff41`, read back at that exact hash from private GitHub branch `ffv2-chunk-read-prefix-xdr-20261225`.

The host fixture models a CHUNK_READ success after a variable-length READ result. Its two CHUNK entries have a stored success and a synthetic NOENT hole, with non-word-aligned payload lengths and separate checksum bytes. It measures the empty-array COMPOUND base and each zero-payload `read_chunk4`, adds the XDR-padded payload lengths, and checks equality with the encoded COMPOUND for each nonempty prefix. A one-byte-short encode buffer fails and an exactly sized buffer succeeds at the predicted byte count.

Configured ordinary and ASan/UBSan CHUNK suites each passed 93/93 after explicit relink. `git diff --check` passed. Logs are in `/home/loghyr/obj/ffv2-reffs-prefix-size-20261225/evidence/`, with final results in `ordinary-prefix-test.log` and `asan-prefix-test.log`.

This validates the additive measurement model for these XDR shapes. The server handler does not yet use that model to select a reply prefix. The draft-author choice for retained V3 oversized nominal strides and the corresponding first-entry result remains open; no source reply policy, store bytes, or runtime behavior was changed.
