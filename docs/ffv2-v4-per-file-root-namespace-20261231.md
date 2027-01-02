<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# V4 per-file root namespace and return recovery join

Design checkpoint, 2026-12-31, for `ds-tktxv.133`. This is an offline
namespace proposal. It assigns no production disk version, admission path,
repair authority, or LAYOUTRETURN ACK.

## Source boundary

- The current provisional retained-root selector reads an inode record,
  fixed `CURRENT`, and selected manifest from one `inode_dirfd`
  (`lib/fs/v4_retained_root_file.c`). It can select only one file in a
  directory with that fixed selector name. The complete-root inspector
  already accepts separate state and inode directory fds, but
  `reffs_v4_retained_owner_open()` currently passes the same state fd for
  both. The native binding is fixed in that state directory.
- The offline `reffs_v4_return_directory_discover()` can now list every
  `return-<inode>-<birth>` child under the held state root and validate its
  scope against the selected owner's store, superblock, and state IDs. It
  does not establish the corresponding complete inode root. The existing
  selected-owner return helpers work only for that owner's one file.
- POSIX V1 persists `ino_<n>.meta` in its superblock directory, while its
  recovery walks directory-referenced inodes. That record does not supply
  the V4 birth identity or selected retained root. A return child cannot
  be resolved by a V1 inode number or current namespace traversal alone.

## Candidate namespace

Keep one separately fenced V4 state root for a store/superblock. Its
durable native binding and store-wide serialization live at the root.
Place each V4 file's versioned inode, fixed `CURRENT`, manifest, and
immutable generation objects in a distinct child named by the exact
`(inode number, birth UUID)` pair. A candidate basename is
`file-<16 lowercase inode hex>-<32 lowercase birth hex>`. Keep the existing
`return-<inode>-<birth>` child as a separate per-file custody namespace
under the same state root. A name is a lookup key, not authority: both
children must be opened without following symlinks and checked against
their held descriptors and decoded identities. The file child has its own
`CURRENT`; the root binding remains shared.

The V4 file child must be created and synced before its first selector or
grant. Its inode must durably enter `PREPARING` with a new nonzero birth UUID;
the empty root must validate before that exact inode enters `ENABLED`.
Interrupted `PREPARING` never promotes itself. A newly created file receives
a new birth UUID even if its inode number is reused. An old V1 inode and V3
payload remain untouched until a separate, verified migration and old-reader
exclusion plan chooses otherwise. This proposal does not make the current
single-inode fixture a multi-file production format.

## Recovery and admission order

1. Acquire an exclusive store-wide authority that covers metadata and
   payload and excludes old processes, including already open handles.
   Validate the root's store/super IDs and durable state binding. The
   current cooperative root lock alone does not prove that exclusion.
2. Discover **all** return children under the held state root. Preserve a
   malformed, missing-scope, or identity-conflicting child and fence the
   affected store or file; never skip it because it is absent from a live
   directory tree. The existing discovery helper stops on such refusal.
3. For each child, derive the file-child lookup key from its decoded scope,
   open that child under the held root, and run the complete-root inspector
   with its own inode dirfd. Require an ENABLED inode and exact
   store/super/file-birth/inode identity match to the return scope. Missing
   or damaged file root is unresolved custody, not an empty substitute.
4. Cold-inventory every grant, receipt, batch, and accepted outcome in each
   joined return child before issuing a new grant or declaring recovery
   complete. Preserve staged and uncertain publication artifacts. Rehydrate
   each accepted report by batch identity and ordinal. A separate durable
   repair-discharge schema and proof are still required.
5. Only after root-wide custody reconciliation may a production admission
   design consider live layout issuance and a nonempty return ACK. A proxy
   return remains an upstream transaction, separate from local custody.

## Interfaces and controls before implementation

Introduce a store-root owner independent of a selected inode, then an
exact-file owner that holds a checked per-file child fd. The existing
`retained_complete_inspect_held_at()` already accepts distinct inode and
state fds; its caller and `retained_owner_open()` need that separation.
The return scanner should take the joined file owner rather than accept a
basename-derived identity on its own. The global binding's current
empty-inode enable helper couples store enablement to one selected file;
later file creation needs its own checked transition under an already
enabled store. Define that transition before implementing it.

An offline fixture should create two complete V4 file children with distinct
birth IDs and `CURRENT` selectors under one held state root, plus two return
children. It should show that cold discovery and joins recover both, then
refuse an orphan return child, reused inode number with a different birth
ID, a swapped file directory, a missing selector, and an interrupted
`PREPARING` file without changing any published result. Tests must inspect
durable bytes after publication cuts. No production service, old reader,
guest, or live repair is qualified by that fixture.
