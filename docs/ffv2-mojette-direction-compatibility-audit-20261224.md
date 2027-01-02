<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Mojette direction compatibility audit (2026-12-24)

This is a source/draft comparison at Reffs `a550dd4f78b5d88b028207c478956383659e3b8b`
and Mojette draft `3f818f914f98`. No stored shard was rewritten or read here.

## Finding

The split draft selects a direction set of size **m** for systematic Mojette
and maps its sorted slots to shard indices `k..k+m-1`. It selects a set of
size **k+m** for non-systematic Mojette. For `k=4, m=2`, the systematic
directions must be `p={-1,1}` (`q=1`), while non-systematic directions are
`p={-3,-2,-1,1,2,3}`.

`lib/ec/mojette_encoding.c::mojette_create` currently generates `k+m`
directions for **both** forms. Systematic encode, decode, and shard-size
functions then use entries `k+i`. At `k=4, m=2`, those are `p={2,3}`.
Non-systematic's `k+m` generation and slot mapping match the draft's
direction rule. The core bin convention and `W=8` in `lib/ec/mojette.c` and
`mojette.h` match the draft's formula in this comparison.

The systematic round-trip tests in `lib/ec/tests/mojette_encoding_test.c`
exercise Reffs encode against Reffs decode, so they do not distinguish the
current `p={2,3}` wire representation from the draft's `p={-1,1}`. Some
test comments also use a transposed size formula. The normative formula is
`B=abs(p)*(Q-1)+P` for `q=1`; at `P=3072, Q=4`, the current `p=2,3`
projections are 3078 and 3081 bins (24,624 and 24,648 bytes). Draft
`p=-1,1` projections are both 3075 bins (24,600 bytes). The existing
73,736-byte test buffers are oversized, so their round trips do not expose
this size mismatch.

## Consequence and gate

A direct change to generate only `m` systematic directions would make new
writers follow the draft, but it would cause the same Reffs encoding value
to interpret existing systematic projection bytes with different direction
and size rules. The current layout carries no direction-version selector in
the code inspected here. This audit has not established whether any retained
production, demo, or test image contains systematic Mojette shards, so it
does not assert an observed data failure. It does establish that a silent
writer/reader switch is unsafe without a compatibility or migration rule.

Before changing the active codec, identify retained systematic Mojette
inputs and choose a stable representation boundary: an explicit versioned
encoding/layout identity or a coordinated migration that rewrites and
verifies retained projections before cutover. Then add independent draft
vectors checking direction order, exact per-slot sizes, projection bytes,
and decode from an independently produced set, alongside the existing
round trips. Fix the transposed test comments as part of that change.
