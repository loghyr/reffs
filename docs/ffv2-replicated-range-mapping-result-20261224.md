<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# REPLICATED range mapping and synthetic qualification

Date: 2026-12-24. Bead: `ds-cu3cb`. Parent design:
`docs/ffv2-simple-profile-range-design-20261224.md`.

REPLICATED range read/write now treats each logical stripe as one
`shard_size` block. The direct writer points all `k` replica slots at
that block, writes them at the same DS block offset, and the direct
reader emits one decoded block. The ordinary striped profiles retain
their `k*shard_size` logical stripe. A partial REPLICATED write in the
v2 CHUNK path refuses `-EIO` before writing if any replica's read-time
guard was unavailable or the replica count exceeds the capture array.
An independent read may still use an intact replica when another
replica is unavailable.

The offline XDR-layout/DS fixture tests two logical blocks with two
replicas: each block has identical per-replica bytes at the same block
offset; readback collapses copies into the original 8 KiB stream. A
second test changes eight bytes across the logical block boundary,
checks both replicas and their untouched neighboring bytes, and reads
the boundary back. A missing-replica read succeeds from the intact
copy, while the corresponding partial write refuses before any
CHUNK_WRITE, FINALIZE, or COMMIT. The fixture checks per-block
write/finalize/commit order and uses no network or live DS.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- `ps_proxy_terminal_read_test`: 19 checks, 0 failures or errors
  (`replicated-range-test-build-20261224.log`,
  `replicated-range-test-20261224.log`).
- `ec_pipeline_range_test`: 14/14;
  `ec_pipeline_stripe_test`: 16/16;
  `ps_proxy_creds_forward_test`: 29/29 (matching
  `replicated-range-*-20261224.log` files).
- Ordinary `make -j4`: exit 0
  (`replicated-range-full-build-20261224.log`).
- `git diff --check`: exit 0.

This qualifies the synthetic range mapping and strict v2 partial-write
guard capture only. It does not establish live DS behavior, conflicting
replica integrity selection, NFSv3 concurrency safety, proxy NFS READ
profile selection, or operational activation. No kernel source,
accepted ref, or runtime state changed.
