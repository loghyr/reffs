<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Lock and escrow response preflight: host result

Date: 2026-12-24. Bead: `ds-7sbhj`.

CHUNK_LOCK, CHUNK_UNLOCK, CHUNK_ESCROW_INSTALL, and
CHUNK_ESCROW_RELEASE now measure a provisional successful COMPOUND response
with `xdr_sizeof` before changing held-lock or escrow records. These
success arms are status-only except INSTALL's fixed-size escrow ID. The
provisional response includes preceding results and the tag, and uses
separate result slots. If it exceeds the attached session's
`ns_maxresponsesize`, the handler returns `NFS4ERR_TOOSMALL` before
record mutation.

The existing lock/unlock fixture now checks refusal before initial lock
record creation, refusal before release, and exact measured-size success
for each. The escrow install/release fixture retains its persistence-failure
checks and additionally checks that a short response limit leaves escrow
state unchanged, followed by exact-size success. After explicit rebuild,
`chunk_test` passes 84/84. The build and test logs are in
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build` with the
`lock-escrow-response-preflight` prefix.

The change does not alter authorization, conflict selection, escrow expiry,
or lock custody. It does not qualify live runtime or Linux NFSD wire lock
activation. CHUNK_ESCROW_ENUMERATE pagination and CHUNK_READ aggregate
response planning remain separate from this patch.
