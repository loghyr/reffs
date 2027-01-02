<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Experimental V4 model: NONE validation correction

`ds-uf15w` corrects the isolated Python model at source base `f61b44f1a1a1556e51984aa868a790fb51b026b4`. `CHECKSUM_ALG_NONE` carries no protocol checksum value. A cold reader can still validate the exact object framing, internal SHA-256 trailer, manifest reference digest, file identity and generation identity before selecting it. A response or synthetic hole using NONE returns an empty checksum value; it does not claim a protocol-level data checksum.

The earlier [synthetic-codec](ffv2-v4-synthetic-codec-20261229.md) and [format-reconciliation](ffv2-v4-model-format-reconciliation-20261229.md) reports describe the prior model correctly at their pinned source. Their statements that NONE cannot cold-select are superseded for this isolated model by this correction. The model still uses the experimental 96/128-byte manifest and has no production backend caller. It does not establish a retained V4 format, keyed authenticity or admission policy.

The corrected decoder also refuses a nonzero algorithm unsupported by this model, even when its internal object trailer has been recomputed. Focused controls cover NONE selection, empty response and hole values, a damaged internal trailer, and unsupported nonzero algorithm. `test_chunk_v4_model` passed 21/21; `test_chunk_v4_publication_model` passed 9/9. No store, service, kernel or runtime test was run.
