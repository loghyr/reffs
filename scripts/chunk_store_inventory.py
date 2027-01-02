#!/usr/bin/env python3

# SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
# SPDX-License-Identifier: AGPL-3.0-or-later

"""Read-only inventory of a quiescent copy of Reffs V3 chunk metadata.

This is a same-host-ABI preflight aid, not a migration or a consistency
snapshot of a running server.  It never opens a file for writing and does
not prove payload integrity.
"""

import argparse
import hashlib
import json
import os
import re
import stat
import struct
import sys


# Match chunk_store_header, chunk_block_disk and chunk_escrow_range_disk in
# lib/nfs4/include/nfs4/chunk_store.h.  Native alignment/endian are required
# because the V3 writer persists these C structs directly.
HEADER = struct.Struct("@IIQQIIII")
BLOCK = struct.Struct("@8I64sIIQQQIIQII16s16s")
ESCROW = struct.Struct("@QII16s")
MAGIC = 0x434B5354
VERSION = 3
BLOCK_BYTES = BLOCK.size
ESCROW_BYTES = ESCROW.size
MAX_BLOCKS = 1024 * 1024
MAX_ESCROWS = 4096
MAX_PAYLOAD_BYTES = 4 * 1024 * 1024
STATE_NAMES = ("empty", "pending", "finalized", "committed")
ALGORITHM_NAMES = ("none", "crc32", "crc32c", "fletcher4", "sha256",
                   "sha512", "blake3", "unknown")
ALGORITHM_LENGTHS = (0, 4, 4, 32, 32, 64, 32)
NAME = re.compile(r"(0|[1-9][0-9]*)\.meta\Z")
READ_BYTES = 1024 * 1024


def _emit(record, output):
    output.write(json.dumps(record, sort_keys=True, separators=(",", ":")) + "\n")


def _identity(st):
    return (st.st_dev, st.st_ino, st.st_size, st.st_mtime_ns, st.st_ctime_ns)


def _read_exact(fd, length):
    data = bytearray()
    while len(data) < length:
        part = os.read(fd, length - len(data))
        if not part:
            break
        data.extend(part)
    return bytes(data)


def _inspect(name, chunks_fd):
    match = NAME.fullmatch(name)
    if not match or int(match.group(1)) > (1 << 64) - 1:
        raise ValueError("unexpected metadata filename")
    fd = os.open(name, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW,
                 dir_fd=chunks_fd)
    try:
        before = os.fstat(fd)
        if not stat.S_ISREG(before.st_mode) or before.st_nlink != 1:
            raise ValueError("entry is not a singly linked regular file")
        header = _read_exact(fd, HEADER.size)
        if len(header) != HEADER.size:
            raise ValueError("short V3 header")
        magic, version, nblocks, inode, chunk_size, algorithm, \
            escrows, escrow_size = HEADER.unpack(header)
        if magic != MAGIC or version != VERSION:
            raise ValueError("unsupported metadata magic or version")
        if inode != int(match.group(1)):
            raise ValueError("filename and header inode differ")
        if nblocks > MAX_BLOCKS or escrows > MAX_ESCROWS or \
           escrow_size != ESCROW_BYTES:
            raise ValueError("metadata geometry exceeds V3 bounds")
        expected = HEADER.size + nblocks * BLOCK_BYTES + escrows * ESCROW_BYTES
        if before.st_size != expected:
            raise ValueError("metadata byte length differs from V3 geometry")
        digest = hashlib.sha256(header)
        states = [0, 0, 0, 0]
        algorithms = [[0] * len(ALGORITHM_NAMES) for _ in STATE_NAMES]
        length_mismatches = [0] * len(STATE_NAMES)
        block_batch = max(1, READ_BYTES // BLOCK_BYTES)
        for start in range(0, nblocks, block_batch):
            count = min(block_batch, nblocks - start)
            part = _read_exact(fd, count * BLOCK_BYTES)
            if len(part) != count * BLOCK_BYTES:
                raise ValueError("short V3 block records")
            digest.update(part)
            for index in range(count):
                fields = BLOCK.unpack_from(part, index * BLOCK_BYTES)
                state, checksum_len, actual_len = fields[0], fields[7], fields[9]
                if state > 3 or checksum_len > 64 or \
                   actual_len > MAX_PAYLOAD_BYTES or \
                   (state != 0 and (actual_len == 0 or chunk_size == 0 or
                                    actual_len > chunk_size)):
                    raise ValueError(f"invalid V3 block {start + index}")
                states[state] += 1
                block_algorithm = fields[6]
                slot = (block_algorithm if block_algorithm < len(ALGORITHM_LENGTHS)
                        else 7)
                algorithms[state][slot] += 1
                if (slot != 7 and
                        checksum_len != ALGORITHM_LENGTHS[slot]):
                    length_mismatches[state] += 1
        escrow_batch = max(1, READ_BYTES // ESCROW_BYTES)
        for start in range(0, escrows, escrow_batch):
            count = min(escrow_batch, escrows - start)
            part = _read_exact(fd, count * ESCROW_BYTES)
            if len(part) != count * ESCROW_BYTES:
                raise ValueError("short V3 escrow records")
            digest.update(part)
            for index in range(count):
                offset, length, _padding, escrow_id = ESCROW.unpack_from(
                    part, index * ESCROW_BYTES)
                if not length or not any(escrow_id) or offset > nblocks or \
                   length > nblocks - offset:
                    raise ValueError(f"invalid V3 escrow {start + index}")
        if os.read(fd, 1):
            raise ValueError("trailing V3 bytes")
        after = os.fstat(fd)
        named = os.stat(name, dir_fd=chunks_fd, follow_symlinks=False)
        if _identity(before) != _identity(after) or \
           (named.st_dev, named.st_ino) != (after.st_dev, after.st_ino):
            raise ValueError("metadata changed during inventory")
        return {
            "kind": "store", "name": name, "inode": inode,
            "version": version, "nblocks": nblocks,
            "chunk_size": chunk_size, "checksum_algorithm": algorithm,
            "escrow_count": escrows, "bytes": before.st_size,
            "block_states": dict(zip(STATE_NAMES, states)),
            "checksum_algorithms": {
                state: {name: count for name, count in
                        zip(ALGORITHM_NAMES, algorithms[index]) if count}
                for index, state in enumerate(STATE_NAMES)},
            "checksum_length_mismatches":
                dict(zip(STATE_NAMES, length_mismatches)),
            "sha256": digest.hexdigest(),
        }
    finally:
        os.close(fd)


def inventory(state_dir, output=sys.stdout):
    """Emit deterministic JSON lines; return zero only for a clean scan."""
    if HEADER.size != 40 or BLOCK_BYTES != 184 or ESCROW_BYTES != 32:
        _emit({"kind": "error", "name": "", "reason": "unsupported C ABI"},
              output)
        return 1
    stores = errors = 0
    state_fd = None
    chunks_fd = None
    try:
        state_fd = os.open(state_dir, os.O_RDONLY | os.O_CLOEXEC |
                           os.O_DIRECTORY | os.O_NOFOLLOW)
        chunks_fd = os.open("chunks", os.O_RDONLY | os.O_CLOEXEC |
                            os.O_DIRECTORY | os.O_NOFOLLOW,
                            dir_fd=state_fd)
        directory_before = os.fstat(chunks_fd)
        for name in sorted(os.listdir(chunks_fd)):
            try:
                record = _inspect(name, chunks_fd)
            except (OSError, ValueError) as exc:
                errors += 1
                _emit({"kind": "error", "name": name,
                       "reason": str(exc)}, output)
            else:
                stores += 1
                _emit(record, output)
        directory_after = os.fstat(chunks_fd)
        if (directory_before.st_dev, directory_before.st_ino,
            directory_before.st_mtime_ns, directory_before.st_ctime_ns) != \
           (directory_after.st_dev, directory_after.st_ino,
            directory_after.st_mtime_ns, directory_after.st_ctime_ns):
            errors += 1
            _emit({"kind": "error", "name": "chunks",
                   "reason": "directory changed during inventory"}, output)
    except OSError as exc:
        errors += 1
        _emit({"kind": "error", "name": "chunks",
               "reason": str(exc)}, output)
    finally:
        if chunks_fd is not None:
            os.close(chunks_fd)
        if state_fd is not None:
            os.close(state_fd)
    _emit({"kind": "summary", "stores": stores, "errors": errors,
           "status": "PASS" if not errors else "FAIL"}, output)
    return 0 if not errors else 1


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("state_dir", help="quiescent, private state copy")
    args = parser.parse_args(argv)
    return inventory(args.state_dir)


if __name__ == "__main__":
    sys.exit(main())
