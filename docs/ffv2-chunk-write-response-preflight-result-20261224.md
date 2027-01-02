<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Split CHUNK write response preflight: host result

Date: 2026-12-24. Bead: `ds-hgiy6`.

The CHUNK_WRITE and CHUNK_WRITE_REPAIR handlers now measure a provisional
successful COMPOUND reply with `xdr_sizeof` before they enter or create the
chunk store. The measurement includes the negotiated tag and any preceding
results. The provisional per-chunk status, activation (ordinary write), and
owner arrays have the exact requested cardinality. Their XDR fields are
fixed-width, so zero-filled values have the same encoded size as final values.
The helper uses a separate copy of result slots and does not alter the live
reply. If the encoded success reply exceeds the attached session's
`ns_maxresponsesize`, the handler returns `NFS4ERR_TOOSMALL` before store or
payload mutation. With no attached session, the existing behavior remains.

The tests establish the actual encoded success size with `xdr_sizeof`, then
check refusal one byte below it and success at the exact size. They also set
an obviously too-small limit on a fresh inode and check that the refusal
does not create a chunk store or data block. Results after explicit test
binary rebuild:

| Host test binary | Result | Saved log |
| --- | ---: | --- |
| `chunk_test` | 82/82 | `chunk-write-response-preflight-test-0-20261224.log` |
| `chunk_repair_test` | 32/32 | `chunk-write-response-preflight-test-1-20261224.log` |

Logs and build output are in
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build`. The first test
attempt in each suite incorrectly used `chunk_store_lookup_any` as a
publication check; that API exposes reserved slots. Those failed logs are
preserved as `chunk-write-response-preflight-test-{0,1}-stop-20261224.log`.
The corrected tests use `chunk_store_lookup` and inode size. No kernel,
guest, or live-service test ran.

## Spec/XDR inconsistency

The split CHUNK draft says per-chunk result arrays must be present with
request cardinality on failures. The current XDR `CHUNK_WRITE4res` and
`CHUNK_WRITE_REPAIR4res` unions carry their arrays only in the `NFS4_OK`
arm; their default error arm is `void`. A `NFS4ERR_TOOSMALL` reply therefore
cannot carry those arrays under the current wire schema. This patch follows
the existing XDR and implements the success-response preflight. The draft
and XDR need an explicit reconciliation before claiming that failure-array
rule. Other lifecycle operations' response-size behavior remains outside
this patch.
