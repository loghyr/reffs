<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Future Linux canonical checksum floor: two-slot reader barrier model

Read-only design model, 2026-12-25. Bead `ds-uiznv`. Linux StGit tip `2aded5e850ced218808ddebcbfe0552f3c726a65`; Chunks `e597788be5336d9e013981427cf61ff0fec32e61`. This models a **future, unassigned** canonical format floor. Floor 5 remains a private syntax-test value, not selected here. No source, store, build or runtime changed.

## Source facts

- Production `nfsd_ffv2_super_decode()` admits only floors 2, 3 and 4 (`fs/nfsd/ffv2_store.c:256-332`). Current `ffv2_store_read_super()` reads both slots; it may skip a bad-CRC alternate, but a valid-CRC unsupported floor stops the load (`:2170-2220`).
- At `ce984133e63c^`, the older `ffv2_store_read_super()` made each slot valid only if decode succeeded, then selected any valid slot. For a future unrecognized floor, a valid legacy alternate could therefore be selected. This is source history, not a complete inventory of deployed kernels.
- The floor-4 private transition `ffv2_readmit_floor_locked()` checks both original slots, pre-encodes two advanced-floor slots, then writes and syncs the alternate followed by the other (`:13758-13845`). It marks uncertain writes as failed and closes custody. That code is specific to floor-4 readmission, not a reusable canonical checksum transition.

## State model for an older reader with skip-on-decode behavior

| Durable super slots | Older cold reader | Constraint on a future canonical writer |
| --- | --- | --- |
| Both legacy | Can select a legacy slot, subject to its other checks. | No canonical append may have started. |
| First new-floor slot durable, other legacy | Can skip the unknown slot and select legacy. | Must still have **no canonical WAL/payload records**. A future new reader must treat this as an incomplete barrier and refuse canonical writes until the barrier is completed under exclusive authority. |
| Interrupted second slot, with a surviving valid legacy slot | Can select legacy. | Same no-canonical-write requirement; a failed or uncertain sync cannot be treated as completion. |
| Both new-floor slots durable, valid and recognizable as the same store | The inspected pre-`ce984133e63c` cold reader finds no decodable slot and refuses. | This is a necessary reader barrier, not sufficient custody or format qualification. Only afterward could a separately qualified canonical writer consider new records. |
| Later one torn new-floor slot, other valid new-floor slot | The inspected older cold reader still has no legacy slot to select. | A future new reader needs its own torn-slot, generation and recovery policy. |

This table assumes that writes and syncs actually establish the stated durable bytes, that no third authority modifies the four-file root, and that the older binary rejects both unrecognized slots when neither legacy slot remains. These are **proof obligations**, not results of an executed compatibility test. An older process that already cached a store or holds open file handles is outside the cold-reader table; it requires external quiescence and root exclusion before the first transition write.

## Required qualification before implementation

1. Inventory every permitted older kernel and its actual decoder/selection behavior, plus hosts and already-open store handles. Bind an exclusive four-file root before modifying either super slot.
2. Assign a distinct canonical checksum floor and record coverage discriminator. Specify a future reader's handling of a one-slot transition, two-slot completion, bad CRC, conflicting identities, failed sync, and restart before any canonical append. Preserve floor-4 and private floor-5 meanings unless separately migrated.
3. Prove on disposable private copies that each older reader refuses a fully transitioned root, that no canonical WAL/payload bytes precede the two durable slots, and that the future new reader does not admit a partly transitioned or mixed-coverage store. Verify output identities and restore the original copy after each synthetic interruption.

The current [old-reader audit](ffv2-linux-canonical-floor-old-reader-audit-20261225.md) and [full-store namespace map](ffv2-canonical-store-namespace-audit-20261225.md) remain prerequisites. This model does not enable a writer, successful locks, repair or operational runtime; it refines blocked `ds-8a65b`.
