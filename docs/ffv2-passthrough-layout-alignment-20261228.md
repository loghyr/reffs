<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs FFv2 PASSTHROUGH layout alignment

Date: 2026-12-28. Bead: `ds-tfwbj`. User-selected direction: align the
PASSTHROUGH layout with the current split core draft.

The MDS now emits one PASSTHROUGH copy per `ffv2l_mirrors` entry. Each
mirror has one stripe and one data server; its protection tuple is
`(data=1, parity=N-1)`. This changes only the FFv2 wire view. The
persisted `layout_segment` geometry stays `ls_k=N, ls_m=0`, and other
encoding output retains the existing one-mirror shape. Cleanup walks
all partially allocated mirrors and their nested objects.

The Reffs client decoder now validates this PASSTHROUGH geometry and
flattens every mirror, retaining its own device ID, filehandle,
stateid, checksum tag and writer ID. It refuses malformed tuples,
stripe counts, data-server counts and inconsistent striping settings.
The prior encoded-layout decoder path remains on mirror zero.

Focused MDS wire tests passed **16/16** in ordinary and ASan/UBSan
builds, including one and three PASSTHROUGH copies and a non-PASSTHROUGH
control. The ASan run also passed with leak detection enabled. Focused
client decoder tests passed **9/9** in both builds, including a
two-mirror XDR round trip, malformed shapes and a one-mirror case.
`git diff --check` and focused source review found no blocker. The
tests do not inject allocation failures; nested cleanup was reviewed
in source. No live LAYOUTGET or NFS I/O ran.

**I/O limit:** the Reffs PS EC stripe path still uses CHUNK operations
for FFv2 PASSTHROUGH. Multi-copy canonical layouts are refused by its
old geometry check, while a one-copy layout could still enter that
unqualified path. This patch does not claim PASSTHROUGH data I/O works.
The plain PS path handles only its first mirror; replicated plain I/O
needs separate work. The draft's corresponding REPLICATED geometry is
also outside this PASSTHROUGH patch.

Build and test logs are retained under
`/home/loghyr/obj/reffs-passthrough-layout-20261228` on loghyr-build.
This feature branch is an offline candidate, not a runtime qualification
or promotion.
