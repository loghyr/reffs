<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# XOR parity draft-vector check (2026-12-24)

Source baseline: Reffs `c20078eaf99f49aa2d51eac7f45a51aa874783e1`.
Independent input: the XOR_PARITY interoperability table at split draft
`53667748fbf703751209ff2f6086d6017ed2474f`.

The new unit case checks all five published k=3, m=1, one-byte rows.
It compares each encoded parity byte to the draft's explicit expected
byte. For each row it then marks each of the four shard positions
missing in turn, decodes, and compares the entire restored four-byte
shard set with the draft row. The existing round-trip and geometry
cases remain in the same suite; the encoder itself was not changed.

Validation from the separate configured build directory:

```text
env PYTHONPATH=/home/loghyr/reply make -C lib/ec/tests xor_test
  PASS
(cd lib/ec/tests && ./xor_test)
  100%: Checks: 11, Failures: 0, Errors: 0
git diff --check
  PASS
```

This establishes the selected local encoder and one-shard recovery
bytes against those five one-byte rows. It is not a cross-peer test,
does not cover all lengths or all k values, and does not qualify a
client or storage runtime.
