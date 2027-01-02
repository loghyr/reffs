<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Isolated C codec for the experimental V4 regular-file inode

The Reffs FS library now contains `reffs_v4_inode_encode()` and `reffs_v4_inode_decode()`. They encode the existing 240–496 byte experimental record with an exact version, phase, store UUID, filesystem UUID, file-birth UUID, inode number, revision, regular-file metadata, bounded security label and domain-separated SHA-256 digest. Decoding checks length, seal and field validity before publishing the result. Encoding leaves the caller's output unchanged on refusal. No backend calls this codec yet.

The file-birth UUID is a new-file identity, separate from the inode number used for lookup. The intended publication contract is to persist it before any dependent chunk or recovery record, preserve it across rename and restart, and mint a new value for a newly created file. PREPARING admits no production I/O; roots and durable identities must validate before a checked ENABLED publication. Recovery must not auto-promote PREPARING, and an ENABLED marker still requires root validation. Those rules are **not implemented** by this pure codec. The V1-root-staging proposal remains a separate alternative and is not mixed into this admission path.

The C test compares all 240 bytes against the literal vector assembled independently by `scripts/test_chunk_v4_inode_model.py`, then checks decode/encode roundtrip, maximal label length, exact-size refusals, resealed old version, unknown phase and zero birth identity, invalid mode/time, and unchanged outputs on refusal. The configured ordinary and Clang ASan/UBSan FS builds and selected tests each passed 3/3. The first configured ordinary test link failed because its test file lacked `config.h`; that log is preserved, and the corrected relink passed. Private logs and report are under `evidence/reffs-v4-c-inode-codec-20261229/` in reffs-docs.

This does not assign a production V4 disk format, write POSIX or RocksDB inode metadata, issue token-bearing handles, migrate V3, prove old-reader exclusion, or enable a canonical CHUNK path. Backend publication, source review of the provisional metadata fields, and cold restart validation remain separate work.
