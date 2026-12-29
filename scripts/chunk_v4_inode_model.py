#!/usr/bin/env python3

# SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
# SPDX-License-Identifier: AGPL-3.0-or-later

"""EXPERIMENTAL portable V4 regular-inode byte model, with no file I/O.

These candidate bytes are not an assigned Reffs disk format. The model does
not read V1 native inode_disk, publish an inode, or prove root durability.
"""

from dataclasses import dataclass, replace
import hashlib
import hmac
import stat
import struct


MAGIC = b"RFINODE4"
VERSION = 4
PREPARING = 1
ENABLED = 2
MAX_LABEL = 256
DOMAIN = b"REFFS-V4-INODE\0"
HEADER = struct.Struct("!8sHHI16s16s16sQQ")
METADATA = struct.Struct("!QQIIq" + "qI" * 4 + "QQQIIIIHHHH")
TRAILER_BYTES = 32
MIN_RECORD = HEADER.size + METADATA.size + TRAILER_BYTES
MAX_RECORD = MIN_RECORD + MAX_LABEL


@dataclass(frozen=True)
class InodeMetadata:
    uid: int
    gid: int
    nlink: int
    mode: int
    size: int
    times: tuple[tuple[int, int], ...]
    changeid: int
    attr_flags: int
    parent_ino: int
    dev_major: int = 0
    dev_minor: int = 0
    sec_label_lfs: int = 0
    sec_label_pi: int = 0
    sec_label: bytes = b""
    dacl_count: int = 0
    sacl_count: int = 0
    xattr_count: int = 0


@dataclass(frozen=True)
class InodeRecord:
    store_id: bytes
    super_id: bytes
    file_id: bytes
    inode_no: int
    revision: int
    phase: int
    metadata: InodeMetadata


def _uint(value, bits):
    return type(value) is int and 0 <= value < 1 << bits


def _int64(value):
    return type(value) is int and -(1 << 63) <= value < 1 << 63


def _id(value):
    return isinstance(value, bytes) and len(value) == 16 and any(value)


def _validate(record):
    if not isinstance(record, InodeRecord) or \
       not all(_id(value) for value in
               (record.store_id, record.super_id, record.file_id)) or \
       not _uint(record.inode_no, 64) or not record.inode_no or \
       not _uint(record.revision, 64) or not record.revision or \
       type(record.phase) is not int or \
       record.phase not in (PREPARING, ENABLED) or \
       not isinstance(record.metadata, InodeMetadata):
        raise ValueError("invalid V4 inode binding or phase")
    meta = record.metadata
    if not _uint(meta.uid, 64) or not _uint(meta.gid, 64) or \
       not _uint(meta.nlink, 32) or not meta.nlink or \
       not _uint(meta.mode, 16) or stat.S_IFMT(meta.mode) != stat.S_IFREG or \
       not _int64(meta.size) or meta.size < 0 or \
       not isinstance(meta.times, tuple) or len(meta.times) != 4 or \
       not _uint(meta.changeid, 64) or \
       not _uint(meta.attr_flags, 64) or \
       not _uint(meta.parent_ino, 64) or \
       not all(_uint(value, 32) for value in
               (meta.dev_major, meta.dev_minor,
                meta.sec_label_lfs, meta.sec_label_pi)) or \
       not isinstance(meta.sec_label, bytes) or \
       len(meta.sec_label) > MAX_LABEL or \
       not all(_uint(value, 16) and value == 0 for value in
               (meta.dacl_count, meta.sacl_count, meta.xattr_count)):
        raise ValueError("invalid V4 inode metadata")
    for item in meta.times:
        if not isinstance(item, tuple) or len(item) != 2 or \
           not _int64(item[0]) or not _uint(item[1], 32) or \
           item[1] >= 1_000_000_000:
            raise ValueError("invalid V4 inode time")


def encode(record):
    _validate(record)
    meta = record.metadata
    total = MIN_RECORD + len(meta.sec_label)
    header = HEADER.pack(MAGIC, VERSION, record.phase, total,
                         record.store_id, record.super_id, record.file_id,
                         record.inode_no, record.revision)
    times = tuple(value for pair in meta.times for value in pair)
    body = METADATA.pack(
        meta.uid, meta.gid, meta.nlink, meta.mode, meta.size,
        *times, meta.changeid, meta.attr_flags, meta.parent_ino,
        meta.dev_major, meta.dev_minor, meta.sec_label_lfs,
        meta.sec_label_pi, len(meta.sec_label), meta.dacl_count,
        meta.sacl_count, meta.xattr_count)
    prefix = header + body + meta.sec_label
    return prefix + hashlib.sha256(DOMAIN + prefix).digest()


def decode(raw):
    if not isinstance(raw, bytes) or not MIN_RECORD <= len(raw) <= MAX_RECORD:
        raise ValueError("V4 inode record length out of bounds")
    magic, version, phase, total, store_id, super_id, file_id, inode_no, \
        revision = HEADER.unpack_from(raw)
    if magic != MAGIC or version != VERSION:
        raise ValueError("unknown V4 inode format")
    if total != len(raw):
        raise ValueError("V4 inode total length mismatch")
    values = METADATA.unpack_from(raw, HEADER.size)
    label_len = values[20]
    if label_len > MAX_LABEL or total != MIN_RECORD + label_len:
        raise ValueError("V4 inode label length mismatch")
    if not hmac.compare_digest(hashlib.sha256(DOMAIN + raw[:-TRAILER_BYTES]).digest(),
                               raw[-TRAILER_BYTES:]):
        raise ValueError("V4 inode digest mismatch")
    meta = InodeMetadata(
        uid=values[0], gid=values[1], nlink=values[2], mode=values[3],
        size=values[4], times=tuple((values[5 + i * 2], values[6 + i * 2])
                                    for i in range(4)),
        changeid=values[13], attr_flags=values[14], parent_ino=values[15],
        dev_major=values[16], dev_minor=values[17],
        sec_label_lfs=values[18], sec_label_pi=values[19],
        sec_label=raw[HEADER.size + METADATA.size:-TRAILER_BYTES],
        dacl_count=values[21], sacl_count=values[22], xattr_count=values[23])
    record = InodeRecord(store_id, super_id, file_id, inode_no, revision,
                         phase, meta)
    _validate(record)
    return record


def enable_candidate(preparing, revision):
    """Model the state step only; caller must validate and sync its V4 root."""
    _validate(preparing)
    if preparing.phase != PREPARING or not _uint(revision, 64) or \
       revision <= preparing.revision:
        raise ValueError("invalid V4 inode phase advance")
    return replace(preparing, phase=ENABLED, revision=revision)
