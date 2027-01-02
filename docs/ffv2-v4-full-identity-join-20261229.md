<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Experimental V4 full-identity join

The pure Python V4 generation, manifest, format-selection and private POSIX
fixtures now join four values: the 16-byte store UUID, 16-byte superblock
UUID, nonzero 64-bit inode number and 16-byte file-birth UUID. This is an
experimental byte layout and cold-selection model. It is not the production
Reffs V3 layout or a deployed V4 reader or writer.

The immutable object header is 132 bytes. The store UUID occupies bytes
20-35, superblock UUID 36-51, file-birth UUID 52-67, and inode number
68-75. The manifest header is 96 bytes and uses the same identity offsets.
Both codecs require complete nonzero identities. Cold selection checks both
present manifest slots and every referenced object before selecting the
highest sequence; a mismatch refuses the open. The stored and projected
CHUNK checksum inputs remain the same canonical fields and payload as the
earlier model. These identity bytes are protected by each record's SHA-256
seal, but are not added to the stored CHUNK checksum input.

The format selector admits a V4 snapshot only through an `ENABLED` inode
whose four identity values match its root and selected manifest. A
`PREPARING` inode cannot admit staged bytes. The private POSIX fixture now
reads a bounded, encoded synthetic inode file named `inode`, stages
`PREPARING`, and permits `ENABLED` only after a complete root validates.
Its inode file-sync, rename and directory-sync cuts withhold a stable
success return. An exact `ENABLED` retry revalidates the referenced root.

Validation: `PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover -s
scripts -p 'test_chunk_v4*.py' -v` passed 63/63 tests. The final local log
is `/home/loghyr/obj/reffs-v4-full-identity-20261229/suite-final.log`,
SHA-256 `7b44a3d7018e6887d27b75cfdc49b53a27fc2b2d0a8c85ce8e480e71934f8d13`.
An initial fixture exception mismatch failed 2/62 tests; its log remains
preserved in the same evidence directory. The corrected run passed before
the full join was added, and the final run includes the added join checks.

Limits: this does not establish a production inode encoding, old-process
exclusion, crash persistence, V1/V3 migration, backend superblock custody,
concurrent-writer serialization or a live CHUNK path. The snapshot receipt
still carries only store and file identities directly; its full binding
depends on the containing selected manifest. The inode metadata size and
manifest logical size are both represented, but their authoritative
relationship remains undecided in this fixture. Interrupted temporary-file
retry across every publication cut is not established by these tests.
