<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# REPLICATED partial-write divergence refusal

Date: 2026-12-24. Bead: `ds-nav8u`. Parent range patch:
`022d165de7c2d18fde3d6d4b53425b599684482d`.

A v2 REPLICATED partial write now withholds its read-time guard-ready
flag when the present replicas disagree byte-for-byte. The range writer
then returns `-EIO` before copying the patch or sending CHUNK_WRITE.
The missing-replica and over-capacity guard-capture refusals remain.
Independent reads still follow the existing mirror decoder's
first-present selection; this patch does not establish which of two
disagreeing copies is intact or newer.

The synthetic test changes one byte in replica 1 before a partial
write. It sees two reads, zero writes/finalizations/commits, the
original disagreement preserved, and the attempted patch absent.
The prior equal-replica partial-write control still succeeds across a
logical-block boundary. The fixture uses no network or live DS.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Ordinary `make -j4`: exit 0
  (`replicated-divergence-full-build-20261224.log`).
- Relinked `ps_proxy_terminal_read_test`: 20 checks, 0 failures or
  errors (`replicated-divergence-test-build-20261224.log`,
  `replicated-divergence-test-20261224.log`).
- `git diff --check`: exit 0.

This protects only the synthetic v2 partial-RMW path. It does not
qualify how independent reads should choose among conflicting but
apparently present replicas, NFSv3 concurrency, live DS behavior, or
runtime activation. No kernel source or accepted ref changed.
