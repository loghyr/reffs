<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Non-systematic Mojette split vector result

Date: 2026-12-24. Bead: `ds-7dc7n`. This follows the
[geometry audit](ffv2-mojette-split-geometry-audit-20261224.md).

`mojette_encoding_test.c` now has a literal 4+2 non-systematic vector
for a two-word row grid. It checks all six projection slots, each
slot's exact byte length, and every byte of every bin against values
derived from the split draft's ascending directions and
`b = row*p + col - off` convention. The expected arrays do not call the
production direction or projection-size helpers.

The test comments and buffer maxima now use the draft and production
formula `B=abs(p)*(Q-1)+P`: 25 bins for the small p=3 test grid and
3081 bins for the 24 KiB data-row grid. The prior values 49 and 9217
were over-allocations caused by swapping `P` and `Q` in comments.

Validation: explicitly rebuilt `mojette_encoding_test`; direct run
passed **22/22** checks with zero failures and errors. Logs:
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build/mojette-split-vector-build-20261224.log`
and `mojette-split-vector-test-20261224.log`. `git diff --check` passed.

This is test-only. The systematic parity direction mismatch and its
retained-data/version gate remain open; no encoder, layout, stored
shard, or runtime behavior changed.
