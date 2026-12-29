#!/usr/bin/env python3

# SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
# SPDX-License-Identifier: AGPL-3.0-or-later

"""Pure V1/V4 file-selection fixture, not a Reffs inode disk codec.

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
    birth_id: bytes = b""


@dataclass(frozen=True)
class V4Root:
    inode_no: int
    store_id: bytes
    birth_id: bytes
    slot0: bytes | None
    slot1: bytes | None
    objects: dict


@dataclass(frozen=True)
class Selection:
    format: int
    snapshot: publication.Snapshot | None


def select_cold(marker, root=None, *, v3_sidecar=False,
                legacy_payload=False):
    """Refuse ambiguous identity before handing a V4 snapshot to a caller.

    A V1 inode can have an unselected V4 staging root. It still uses V1;
    the staged bytes cannot serve a successful V4 result. A V4 marker must
    bind exactly to a complete root and cannot fall back to old V3 bytes.
    """
    if not isinstance(marker, InodeMarker) or \
       not generations._u64(marker.inode_no) or not marker.inode_no:
        raise ValueError("invalid inode marker")
    if marker.version == 1:
        if marker.store_id or marker.birth_id:
            raise ValueError("V1 marker carries V4 identity")
        return Selection(1, None)
    if marker.version != 4 or \
       not generations._id_ok(marker.store_id) or \
       not generations._id_ok(marker.birth_id):
        raise ValueError("unknown or incomplete inode format")
    if v3_sidecar or legacy_payload:
        raise ValueError("V4 marker overlaps legacy file bytes")
    if not isinstance(root, V4Root) or root.inode_no != marker.inode_no or \
       root.store_id != marker.store_id or \
       root.birth_id != marker.birth_id:
        raise ValueError("V4 root and inode identity differ")
    snapshot = publication.select_snapshot(root.slot0, root.slot1,
                                           root.objects)
    if snapshot.manifest.store_id != marker.store_id or \
       snapshot.manifest.file_id != marker.birth_id:
        raise ValueError("V4 snapshot and inode identity differ")
    return Selection(4, snapshot)


def transition_images(v1_marker, v4_marker, root, cut):
    """List conservative abstract cold images at a V1-to-V4 format cut.

    These are possible inputs to select_cold, not filesystem predictions.
    The proposed transition assumes exclusive ownership and a validated,
    durable root before the V4 marker can become the selected inode record.
    """
    if cut not in ("before_root_sync", "after_root_sync",
                   "after_marker_rename", "after_marker_sync"):
        raise ValueError("unknown format-transition cut")
    select_cold(v1_marker)
    if not isinstance(v4_marker, InodeMarker) or \
       v1_marker.version != 1 or v1_marker.inode_no != v4_marker.inode_no:
        raise ValueError("format transition changes inode number")
    select_cold(v4_marker, root)
    if cut == "before_root_sync":
        return ((v1_marker, None), (v1_marker, root))
    if cut == "after_root_sync":
        return ((v1_marker, root),)
    if cut == "after_marker_rename":
        return ((v1_marker, root), (v4_marker, root))
    return ((v4_marker, root),)
