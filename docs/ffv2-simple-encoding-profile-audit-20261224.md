<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 PASSTHROUGH and REPLICATED implementation audit

Date: 2026-12-24. Scope: read-only comparison of Reffs at `90abc5e0` with
PASSTHROUGH draft `250b0566651b` and REPLICATED draft `d77728a3f71f`.
This is a source and local-test assessment, not a wire interoperability or
runtime qualification.

## Transformation and binding

| Profile | Draft rule | Reffs implementation | Assessment |
| --- | --- | --- | --- |
| PASSTHROUGH | One input becomes one byte-identical output, including zero length; it adds no redundancy. A consuming protocol may apply it to multiple copies. | `ec_stripe_create(k)` has `m=0`; encode leaves its `k` already separated data buffers unchanged. Decode rejects any missing stripe. The pipeline maps `EC_ENCODING_STRIPE` to wire PASSTHROUGH. | Each individual stripe uses the identity transform. The `k`-stripe distribution is a pipeline binding, not part of the standalone transform. Zero-length pipeline I/O was not established by these tests. |
| REPLICATED | An input of length L becomes N byte-identical outputs of length L; any intact one reconstructs; no integrity or version choice is supplied. | `ec_mirror_create(k)` has `m=0` and copies `data[0]` to all k slots. Decode selects the first present slot and fills missing slots. The pipeline uses same-offset replicas and collapses read output to one shard. | The local transform and stated pipeline shape correspond to the draft with `N=k`. Selecting the first present slot is not proof that it is intact when copies disagree. Zero-length pipeline I/O and conflicting-copy selection were not qualified. |

`ec_stripe_create` and `ec_mirror_create` accept `1 <= k <= 255`. The drafts
require bounded parameters, indices, lengths and arithmetic, but specify no
particular `k` ceiling. The source-level cap is therefore an implementation
limit, not a draft discrepancy by itself.

## Geometry gap

`ec_create_encoding(k, m, type)` ignores caller `m` for STRIPE and REPLICATED
and constructs codecs with `ec_m=0`. It similarly constructs fixed-parity XOR
and LINUX_MD codecs regardless of caller `m`. `ec_layout_validate_request`
compares caller `(k,m,type)` to a v2 layout, but does not compare those values
to the constructed codec's geometry. Thus a mutually matching caller and
layout can still disagree with the codec's `ec_m`. This is a source-level
validation gap; no live or test failure is inferred. The read and write
pipeline paths both use caller geometry and later construct the codec, so
the mismatch deserves an explicit guard before DS resolution. Other pipeline
entry points should be covered by the same rule.

Bounded follow-up: in a separate implementation task, validate requested
`k,m` against the constructed codec and layout before any DS dispatch; return
`-EINVAL` for mismatches. Add focused controls for STRIPE and REPLICATED with
`m != 0`, then the analogous fixed-parity profiles. Keep the current profile
wire values and codec algorithms unchanged. This audit does not authorize
that source patch.

## Evidence and limits

- `mirror_test`: 9 checks, 0 failures or errors. It covers replica copying,
  first-present selection, all-absent refusal, invalid pointers and k=1.
- `ec_pipeline_stripe_test`: 11 checks, 0 failures or errors. It covers
  padding, stripe pointer offsets and selected finalize counts. It is not
  an end-to-end PASSTHROUGH or REPLICATED layout test.
- Build and test logs are retained under
  `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/` as
  `simple-encoding-{mirror,stripe}-{build,test}-20261224.log`.
- Neither suite proves empty-input transformation through the full pipeline,
  DS interoperability, integrity selection, or live recovery behavior.

No source files, kernel files, runtime state, or accepted refs were changed
for this assessment.
