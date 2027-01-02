<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Repair Reffs Linux-md short-shard encoding and recovery

The Reffs Linux-md RAID wrapper at branch
`ffv2-rs-md-vectors-20261224`, commit `37713ef1`, passes its
existing 4096-byte shard tests but its new one-byte, k=3,m=2
published-vector test failed with SIGSEGV. The test source and the
original failure log are preserved at
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build/md-vector-test-20261224.log`.
The RS one-byte draft-vector suite passed 11/11. This is a local
encoder-path result; no production deployment or remote trigger was
observed.

`lib/ec/linux_md.c` passes `shard_len` directly to the vendored RAID6
dispatch. The vendored generator advances by native/SIMD word blocks,
so its direct call does not establish safe behavior for a one-byte
shard. Diagnose the supported length/alignment contract, then provide
a bounded safe path for short and non-block-aligned shards in encode
and the decode cases that invoke the generator or recovery functions.
Preserve the fast path for supported lengths and the exact published
parity bytes. Avoid changes to the draft or the vendored RAID6 code.

Acceptance: the published one-byte k=3,m=2 vector passes with the
Reffs MD wrapper; focused small/non-aligned encode/decode and existing
4096-byte tests pass; no unhandled memory error in the selected
instrumented tests; report exact source commit and limits. This issue
does not authorize client/runtime interoperation or source promotion.
