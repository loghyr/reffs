<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Retained systematic Mojette input inventory: bounded text pass

Date: 2026-12-24. Bead: `ds-fbqcw`. This is a read-only inventory to
inform the [direction compatibility decision](ffv2-mojette-direction-compatibility-audit-20261224.md),
not proof that all retained shard bytes have been classified. No file,
image, store, source, or mount was changed.

## What the inspected files establish

- The preserved frozen November portable capsule at
  `/home/loghyr/obj/ffv2-frozen-demo-portable-inputs-20261113-01`
  names **RS(1,1)** and 4096-byte data in `package/README.md`; its
  `package/EVIDENCE.md` names member-1 CRC32 and RS reconstruction.
  This specific accepted demo input is not presented as systematic
  Mojette. The older November rehearsal handoff also calls its pinned
  package AUTH_SYS/XFS/RS(1,1).
- The source snapshot under
  `/home/loghyr/obj/cr5-assessment-20261006/reffs/deploy/benchmark/results`
  contains benchmark reports explicitly naming Mojette systematic
  runs, including 4+2 and 8+2 rows. Those reports demonstrate that
  the algorithm was exercised historically; this inventory did not
  locate the corresponding retained shard images or prove their
  persistence in the current task directories.
- The EC client lab guide in
  `/home/loghyr/obj/ffv2-ec-client-guide-20261216` describes a
  systematic Mojette experiment. It is guidance, not evidence of a
  retained data image.

For scope, a case-insensitive search over `.md`, `.json`, `.txt`,
`.manifest`, and `.receipt` files below `/home/loghyr/obj`, excluding
`.log`, considered **37,765** text paths and found **21** paths
containing `mojette` or `systematic`. The matches were source/docs,
benchmark reports, the lab guide, and source-diff text; none was an
explicit manifest naming a currently retained systematic Mojette
shard image. A corresponding manifest/receipt/result JSON search
under `/home/loghyr/work` found only kernel build-object references
in the matched files, not shard identities.

## Classification limit

The text pass did not decode binary images, RocksDB state, or retained
Reffs metadata. A name search at depth four found 706 `.img`, `.qcow2`,
`.raw`, or `.meta` paths in `/home/loghyr/obj`; that number is a file-name
count, not a count of data stores or Mojette candidates. A binary store
may contain systematic projections without that fact appearing in a
searched text file. No universal absence claim follows.

The direction migration remains held. Before changing the systematic
codec, an owner must identify the retained data stores that matter,
read their encoding/layout identity with a trusted offline decoder or
proven metadata path, and choose versioned interpretation or verified
rewrite. The frozen RS(1,1) capsule result narrows one accepted demo
input only; it does not settle other retained stores.
