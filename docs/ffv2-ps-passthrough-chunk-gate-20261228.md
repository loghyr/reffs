<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs PS FFv2 PASSTHROUGH CHUNK gate

Date: 2026-12-28. Bead: `ds-v70xp`.

The PS EC paths now refuse an FFv2 PASSTHROUGH layout before resolving a
device, opening a DS session, or dispatching CHUNK operations. The helper
returns `-EOPNOTSUPP`, and all seven EC entry paths preserve that result.
FFv1 and encoded FFv2 layouts keep their previous validation behavior.
This is a fail-closed boundary; it does not implement ordinary NFS I/O for
multiple PASSTHROUGH copies.

The offline fixture covers one-copy and two-copy PASSTHROUGH layouts. The
range tests observe a layout return and zero device, session, CHUNK read,
CHUNK write, finalize, and commit calls. The direct validation test checks
FFv1 and FFv2 RS controls. A pre-existing replicated-read fixture used
4,096 separate Check assertions and exceeded Check's result packing; one
full-buffer comparison now checks the same expected bytes.

An instrumented run exposed an existing zero-length owner-string path
that passed a null XDR value pointer to `memcpy` with length zero. The
decoder now skips that copy. The full proxy suite then passed with UBSan
configured to stop on the first error.

The ordinary dispatcher passed **33/33** and proxy suite **22/22**.
The ASan/UBSan dispatcher passed **33/33**. The full proxy suite passed
**22/22** with UBSan halt-on-error and leak detection disabled. The three
PASSTHROUGH refusal tests passed **3/3** with both UBSan halt-on-error and
ASan leak detection enabled. A strict leak run of the full proxy suite
still reports allocations from the pre-existing `mds_layout_error` fixture
path; this patch does not claim that unrelated suite is leak clean.

No live NFS service or guest was run. Reffs PS mirrored plain I/O and the
separate REPLICATED layout geometry remain unqualified. Logs are retained
under `/home/loghyr/obj/reffs-passthrough-ps-gate-20261228`.
