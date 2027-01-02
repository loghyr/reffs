<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Trusted-stateid expiry custody: current source assessment

Read-only assessment at Reffs `be27e5da6be818006ce54f39f293f0e96fa76e2c`.
The governing input is the local split Trusted Stateids draft at SHA-256
`784cb1dfb6bf779bb11493fca3d3bdb7a11df28a724d7c8c4f5af7cd405be186`,
especially Expiry, Revocation and Ordering, and Data Server Recovery.
No source, build, test, service or accepted ref changed for this assessment.

## Current paths and gap

| Path | Source observation | Consequence for the draft contract |
| --- | --- | --- |
| Registration/renewal | `trust_stateid_register_fh()` looks up by stateid `other`, superblock and inode, then stores the supplied monotonic deadline and `TRUST_ACTIVE` on an exact binding renewal (`trust_stateid.c:449-493`). It does not compare that deadline with the retained one or current time. | An earlier value can shorten the retained deadline. A future value can also reactivate an entry whose old deadline already passed while it remains in the table. The draft instead retains the later deadline and makes expiry terminal. |
| New entry | The same function allocates and adds a new active entry when the lookup misses (`trust_stateid.c:499-525`). | The add is not a uniqueness transaction and consults no retirement record. The current source does not prove that an expired or withdrawn `other` stays unusable. |
| Local renewal scan | `trust_stateid_renewal_scan()` unconditionally stores `now + lease_sec` into a near-expiry entry (`trust_stateid.c:210-273`). | This is an independent DS-side extension, not a checked later MDS registration. It has no compare-and-swap with a concurrent registration or reaper. The draft permits extension only through authorized renewal under a conservative clock bound. |
| Reaper | The reaper observes an expired deadline and drops the entry's creation reference (`trust_stateid.c:278-338`); its release callback removes the hash entry. | The table loses the expiry history needed to reject a delayed registration of that value. The reaper also has no serialized decision against a renewal occurring after its deadline read. |
| Targeted revoke | `trust_stateid_revoke_match()` deletes the entry and drops its refs (`trust_stateid.c:542-605`). A target-scoped bulk revoke similarly deletes matching entries (`trust_stateid.c:608-683`). | Neither retains a retirement marker. The draft requires revoked values to stay unusable until their last possible expiry or an issuer-wide withdrawal barrier. |
| Issuer-wide bulk revoke | `target == 0` makes the bulk walk remove all entries for that numeric issuer (`trust_stateid.c:613-681`). | This can be the eventual history-clear point only after an issuer identity and admission/drain barrier are proved. The current function has no retained-history or recovery marker to clear. |
| Data admission | `chunk_check_trusted_stateid()` checks the retained monotonic deadline and flags after lookup (`chunk.c:453-480`). | It refuses a currently expired entry, but cannot recover a forgotten expiry or distinguish missing-after-loss from never-registered. It uses `now > exp`, while the draft stops admission when the conservative boundary is reached. |
| Wire result | `nfs4_op_trust_stateid()` rejects a failed wall-to-monotonic conversion as `NFS4ERR_INVAL`, maps helper `-EINVAL` to the same status, and other failures to `SERVERFAULT` (`trust_stateid_ops.c:200-225`). | It has no separate terminal `BAD_STATEID` result or recovery hold. An expired request and a retired registration need distinct results under the draft. |

The table's exact-match lookup does not include the issuer in its key, even
though issuer identity is checked after a matching entry is found. A future
retirement key and clear operation must define issuer *incarnation*, not
assume a numeric client ID remains a durable authority after restart.
Legacy `te_sb == 0` rebinding also changes a plain field of a live entry;
the immutable-mode patch did not resolve that separate lifetime boundary.

## Bounded next implementation sequence

1. First isolate a no-regression deadline update: refuse an already-expired
   supplied deadline, retain the maximum of current and later authorized
   deadlines for an otherwise identical live entry, and do not change
   flags when a request is refused. Test exact, earlier and later values.
   This is only a monotonicity improvement, **not terminal-expiry
   compliance**.
2. Specify and implement one serialized admission/retirement decision per
   exact issuer/file/stateid key. Expiry, explicit revoke and target-scoped
   bulk revoke must leave a terminal record until a qualified issuer-wide
   withdrawal. Bound retained records and refuse new grants when the bound
   cannot be maintained; do not discard retirement history to make room.
   The local renewal scan must be removed from the trust contract or
   separately proved to carry the MDS's authorized later deadline.
3. Define the issuer-wide withdrawal and recovery marker before accepting
   post-loss registration. If the server cannot validate retained lifetime
   and retirement history after restart, keep that scope closed to same-ID
   restoration until the draft's issuer-wide barrier completes. Validate
   admission/drain ordering and exact status mapping separately. No
   successful V4 private successor or canonical CHUNK path follows from
   these table changes alone.

There is no safe claim that a small atomic max on `te_expire_ns` closes the
terminal or restart rules. The proposed sequence is a plan; no patch or
runtime qualification was executed in this assessment.
