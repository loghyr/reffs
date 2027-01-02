<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# RocksDB V1 inode length refusal fixture

The focused `rocksdb_test` fixture creates and cold-recovers an exact V1
root/child inode pair, then appends one byte to the child's persisted inode
value while the backend is closed. The following cold recovery refuses the
child and returns `-EIO`; reading the value afterward confirms the extended
bytes remain unchanged. This is the existing V1 reader boundary. It does not
introduce a V4 inode format or a migration path.

The first test execution expected `-EINVAL` and failed 17/18. The inode
loader returns `-EINVAL` for the value length, but descendant allocation in
RocksDB directory recovery maps that failure to `-EIO`. That initial log was
retained. After correcting the fixture expectation, the ordinary and
ASan/UBSan `rocksdb_test` runs each passed 18/18. The instrumented run used
the existing RocksDB `check_malloc_usable_size=0` compatibility setting.

Evidence: `/home/loghyr/obj/reffs-rocksdb-inode-refusal-20261229/` contains
the initial and final ordinary logs and the instrumented build/test logs.
This is an offline metadata recovery test; it does not qualify live NFS,
cross-version migration, or a production V4 store.
