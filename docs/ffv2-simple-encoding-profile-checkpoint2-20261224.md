<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Split passthrough, replicated, and XOR profile checkpoint

Date: 2026-12-24. Bead: `ds-pzd5k`. Draft inputs: Passthrough
`250b0566651b`, Replicated `d77728a3f71f`, XOR Parity
`53667748fbf7`; Reffs baseline `5f4805807b88da742ada7edf40fa2f81a0ed933c`.
This compares the local codec and caller mapping, not wire or runtime
interoperability.

The [earlier passthrough/replicated audit](ffv2-simple-encoding-profile-audit-20261224.md)
is retained as historical evidence. Its then-open geometry gap has a
current `ec_codec_geometry_matches()` guard at seven pipeline entry
points; this checkpoint does not requalify every one of those paths.

| Profile | Draft rule | Reffs source and focused evidence | Limit |
| --- | --- | --- | --- |
| Passthrough, value 1 | One input block maps to identical bytes and length; no redundancy. The consuming binding may apply this independently to multiple blocks. | `ec_stripe_create(k)` has no parity, and its encode/decode leave present stripe bytes unchanged. The caller maps it to `FFV2_ENCODING_PASSTHROUGH`; the stripe math suite passes 17/17. | No independent byte-vector assertion or live DS read/write was run here. All stripes must be present for the local decoder. |
| Replicated, value 5 | N identical output shards; any one intact copy restores the input, but the encoding does not choose between disagreeing surviving copies. | `ec_mirror_create(N)` copies the first shard into separate output buffers and recovers missing slots from the first present shard. The pipeline maps the registered value and uses an alias-aware branch. The mirror suite passes 9/9. | First-present selection is only a local reconstruction rule; it is not an integrity or version-selection proof for conflicting copies. |
| XOR Parity, value 6 | k data shards plus one bytewise XOR parity shard; one loss recoverable. | `ec_xor_create(k)` enforces k=1..254 and m=1; caller geometry is compared before layout use. The suite includes all five literal split-draft byte vectors, single-loss recovery, and two-loss refusal; it passes 11/11. | No mixed-peer or storage-format compatibility claim follows from the host codec tests. |

The split registry assigns XOR value `0x6` and Linux md RAID value
`0x7`. Two Reffs comments still called them proposed `0x7` and `0x8`;
those comments were corrected. The code uses the named enum values,
so this edit does not alter emitted wire values or encoder behavior.

Validation: explicitly rebuilt `xor_test`, `mirror_test`, and
`ec_pipeline_stripe_test`; direct runs passed **37/37** checks, zero
failures and errors. Logs are retained in
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build/` with the
`simple-profiles-` prefix. `git diff --check` passed. No source
algorithm, retained shard, Linux NFSD, or runtime state was changed.
