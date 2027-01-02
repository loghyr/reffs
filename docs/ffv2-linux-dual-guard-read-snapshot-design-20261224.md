<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Linux CHUNK read snapshot: two guard meanings

Date: 2026-12-24. Bead: `ds-g56sq`. Inputs: published Chunks
`e597788be5336d9e013981427cf61ff0fec32e61`; Linux source
`cc7b60d2c5c183bdf4e59e89087d755993b553ab`; [provenance audit](ffv2-linux-retained-checksum-provenance-audit-20261224.md).
This is a design for a later bounded patch, not implementation approval
or runtime qualification.

## Required snapshot contract

A successful read of a retained generation needs two distinct guards:

1. The **accepted-generation guard** from the selected visible
   transaction. Together with that transaction's owner triple,
   writer payload ID, effective length and payload bytes, it is the
   canonical stored-checksum input. Later CAS state must not rewrite
   that input.
2. The **current CAS guard** from the registration at the read
   snapshot's linearization point. It is the transmitted `cr_guard`.
   Together with the response owner, payload ID, effective length and
   bytes, it is the canonical response-checksum input. It may differ
   from the accepted-generation guard.

`nfsd_ffv2_store_read_snapshot()` already holds `store->lock` while it
chooses `registration->visible[index]` (`ffv2_store.c:6353-6388`). A
future snapshot result can carry both guards from that one lock hold,
then let the prototype read the append-only payload outside the lock.
It should preserve the selected version/object identity and payload
offset in the same copied snapshot. The exact struct and API change
are left to the implementation patch; existing `visible.guard_*`
currently means the visible transaction's accepted guard
(`:6330-6350`) and must not silently change meaning for stored
validation. The response guard comes from `registration->guard[index]`,
which is already visible to the store's test-view helper
(`:13987-13998`).

The pending-successor case is the discriminating schedule. Replay
advances `registration->guard` for a PREPARED write but retains the
predecessor in `registration->visible` (`:2983-2997`). The existing
fixture records current generation 1 in HEADER_READ and generation 0
in CHUNK_READ for that predecessor (`ffv2_test.c:9793-9820`). Under
the published `cr_guard` definition, the read payload and owner stay
the predecessor's, while the transmitted guard and response checksum
must use the current generation 1. A focused test should assert both
guard values in the snapshot, the unchanged predecessor bytes and
owner, the response guard, and a response checksum that changes with
the transmitted guard. It should also assert a stored check against
the predecessor's accepted guard, not against the current guard.

For synthetic NFS4ERR_NOENT, the draft explicitly requires the zero
owner, zero guard, zero payload ID and zero-filled payload. That is a
response-only checksum; there is no stored generation to validate.
Other per-chunk error entries do not carry verified data. The design
must preserve those exceptions, even if a registration has historical
CAS state. The snapshot should refuse inconsistent version/object or
payload metadata before publishing a successful read, and a failed
stored checksum must not be masked by a newly computed response
checksum.

## Gates before implementation or wire exposure

The floor-4 payload checksum is still payload-only and lacks a
coverage-version tag. The WAL/payload accepted-generation join and
an explicit old-reader/format-floor decision remain prerequisites for
using canonical stored checksums (`ds-8a65b`). The existing KUnit
expectation for the pending-successor response guard needs deliberate
revision when the snapshot contract is implemented. A test-only
response change without the stored-generation transition would not
qualify the new draft checksum semantics. No format floor, source,
build, test, or runtime state changed in this design slice.
