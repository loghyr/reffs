<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Split Mojette geometry and EOF audit

Date: 2026-12-24. Bead: `ds-pmv1j`. Inputs: Mojette draft
`3f818f914f98eff9b99b8c6356672968c638cddc` and Reffs source
`2db618c93b6b19eeadda06d43cef7c7e048d9571`. This is a read-only
source/draft comparison, not an interoperability or retained-data test.

## Direction and size comparison

The draft fixes 8-byte elements, `q=1`, ascending nonzero `p`, and
`B=abs(p)*(Q-1)+P` bins for a `P`-column, `Q=k`-row grid. The core
Reffs `moj_directions_generate()` and `moj_projection_size()` implement
that ordering and formula for a given direction count. The wrapper's
choice of direction count differs by encoding form:

| 4+2 form | Draft direction slots | Reffs `mojette_create()` and wrapper | Result at 4096-byte data row (`P=512`, `Q=4`) |
| --- | --- | --- | --- |
| Non-systematic | Six projection slots: `−3, −2, −1, +1, +2, +3`. | Generates six and maps them to all six slots. | Same direction and size sequence: 4168, 4144, 4120, 4120, 4144, 4168 bytes. This is source-level parity, not a cross-peer vector. |
| Systematic | Four raw rows, then two parity slots with `−1, +1` (the rule uses `N=m`). | Generates six directions (`N=k+m`) and uses its final two, `+2, +3`, for parity. | Draft requires 4120, 4120 bytes. Current Reffs uses 4144, 4168 bytes. The parity bytes and shard slot geometry differ. |

This is a wire-visible systematic-layout mismatch. Existing systematic
Reffs fixtures use the `+2, +3` layout and compare local encode/decode
results; those local round trips cannot prove draft layout. A silent
direction switch would reinterpret retained systematic parity. The
[retained-input inventory](ffv2-mojette-retained-input-inventory-20261224.md)
did not establish that all retained systematic Mojette shards are absent,
so a format/version and data-migration decision precedes a writer change.
The draft's 4+2 projection-size table lists all six non-systematic
directions but does not label the form in its caption; its normative
systematic direction rule remains `N=m`.

The existing `mojette_encoding_test.c` comments compute a p=3 maximum
with `abs(p)*(P-1)+abs(q)*(Q-1)+1`, swapping the draft's `P` and `Q`
roles. The production `moj_projection_size()` uses the draft formula.
At 24 KiB per row with `P=3072`, `Q=4`, its p=3 projection is
`(3072+9)*8 = 24648` bytes; the test's 73736-byte buffer is an
over-allocation, not evidence of a 73736-byte on-wire projection.

## EOF and reconstruction scope

The Reffs CHUNK_READ correction treats offsets as chunk indices,
returns empty EOF at or beyond store high-water, and produces a
checksummed zero hole within the high-water range. The PS read helper
requires the expected final projection byte count. These source and
focused-test facts address the narrow projection-end rule; they do
not prove a complete Mojette read, mixed-peer EOF, or repair sequence.

The Mojette wrapper tests local recovery with missing data/parity
shards and uses the same generated direction table for encode and
decode. The Reffs client currently refuses `UNAVAILABLE` or proxy
layout positions. Thus those tests do not establish draft degraded
grant behavior or reconstruction over an unavailable position.

## Bounded next work

1. Pin independent draft geometry vectors for systematic and
   non-systematic 4+2, including each parity slot's exact length and
   byte content. Correct the test comments and add independent size
   assertions so a shared encoder/decoder convention cannot hide a
   direction mismatch.
2. Identify retained systematic Mojette shards and their format
   version before any switch. Decide whether a new profile/version is
   required or whether retained data can be migrated and proved.
3. Only after that decision, change systematic direction selection
   and validate independent vectors, local recovery, retained-data
   compatibility/refusal, and mixed-peer behavior. Keep degraded
   position admission and live runtime held separately.

No source, build output, test, retained shard, or runtime state was
changed in this audit.
