#!/usr/bin/env python3

# SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
# SPDX-License-Identifier: AGPL-3.0-or-later

"""Verify one explicitly paired, quiescent private Reffs V3 store copy.

The V3 checksum covers payload bytes only. A matching result does not prove
that the metadata and payload were captured atomically, nor that another
reader is excluded from this legacy format. No file is opened for writing.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import struct
import sys
import zlib

import chunk_store_inventory as v3


PAYLOAD_NAME = re.compile(r"ino_(0|[1-9][0-9]*)\.dat\Z")
MASK64 = (1 << 64) - 1
OFF_MAX = (1 << 63) - 1
CRC32C_NIBBLES = (
    0x00000000, 0x105ec76f, 0x20bd8ede, 0x30e349b1,
    0x417b1dbc, 0x5125dad3, 0x61c69362, 0x7198540d,
    0x82f63b78, 0x92a8fc17, 0xa24bb5a6, 0xb21572c9,
    0xc38d26c4, 0xd3d3e1ab, 0xe330a81a, 0xf36e6f75,
)


def _checksum(algorithm, data):
    if algorithm == 1:
        return zlib.crc32(data).to_bytes(4, "big")
    if algorithm == 2:
        value = 0xffffffff
        for byte in data:
            value ^= byte
            value = CRC32C_NIBBLES[value & 15] ^ (value >> 4)
            value = CRC32C_NIBBLES[value & 15] ^ (value >> 4)
        return (value ^ 0xffffffff).to_bytes(4, "big")
    if algorithm == 3:
        if len(data) % 4:
            raise ValueError("Fletcher4 payload length is not word-aligned")
        a = b = c = d = 0
        for (word,) in struct.iter_unpack("<I", data):
            a = (a + word) & MASK64
            b = (b + a) & MASK64
            c = (c + b) & MASK64
            d = (d + c) & MASK64
        return b"".join(value.to_bytes(8, "big") for value in (a, b, c, d))
    if algorithm == 4:
        return hashlib.sha256(data).digest()
    if algorithm == 5:
        return hashlib.sha512(data).digest()
    return None  # NONE, BLAKE3 without a Python provider, or unknown tag.


def _open_regular(path):
    fd = os.open(path, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW)
    before = os.fstat(fd)
    if not stat.S_ISREG(before.st_mode) or before.st_nlink != 1:
        os.close(fd)
        raise ValueError("input is not a singly linked regular file")
    return fd, before


def _read_exact_at(fd, count, offset):
    data = bytearray()
    while len(data) < count:
        part = os.pread(fd, count - len(data), offset + len(data))
        if not part:
            break
        data.extend(part)
    return bytes(data)


def _hash_file(fd, length):
    digest = hashlib.sha256()
    for offset in range(0, length, v3.READ_BYTES):
        part = _read_exact_at(fd, min(v3.READ_BYTES, length - offset), offset)
        if len(part) != min(v3.READ_BYTES, length - offset):
            raise ValueError("input shortened during hash")
        digest.update(part)
    return digest.hexdigest()


def _stable(path, fd, before):
    after = os.fstat(fd)
    named = os.stat(path, follow_symlinks=False)
    return (v3._identity(before) == v3._identity(after) and
            stat.S_ISREG(named.st_mode) and
            (named.st_dev, named.st_ino) == (after.st_dev, after.st_ino))


def verify_pair(metadata, payload):
    """Return (exit status, JSON-safe receipt) for one explicit file pair."""
    meta_name, payload_name = Path(metadata).name, Path(payload).name
    meta_match, payload_match = v3.NAME.fullmatch(meta_name), \
        PAYLOAD_NAME.fullmatch(payload_name)
    if not meta_match or not payload_match or \
       meta_match.group(1) != payload_match.group(1):
        raise ValueError("metadata and payload filenames do not pair by inode")
    meta_fd = payload_fd = None
    try:
        meta_fd, meta_before = _open_regular(metadata)
        payload_fd, payload_before = _open_regular(payload)
        # Reuse the inventory's full V3 geometry and escrow validation.
        chunks_fd = os.open(str(Path(metadata).parent),
                            os.O_RDONLY | os.O_CLOEXEC | os.O_DIRECTORY |
                            os.O_NOFOLLOW)
        try:
            summary = v3._inspect(meta_name, chunks_fd)
        finally:
            os.close(chunks_fd)
        raw_header = _read_exact_at(meta_fd, v3.HEADER.size, 0)
        if len(raw_header) != v3.HEADER.size:
            raise ValueError("short V3 header")
        _magic, _version, nblocks, inode, stride, _algorithm, \
            _escrows, _escrow_size = v3.HEADER.unpack(raw_header)
        if inode != int(meta_match.group(1)) or (not stride and nblocks):
            raise ValueError("invalid V3 inode or stride")
        verified = unverifiable = empty = pending = 0
        for index in range(nblocks):
            record = _read_exact_at(meta_fd, v3.BLOCK_BYTES,
                                    v3.HEADER.size + index * v3.BLOCK_BYTES)
            if len(record) != v3.BLOCK_BYTES:
                raise ValueError("short V3 block record")
            fields = v3.BLOCK.unpack(record)
            state, algorithm, value_len, actual_len = \
                fields[0], fields[6], fields[7], fields[9]
            if state == 0:
                empty += 1
                continue
            if state == 1:
                pending += 1
                continue
            offset = index * stride
            if offset > OFF_MAX or actual_len > OFF_MAX - offset or \
               actual_len > payload_before.st_size - offset:
                raise ValueError(f"payload ends before block {index}")
            if algorithm < len(v3.ALGORITHM_LENGTHS) and \
               value_len != v3.ALGORITHM_LENGTHS[algorithm]:
                raise ValueError(f"invalid checksum shape at block {index}")
            data = _read_exact_at(payload_fd, actual_len, offset)
            if len(data) != actual_len:
                raise ValueError(f"short payload at block {index}")
            expected = _checksum(algorithm, data)
            if expected is None:
                unverifiable += 1
            elif record[32:32 + value_len] != expected:
                raise ValueError(f"checksum mismatch at block {index}")
            else:
                verified += 1
        meta_hash = _hash_file(meta_fd, meta_before.st_size)
        payload_hash = _hash_file(payload_fd, payload_before.st_size)
        if meta_hash != summary["sha256"] or \
           not _stable(metadata, meta_fd, meta_before) or \
           not _stable(payload, payload_fd, payload_before):
            raise ValueError("input identity changed during verification")
        status = "PASS" if not unverifiable and not pending else "INCOMPLETE"
        return (0 if status == "PASS" else 2), {
            "status": status, "inode": inode, "nblocks": nblocks,
            "empty": empty, "pending": pending, "verified": verified,
            "unverifiable": unverifiable, "metadata_sha256": meta_hash,
            "payload_sha256": payload_hash,
            "payload_bytes": payload_before.st_size,
            "coverage": "legacy-payload-only",
        }
    finally:
        if payload_fd is not None:
            os.close(payload_fd)
        if meta_fd is not None:
            os.close(meta_fd)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("metadata", help="private V3 N.meta copy")
    parser.add_argument("payload", help="paired private ino_N.dat copy")
    args = parser.parse_args(argv)
    try:
        code, receipt = verify_pair(args.metadata, args.payload)
    except (OSError, ValueError) as exc:
        code, receipt = 1, {"status": "FAIL", "reason": str(exc)}
    print(json.dumps(receipt, sort_keys=True, separators=(",", ":")))
    return code


if __name__ == "__main__":
    sys.exit(main())
