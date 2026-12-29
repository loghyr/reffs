#!/usr/bin/env python3

# SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
# SPDX-License-Identifier: AGPL-3.0-or-later

"""EXPERIMENTAL in-memory FFv2 generation/manifest format model.

This is a syntax and cold-selection fixture, not a Reffs disk format,
publication algorithm, migration tool, or production reader. No file I/O.
The fixture cap is deliberately small and is not an operational limit.
"""

from dataclasses import dataclass, replace
import hashlib
import struct

from chunk_store_inventory import ALGORITHM_LENGTHS
from chunk_store_verify_pair import _checksum


OBJECT_MAGIC = b"FFV2GEN4"
MANIFEST_MAGIC = b"FFV2MNF4"
VERSION = 4
COVERAGE_CANONICAL = 1
MAX_PAYLOAD = 4 * 1024 * 1024
MAX_ENTRIES = 1024
MAX_CHUNKS = 1024 * 1024
HASH_BYTES = 32
ZERO_HASH = bytes(HASH_BYTES)
OBJECT_HEADER = struct.Struct("!8sIII16s16s16sQQQIIQIIIIII")
MANIFEST_HEADER = struct.Struct("!8sIII16s16s16sQQQI")
MANIFEST_ENTRY = struct.Struct("!QQ32sQ32sQ32s")
CANONICAL_HEADER = struct.Struct("!IIQIIIIII")


@dataclass(frozen=True)
class Generation:
    store_id: bytes
    super_id: bytes
    file_id: bytes
    inode_no: int
    index: int
    generation_id: int
    guard_gen: int
    guard_client: int
    owner_cohort: int
    owner_client: int
    owner_id: int
    payload_id: int
    algorithm: int


@dataclass(frozen=True)
class DecodedGeneration:
    identity: Generation
    payload: bytes
    checksum: bytes


@dataclass(frozen=True)
class Reference:
    generation_id: int
    digest: bytes


EMPTY = Reference(0, ZERO_HASH)


@dataclass(frozen=True)
class Entry:
    index: int
    committed: Reference
    private: Reference = EMPTY
    predecessor: Reference = EMPTY


@dataclass(frozen=True)
class Manifest:
    store_id: bytes
    super_id: bytes
    file_id: bytes
    inode_no: int
    sequence: int
    high_water: int
    entries: tuple[Entry, ...]


def _id_ok(value):
    return isinstance(value, bytes) and len(value) == 16 and any(value)


def _u32(value):
    return isinstance(value, int) and 0 <= value < 1 << 32


def _u64(value):
    return isinstance(value, int) and 0 <= value < 1 << 64


def _canonical_checksum(generation, payload):
    length = ALGORITHM_LENGTHS[generation.algorithm]
    header = CANONICAL_HEADER.pack(
        generation.guard_gen, generation.guard_client,
        generation.owner_cohort, generation.owner_client,
        generation.owner_id, generation.payload_id, len(payload),
        generation.algorithm, length)
    return _checksum(generation.algorithm, header + bytes(length) + payload)


def encode_generation(generation, payload):
    if not isinstance(payload, bytes) or not 0 < len(payload) <= MAX_PAYLOAD:
        raise ValueError("invalid generation payload length")
    if not _id_ok(generation.store_id) or \
       not _id_ok(generation.super_id) or \
       not _id_ok(generation.file_id) or \
       not _u64(generation.inode_no) or not generation.inode_no or \
       not _u64(generation.index) or \
       not _u64(generation.generation_id) or not generation.generation_id or \
       not _u32(generation.guard_gen) or \
       not _u32(generation.guard_client) or \
       not _u64(generation.owner_cohort) or \
       not _u32(generation.owner_client) or \
       not _u32(generation.owner_id) or \
       not _u32(generation.payload_id) or \
       not _u32(generation.algorithm) or \
       generation.algorithm >= len(ALGORITHM_LENGTHS):
        raise ValueError("invalid generation identity or algorithm")
    checksum = _canonical_checksum(generation, payload)
    if checksum is None and generation.algorithm != 0:
        raise ValueError("checksum algorithm is not implemented by model")
    if checksum is None:
        checksum = b""
    header = OBJECT_HEADER.pack(
        OBJECT_MAGIC, VERSION, COVERAGE_CANONICAL, OBJECT_HEADER.size,
        generation.store_id, generation.super_id, generation.file_id,
        generation.inode_no, generation.index, generation.generation_id,
        generation.guard_gen, generation.guard_client,
        generation.owner_cohort, generation.owner_client,
        generation.owner_id, generation.payload_id, len(payload),
        generation.algorithm, len(checksum))
    body = header + checksum + payload
    return body + hashlib.sha256(body).digest()


def decode_generation(raw):
    if len(raw) < OBJECT_HEADER.size + HASH_BYTES:
        raise ValueError("short generation object")
    fields = OBJECT_HEADER.unpack_from(raw)
    magic, version, coverage, header_len, store_id, super_id, file_id, \
        inode_no, index, gen_id, guard_gen, guard_client, cohort, \
        owner_client, owner_id, \
        payload_id, payload_len, algorithm, checksum_len = fields
    if magic != OBJECT_MAGIC or version != VERSION or \
       coverage != COVERAGE_CANONICAL or \
       header_len != OBJECT_HEADER.size or not _id_ok(store_id) or \
       not _id_ok(super_id) or not _id_ok(file_id) or \
       not inode_no or not gen_id or \
       algorithm >= len(ALGORITHM_LENGTHS) or \
       checksum_len != ALGORITHM_LENGTHS[algorithm] or \
       not 0 < payload_len <= MAX_PAYLOAD:
        raise ValueError("invalid generation header")
    expected_len = header_len + checksum_len + payload_len + HASH_BYTES
    if len(raw) != expected_len:
        raise ValueError("generation length or trailer mismatch")
    if hashlib.sha256(raw[:-HASH_BYTES]).digest() != raw[-HASH_BYTES:]:
        raise ValueError("generation digest mismatch")
    checksum = raw[header_len:header_len + checksum_len]
    payload = raw[header_len + checksum_len:-HASH_BYTES]
    identity = Generation(store_id, super_id, file_id, inode_no, index,
                          gen_id, guard_gen, guard_client, cohort,
                          owner_client, owner_id, payload_id, algorithm)
    computed = _canonical_checksum(identity, payload)
    if computed is None and algorithm != 0:
        raise ValueError("unsupported stored checksum algorithm")
    if computed is not None and checksum != computed:
        raise ValueError("stored-generation checksum mismatch")
    # NONE has no protocol checksum. The object seal above still validates
    # the exact retained header and payload before this record is returned.
    return DecodedGeneration(identity, payload, checksum)


def reference(raw):
    decoded = decode_generation(raw)
    return Reference(decoded.identity.generation_id, hashlib.sha256(raw).digest())


def response_checksum(raw_generation, current_guard_gen, current_guard_client):
    """Validate stored bytes, then checksum the fields returned on a read.

    This fixture returns (algorithm, value). It never replaces the stored
    validation with a checksum over unverified response bytes.
    """
    decoded = decode_generation(raw_generation)
    if not _u32(current_guard_gen) or not _u32(current_guard_client):
        raise ValueError("invalid current response guard")
    response = replace(decoded.identity, guard_gen=current_guard_gen,
                       guard_client=current_guard_client)
    value = _canonical_checksum(response, decoded.payload)
    return response.algorithm, b"" if value is None else value


def synthetic_hole_checksum(algorithm, nominal_size):
    """Checksum a NOENT zero response; no stored generation exists."""
    if not _u32(algorithm) or algorithm >= len(ALGORITHM_LENGTHS) or \
       not isinstance(nominal_size, int) or \
       not 0 < nominal_size <= MAX_PAYLOAD:
        raise ValueError("invalid synthetic response geometry or algorithm")
    empty = Generation(bytes(16), bytes(16), bytes(16), 0, 0, 0, 0, 0,
                       0, 0, 0, 0, algorithm)
    value = _canonical_checksum(empty, bytes(nominal_size))
    if value is None and algorithm != 0:
        raise ValueError("checksum algorithm is not implemented by model")
    return algorithm, b"" if value is None else value


def _reference_ok(ref):
    return ((ref.generation_id == 0 and ref.digest == ZERO_HASH) or
            (_u64(ref.generation_id) and ref.generation_id > 0 and
             isinstance(ref.digest, bytes) and
             len(ref.digest) == HASH_BYTES and ref.digest != ZERO_HASH))


def encode_manifest(manifest):
    if not _id_ok(manifest.store_id) or \
       not _id_ok(manifest.super_id) or \
       not _id_ok(manifest.file_id) or \
       not _u64(manifest.inode_no) or not manifest.inode_no or \
       not _u64(manifest.sequence) or not manifest.sequence or \
       not _u64(manifest.high_water) or \
       manifest.high_water > MAX_CHUNKS or \
       len(manifest.entries) > MAX_ENTRIES:
        raise ValueError("invalid manifest identity or count")
    previous = -1
    records = []
    for entry in manifest.entries:
        if not _u64(entry.index) or entry.index <= previous or \
           entry.index >= manifest.high_water or \
           not all(_reference_ok(ref) for ref in
            (entry.committed, entry.private, entry.predecessor)) or \
           (entry.committed == EMPTY and entry.private == EMPTY):
            raise ValueError("invalid manifest entry")
        previous = entry.index
        records.append(MANIFEST_ENTRY.pack(
            entry.index, entry.committed.generation_id,
            entry.committed.digest, entry.private.generation_id,
            entry.private.digest, entry.predecessor.generation_id,
            entry.predecessor.digest))
    header = MANIFEST_HEADER.pack(
        MANIFEST_MAGIC, VERSION, COVERAGE_CANONICAL, MANIFEST_HEADER.size,
        manifest.store_id, manifest.super_id, manifest.file_id,
        manifest.inode_no, manifest.sequence,
        manifest.high_water, len(records))
    body = header + b"".join(records)
    return body + hashlib.sha256(body).digest()


def decode_manifest(raw):
    if len(raw) < MANIFEST_HEADER.size + HASH_BYTES:
        raise ValueError("short manifest")
    magic, version, coverage, header_len, store_id, super_id, file_id, \
        inode_no, sequence, high_water, count = MANIFEST_HEADER.unpack_from(raw)
    if magic != MANIFEST_MAGIC or version != VERSION or \
       coverage != COVERAGE_CANONICAL or \
       header_len != MANIFEST_HEADER.size or not _id_ok(store_id) or \
       not _id_ok(super_id) or not _id_ok(file_id) or \
       not inode_no or not sequence or high_water > MAX_CHUNKS or \
       count > MAX_ENTRIES:
        raise ValueError("invalid manifest header")
    expected_len = header_len + count * MANIFEST_ENTRY.size + HASH_BYTES
    if len(raw) != expected_len:
        raise ValueError("manifest length or trailer mismatch")
    if hashlib.sha256(raw[:-HASH_BYTES]).digest() != raw[-HASH_BYTES:]:
        raise ValueError("manifest digest mismatch")
    entries = []
    previous = -1
    for i in range(count):
        fields = MANIFEST_ENTRY.unpack_from(raw,
                                            header_len + i * MANIFEST_ENTRY.size)
        index, committed, committed_hash, private, private_hash, \
            predecessor, predecessor_hash = fields
        entry = Entry(index, Reference(committed, committed_hash),
                      Reference(private, private_hash),
                      Reference(predecessor, predecessor_hash))
        if index <= previous or index >= high_water or \
           not all(_reference_ok(ref) for ref in
            (entry.committed, entry.private, entry.predecessor)) or \
           (entry.committed == EMPTY and entry.private == EMPTY):
            raise ValueError("invalid manifest entry")
        entries.append(entry)
        previous = index
    return Manifest(store_id, super_id, file_id, inode_no, sequence,
                    high_water, tuple(entries))


def select_cold(slot_a, slot_b, objects):
    """Select a complete slot; objects maps (index, generation_id) to bytes.

    Any present invalid slot refuses selection. This intentionally strict
    rule avoids silently discarding a potentially acknowledged generation.
    """
    selected = []
    for raw in (slot_a, slot_b):
        if raw is None:
            continue
        manifest = decode_manifest(raw)
        selected.append((manifest.sequence, raw, manifest))
    if not selected:
        raise ValueError("no manifest slot")
    if len(selected) == 2 and (
        selected[0][2].store_id != selected[1][2].store_id or
        selected[0][2].super_id != selected[1][2].super_id or
        selected[0][2].file_id != selected[1][2].file_id or
        selected[0][2].inode_no != selected[1][2].inode_no):
        raise ValueError("manifest slots belong to different files")
    for _sequence, _raw, manifest in selected:
        for entry in manifest.entries:
            for ref in (entry.committed, entry.private, entry.predecessor):
                if ref == EMPTY:
                    continue
                object_raw = objects.get((entry.index, ref.generation_id))
                if object_raw is None or hashlib.sha256(object_raw).digest() != ref.digest:
                    raise ValueError("missing or changed generation reference")
                generation = decode_generation(object_raw)
                if generation.identity.store_id != manifest.store_id or \
                   generation.identity.super_id != manifest.super_id or \
                   generation.identity.file_id != manifest.file_id or \
                   generation.identity.inode_no != manifest.inode_no or \
                   generation.identity.index != entry.index or \
                   generation.identity.generation_id != ref.generation_id:
                    raise ValueError("unverifiable generation identity")
    selected.sort(key=lambda item: item[0], reverse=True)
    if len(selected) == 2 and selected[0][0] == selected[1][0] and \
       selected[0][1] != selected[1][1]:
        raise ValueError("ambiguous equal-sequence manifests")
    return selected[0][2]
