<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Repair-state response preflight: host result

Date: 2026-12-24. Bead: `ds-ed1to`.

CHUNK_ERROR and CHUNK_REPAIRED now measure a provisional status-only
successful COMPOUND reply with `xdr_sizeof` before changing repair state.
The trial includes preceding results and the tag, and uses a separate
result-slot copy. If it exceeds the attached session's
`ns_maxresponsesize`, the handler returns `NFS4ERR_TOOSMALL` before
setting or clearing quarantine bits or clearing layout repair flags.

The CHUNK_ERROR fixture confirms that a one-byte-short limit leaves a
committed chunk unquarantined; the exact measured size allows quarantine
and its existing cold-store check still passes. CHUNK_REPAIRED fixtures
exercise both the zero-count layout-only clear and the nonzero committed
quarantine clear. They confirm refusal preserves the respective flags
and exact-size success clears them. The repair-completed counter remains
unchanged on the zero-count refusal.

After rebuilding the affected binaries, `chunk_test` passes 84/84 and
`chunk_repair_test` passes 32/32. Build and test logs are in
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build` with the
`repair-status-response-preflight` prefix. No kernel, guest, or live-service
test ran. This patch does not change repair authorization, payload checksum
coverage, or the retained-state recovery contract.
