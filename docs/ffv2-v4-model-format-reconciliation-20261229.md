<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Experimental V4 fixture versus proposed retained format

Source pin: Reffs `c7160c0a642a8107bd9c8479cdb9a6468e7091c5`. Compared `scripts/chunk_v4_model.py`, `scripts/chunk_v4_publication_model.py`, the isolated `lib/fs/v4_manifest_codec.c`, and [the provisional empty-store layout](ffv2-reffs-v4-empty-store-layout-proposal-20261225.md). This is an accounting of existing bytes, not an assigned production format.

Status update (2026-12-30): the right-hand candidate now has a separate offline manifest/CURRENT codec (`lib/fs/v4_retained_root_codec.c`) and an initial empty-root publisher (`lib/fs/v4_retained_root_publish.c`). The codec encodes and checks provisional 124-byte headers, 72-byte rows, and 128-byte selectors; independent literal vectors and focused tests cover those bytes. A read-only file path joins a versioned inode to the named manifest through CURRENT, and a separate offline transition can enable an empty inode after root validation. These have no production caller. The 204-byte generation object, private origin and replay/result custody are still incomplete; this candidate is not a deployable retained format.

| Topic | Executable experimental model and C decoder | Provisional retained-format proposal |
| --- | --- | --- |
| Manifest header | 96 bytes, `FFV2MNF4`, three 16-byte identities, inode, sequence, `logical_size`, 1,024-entry cap | 124 bytes, integer magic, four 16-byte identities including manifest UUID, inode, sequence, nominal stride, checksum algorithm, `high_water`, row count, reserved word; proposed row cap 1,048,576 |
| Manifest row | 128 bytes: index plus three 64-bit generation IDs and SHA-256 digests | 72 bytes: index, three object UUIDs, current guard, phase bytes and flags |
| Manifest seal | SHA-256 over header and rows, no domain prefix | SHA-256 over `REFFS-CHUNK-MANIFEST-V4` followed by header and rows |
| Selected root | Python `select_cold` examines two present manifest slots, refuses either damaged slot and ambiguous equal sequence, then selects the higher sequence | One `CURRENT` selector names an immutable manifest UUID, sequence and digest; its own domain-separated seal and matching manifest must validate |
| Generation object | 132-byte header with three identities, inode, index, 64-bit generation ID, guard/owner/payload metadata, algorithm and checksum length; checksum bytes, payload and SHA-256 trailer follow | Proposed 204-byte fixed header including object UUID, owner and writer session fields and 64-byte checksum slot; payload and domain-separated trailer follow |
| Private authority and results | No originating authorization context, replay identity or durable result receipt | The proposal explicitly marks its originating context and replay/result representation incomplete; neither format is a complete WRITE/FINALIZE/COMMIT store |
| `CHECKSUM_ALG_NONE` | Object syntax can encode NONE, but the Python cold selector refuses it because it cannot mark the generation checksum verified | The proposal allows NONE at the wire checksum layer while still requiring internal identity, integrity and publication checks |

The model's `logical_size` and the proposal's `high_water` are different facts. The [length-semantics correction](ffv2-reffs-v4-length-semantics-correction-20261225.md) says the split CHUNK_READ EOF rule does not by itself require a committed byte length in the manifest. Renaming the field would not resolve this difference; the eventual format must specify high-water, sparse holes, short payloads and local `i_size` independently.

The original `lib/fs/v4_manifest_codec.c` decoder deliberately matches the **experimental model**. It validates only that model's syntax and seal; it cannot read the separate 124/72-byte candidate or `CURRENT`. The newer retained-root codec and offline publisher cover candidate manifest/selector syntax and empty-root publication, but cannot verify a referenced generation or admit production V4 I/O. Connecting either format to production before assigning and qualifying one coherent retained format would turn a fixture choice into a disk-compatibility commitment.

Before a production writer is connected, assign one versioned format with exact byte fields and checksum domains; resolve the `high_water`/size and NONE rules; encode the complete private origin, lifecycle, predecessor, repair and replay/result custody required by the chosen scope; then prove old-reader exclusion and independent cold validation on every supported backend. Preserve V3 bytes and keep PREPARING closed to production I/O until an exact validated root can be durably enabled. This note does not claim those gates are complete.
