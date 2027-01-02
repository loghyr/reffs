<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 cold CHUNK block-geometry bound: first implementation slice

Date: 2026-12-24. Open Bead: `ds-pmi4f`. The source baseline was Reffs
`bbc4f05ad8bcd6cc72699c25b42d805f0bfc8b9e`, with a clean tree
before this edit. The split Chunks draft was
`ee0214b7c80be9b2d1f8e67e47655c2b3d7fa4cc`.

The shared CHUNK_WRITE/CHUNK_WRITE_REPAIR validator limits each entire
wire payload to `CHUNK_MAX_PAYLOAD_BYTES` (4 MiB). A block's stored
**actual** size is drawn from that payload and cannot be larger. The
metadata loader now refuses a V3 record whose actual size exceeds that
same limit before converting or publishing the store. It also refuses
a nonempty block whose actual size is zero or greater than the retained
nominal file stride. These are bounds on `cbd_chunk_size` and its
relationship to `csh_chunk_size`; they do not cap the **nominal stride**
itself or change the on-disk format.

The existing synthetic cold-record fixture now persists a block at the
limit and confirms it loads, then persists one above the limit and
confirms `-EIO` with no loaded store. The same fixture checks zero
actual size and actual size greater than the nominal stride for a
nonempty block. It checks that the final invalid file remains present
and the inode does not acquire a substitute empty store.
This is a metadata validation fixture, not a payload I/O or restart run.

Verification in the configured Fedora host build at
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build`:

- Top-level `make -j4`: pass; `chunk_store.lo` rebuilt. Log:
  `chunk-cold-size-build.log` SHA-256
  `743560cbd1e5f2767ef3553f3b16e07f9c4a21bd590150a46bae44b32f18eb2f`.
- Explicit `make chunk_test`: pass; test object and binary relinked.
  Log: `chunk-cold-size-test-build.log` SHA-256
  `7e1e5fa6bb2cf507261b5b70e677c56502fd76c322bf79305bb02f750567b276`.
- `./chunk_test`: **90 checks, 0 failures, 0 errors**. Log:
  `chunk-cold-size-test.log` SHA-256
  `bb6838d36e6df51ce76fc64bb451a5b2f6ac1c0e0c9d49fc1d7ec08697efca98`.

After the nominal-stride consistency extension, the same top-level
build, explicit relink and CHUNK host suite passed again, with **90
checks, 0 failures, 0 errors**. The preserved logs are
`chunk-cold-geometry-build.log` SHA-256
`743560cbd1e5f2767ef3553f3b16e07f9c4a21bd590150a46bae44b32f18eb2f`,
`chunk-cold-geometry-test-build.log` SHA-256
`7e1e5fa6bb2cf507261b5b70e677c56502fd76c322bf79305bb02f750567b276`,
and `chunk-cold-geometry-test.log` SHA-256
`d813f28d379066b5d6e2b9818bdd3b8a91e87b2fd4de9f1c6c231a1297c1eb7e`.

The adjacent `chunk_repair_test` was explicitly relinked and run after
the geometry extension. Its first run stopped at **33/34**: the direct
`test_repaired_clears_quarantined_committed_chunk` fixture had written a
committed block with a nonzero actual size but left the persisted file
stride zero. The new loader correctly refused that synthetic metadata
on the fixture's cold reopen. This was a fixture setup error; the
original failure log remains at `chunk-cold-geometry-repair-test.log`
SHA-256
`b2962da5c94a39a1413681d0d237c2e9cd7b125df37e5ed8dcb39ccf5101c33e`.
Its relink log is `chunk-cold-geometry-repair-build.log` SHA-256
`2b32b9e0a7599cad53c2327a8336dda74d6d3f2f7cf74f8f8405207be6d76019`.
The fixture now records the nominal stride alongside its committed
block. After a fresh explicit relink, the repair suite passed **34/34**.
The corrected build and test logs are
`chunk-cold-geometry-repair-fixed-build.log` SHA-256
`8d96df20f444ff7e192f03cea8e47e7f06c44a101da946f7df975cd1cdf57ad9`
and `chunk-cold-geometry-repair-fixed-test.log` SHA-256
`cf48851fc3b98f0deb99c0f9baee517e7efc5c9e0a7d1473fbb540f49d11e076`.

The [reply-bound audit](ffv2-chunk-read-reply-bound-audit-20261224.md)
still applies: aggregate CHUNK_READ payload and compound-response
preflight, a compatible nominal-stride maximum, PS short-prefix
continuation, and a single-chunk cannot-fit result remain unresolved.
`ds-bqpbd` owns the draft result-shape/status choices. No Linux source,
live service, guest, runtime qualification, or accepted ref changed.
