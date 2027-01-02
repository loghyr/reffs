<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 MDS size observation prerequisite

Date: 2026-12-28. Bead: `ds-6r78t`.

The Reffs client now has a size-only MDS GETATTR helper. It requests
FATTR4_SIZE, checks the three COMPOUND result positions and statuses,
requires an exact size bitmap and eight XDR value bytes, then publishes
the decoded 64-bit size. Malformed or failed replies leave the caller's
size unchanged.

The synthetic dispatcher suite passed 39/39 ordinary and 39/39 with
ASan/UBSan. Controls covered the exact request and high/low 64-bit
response, missing size, short value, preceding-operation and GETATTR
errors, truncated reply, RPC error, and invalid inputs. UBSan halted
on errors; leak detection was disabled for the existing full dispatcher
fixture. No network MDS or runtime qualification was used.

This is one observation, not a guarantee that the metadata server's
size view is current with every data server. The mirrored-read caller
must still define its consistency boundary and refresh order before
using an EOF comparison. The FFv2 plain demo gate remains in force.
Logs: `/home/loghyr/obj/reffs-mds-size-20261228`.
