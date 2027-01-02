<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Trusted-stateid MDS renewal deadline result

At Reffs base `1dc6985a4cbb7b429f4e9ec4256e0d9ecf005e1b`, the
registration helper replaced an existing deadline with each otherwise
identical request, including an earlier one. The split Trusted Stateids
draft requires an already-expired request to return `NFS4ERR_INVAL`, an
expired retained entry to remain unusable, and an earlier exact renewal
not to shorten the retained deadline. The [source assessment](ffv2-trust-expiry-custody-assessment-20261229.md)
records the larger retirement and recovery contract.

`trust_stateid_register_fh()` now refuses a supplied nonzero deadline that
has already passed. For an exact live grant it checks the retained deadline
before updating, retains an identical or earlier value, and advances only
to a later value through an atomic compare-and-exchange. A retained expired
entry returns `-ESTALE`; the operation maps that to
`NFS4ERR_BAD_STATEID`. The wire handler still maps a supplied invalid
deadline to `NFS4ERR_INVAL`. The direct helper retains its legacy
zero-deadline behavior, but cannot change a live entry between zero and
nonzero deadline conventions.

Focused test fixtures cover later then earlier renewal, invalid supplied
deadline, refusal of a retained expired entry without changing its flags
or deadline, and wire `BAD_STATEID` mapping. Two older tests had installed
already-expired entries to exercise read-side expiry. Their setup now
installs a valid entry and sets the fixture deadline to expired before
checking the same read-side behavior. The initial run stopped on exactly
those two setup assertions; its log is preserved.

The configured ordinary `lib/nfs4` build and focused trust suite passed
**76/76**, as did the separately configured Clang ASan/UBSan build and
suite with leak detection and halt-on-error enabled. `git diff --check`
passed. Raw logs are under
`/home/loghyr/obj/reffs-trust-deadline-20261229/`; SHA-256 values are
`9368c4e06120ac4ad063762e2f82581dc085e1f6c1b6cf993e10e2bddeebd2eb`
for the initial fixture STOP,
`bb867ff667ea7d2d6e06d0e5e9cdcbaadfe3cd37a25c2800526c73a021ac2175`
for the final ordinary pass, and
`4862f2561270f04b1aa1dcd0d418e0e36bea2411a0a5e19b71e46a8d443d516b`
for the instrumented pass.

This narrows only the MDS registration path. The local renewal scan can
still change a deadline independently, and the reaper or revoke path still
forgets retired IDs. There is no serialized terminal-expiry decision,
issuer-incarnation recovery marker, absolute-time/clock-confidence proof,
or live service qualification. No canonical V4 writer or accepted ref was
changed.
