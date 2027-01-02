<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Experimental FFv2 V4 inode byte model

Bead `ds-v81yy`. `scripts/chunk_v4_inode_model.py` is a pure, portable
candidate codec for a **regular-file** identity record. It performs no file
I/O, has no Reffs backend caller, and does not assign the production V4 disk
format. The existing V1 inode readers and CHUNK V3 store remain unchanged.

The candidate has an 80-byte fixed header: eight-byte `RFINODE4` magic,
big-endian version 4, phase 1 (`PREPARING`) or 2 (`ENABLED`), exact total
length, three nonzero 16-byte store/superblock/file-birth identities, inode
number and revision. A 128-byte fixed metadata body explicitly encodes UID,
GID, link count, regular-file mode, nonnegative size, four seconds/nanoseconds
pairs, change ID, attribute flags, parent inode, device numbers, security
label type and length, and zero-only ACL/xattr counts. The opaque label is
0–256 bytes. A 32-byte SHA-256 trailer covers literal domain
`REFFS-V4-INODE\0` followed by every preceding record byte. Exact record
length is 240–496 bytes; unknown phase/version, zero binding, malformed
length, digest, time, mode, or reserved counts refuse decoding.

| Byte interval | Candidate field |
| --- | --- |
| `[0,8)`, `[8,10)`, `[10,12)`, `[12,16)` | magic, version, phase, total length |
| `[16,32)`, `[32,48)`, `[48,64)` | store, superblock, file-birth IDs |
| `[64,72)`, `[72,80)` | inode number, revision |
| `[80,104)`, `[104,112)`, `[112,160)` | UID/GID/link count/mode, size, four times |
| `[160,184)`, `[184,200)`, `[200,208)` | change/flags/parent, device/label type, label length and reserved counts |
| `[208,208+L)`, `[208+L,240+L)` | label bytes and SHA-256 trailer |

The literal zero-label vector uses inode 17, revision 1, distinct fixed
identities, and small metadata values. Its trailer is
`9fb74480f05b874f68e44b506d990d5cdd7442b0715da94d71e1e5fc77118769`.
The test assembles the body independently with integer byte conversions,
checks offsets and that trailer, then compares the complete encoded bytes.
It also checks maximal label length, malformed/trailing/truncated values,
semantic refusals after resealing, and a candidate phase advance that
retains identity while increasing revision. The full `test_chunk_v4*.py`
suite passed **56/56**. Log:
`/home/loghyr/obj/reffs-v4-inode-codec-20261229/v4-suite.log`.

SHA-256 here is an internal byte-integrity check, not a signature or
authority proof. The candidate revision does not serialize competing inode
syncs. The model cannot prove UUID minting, superblock identity persistence,
manifest/root readiness before `ENABLED`, deletion/reuse, token-bearing
handles, old-process exclusion, cross-backend publication, or power-loss
behavior. Its fixed metadata body is a provisional choice and needs source
review before any POSIX or RocksDB reader or writer uses it. Existing
checked V1 sync callbacks do not emit these bytes.
