<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# PASSTHROUGH and REPLICATED range-path mapping

Date: 2026-12-24. Bead: `ds-ito0i`. Read-only comparison at Reffs
`8289da0d` with PASSTHROUGH draft `250b0566651b` and REPLICATED draft
`d77728a3f71f`. The whole-file profile audit is
`docs/ffv2-simple-encoding-profile-audit-20261224.md`.

## Current boundary

Both direct per-stripe helpers reject `m<=0` before LAYOUTGET.
`ec_stripe_create(k)` and `ec_mirror_create(k)` both construct `m=0`
codecs. Consequently, the range wrappers can accept a zero-parity
caller/layout tuple and then fail in their per-stripe helper. This
source fact does not establish any successful simple-profile range I/O.

The two profiles require different corrections:

| Profile | Logical mapping | Current per-stripe shape | Bounded change |
| --- | --- | --- | --- |
| PASSTHROUGH | Each of k shard slots carries its own unchanged byte slice; no parity and no missing-stripe recovery. A range stripe spans `k*shard_size`. | The range and per-stripe geometry already uses `k*shard_size`, splits input among k data pointers and joins k decoded shards. The `m<=0` guard and `calloc(0)` parity-pointer check prevent the zero-parity path. | Admit `m=0` only for PASSTHROUGH, let the parity-pointer array be absent when `m=0`, and keep all k data slots. Test the direct read/write path's pre-layout gate plus a synthetic successful layout/DS round trip before claiming range support. |
| REPLICATED | N=k replicas each carry the **same** input block. A logical range stripe spans `shard_size`; any intact replica yields one logical block. | The range wrapper assumes `k*shard_size`. Per-stripe write points data slots at disjoint slices, and per-stripe read joins all k decoded shards. Simply permitting `m=0` would therefore use the wrong logical length and data mapping. | Separate geometry change: use one logical shard per stripe, point/copy each replica from that shard, and return one shard on read. Re-evaluate partial-stripe RMW and missing-replica handling with a shared layout. Do not use the PASSTHROUGH admission patch as a REPLICATED activation. |

The standalone drafts specify transform bytes and replica behavior;
range placement and access are consuming-protocol bindings. Neither
draft supplies a special empty-range operation. The current wrappers
return success for `length=0` before any layout or codec work. That
local no-op is not evidence of an empty-input wire round trip.

## Validation sequence and limits

First isolate PASSTHROUGH zero-parity admission and pointer cleanup,
with a matching-geometry pre-layout positive and wrong-profile
negative. The existing pure range suite covers overlap arithmetic but
does not exercise layout/DS I/O. A later synthetic layout/DS fixture
must show actual k-slice write/read behavior before a positive range
claim. Handle REPLICATED as a separate mapping patch and require a
distinct same-offset replica/read-collapse fixture. Preserve the
existing refusal until that mapping is proved.

No source, build, test, kernel, or runtime state changed in this
assessment. It does not authorize successful locks, repair, or live
DS qualification.
