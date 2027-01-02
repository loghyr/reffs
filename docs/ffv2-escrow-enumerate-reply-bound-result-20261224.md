<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# CHUNK_ESCROW_ENUMERATE reply-room result

Date: 2026-12-24. Bead: `ds-jjsm1`. This patch starts from Reffs
`a1cdb02e5f8f99278b62a07b80ed777376811d45` on the private split-audit
branch. It changes host-side response planning only.

The handler now measures a provisional successful COMPOUND result before
allocating or publishing the enumeration entries. The trial includes the
existing result prefix, the exact number of fixed-width entries, and a
continuation cookie when another matching escrow remains. It first tries the
requested page; if that does not fit the session reply cap, it searches for
the largest smaller page that advances the cursor. If no advancing page fits,
it returns `NFS4ERR_TOOSMALL`. The zero-maxcount probe also measures its
empty success. The same store scan and cookie-verifier rules remain in place.

The focused host fixture installs two escrow ranges and compares the full
page with a one-entry continuation page. It includes a preceding COMPOUND
result, tests one byte below and exactly at the measured one-entry size,
resumes with the cookie to receive the second range, then checks exact-size
delivery of the full page. It checks that a too-small reply leaves the two
escrow ranges present. The explicit `chunk_test` rebuild and run passed
**87/87** (`Failures: 0`, `Errors: 0`); logs are under
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build/lib/nfs4/tests/`
with the `escrow-enumerate-bound-test-check-20261224` prefix. The top-level
host build passed and its log is
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build/escrow-enumerate-bound-build-20261224.log`.

This does not establish safe Proxy delivery, escrow recovery, wire lock
activation, live NFS behavior, or the unrelated CHUNK_READ size rules.
`chunk_store_get()` and the escrow refresh path retain their prior in-memory
behavior; this patch does not adjudicate their corruption/restart semantics.
