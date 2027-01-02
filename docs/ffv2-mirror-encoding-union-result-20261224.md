<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFV2 mirror encoding union alignment (2026-12-24)

Bead: `ds-3wlf8`. Parent source:
`ffv2-proxy-terminal-read-fixture-20261224` at
`3c5c180a432317d43476830df5501a1843c92909`.

The core draft represents each mirror's encoding discriminator and `(k,m)`
geometry as `ffv2_encoding_type_data4`. Reffs previously used adjacent
`ffv2m_coding_type` and `ffv2m_protection` fields. The new XDR union and
`ffv2m_encoding_type_data` field align the type structure and names. The
server fills the correct union arm, and the client reads its discriminator.

The draft repeats the C member name `ffv2etd_protection` in three union
arms. `rpcgen` emits an invalid C struct with duplicate members for that
literal spelling. Reffs therefore names the three C arms separately; each
arm remains the same `ffv2_data_protection4` on the wire. Both `rpcgen -h`
and `rpcgen -c` parse the updated source, and the full Reffs build passed.

To verify byte identity, an old-source `rpcgen` build and the updated build
each encoded a one-mirror FFV2 layout with geometry 4+2, 4,096-byte stripe
unit, CRC32, and the same other fields. PASSTHROUGH (1), RS Vandermonde (4),
and REPLICATED (5) each matched byte-for-byte by `cmp`; each sample is 44
bytes. These are XDR-shape probes, not claims that 4+2 is a valid
PASSTHROUGH or REPLICATED layout. SHA-256 pairs were respectively:

- 1: `896db58317b4d146222d30d77a592ec8a60da286d45d1f7778f6bd26b53c0f1a`
- 4: `8fd08d14dc7bafb437dc92314d237720357a9d58cfa0f2a779c6a61cca80d504`
- 5: `b4957fa4fd48f9dd2ab342e6a7929e56de4d6cd8003604ff774cdbb8b4c660f6`

Focused tests passed: `ps_proxy_terminal_read_test` 2/2,
`ffv2_prototype_test` 21/21, and `ec_layout_checksum_test` 6/6. Build,
test, and byte-comparison artifacts are retained under
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`.

These checks establish the sampled XDR compatibility and the existing
focused callers. They do not qualify all encoding variants, live NFS, or
the separate checksum-coverage migration.
