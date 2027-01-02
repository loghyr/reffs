# SPDX-FileCopyrightText: 2023 Tom Haynes <loghyr@gmail.com>
# SPDX-License-Identifier: AGPL-3.0-or-later

ACLOCAL_AMFLAGS = -Im4

REFFS_GIT_VERSION = $(shell git -C $(top_srcdir) describe --always --dirty 2>/dev/null || echo "unknown")

# `lib/nfs4/client` is in the include path because reffsd's proxy-server
# startup opens an MDS-facing client session (ec_client.h).  This does
# not cross the lib/nfs4/include layering boundary -- client/ is a
# sibling library, not the server-side headers.
AM_CFLAGS = \
	-DREFFS_GIT_VERSION='"$(REFFS_GIT_VERSION)"' \
	-I$(top_srcdir)/lib/include	\
	-I$(top_srcdir)/lib/nfs3		\
	-I$(top_srcdir)/lib/nlm		\
	-I$(top_srcdir)/lib/nsm		\
	-I$(top_srcdir)/lib/nfs4/client	\
	-I$(top_srcdir)/lib/nfs4/dstore	\
	-I$(top_srcdir)/lib/nfs4/ps	\
	-I$(top_builddir)/lib/xdr	\
	-I$(top_srcdir)/third_party/tomlc99	\
	$(TIRPC_CFLAGS)			\
	@CHECK_CFLAGS@			\
	$(URCU_CFLAGS)			\
	$(URCU_CDS_CFLAGS)		\
	$(FUSE_CFLAGS)			\
	$(ZLIB_CFLAGS)			\
	$(URING_CFLAGS)			\
	$(PTHREAD_CFLAGS)		\
	$(OPENSSL_CFLAGS)		\
	$(HDR_HISTOGRAM_CFLAGS)		\
	$(ZSTD_CFLAGS)			\
	$(JEMALLOC_FLAGS)

LDADD = \
	$(top_builddir)/lib/nfs4/server/libreffs_nfs4_server.la	\
	$(top_builddir)/lib/nfs4/dstore/libreffs_dstore.la	\
	$(top_builddir)/lib/nfs4/ps/libreffs_nfs4_ps_sb.la	\
	$(top_builddir)/lib/nfs4/ps/libreffs_nfs4_ps.la		\
	$(top_builddir)/lib/nfs4/client/libreffs_nfs4_client.la	\
	$(top_builddir)/lib/tls/libreffs_tls.la			\
	$(top_builddir)/lib/ec/libreffs_ec.la			\
	$(top_builddir)/lib/nfs3/libreffs_nfs3.la		\
	$(top_builddir)/lib/mount3/libreffs_mount3.la	\
	$(top_builddir)/lib/nlm/libnlm.la		\
	$(top_builddir)/lib/nsm/libnsm.la		\
	$(top_builddir)/lib/probe1/libreffs_probe1.la	\
	$(top_builddir)/lib/fs/libreffs_fs.la		\
	$(top_builddir)/lib/rpc/libreffs_rpc.la		\
	$(top_builddir)/lib/io/libreffs_io.la		\
	$(top_builddir)/lib/config/libreffs_config.la	\
	$(top_builddir)/lib/utils/libreffs_utils.la	\
	$(top_builddir)/lib/trace/libreffs_trace.la	\
	$(top_builddir)/lib/backends/libbackends.la	\
	$(top_builddir)/lib/xdr/libreffs_xdr.la		\
	$(TIRPC_LIBS)					\
	$(PTHREAD_LIBS)					\
	$(UUID_LIBS)					\
	$(URCU_LIBS)					\
	$(URCU_CDS_LIBS)				\
	$(XXHASH_LIBS)					\
	$(ZLIB_LIBS)					\
	$(URING_LIBS)					\
	$(FUSE_LIBS)					\
	$(OPENSSL_LIBS)					\
	$(HDR_HISTOGRAM_LIBS)				\
	$(ZSTD_LIBS)					\
	$(JEMALLOC_LIBS)

reffsd_SOURCES = reffsd.c
reffsd_LDADD = $(LDADD)

reffs_probe1_clnt_SOURCES = probe1_client.c
reffs_probe1_clnt_LDADD = $(LDADD)

reffs_registry_tool_SOURCES = reffs_registry_tool.c reffs_registry_counter.c
reffs_registry_tool_LDADD = $(LDADD) $(ROCKSDB_LIBS)

check_PROGRAMS = probe1_native_scope_test
TESTS = probe1_native_scope_test
probe1_native_scope_test_SOURCES = probe1_native_scope_test.c
probe1_native_scope_test_CFLAGS = $(AM_CFLAGS) \
	-I$(top_srcdir)/lib/fs/tests -I$(top_srcdir)/lib/tests
probe1_native_scope_test_LDADD = \
	$(top_builddir)/lib/fs/tests/libreffs_fs_test.la \
	$(top_builddir)/lib/tests/libreffs_test.la \
	$(LDADD) $(CHECK_LIBS)

if HAVE_ROCKSDB
check_PROGRAMS += reffs_registry_counter_test
TESTS += reffs_registry_counter_test
reffs_registry_counter_test_SOURCES = \
	reffs_registry_counter_test.c reffs_registry_counter.c
reffs_registry_counter_test_LDADD = $(LDADD) $(CHECK_LIBS) $(ROCKSDB_LIBS)
endif

bin_PROGRAMS = \
	reffsd \
	reffs_probe1_clnt \
	reffs_registry_tool

EXTRA_DIST = asan_reffsd.sh asan-suppressions.txt
dist_data_DATA = asan-suppressions.txt
dist_bin_SCRIPTS = asan_reffsd.sh

all-local:
	@if [ "$(top_srcdir)" != "$(top_builddir)" ]; then \
		$(INSTALL_DATA) $(top_srcdir)/src/asan-suppressions.txt $(top_builddir)/src/asan-suppressions.txt; \
		cp $(top_srcdir)/src/asan_reffsd.sh $(top_builddir)/src/; \
		chmod +x $(top_builddir)/src/asan_reffsd.sh; \
	fi
