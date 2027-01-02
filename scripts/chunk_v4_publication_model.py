#!/usr/bin/env python3

# SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
# SPDX-License-Identifier: AGPL-3.0-or-later

"""EXPERIMENTAL, in-memory publication cut and receipt fixture.

This represents a receipt and manifest as one abstract snapshot. It does not
implement an atomic filesystem operation, sync semantics, or a Reffs writer.
No file I/O occurs. The two possible post-rename crash images are inputs to
the model, not predictions about a particular filesystem.
"""

from dataclasses import dataclass
import hashlib
import struct

import chunk_v4_model as generations


MAGIC = b"FFV2SNP4"
VERSION = 1  # fixture envelope, separate from the proposed object version
HEADER = struct.Struct("!8sIII")
RECEIPT = struct.Struct("!16s16sQQII32sQIIIII8s")
TRAILER = 32
MAX_MANIFEST = (generations.MANIFEST_HEADER.size +
                generations.MAX_ENTRIES * generations.MANIFEST_ENTRY.size +
                TRAILER)


@dataclass(frozen=True)
class Receipt:
    store_id: bytes
    file_id: bytes
    index: int
    cohort_id: int
    client_id: int
    owner_id: int
    request_digest: bytes
    generation_id: int
    guard_gen: int
    guard_client: int
    status: int
    stability: int
    activated: bool
    verifier: bytes


@dataclass(frozen=True)
class Snapshot:
    manifest: generations.Manifest
    receipts: tuple[Receipt, ...]


def request_digest(request_bytes):
    """Hash caller-supplied fixture bytes; wire canonicalization is unset."""
    if not isinstance(request_bytes, bytes):
        raise ValueError("request bytes must be bytes")
    return hashlib.sha256(request_bytes).digest()


def _receipt_key(receipt):
    return (receipt.index, receipt.cohort_id, receipt.client_id,
            receipt.owner_id)


def _receipt_valid(manifest, receipt):
    if receipt.store_id != manifest.store_id or \
       receipt.file_id != manifest.file_id or \
       not all(generations._u64(value) for value in
               (receipt.index, receipt.cohort_id, receipt.generation_id)) or \
       not receipt.generation_id or \
       not all(generations._u32(value) for value in
               (receipt.client_id, receipt.owner_id, receipt.guard_gen,
                receipt.guard_client, receipt.status, receipt.stability)) or \
       receipt.status != 0 or receipt.stability not in (0, 1, 2) or \
       not isinstance(receipt.activated, bool) or \
       not isinstance(receipt.request_digest, bytes) or \
       len(receipt.request_digest) != 32 or \
       not isinstance(receipt.verifier, bytes) or \
       len(receipt.verifier) != 8:
        return False
    for entry in manifest.entries:
        if entry.index == receipt.index:
            return receipt.generation_id in (
                entry.committed.generation_id, entry.private.generation_id,
                entry.predecessor.generation_id)
    return False


def encode_snapshot(manifest_raw, receipts):
    manifest = generations.decode_manifest(manifest_raw)
    if len(manifest_raw) > MAX_MANIFEST or len(receipts) > generations.MAX_ENTRIES:
        raise ValueError("snapshot exceeds fixture cap")
    previous = None
    packed = []
    for receipt in receipts:
        key = _receipt_key(receipt)
        if not _receipt_valid(manifest, receipt) or \
           (previous is not None and key <= previous):
            raise ValueError("invalid or duplicate snapshot receipt")
        previous = key
        packed.append(RECEIPT.pack(
            receipt.store_id, receipt.file_id, receipt.index,
            receipt.cohort_id, receipt.client_id, receipt.owner_id,
            receipt.request_digest, receipt.generation_id,
            receipt.guard_gen, receipt.guard_client, receipt.status,
            receipt.stability, int(receipt.activated), receipt.verifier))
    body = (HEADER.pack(MAGIC, VERSION, len(manifest_raw), len(receipts)) +
            manifest_raw + b"".join(packed))
    return body + hashlib.sha256(body).digest()


def decode_snapshot(raw):
    if len(raw) < HEADER.size + generations.MANIFEST_HEADER.size + \
       2 * TRAILER:
        raise ValueError("short snapshot")
    magic, version, manifest_len, count = HEADER.unpack_from(raw)
    if magic != MAGIC or version != VERSION or \
       not generations.MANIFEST_HEADER.size + TRAILER <= manifest_len <= MAX_MANIFEST or \
       count > generations.MAX_ENTRIES:
        raise ValueError("invalid snapshot header")
    if len(raw) != HEADER.size + manifest_len + count * RECEIPT.size + TRAILER:
        raise ValueError("snapshot length mismatch")
    if hashlib.sha256(raw[:-TRAILER]).digest() != raw[-TRAILER:]:
        raise ValueError("snapshot digest mismatch")
    manifest_raw = raw[HEADER.size:HEADER.size + manifest_len]
    manifest = generations.decode_manifest(manifest_raw)
    receipts = []
    previous = None
    for i in range(count):
        offset = HEADER.size + manifest_len + i * RECEIPT.size
        fields = RECEIPT.unpack_from(raw, offset)
        if fields[12] > 1:
            raise ValueError("invalid snapshot receipt")
        receipt = Receipt(*fields[:12], bool(fields[12]), fields[13])
        key = _receipt_key(receipt)
        if not _receipt_valid(manifest, receipt) or \
           (previous is not None and key <= previous):
            raise ValueError("invalid or duplicate snapshot receipt")
        previous = key
        receipts.append(receipt)
    return Snapshot(manifest, tuple(receipts))


def select_snapshot(slot_a, slot_b, objects):
    """Validate every present slot and object, then choose its full snapshot."""
    decoded = []
    for raw in (slot_a, slot_b):
        decoded.append(decode_snapshot(raw) if raw is not None else None)
    manifests = [generations.encode_manifest(item.manifest) if item else None
                 for item in decoded]
    selected = generations.select_cold(*manifests, objects)
    for item in decoded:
        if item is None:
            continue
        for receipt in item.receipts:
            object_raw = objects[(receipt.index, receipt.generation_id)]
            identity = generations.decode_generation(object_raw).identity
            if (identity.owner_cohort != receipt.cohort_id or
                    identity.owner_client != receipt.client_id or
                    identity.owner_id != receipt.owner_id or
                    identity.guard_gen != receipt.guard_gen or
                    identity.guard_client != receipt.guard_client):
                raise ValueError("receipt and generation identity differ")
    present = [(raw, item) for raw, item in zip((slot_a, slot_b), decoded)
               if item is not None]
    if len(present) == 2 and \
       present[0][1].manifest.sequence == present[1][1].manifest.sequence and \
       present[0][0] != present[1][0]:
        raise ValueError("ambiguous equal-sequence snapshot receipts")
    for _raw, item in present:
        if item.manifest == selected:
            return item
    raise ValueError("selected manifest has no snapshot")


def retry_receipt(snapshot, store_id, file_id, index, cohort_id,
                  client_id, owner_id, request_bytes):
    """Return an exact saved result, ABSENT, or refuse a changed request."""
    if snapshot.manifest.store_id != store_id or \
       snapshot.manifest.file_id != file_id:
        raise ValueError("retry has different file identity")
    key = (index, cohort_id, client_id, owner_id)
    digest = request_digest(request_bytes)
    for receipt in snapshot.receipts:
        if _receipt_key(receipt) == key:
            if receipt.request_digest != digest:
                raise ValueError("owner retry changed request bytes")
            return receipt
    return None


def publication_images(prior_slot, successor_slot, prior_objects,
                       successor_key, successor_object, cut):
    """Return allowed abstract cold images at a publication cut.

    The predecessor slot is assumed fully durable. Candidate temp bytes do
    not become a named slot here. A rename lacking directory sync has two
    possible cold images; this is a conservative abstract choice.
    """
    if cut not in ("before_object_sync", "after_object_sync",
                   "after_candidate_sync", "after_slot_rename",
                   "after_slot_sync"):
        raise ValueError("unknown publication cut")
    objects = dict(prior_objects)
    if cut != "before_object_sync":
        objects[successor_key] = successor_object
    old = (prior_slot, None, objects)
    if cut in ("before_object_sync", "after_object_sync",
               "after_candidate_sync"):
        return (old,)
    new = (prior_slot, successor_slot, objects)
    if cut == "after_slot_rename":
        return (old, new)
    return (new,)
