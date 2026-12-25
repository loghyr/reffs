# Reffs V4 initial file-admission state

Design-only refinement of the [V4 empty-store proposal](ffv2-reffs-v4-empty-store-layout-proposal-20261225.md) for blocked `ds-8a65b`. Source pin: Reffs `e25f098f7d8992c1de273b67dcf752b131ec84b7`. The byte encoding and API below are not assigned or implemented. No source, build, store or service was changed.

## Gap in the current proposal

The V4 proposal requires a durable file UUID before a manifest can bind to it, but also says an interruption before initial publication leaves the file unadmitted while a missing selector for an already CHUNK-enabled inode fences it. Those outcomes require a durable distinction between *identity prepared* and *CHUNK enabled*. A UUID by itself cannot express that distinction. The current `inode_disk` has neither a file UUID nor such an admission state; POSIX and RocksDB currently use different persistence envelopes and `void` sync callbacks, as detailed in the [inode-publication seam](ffv2-canonical-reffs-identity-publication-seam-20261225.md).

## Candidate state contract

| Durable inode state | Allowed interpretation on cold load |
| --- | --- |
| No V4 binding | Legacy/non-CHUNK inode only. Never infer V4 from a manifest filename. |
| `PREPARING` with a nonzero file UUID and complete store/super/inode binding | No canonical layout, WRITE or READ admission. A matching staged manifest and selector may exist, but are not authority. An interrupted preparation needs explicit recovery or abandonment; do not mint a replacement UUID or silently construct an empty store. |
| `ENABLED` with the same binding | Admit only after exact selector, manifest and referenced-object validation. A missing, corrupt or mismatched component fences the file; it does not revert to `PREPARING` or legacy behavior. |
| Unknown state or conflicting binding | Refuse admission. |

The **candidate** initial order is: durably publish `PREPARING` and its UUID through a checked V2 inode operation; durably publish and verify an immutable empty manifest; durably publish its matching `CURRENT` selector; then durably publish `ENABLED` using a checked transition that preserves the original UUID. The last inode transition is the CHUNK admission point. An uncertain result at any step grants no layout and no stable success. Cold code must never choose a staged manifest by filename or create an empty substitute. This order is a proposed state rule, not proof that current backend APIs provide the required durability.

Ordinary inode updates must retain the UUID and admission state. The POSIX backend currently writes a temporary inode file and renames it, with last-writer-wins behavior documented in its sync comment; a future checked transition must serialize against such writes. RocksDB's inode value is likewise replaced through its writebatch. The design needs an explicit transition authority and stale-snapshot rule so a later metadata sync cannot regress `ENABLED`, replace the UUID or make a prior selector point at a different incarnation. Deletion and inode-number reuse require a fresh UUID and a separate ordering rule.

## Remaining decisions and offline evidence

The exact V2 inode bytes, state values, backend root switch, UUID minting/collision check, checked POSIX file and directory syncs, checked RocksDB write result, and failure/restart policy for `PREPARING` remain to be specified. An implementation must prove that old binaries cannot reach either the new metadata root or its payload root, including already-open handles. The initial-publication matrix must inspect durable bytes after each boundary and show that only a validated `ENABLED` binding admits canonical CHUNK operations. No format writer, conversion or runtime activation follows from this note.
