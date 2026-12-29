#!/usr/bin/env python3

# SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
# SPDX-License-Identifier: AGPL-3.0-or-later

"""Pure CHUNK_WRITE result-shape checks for an experimental V4 snapshot.

This is not a durable receipt codec, request canonicalizer, or wire handler.
"""

from dataclasses import dataclass

import chunk_v4_model as generations
import chunk_v4_publication_model as publication


@dataclass(frozen=True)
class BlockResult:
    status: int
    activated: bool
    owner_cohort: int
    owner_client: int
    owner_id: int
    generation: generations.Reference = generations.EMPTY


@dataclass(frozen=True)
class WriteResult:
    store_id: bytes
    file_id: bytes
    request_digest: bytes
    status: int
    count: int | None
    stability: int | None
    verifier: bytes | None
    blocks: tuple[BlockResult, ...]


def validate(snapshot, offset, owner_cohort, owner_client, co_ids,
             requested_stability, result):
    """Validate a planned result against one already selected snapshot.

    The caller supplies its requested co_id vector and a digest of its exact
    request. This function cannot determine whether that digest used the
    eventual canonical wire encoding or whether the snapshot is durable.
    """
    if not isinstance(snapshot, publication.Snapshot) or \
       not isinstance(result, WriteResult) or \
       result.store_id != snapshot.manifest.store_id or \
       result.file_id != snapshot.manifest.file_id or \
       not isinstance(result.request_digest, bytes) or \
       len(result.request_digest) != 32 or \
       not generations._u32(result.status) or \
       not generations._u64(offset) or \
       not generations._u64(owner_cohort) or \
       not generations._u32(owner_client) or \
       requested_stability not in (0, 1, 2) or \
       not isinstance(co_ids, tuple) or \
       len(co_ids) > generations.MAX_ENTRIES or \
       any(not generations._u32(value) for value in co_ids) or \
       len(set(co_ids)) != len(co_ids) or \
       (co_ids and offset > (1 << 64) - len(co_ids)):
        raise ValueError("invalid result or request identity")
    if result.status:
        if result.count is not None or result.stability is not None or \
           result.verifier is not None or result.blocks != ():
            raise ValueError("top-level error has a void result arm")
        return
    if not isinstance(result.blocks, tuple) or \
       len(result.blocks) != len(co_ids) or \
       not generations._u32(result.count) or \
       result.stability not in (0, 1, 2) or \
       result.stability < requested_stability or \
       not isinstance(result.verifier, bytes) or \
       len(result.verifier) != 8:
        raise ValueError("incomplete successful result")
    entries = {entry.index: entry for entry in snapshot.manifest.entries}
    successes = 0
    for index, (co_id, block) in enumerate(zip(co_ids, result.blocks)):
        if not isinstance(block, BlockResult) or \
           not generations._u32(block.status) or \
           not isinstance(block.activated, bool) or \
           (block.owner_cohort, block.owner_client, block.owner_id) != \
           (owner_cohort, owner_client, co_id):
            raise ValueError("block result or echoed owner differs")
        if block.status:
            if block.activated or block.generation != generations.EMPTY:
                raise ValueError("rejected block has an accepted generation")
            continue
        entry = entries.get(offset + index)
        if entry is None or block.generation == generations.EMPTY:
            raise ValueError("accepted generation is not selected")
        expected = entry.committed if block.activated else entry.private
        if block.generation != expected:
            raise ValueError("accepted generation is not selected")
        successes += 1
    if result.count != successes:
        raise ValueError("successful result count differs from statuses")
