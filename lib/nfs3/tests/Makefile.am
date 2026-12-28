# SPDX-FileCopyrightText: 2023 Tom Haynes <loghyr@gmail.com>
# SPDX-License-Identifier: AGPL-3.0-or-later

AM_CFLAGS = -Im4 -I$(top_srcdir)/lib/fs @CHECK_CFLAGS@		\
	$(URCU_CFLAGS) $(URCU_CDS_CFLAGS) $(FUSE_CFLAGS)	\
	$(TIRPC_CFLAGS) $(ZLIB_CFLAGS)				\
	$(JEMALLOC_CFLAGS) $(HDR_HISTOGRAM_CFLAGS)		\
	$(OPENSSL_CFLAGS)					\
	$(ZSTD_CFLAGS)						\
	-I$(top_srcdir)/lib/include				\
	-I$(top_srcdir)/lib/tests				\
	-I$(top_srcdir)/lib/fs/tests			\
	-I$(top_srcdir)/lib/nfs4/tests			\
	-I$(top_builddir)/lib/xdr				\
	-I$(top_builddir)/lib/rpc/tests

LDADD = \
	@CHECK_LIBS@					\
	$(top_builddir)/lib/nfs4/tests/libdstore_mock.la \
	$(top_builddir)/lib/tests/libreffs_test.la	\
	$(top_builddir)/lib/fs/tests/libreffs_fs_test.la \
	$(top_builddir)/lib/nfs3/libreffs_nfs3.la	\
	$(top_builddir)/lib/nfs4/server/libreffs_nfs4_server.la \
	$(top_builddir)/lib/nfs4/dstore/libreffs_dstore.la \
	$(top_builddir)/lib/nfs4/ps/libreffs_nfs4_ps.la \
	$(top_builddir)/lib/ec/libreffs_ec.la		\
	$(top_builddir)/lib/nfs4/client/libreffs_nfs4_client.la \
	$(top_builddir)/lib/tls/libreffs_tls.la	\
	$(top_builddir)/lib/nlm/libnlm.la		\
	$(top_builddir)/lib/nsm/libnsm.la		\
	$(top_builddir)/lib/fs/libreffs_fs.la		\
	$(top_builddir)/lib/rpc/libreffs_rpc.la		\
	$(top_builddir)/lib/io/libreffs_io.la		\
	$(top_builddir)/lib/utils/libreffs_utils.la	\
	$(top_builddir)/lib/trace/libreffs_trace.la	\
	$(top_builddir)/lib/backends/libbackends.la	\
	$(top_builddir)/lib/xdr/libreffs_xdr.la		\
	-lxxhash					\
	-lpthread					\
	$(URCU_LIBS) $(URCU_CDS_LIBS) $(FUSE_LIBS)	\
	$(TIRPC_LIBS) $(ZLIB_LIBS) $(UUID_LIBS) \
	$(OPENSSL_LIBS)					\
	$(URING_LIBS)					\
	$(ZSTD_LIBS)					\
	$(HDR_HISTOGRAM_LIBS) $(JEMALLOC_LIBS)

check_PROGRAMS = $(TESTS)

TESTS = inband_layout_test
