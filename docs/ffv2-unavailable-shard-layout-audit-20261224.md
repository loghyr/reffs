<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFV2 unavailable-shard layout audit (2026-12-24)

Scope: read-only comparison of the split core draft with this Reffs checkout at
`90b471e608b7741bcb7127ea6684df4683747804`. No implementation or runtime
qualification is claimed.

## Draft rule

The core draft's *Unavailable Shard Positions* section says that
`FFV2_DS_FLAGS_UNAVAILABLE` takes precedence over other data-server flags. A
client must not send I/O or query chunk state at that position or count it as
successful. The layout retains all original `k+m` positions and coding
parameters. The MDS must return at least `k` usable positions that satisfy the
encoding's reconstruction criterion, and may send the flag only to clients
that negotiated trusted stateids. Passthrough/replicated mirrors require full
stripe coverage and are omitted when unusable.

## Current code boundary

- `lib/xdr/nfsv42_xdr.x` defines the flag as `0x20`, but
  `lib/nfs4/server/layout.c` emits only positional ACTIVE/PARITY plus stored
  `ldf_flags`. This audit found no path that selects UNAVAILABLE or proves the
  draft's reconstruction criterion before issuing a layout.
- `lib/nfs4/client/mds_layout.c` copies each data-server flag into its
  corresponding `ec_mirror`, preserving position during decode, then rejects
  flags outside ACTIVE/PARITY/REPAIR. Its comment states that this client has
  not negotiated the trusted-stateid feature needed for unavailable positions.
  Rejection is the correct current boundary; merely allowing the flag there
  would leave a flagged position eligible for I/O.
- `lib/nfs4/ps/ec_pipeline.c::ec_resolve_mirrors` gets device information and
  opens a DS session/connection for every mirror. The whole-file read path
  has an explicit `skip_ds_mask`, retains the original `present[i]` indices
  for decoding, and limits skip count. It currently resolves all mirrors
  before applying that mask. Its proxy READ caller passes a zero mask. Thus
  this pre-existing skip mechanism does not implement layout-driven
  UNAVAILABLE handling.
- `lib/nfs4/client/mds_session.c` defaults EXCHANGE_ID to `USE_NON_PNFS`; its
  explicit flags serve separate caller roles. Neither the presence of a
  trusted-stateid device coupling bit nor this DS-side support proves that a
  particular client negotiated eligibility for UNAVAILABLE layouts.

## Required implementation gates

1. Establish and retain exact per-client trusted-stateid negotiation state at
   LAYOUTGET. Issue UNAVAILABLE only for an eligible client, and only after
   checking usable positions against the selected encoding's actual
   reconstruction criterion. Keep `k+m`, roles, and indices stable.
2. On the consuming side, validate the flag against the negotiated capability
   and layout shape. Skip the flagged slot before GETDEVICEINFO, connection,
   CHUNK state query, and I/O; retain its original index as absent for decode.
   Apply the same rule after layout refresh. Decide write behavior separately;
   the existing whole-file read mask is insufficient for it.
3. Test flagged data and parity positions, a layout refresh, insufficient or
   non-reconstructable surviving positions, an unnegotiated recipient, and
   passthrough/replicated coverage. Assert that flagged positions receive no
   DS operation and that successful decoding uses the original shard indices.

The current implementation safely refuses this new layout feature. This
audit does not demonstrate that any complete unavailable-shard layout is
currently emitted, consumed, or reconstructable in Reffs.
