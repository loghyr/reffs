#!/usr/bin/env python3

# SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
# SPDX-License-Identifier: AGPL-3.0-or-later

"""Private POSIX publication-order fixture for experimental FFv2 V4 bytes.

Only caller-owned, initially empty test directories may be supplied. This is
not a production store, a power-loss simulator, or a migration utility.
"""

from dataclasses import dataclass
import errno
import hashlib
import os
import stat

import chunk_v4_format_model as formats
import chunk_v4_inode_model as inodes
import chunk_v4_model as generations
import chunk_v4_publication_model as publication


MAX_OBJECT = (generations.OBJECT_HEADER.size + 64 +
              generations.MAX_PAYLOAD + 32)
MAX_SNAPSHOT = (publication.HEADER.size + publication.MAX_MANIFEST +
                generations.MAX_ENTRIES * publication.RECEIPT.size + 32)


@dataclass(frozen=True)
class PublishStop(Exception):
    stage: str
    slot_renamed: bool


@dataclass(frozen=True)
class InodePublishStop(Exception):
    stage: str
    inode_renamed: bool


def _read_at(directory, name, limit):
    fd = os.open(name, os.O_RDONLY | os.O_NOFOLLOW, dir_fd=directory)
    try:
        before = os.fstat(fd)
        if not stat.S_ISREG(before.st_mode) or before.st_size > limit:
            raise ValueError("non-regular or oversized fixture file")
        parts = []
        remaining = before.st_size
        while remaining:
            part = os.read(fd, min(remaining, 64 * 1024))
            if not part:
                raise ValueError("short fixture file")
            parts.append(part)
            remaining -= len(part)
        after = os.fstat(fd)
        if os.read(fd, 1) or (before.st_dev, before.st_ino, before.st_size) != \
           (after.st_dev, after.st_ino, after.st_size):
            raise ValueError("fixture file changed during read")
        return b"".join(parts)
    finally:
        os.close(fd)


def _slots_at(directory):
    slots = []
    for name in ("slot0", "slot1"):
        try:
            slots.append(_read_at(directory, name, MAX_SNAPSHOT))
        except FileNotFoundError:
            slots.append(None)
    return tuple(slots)


def _objects_at(directory, slots):
    objects = {}
    for slot in slots:
        if slot is None:
            continue
        snapshot = publication.decode_snapshot(slot)
        for entry in snapshot.manifest.entries:
            for ref in (entry.committed, entry.private, entry.predecessor):
                if ref == generations.EMPTY:
                    continue
                key = (entry.index, ref.generation_id)
                old = objects.get(key)
                if old is not None:
                    if hashlib.sha256(old).digest() != ref.digest:
                        raise ValueError("generation key has two digests")
                    continue
                raw = _read_at(directory, "obj-" + ref.digest.hex(),
                               MAX_OBJECT)
                if hashlib.sha256(raw).digest() != ref.digest:
                    raise ValueError("generation object digest mismatch")
                objects[key] = raw
    return objects


def cold_open(root):
    """Open task-owned fixture files as a fresh, bounded reader."""
    directory = os.open(root, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
    try:
        slots = _slots_at(directory)
        return publication.select_snapshot(*slots,
                                           _objects_at(directory, slots))
    finally:
        os.close(directory)


def cold_open_bound(root):
    """Select V4 bytes only through a complete encoded inode binding."""
    directory = os.open(root, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
    try:
        record = inodes.decode(_read_at(directory, "inode", inodes.MAX_RECORD))
        marker = formats.InodeMarker(
            record.inode_no, 4, record.store_id, record.super_id,
            record.file_id, "enabled" if record.phase == inodes.ENABLED
            else "preparing")
        if record.phase == inodes.PREPARING:
            return formats.select_cold(marker)
        slots = _slots_at(directory)
        root = formats.V4Root(
            record.inode_no, record.store_id, record.super_id,
            record.file_id, slots[0], slots[1],
            _objects_at(directory, slots))
        return formats.select_cold(marker, root)
    finally:
        os.close(directory)


def _verify_root_binding(directory, record):
    slots = _slots_at(directory)
    selected = publication.select_snapshot(*slots,
                                           _objects_at(directory, slots))
    manifest = selected.manifest
    if (manifest.store_id, manifest.super_id, manifest.file_id,
        manifest.inode_no) != (record.store_id, record.super_id,
                              record.file_id, record.inode_no):
        raise ValueError("enabled inode and root identity differ")


def publish_inode(root, raw, fault=None):
    """Model checked PREPARING/ENABLED inode publication in a private root.

    The named inode and root are serialized by this fixture's sole caller.
    A stopped temp file is left as evidence; this does not predict crash
    persistence and does not write the production inode format.
    """
    record = inodes.decode(raw)
    directory = os.open(root, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
    renamed = False
    stage = "start"
    try:
        try:
            existing = _read_at(directory, "inode", inodes.MAX_RECORD)
        except FileNotFoundError:
            existing = None
        if existing == raw:
            if record.phase == inodes.ENABLED:
                _verify_root_binding(directory, record)
            fd = os.open("inode", os.O_RDONLY | os.O_NOFOLLOW,
                         dir_fd=directory)
            try:
                os.fsync(fd)
            finally:
                os.close(fd)
            os.fsync(directory)
            return record
        if existing is None:
            if record.phase != inodes.PREPARING or \
               any(slot is not None for slot in _slots_at(directory)):
                raise ValueError("new inode must prepare an empty root")
        else:
            prior = inodes.decode(existing)
            if inodes.enable_candidate(prior, record.revision) != record:
                raise ValueError("inode transition changes binding or metadata")
            _verify_root_binding(directory, record)
        stage = "inode_file_sync"
        try:
            _write_temp(directory, "inode.tmp", raw, stage, fault)
        except PublishStop as stopped:
            raise InodePublishStop(stopped.stage, False) from stopped
        stage = "inode_rename"
        if fault == stage:
            raise InodePublishStop(stage, False)
        os.replace("inode.tmp", "inode", src_dir_fd=directory,
                   dst_dir_fd=directory)
        renamed = True
        stage = "inode_dir_sync"
        if fault == stage:
            raise InodePublishStop(stage, True)
        os.fsync(directory)
        return record
    except InodePublishStop:
        raise
    except (OSError, ValueError) as error:
        raise InodePublishStop(stage, renamed) from error
    finally:
        os.close(directory)


def _write_temp(directory, name, payload, sync_stage, fault):
    fd = os.open(name, os.O_WRONLY | os.O_CREAT | os.O_EXCL |
                 os.O_NOFOLLOW, 0o600, dir_fd=directory)
    try:
        view = memoryview(payload)
        while view:
            count = os.write(fd, view[:64 * 1024])
            if count <= 0:
                raise OSError(errno.EIO, "short fixture write")
            view = view[count:]
        if fault == sync_stage:
            raise PublishStop(sync_stage, False)
        os.fsync(fd)
    finally:
        os.close(fd)


def publish(root, object_raw, snapshot_raw, slot_index, fault=None):
    """Publish to an empty slot; return only after every checked sync.

    Injected failure names one boundary *before* the operation. The caller
    owns the directory and must not use it concurrently with this fixture.
    """
    if slot_index not in (0, 1):
        raise ValueError("invalid fixture slot")
    if len(object_raw) > MAX_OBJECT or len(snapshot_raw) > MAX_SNAPSHOT:
        raise ValueError("fixture bytes exceed cap")
    generation = generations.decode_generation(object_raw)
    snapshot = publication.decode_snapshot(snapshot_raw)
    digest = hashlib.sha256(object_raw).digest()
    if generation.identity.store_id != snapshot.manifest.store_id or \
       generation.identity.super_id != snapshot.manifest.super_id or \
       generation.identity.file_id != snapshot.manifest.file_id or \
       generation.identity.inode_no != snapshot.manifest.inode_no or \
       not any(entry.index == generation.identity.index and
               any(ref.generation_id == generation.identity.generation_id and
                   ref.digest == digest for ref in
                   (entry.committed, entry.private, entry.predecessor))
               for entry in snapshot.manifest.entries):
        raise ValueError("object is not referenced by snapshot")
    directory = os.open(root, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
    renamed = False
    stage = "start"
    try:
        slots = _slots_at(directory)
        if slots[slot_index] is not None:
            raise ValueError("target slot is occupied")
        if any(raw is not None for raw in slots):
            previous = publication.select_snapshot(
                *slots, _objects_at(directory, slots))
            if previous.manifest.store_id != snapshot.manifest.store_id or \
               previous.manifest.super_id != snapshot.manifest.super_id or \
               previous.manifest.file_id != snapshot.manifest.file_id or \
               previous.manifest.inode_no != snapshot.manifest.inode_no or \
               previous.manifest.sequence >= snapshot.manifest.sequence:
                raise ValueError("snapshot identity or sequence is stale")

        object_name = "obj-" + digest.hex()
        try:
            existing = _read_at(directory, object_name, MAX_OBJECT)
        except FileNotFoundError:
            existing = None
        if existing is not None and existing != object_raw:
            raise ValueError("content-addressed object changed")
        if existing is None:
            stage = "object_file_sync"
            _write_temp(directory, object_name + ".tmp", object_raw,
                        stage, fault)
            stage = "object_rename"
            if fault == stage:
                raise PublishStop(stage, False)
            os.replace(object_name + ".tmp", object_name,
                       src_dir_fd=directory, dst_dir_fd=directory)
        else:
            # A visible object from an interrupted earlier attempt may not
            # have reached its file or directory sync before that attempt
            # stopped. Exact bytes alone do not make it durable.
            stage = "object_file_sync"
            if fault == stage:
                raise PublishStop(stage, False)
            fd = os.open(object_name, os.O_RDONLY | os.O_NOFOLLOW,
                         dir_fd=directory)
            try:
                os.fsync(fd)
            finally:
                os.close(fd)
        stage = "object_dir_sync"
        if fault == stage:
            raise PublishStop(stage, False)
        os.fsync(directory)

        # A slot may be named only after every reference can be cold-read.
        publication.select_snapshot(snapshot_raw, None,
                                    _objects_at(directory, (snapshot_raw,)))
        slot_name = "slot" + str(slot_index)
        stage = "slot_file_sync"
        _write_temp(directory, slot_name + ".tmp", snapshot_raw,
                    stage, fault)
        stage = "slot_rename"
        if fault == stage:
            raise PublishStop(stage, False)
        os.replace(slot_name + ".tmp", slot_name,
                   src_dir_fd=directory, dst_dir_fd=directory)
        renamed = True
        stage = "slot_dir_sync"
        if fault == stage:
            raise PublishStop(stage, True)
        os.fsync(directory)
        slots = _slots_at(directory)
        return publication.select_snapshot(*slots,
                                           _objects_at(directory, slots))
    except PublishStop:
        raise
    except (OSError, ValueError) as error:
        raise PublishStop(stage, renamed) from error
    finally:
        os.close(directory)
