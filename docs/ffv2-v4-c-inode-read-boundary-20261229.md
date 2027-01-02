<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Bounded read-only V4 inode record loader

`reffs_v4_inode_read_at()` reads one experimental V4 inode record from a caller-owned directory descriptor. It accepts only a single basename, opens with `O_NOFOLLOW`, requires a regular file and a length within the 240–496 byte codec bound, reads exactly that length, and rejects a trailing byte or changed file size. It decodes and verifies the record, then checks the caller's authoritative store UUID, filesystem UUID and inode number before publishing the result. The returned file-birth UUID is available for the later filehandle and manifest joins.

The loader returns both PREPARING and ENABLED as **data**, without granting production I/O. PREPARING remains closed; an ENABLED record still requires a valid selected root. The caller must serialize its namespace against concurrent writers and establish durable authority for the expected identities. This helper has no production POSIX or RocksDB caller and does not change the V1 `ino_*.meta` path or V3 CHUNK store.

Focused fixture controls cover both phase records, expected-identity mismatch, symlink and directory refusal, short/trailing/damaged records, invalid basename and unchanged output on refusal. The configured ordinary and Clang ASan/UBSan FS builds and selected tests passed 3/3 each. Logs are retained privately under `evidence/reffs-v4-c-inode-io-20261229/` in reffs-docs. No cold restart, power-loss, live service or old-process exclusion is claimed.
