<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Private POSIX V4 publication fixture

`scripts/chunk_v4_posix_fixture.py` exercises the experimental generation
and sealed-snapshot codecs in a **caller-owned test directory**. It is not
Reffs storage, a V3 migrator, or a crash-durability qualification. The test
uses tiny `TemporaryDirectory` trees and leaves no production caller.

The publisher validates the object and snapshot before writing. It creates
the content-addressed object using an exclusive temporary name, syncs its
file, renames it into place, and syncs the directory. If the exact object
already exists from an interrupted attempt, it checks the bytes and syncs
that file and directory again before referencing it. It then cold-reads
every object named by the new snapshot, writes and syncs a temporary
snapshot, renames it into one empty slot, and syncs the directory. Only a
completed final sync permits a successful return. A second writer or slot
replacement is outside this fixture's contract.

The fresh reader opens both named slots and every referenced object with
`O_NOFOLLOW`, checks regular-file type and size bounds before reading,
verifies each digest and canonical stored checksum, and uses the model's
strict two-slot selector. It refuses a present damaged slot or missing
object instead of selecting an older slot silently. File reads use bounded
chunks; the fixture caps objects at the model's 4 MiB payload plus header,
checksum and trailer, and snapshot receipts at 1,024.

Fault injection stops immediately before each object or snapshot file sync,
rename, or directory sync. A stop before snapshot rename leaves the old
selection on a fresh open. A stop before the final directory sync can leave
the new snapshot **visible**; the publisher still returns a STOP, not a
stable-success claim. The test can observe only process-visible names on
the running filesystem. It cannot infer what a power loss would retain.
The two possible cold images after an unsynced rename remain an abstract
choice in `chunk_v4_publication_model.py`.

The fixture does not provide concurrent-writer serialization, durable
request-result replay, uncertain-sync adjudication, old-process exclusion,
V3 import, or an authoritative file-size rule. No production CHUNK_WRITE or
CHUNK_READ path is connected to it.

A later fixture revision adds an encoded synthetic V4 inode named `inode`.
The bounded cold reader admits a canonical snapshot only for `ENABLED` and
only when the inode, selected manifest and referenced objects carry the same
store, superblock, inode and file-birth identity. The checked inode publisher
first records `PREPARING`; it refuses `ENABLED` until the complete root can
be selected, and requires a later revision with unchanged identity and
metadata. File-sync, rename and directory-sync cuts withhold stable success.
An exact `ENABLED` retry rechecks the root. This path is still a private
fixture, not the Reffs inode file or a power-loss persistence test.
