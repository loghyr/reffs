<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 trusted-stateid renewal identity

At source base `44c3f4df9780dc1239766d9cd28e4eab8ea9e345`, the Reffs
trusted-stateid table accepted a re-registration of the same entry with a
changed I/O mode, and did not compare the new principal against the
stored principal. The current split Trusted Stateids draft says an existing
entry retains its target client, client tag, I/O mode and principal; a
change returns `NFS4ERR_INVAL`. Source input: local draft
`/home/loghyr/Documents/ietf/trusted-stateids/draft-haynes-nfsv4-trusted-stateids.md`,
SHA-256 `784cb1dfb6bf779bb11493fca3d3bdb7a11df28a724d7c8c4f5af7cd405be186`,
Registration and Identity and Principal Binding sections.

`trust_stateid_register_fh()` now refuses a changed I/O mode or principal
before updating the entry. The original I/O mode becomes write-once, so
readers no longer race an in-place renewal of that plain field. The helper
also refuses a principal longer than its 255-byte storage limit instead of
truncating it. The wire handler copies the declared, bounded principal
bytes into a terminated local string and rejects embedded NUL bytes before
passing them to the table; it no longer relies on a terminator beyond the
XDR field's declared length. Existing `-EINVAL` mapping yields
`NFS4ERR_INVAL` for a conflicting operation.

Focused tests cover an exact renewal, changed mode and principal with the
original binding and expiry retained, the storage boundary, a wire mode
conflict, and a nonterminated wire field plus embedded-NUL refusal. The
configured ordinary `lib/nfs4` build and `trust_stateid_test` passed
**74/74** checks. A separately configured Clang ASan/UBSan build and the
same focused suite passed **74/74** with leak detection and halt-on-error
enabled. `git diff --check` passed. Logs are under
`/home/loghyr/obj/reffs-trust-immutable-20261229/`; the final raw test
logs have SHA-256
`413192ab669a1e7456b17d4dd739371136988d15ae872c582018a8984dbab8bf`
(ordinary) and
`d7486385e7bcfd363bd7d2fe4a066892f8d2e615bc57dd852ea1cf42ee7429a3`
(instrumented).

This patch does not settle expiry monotonicity or terminal expiry,
legacy `te_sb == 0` rebinding, authority-incarnation custody, canonical
V4 format admission, or any live service behavior. No kernel source or
accepted ref changed. The tests are host fixtures, not a wire peer or
runtime qualification.
