#!/usr/bin/env python3

# SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
# SPDX-License-Identifier: AGPL-3.0-or-later

"""Pure V1/PREPARING/ENABLED selection, not a Reffs inode disk codec.

The caller supplies an already decoded inode marker and V4 root. This model
does not publish either one or prove that an older binary refuses the marker.
"""

from dataclasses import dataclass

import chunk_v4_model as generations
import chunk_v4_publication_model as publication


@dataclass(frozen=True)
class InodeMarker:
    inode_no: int
    version: int
    store_id: bytes = b""
    super_id: bytes = b""
    birth_id: bytes = b""
    phase: str = "legacy"


@dataclass(frozen=True)
class V4Root:
    inode_no: int
    store_id: bytes
    super_id: bytes
    birth_id: bytes
    slot0: bytes | None
    slot1: bytes | None
    objects: dict


@dataclass(frozen=True)
class Selection:
    format: int
    phase: str
    snapshot: publication.Snapshot | None


def select_cold(marker, root=None, *, v3_sidecar=False,
                legacy_payload=False):
    """Refuse ambiguous identity before handing a V4 snapshot to a caller.

    A V1 inode cannot select an orphaned root. PREPARING holds a durable
    identity but admits no canonical I/O, even with a staged root. ENABLED
    requires a complete, exact root and cannot fall back to old V3 bytes.
    """
    if not isinstance(marker, InodeMarker) or \
       not generations._u64(marker.inode_no) or not marker.inode_no:
        raise ValueError("invalid inode marker")
    if marker.version == 1:
        if marker.store_id or marker.super_id or marker.birth_id or \
           marker.phase != "legacy":
            raise ValueError("V1 marker carries V4 identity")
        return Selection(1, "legacy", None)
    if marker.version != 4 or \
       marker.phase not in ("preparing", "enabled") or \
       not generations._id_ok(marker.store_id) or \
       not generations._id_ok(marker.super_id) or \
       not generations._id_ok(marker.birth_id):
        raise ValueError("unknown or incomplete inode format")
    if v3_sidecar or legacy_payload:
        raise ValueError("V4 marker overlaps legacy file bytes")
    if marker.phase == "preparing" and root is None:
        return Selection(4, "preparing", None)
    if not isinstance(root, V4Root) or root.inode_no != marker.inode_no or \
       root.store_id != marker.store_id or \
       root.super_id != marker.super_id or \
       root.birth_id != marker.birth_id:
        raise ValueError("V4 root and inode identity differ")
    if marker.phase == "preparing":
        return Selection(4, "preparing", None)
    snapshot = publication.select_snapshot(root.slot0, root.slot1,
                                           root.objects)
    if snapshot.manifest.store_id != marker.store_id or \
       snapshot.manifest.super_id != marker.super_id or \
       snapshot.manifest.inode_no != marker.inode_no or \
       snapshot.manifest.file_id != marker.birth_id:
        raise ValueError("V4 snapshot and inode identity differ")
    return Selection(4, "enabled", snapshot)


def transition_images(v1_marker, preparing, enabled, root, cut):
    """List conservative cold images at a three-state format transition.

    These are possible inputs to select_cold, not filesystem predictions.
    The proposed transition assumes exclusive ownership. ENABLED may become
    selected only after a validated root has reached its own durability cut.
    """
    if cut not in ("after_prepare_rename", "after_prepare_sync",
                   "before_root_sync", "after_root_sync",
                   "after_enable_rename", "after_enable_sync"):
        raise ValueError("unknown format-transition cut")
    select_cold(v1_marker)
    if not isinstance(preparing, InodeMarker) or \
       not isinstance(enabled, InodeMarker) or \
       v1_marker.version != 1 or preparing.phase != "preparing" or \
       enabled.phase != "enabled" or \
       (preparing.inode_no, preparing.store_id, preparing.super_id,
        preparing.birth_id) != \
       (enabled.inode_no, enabled.store_id, enabled.super_id,
        enabled.birth_id) or \
       v1_marker.inode_no != enabled.inode_no:
        raise ValueError("format transition changes identity or phase")
    select_cold(preparing)
    select_cold(enabled, root)
    if cut == "after_prepare_rename":
        return ((v1_marker, None), (preparing, None))
    if cut == "after_prepare_sync":
        return ((preparing, None),)
    if cut == "before_root_sync":
        return ((preparing, None), (preparing, root))
    if cut == "after_root_sync":
        return ((preparing, root),)
    if cut == "after_enable_rename":
        return ((preparing, root), (enabled, root))
    return ((enabled, root),)
