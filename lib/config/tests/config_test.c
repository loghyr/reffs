/*
 * SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/*
 * config_test.c -- unit tests for lib/config/config.c
 *
 * Tests:
 *   defaults  -- reffs_config_defaults() fills expected values
 *   load      -- reffs_config_load() parses TOML and overrides defaults
 *   helpers   -- reffs_role_str() and reffs_role_exchgid_flags()
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <check.h>

#include "nfsv42_xdr.h"
#include "reffs/settings.h"
#include "libreffs_test.h"

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

/*
 * Write a string to a temp file and return the path (caller must
 * unlink + free).  Returns NULL on error.
 */
static char *write_toml(const char *content)
{
	char *path = strdup("/tmp/reffs_config_test_XXXXXX");
	int fd = mkstemp(path);
	if (fd < 0) {
		free(path);
		return NULL;
	}
	if (write(fd, content, strlen(content)) < 0) {
		close(fd);
		unlink(path);
		free(path);
		return NULL;
	}
	close(fd);
	return path;
}

/* ------------------------------------------------------------------ */
/* defaults                                                            */
/* ------------------------------------------------------------------ */

START_TEST(test_defaults_port)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);
	ck_assert_int_eq(cfg.port, 2049);
}
END_TEST

START_TEST(test_defaults_role)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);
	ck_assert_int_eq(cfg.role, REFFS_ROLE_STANDALONE);
}
END_TEST

/*
 * probe_port defaults to the XDR-pinned PROBE_PORT (20490).  Config
 * surface lets operators override it so two reffsd on the same host
 * can pick non-conflicting admin ports.
 */
START_TEST(test_defaults_probe_port)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);
	ck_assert_int_eq(cfg.probe_port, 20490);
}
END_TEST

/*
 * [server] probe_port overrides the default; covers the same TOML
 * path as test_load_server_port but for the probe listener.
 */
START_TEST(test_load_server_probe_port)
{
	struct reffs_config cfg;

	reffs_config_defaults(&cfg);

	char *path = write_toml("[server]\nprobe_port = 30491\n");

	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_int_eq(cfg.probe_port, 30491);

	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_defaults_minor_versions)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);
	ck_assert_uint_eq(cfg.n_minor_versions, 2);
	ck_assert_int_eq(cfg.minor_versions[0], 1);
	ck_assert_int_eq(cfg.minor_versions[1], 2);
}
END_TEST

START_TEST(test_defaults_grace_period)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);
	ck_assert_uint_eq(cfg.grace_period, 45);
}
END_TEST

START_TEST(test_defaults_chunk_lifecycle_delay_counts)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);
	ck_assert_uint_eq(cfg.test_chunk_write_delay_count, 0);
	ck_assert_uint_eq(cfg.test_chunk_finalize_delay_count, 0);
	ck_assert_uint_eq(cfg.test_chunk_commit_delay_count, 0);
}
END_TEST

START_TEST(test_defaults_tls_off)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);
	ck_assert(!cfg.tls);
}
END_TEST

START_TEST(test_defaults_backend_ram)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);
	ck_assert_int_eq(cfg.backend_type, REFFS_BACKEND_RAM);
}
END_TEST

START_TEST(test_defaults_log_level_info)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);
	ck_assert_int_eq(cfg.log_level, REFFS_LOG_INFO);
}
END_TEST

START_TEST(test_defaults_one_export)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);
	ck_assert_uint_eq(cfg.nexports, 1);
	ck_assert_str_eq(cfg.exports[0].path, "/");
	/* Default: one "*" catch-all rule, rw, sys */
	ck_assert_uint_eq(cfg.exports[0].nrules, 1);
	ck_assert_str_eq(cfg.exports[0].rules[0].match, "*");
	ck_assert(cfg.exports[0].rules[0].rw);
	ck_assert(!cfg.exports[0].rules[0].root_squash);
	ck_assert_uint_eq(cfg.exports[0].rules[0].nflavors, 1);
	ck_assert_int_eq(cfg.exports[0].rules[0].flavors[0], REFFS_AUTH_SYS);
}
END_TEST

START_TEST(test_defaults_iouring_sizes)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);
	ck_assert_uint_eq(cfg.network_sq_size, 2048);
	ck_assert_uint_eq(cfg.network_cq_size, 8192);
	ck_assert_uint_eq(cfg.backend_sq_size, 512);
	ck_assert_uint_eq(cfg.backend_cq_size, 2048);
}
END_TEST

/* ------------------------------------------------------------------ */
/* load -- empty file leaves defaults intact                            */
/* ------------------------------------------------------------------ */

START_TEST(test_load_empty_file)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml("");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_int_eq(cfg.port, 2049);
	ck_assert_int_eq(cfg.role, REFFS_ROLE_STANDALONE);

	unlink(path);
	free(path);
}
END_TEST

/* ------------------------------------------------------------------ */
/* load -- [server] overrides                                           */
/* ------------------------------------------------------------------ */

START_TEST(test_load_server_port)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml("[server]\nport = 2050\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_int_eq(cfg.port, 2050);

	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_load_server_chunk_lifecycle_delay_counts)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml("[server]\n"
				"test_chunk_write_delay_count = 3\n"
				"test_chunk_finalize_delay_count = 2\n"
				"test_chunk_commit_delay_count = 1\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_uint_eq(cfg.test_chunk_write_delay_count, 3);
	ck_assert_uint_eq(cfg.test_chunk_finalize_delay_count, 2);
	ck_assert_uint_eq(cfg.test_chunk_commit_delay_count, 1);

	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_load_server_role_mds)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml("[server]\nrole = \"mds\"\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_int_eq(cfg.role, REFFS_ROLE_MDS);

	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_load_server_role_ds_erasure)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml("[server]\nrole = \"ds_erasure\"\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_int_eq(cfg.role, REFFS_ROLE_DS_ERASURE);

	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_load_server_tls)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml("[server]\ntls = true\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert(cfg.tls);

	unlink(path);
	free(path);
}
END_TEST

/*
 * [server] register_with_rpcbind defaults to true.  This pins the
 * upgrade-safe default for NFSv3 MOUNT auto-discovery; an admin who
 * upgrades reffsd into an existing rpcbind environment without
 * reading the changelog must continue to see MOUNT discovery work.
 */
START_TEST(test_defaults_register_with_rpcbind_true)
{
	struct reffs_config cfg;

	reffs_config_defaults(&cfg);
	ck_assert(cfg.register_with_rpcbind);
}
END_TEST

START_TEST(test_load_server_register_with_rpcbind_true)
{
	struct reffs_config cfg;

	reffs_config_defaults(&cfg);

	char *path = write_toml("[server]\nregister_with_rpcbind = true\n");

	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert(cfg.register_with_rpcbind);

	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_load_server_register_with_rpcbind_false)
{
	struct reffs_config cfg;

	reffs_config_defaults(&cfg);

	char *path = write_toml("[server]\nregister_with_rpcbind = false\n");

	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert(!cfg.register_with_rpcbind);

	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_load_server_log_level_debug)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml("[server]\nlog_level = \"debug\"\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_int_eq(cfg.log_level, REFFS_LOG_DEBUG);

	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_load_server_minor_versions)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml("[server]\nminor_versions = [2]\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_uint_eq(cfg.n_minor_versions, 1);
	ck_assert_int_eq(cfg.minor_versions[0], 2);

	unlink(path);
	free(path);
}
END_TEST

/* ------------------------------------------------------------------ */
/* load -- [backend] overrides                                          */
/* ------------------------------------------------------------------ */

START_TEST(test_load_backend_posix)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path =
		write_toml("[backend]\ntype = \"posix\"\npath = \"/data\"\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_int_eq(cfg.backend_type, REFFS_BACKEND_POSIX);
	ck_assert_str_eq(cfg.backend_path, "/data");

	unlink(path);
	free(path);
}
END_TEST

/* ------------------------------------------------------------------ */
/* load -- [[export]] overrides                                         */
/* ------------------------------------------------------------------ */

START_TEST(test_load_export_basic)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml("[[export]]\n"
				"path = \"/exports/data\"\n"
				"\n"
				"    [[export.clients]]\n"
				"    match       = \"192.168.1.0/24\"\n"
				"    access      = \"ro\"\n"
				"    root_squash = true\n"
				"    flavors     = [\"krb5\"]\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_uint_eq(cfg.nexports, 1);
	ck_assert_str_eq(cfg.exports[0].path, "/exports/data");
	ck_assert_uint_eq(cfg.exports[0].nrules, 1);
	ck_assert_str_eq(cfg.exports[0].rules[0].match, "192.168.1.0/24");
	ck_assert(!cfg.exports[0].rules[0].rw); /* access=ro */
	ck_assert(cfg.exports[0].rules[0].root_squash);
	ck_assert_uint_eq(cfg.exports[0].rules[0].nflavors, 1);
	ck_assert_int_eq(cfg.exports[0].rules[0].flavors[0], REFFS_AUTH_KRB5);

	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_load_export_multiple_flavors)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml(
		"[[export]]\n"
		"path = \"/\"\n"
		"\n"
		"    [[export.clients]]\n"
		"    match   = \"*\"\n"
		"    flavors = [\"sys\", \"krb5\", \"krb5i\", \"krb5p\"]\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_uint_eq(cfg.exports[0].nrules, 1);
	ck_assert_uint_eq(cfg.exports[0].rules[0].nflavors, 4);
	ck_assert_int_eq(cfg.exports[0].rules[0].flavors[0], REFFS_AUTH_SYS);
	ck_assert_int_eq(cfg.exports[0].rules[0].flavors[1], REFFS_AUTH_KRB5);
	ck_assert_int_eq(cfg.exports[0].rules[0].flavors[2], REFFS_AUTH_KRB5I);
	ck_assert_int_eq(cfg.exports[0].rules[0].flavors[3], REFFS_AUTH_KRB5P);

	unlink(path);
	free(path);
}
END_TEST

/*
 * Intent: an export with multiple [[export.clients]] rules is parsed
 * in order with the correct per-rule options.
 */
START_TEST(test_load_export_multi_rule)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml("[[export]]\n"
				"path = \"/multi\"\n"
				"\n"
				"    [[export.clients]]\n"
				"    match       = \"10.0.0.0/8\"\n"
				"    access      = \"rw\"\n"
				"    root_squash = false\n"
				"    flavors     = [\"sys\"]\n"
				"\n"
				"    [[export.clients]]\n"
				"    match       = \"*\"\n"
				"    access      = \"ro\"\n"
				"    root_squash = true\n"
				"    flavors     = [\"krb5\"]\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_uint_eq(cfg.nexports, 1);
	ck_assert_uint_eq(cfg.exports[0].nrules, 2);
	/* First rule */
	ck_assert_str_eq(cfg.exports[0].rules[0].match, "10.0.0.0/8");
	ck_assert(cfg.exports[0].rules[0].rw);
	ck_assert(!cfg.exports[0].rules[0].root_squash);
	ck_assert_int_eq(cfg.exports[0].rules[0].flavors[0], REFFS_AUTH_SYS);
	/* Second rule */
	ck_assert_str_eq(cfg.exports[0].rules[1].match, "*");
	ck_assert(!cfg.exports[0].rules[1].rw);
	ck_assert(cfg.exports[0].rules[1].root_squash);
	ck_assert_int_eq(cfg.exports[0].rules[1].flavors[0], REFFS_AUTH_KRB5);

	unlink(path);
	free(path);
}
END_TEST

/* ------------------------------------------------------------------ */
/* load -- default_coding (per-export encoding selection)                  */
/*                                                                      */
/* Per-export default coding configuration.                             */
/* ------------------------------------------------------------------ */

/*
 * Absent default_coding -> spec is zero-initialised, which the
 * LAYOUTGET dispatch interprets as PASSTHROUGH with k = ss_layout_width.
 * This pins today's behaviour (no per-export encoding config required).
 */
START_TEST(test_config_default_coding_absent)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml("[[export]]\n"
				"path = \"/no-coding\"\n"
				"\n"
				"    [[export.clients]]\n"
				"    match = \"*\"\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_uint_eq(cfg.nexports, 1);
	ck_assert(reffs_coding_spec_is_unset(&cfg.exports[0].default_coding));

	unlink(path);
	free(path);
}
END_TEST

/*
 * "passthrough" (no :K+M) -> PASSTHROUGH encoding, k = m = 0.
 * Explicit form of the absent-field default.
 */
START_TEST(test_config_default_coding_passthrough)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml("[[export]]\n"
				"path = \"/pt\"\n"
				"default_coding = \"passthrough\"\n"
				"\n"
				"    [[export.clients]]\n"
				"    match = \"*\"\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_int_eq(cfg.exports[0].default_coding.cs_encoding_type,
			 REFFS_ENCODING_PASSTHROUGH);
	ck_assert_uint_eq(cfg.exports[0].default_coding.cs_k, 0);
	ck_assert_uint_eq(cfg.exports[0].default_coding.cs_m, 0);

	unlink(path);
	free(path);
}
END_TEST

/*
 * "rs:4+2" -> REFFS_ENCODING_RS_VANDERMONDE, k=4, m=2.
 * The canonical Bucket 2 bench setting.
 */
START_TEST(test_config_default_coding_rs_4_2)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml("[[export]]\n"
				"path = \"/rs42\"\n"
				"default_coding = \"rs:4+2\"\n"
				"\n"
				"    [[export.clients]]\n"
				"    match = \"*\"\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_int_eq(cfg.exports[0].default_coding.cs_encoding_type,
			 REFFS_ENCODING_RS_VANDERMONDE);
	ck_assert_uint_eq(cfg.exports[0].default_coding.cs_k, 4);
	ck_assert_uint_eq(cfg.exports[0].default_coding.cs_m, 2);

	unlink(path);
	free(path);
}
END_TEST

/*
 * "mojette-sys:8+2" -> REFFS_ENCODING_MOJETTE_SYSTEMATIC, k=8, m=2.
 * Wider geometry recommended for storage-efficient deployments
 * (per ec_benchmark_full_report.md S8 conclusion 6).
 */
START_TEST(test_config_default_coding_mojette_sys_8_2)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml("[[export]]\n"
				"path = \"/moj82\"\n"
				"default_coding = \"mojette-sys:8+2\"\n"
				"\n"
				"    [[export.clients]]\n"
				"    match = \"*\"\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_int_eq(cfg.exports[0].default_coding.cs_encoding_type,
			 REFFS_ENCODING_MOJETTE_SYSTEMATIC);
	ck_assert_uint_eq(cfg.exports[0].default_coding.cs_k, 8);
	ck_assert_uint_eq(cfg.exports[0].default_coding.cs_m, 2);

	unlink(path);
	free(path);
}
END_TEST

/*
 * Invalid encoding name -> spec stays zero (TRACE, no parse failure).
 * Forgiving parser per existing TOML pattern (layout_types,
 * dstores all skip unknown values rather than abort).
 */
START_TEST(test_config_default_coding_invalid_encoding)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml("[[export]]\n"
				"path = \"/bad\"\n"
				"default_coding = \"bogus:4+2\"\n"
				"\n"
				"    [[export.clients]]\n"
				"    match = \"*\"\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert(reffs_coding_spec_is_unset(&cfg.exports[0].default_coding));

	unlink(path);
	free(path);
}
END_TEST

/*
 * Malformed format ("rs" missing :K+M, "rs:4" missing +M,
 * "rs:0+2" k=0 invalid) -> all leave spec zero (TRACE).
 * Three sub-cases packed into one test to keep total count <= 7.
 */
START_TEST(test_config_default_coding_invalid_format)
{
	struct reffs_config cfg;
	char *path;

	/* "rs" -- no colon, encoding is not passthrough */
	reffs_config_defaults(&cfg);
	path = write_toml("[[export]]\n"
			  "path = \"/m1\"\n"
			  "default_coding = \"rs\"\n");
	ck_assert_ptr_nonnull(path);
	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert(reffs_coding_spec_is_unset(&cfg.exports[0].default_coding));
	unlink(path);
	free(path);

	/* "rs:4" -- missing +M */
	reffs_config_defaults(&cfg);
	path = write_toml("[[export]]\n"
			  "path = \"/m2\"\n"
			  "default_coding = \"rs:4\"\n");
	ck_assert_ptr_nonnull(path);
	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert(reffs_coding_spec_is_unset(&cfg.exports[0].default_coding));
	unlink(path);
	free(path);

	/* "rs:0+2" -- k=0 invalid */
	reffs_config_defaults(&cfg);
	path = write_toml("[[export]]\n"
			  "path = \"/m3\"\n"
			  "default_coding = \"rs:0+2\"\n");
	ck_assert_ptr_nonnull(path);
	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert(reffs_coding_spec_is_unset(&cfg.exports[0].default_coding));
	unlink(path);
	free(path);

	/* "passthrough:4+2" -- PASSTHROUGH with m > 0 invalid */
	reffs_config_defaults(&cfg);
	path = write_toml("[[export]]\n"
			  "path = \"/m4\"\n"
			  "default_coding = \"passthrough:4+2\"\n");
	ck_assert_ptr_nonnull(path);
	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert(reffs_coding_spec_is_unset(&cfg.exports[0].default_coding));
	unlink(path);
	free(path);
}
END_TEST

/*
 * "mirrored:3+0" -> REFFS_ENCODING_REPLICATED, k=3, m=0.
 *
 * K+0 is the only form that describes replication, and the old
 * "M == 0 IFF PASSTHROUGH" invariant rejected it -- so an export
 * could not declare itself replicated, and LAYOUTGET derived
 * PASSTHROUGH from geometry instead while the client wrote chunks.
 */
START_TEST(test_config_default_coding_mirrored)
{
	struct reffs_config cfg;

	reffs_config_defaults(&cfg);

	char *path = write_toml("[[export]]\n"
				"path = \"/mir\"\n"
				"default_coding = \"mirrored:3+0\"\n"
				"\n"
				"    [[export.clients]]\n"
				"    match = \"*\"\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_int_eq(cfg.exports[0].default_coding.cs_encoding_type,
			 REFFS_ENCODING_REPLICATED);
	ck_assert_uint_eq(cfg.exports[0].default_coding.cs_k, 3);
	ck_assert_uint_eq(cfg.exports[0].default_coding.cs_m, 0);

	unlink(path);
	free(path);
}
END_TEST

/*
 * Replication has no parity shards and needs a positive copy count.
 * Invalid shapes leave the spec unset.
 */
START_TEST(test_config_default_coding_mirrored_invalid)
{
	struct reffs_config cfg;
	char *path;

	/* Parity shards on a parityless encoding. */
	reffs_config_defaults(&cfg);
	path = write_toml("[[export]]\n"
			  "path = \"/mi1\"\n"
			  "default_coding = \"mirrored:3+1\"\n");
	ck_assert_ptr_nonnull(path);
	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert(reffs_coding_spec_is_unset(&cfg.exports[0].default_coding));
	unlink(path);
	free(path);

	/* Zero copies cannot represent a REPLICATED value. */
	reffs_config_defaults(&cfg);
	path = write_toml("[[export]]\n"
			  "path = \"/mi2\"\n"
			  "default_coding = \"mirrored:0+0\"\n");
	ck_assert_ptr_nonnull(path);
	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert(reffs_coding_spec_is_unset(&cfg.exports[0].default_coding));
	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_config_default_coding_single_copy_replicated)
{
	struct reffs_config cfg;
	char *path;

	reffs_config_defaults(&cfg);
	path = write_toml("[[export]]\n"
			  "path = \"/mi_single\"\n"
			  "default_coding = \"mirrored:1+0\"\n");
	ck_assert_ptr_nonnull(path);
	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_uint_eq(cfg.exports[0].default_coding.cs_encoding_type,
			  REFFS_ENCODING_REPLICATED);
	ck_assert_uint_eq(cfg.exports[0].default_coding.cs_k, 1);
	ck_assert_uint_eq(cfg.exports[0].default_coding.cs_m, 0);
	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_config_default_coding_xor_parity_shape)
{
	struct reffs_config cfg;
	char *path;

	reffs_config_defaults(&cfg);
	path = write_toml("[[export]]\n"
			  "path = \"/xor_valid\"\n"
			  "default_coding = \"xor-parity:1+1\"\n");
	ck_assert_ptr_nonnull(path);
	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_uint_eq(cfg.exports[0].default_coding.cs_encoding_type,
			  REFFS_ENCODING_XOR_PARITY);
	ck_assert_uint_eq(cfg.exports[0].default_coding.cs_k, 1);
	ck_assert_uint_eq(cfg.exports[0].default_coding.cs_m, 1);
	unlink(path);
	free(path);

	reffs_config_defaults(&cfg);
	path = write_toml("[[export]]\n"
			  "path = \"/xor_invalid\"\n"
			  "default_coding = \"xor-parity:3+2\"\n");
	ck_assert_ptr_nonnull(path);
	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert(reffs_coding_spec_is_unset(&cfg.exports[0].default_coding));
	unlink(path);
	free(path);
}
END_TEST

/*
 * k + m exceeds LAYOUT_SEG_MAX_FILES (32) -> spec stays zero.
 * The supported cap is 32; this test pins the right boundary.
 * Try k+m = 33 (one over the cap).
 */
START_TEST(test_config_default_coding_max_k_m)
{
	struct reffs_config cfg;
	char *path;

	/* k=31 m=2 -> k+m=33 over LAYOUT_SEG_MAX_FILES=32 */
	reffs_config_defaults(&cfg);
	path = write_toml("[[export]]\n"
			  "path = \"/big\"\n"
			  "default_coding = \"rs:31+2\"\n");
	ck_assert_ptr_nonnull(path);
	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert(reffs_coding_spec_is_unset(&cfg.exports[0].default_coding));
	unlink(path);
	free(path);

	/* k=30 m=2 -> k+m=32 == cap, should succeed */
	reffs_config_defaults(&cfg);
	path = write_toml("[[export]]\n"
			  "path = \"/edge\"\n"
			  "default_coding = \"rs:30+2\"\n");
	ck_assert_ptr_nonnull(path);
	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_int_eq(cfg.exports[0].default_coding.cs_encoding_type,
			 REFFS_ENCODING_RS_VANDERMONDE);
	ck_assert_uint_eq(cfg.exports[0].default_coding.cs_k, 30);
	ck_assert_uint_eq(cfg.exports[0].default_coding.cs_m, 2);
	unlink(path);
	free(path);
}
END_TEST

/* ------------------------------------------------------------------ */
/* load -- [[data_server]] entries                                      */
/* ------------------------------------------------------------------ */

START_TEST(test_load_data_server_single)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml("[[data_server]]\n"
				"id      = 42\n"
				"address = \"192.168.2.105\"\n"
				"path    = \"/ds1\"\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_uint_eq(cfg.ndata_servers, 1);
	ck_assert_uint_eq(cfg.data_servers[0].id, 42);
	ck_assert_str_eq(cfg.data_servers[0].address, "192.168.2.105");
	ck_assert_str_eq(cfg.data_servers[0].path, "/ds1");

	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_load_data_server_multiple)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml("[[data_server]]\n"
				"id      = 100\n"
				"address = \"192.168.2.105\"\n"
				"path    = \"/foo\"\n"
				"\n"
				"[[data_server]]\n"
				"id      = 200\n"
				"address = \"192.168.2.106\"\n"
				"path    = \"/bar\"\n"
				"\n"
				"[[data_server]]\n"
				"id      = 300\n"
				"address = \"10.0.0.1\"\n"
				"path    = \"/baz\"\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_uint_eq(cfg.ndata_servers, 3);
	ck_assert_uint_eq(cfg.data_servers[0].id, 100);
	ck_assert_str_eq(cfg.data_servers[0].address, "192.168.2.105");
	ck_assert_str_eq(cfg.data_servers[0].path, "/foo");
	ck_assert_uint_eq(cfg.data_servers[1].id, 200);
	ck_assert_str_eq(cfg.data_servers[1].address, "192.168.2.106");
	ck_assert_str_eq(cfg.data_servers[1].path, "/bar");
	ck_assert_uint_eq(cfg.data_servers[2].id, 300);
	ck_assert_str_eq(cfg.data_servers[2].address, "10.0.0.1");
	ck_assert_str_eq(cfg.data_servers[2].path, "/baz");

	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_load_data_server_none)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml("[server]\nrole = \"mds\"\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_uint_eq(cfg.ndata_servers, 0);

	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_load_data_server_mount_port)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	/* Separate mountd port for a knfsd DS (port = nfsd). */
	char *path = write_toml("[[data_server]]\n"
				"id         = 42\n"
				"address    = \"169.254.0.5\"\n"
				"path       = \"/ds1\"\n"
				"port       = 3049\n"
				"mount_port = 20048\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_uint_eq(cfg.ndata_servers, 1);
	ck_assert_uint_eq(cfg.data_servers[0].port, 3049);
	ck_assert_uint_eq(cfg.data_servers[0].mount_port, 20048);

	unlink(path);
	free(path);
}
END_TEST

static const char prototype_config_prefix[] =
	"[[data_server]]\n"
	"id = 7\n"
	"address = \"192.0.2.7\"\n"
	"path = \"/kernel-ds\"\n"
	"[data_server.prototype_registration]\n"
	"fixed_inventory = true\n"
	"auth_domain = \"client.example\"\n"
	"store_uuid = \"00112233445566778899aabbccddeeff\"\n"
	"binding_token = \"000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\"\n"
	"chunk_size = 4096\n"
	"data_count = 1\n"
	"parity_count = 1\n"
	"writer_id = 17\n"
	"pnfs_clientid = 23\n"
	"[[data_server.prototype_registration.objects]]\n"
	"name = \"ffv2-member-0\"\n"
	"ordinary_handle = \"01020304\"\n"
	"persisted_handle = \"101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f\"\n"
	"[[data_server.prototype_registration.objects]]\n"
	"name = \"ffv2-member-1\"\n"
	"ordinary_handle = \"05060708\"\n"
	"persisted_handle = \"303132333435363738393a3b3c3d3e3f404142434445464748494a4b4c4d4e4f\"\n";

START_TEST(test_load_prototype_registration)
{
	struct reffs_config cfg;
	char *path;

	reffs_config_defaults(&cfg);
	path = write_toml(prototype_config_prefix);
	ck_assert_ptr_nonnull(path);
	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert(cfg.data_servers[0].prototype_registration.enabled);
	ck_assert(cfg.data_servers[0].prototype_registration.fixed_inventory);
	ck_assert_str_eq(
		cfg.data_servers[0].prototype_registration.objects[0].name,
		"ffv2-member-0");
	ck_assert_str_eq(cfg.data_servers[0].prototype_registration.auth_domain,
			 "client.example");
	ck_assert_uint_eq(
		cfg.data_servers[0].prototype_registration.object_count, 2);
	ck_assert_uint_eq(cfg.data_servers[0]
				  .prototype_registration.objects[1]
				  .ordinary_handle_len,
			  4);
	ck_assert_uint_eq(
		cfg.data_servers[0].prototype_registration.binding_token[31],
		0x1f);
	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_load_prototype_chunk_size_bounds)
{
	static const char old_value[] = "chunk_size = 4096";
	static const struct {
		uint32_t size;
		int expected;
	} cases[] = {
		{ 63, -EINVAL },
		{ 64, 0 },
		{ 4096, 0 },
		{ REFFS_CONFIG_PROTOTYPE_MAX_CHUNK_SIZE + 1, -EINVAL },
	};
	const char *position = strstr(prototype_config_prefix, old_value);
	char text[4096];

	ck_assert_ptr_nonnull(position);
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		struct reffs_config cfg;
		char *path;

		snprintf(text, sizeof(text), "%.*schunk_size = %u%s",
			 (int)(position - prototype_config_prefix),
			 prototype_config_prefix, cases[i].size,
			 position + strlen(old_value));
		reffs_config_defaults(&cfg);
		path = write_toml(text);
		ck_assert_ptr_nonnull(path);
		ck_assert_int_eq(reffs_config_load(&cfg, path),
				 cases[i].expected);
		unlink(path);
		free(path);
	}
}
END_TEST

START_TEST(test_load_prototype_full_width_pnfs_clientid)
{
	static const char old_value[] = "pnfs_clientid = 23";
	const char *position = strstr(prototype_config_prefix, old_value);
	struct reffs_config cfg;
	char text[4096];
	char *path;

	ck_assert_ptr_nonnull(position);
	snprintf(text, sizeof(text),
		 "%.*spnfs_clientid = \"0xffffffffffffffff\"%s",
		 (int)(position - prototype_config_prefix),
		 prototype_config_prefix, position + strlen(old_value));
	reffs_config_defaults(&cfg);
	path = write_toml(text);
	ck_assert_ptr_nonnull(path);
	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_uint_eq(
		cfg.data_servers[0].prototype_registration.pnfs_clientid,
		UINT64_MAX);
	unlink(path);
	free(path);
}
END_TEST

static void assert_bad_prototype_config(const char *text)
{
	struct reffs_config cfg;
	char *path;

	reffs_config_defaults(&cfg);
	path = write_toml(text);
	ck_assert_ptr_nonnull(path);
	ck_assert_int_eq(reffs_config_load(&cfg, path), -EINVAL);
	unlink(path);
	free(path);
}

static void assert_bad_prototype_identity(const char *auth_domain,
					  const char *store_uuid,
					  const char *binding_token)
{
	char auth_line[512] = "";
	char store_line[256] = "";
	char token_line[256] = "";
	char text[4096];

	if (auth_domain)
		snprintf(auth_line, sizeof(auth_line), "auth_domain=\"%s\"\n",
			 auth_domain);
	if (store_uuid)
		snprintf(store_line, sizeof(store_line), "store_uuid=\"%s\"\n",
			 store_uuid);
	if (binding_token)
		snprintf(token_line, sizeof(token_line),
			 "binding_token=\"%s\"\n", binding_token);
	snprintf(
		text, sizeof(text),
		"[[data_server]]\nid=7\naddress=\"192.0.2.7\"\npath=\"/ds\"\n"
		"[data_server.prototype_registration]\n%s%s%s"
		"chunk_size=4096\ndata_count=1\nparity_count=0\nwriter_id=1\npnfs_clientid=2\n"
		"[[data_server.prototype_registration.objects]]\nordinary_handle=\"01\"\n"
		"persisted_handle=\"101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f\"\n",
		auth_line, store_line, token_line);
	assert_bad_prototype_config(text);
}

START_TEST(test_load_prototype_rejects_missing_identity)
{
	assert_bad_prototype_config(
		"[[data_server]]\nid=7\naddress=\"192.0.2.7\"\npath=\"/ds\"\n"
		"[data_server.prototype_registration]\n"
		"store_uuid=\"00112233445566778899aabbccddeeff\"\n"
		"binding_token=\"000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\"\n"
		"chunk_size=4096\ndata_count=1\nparity_count=0\nwriter_id=1\npnfs_clientid=2\n"
		"[[data_server.prototype_registration.objects]]\nordinary_handle=\"01\"\n"
		"persisted_handle=\"101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f\"\n");
}
END_TEST

START_TEST(test_load_prototype_rejects_bad_hex_lengths_and_digits)
{
	const char *bad_values[] = {
		"00",
		"00112233445566778899aabbccddeef",
		"00112233445566778899aabbccddeeff00",
		"00112233445566778899aabbccddeefg",
	};

	for (size_t i = 0; i < sizeof(bad_values) / sizeof(bad_values[0]);
	     i++) {
		char text[2048];

		snprintf(
			text, sizeof(text),
			"[[data_server]]\nid=7\naddress=\"192.0.2.7\"\npath=\"/ds\"\n"
			"[data_server.prototype_registration]\nauth_domain=\"domain\"\n"
			"store_uuid=\"%s\"\n"
			"binding_token=\"000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\"\n"
			"chunk_size=4096\ndata_count=1\nparity_count=0\nwriter_id=1\npnfs_clientid=2\n"
			"[[data_server.prototype_registration.objects]]\nordinary_handle=\"01\"\n"
			"persisted_handle=\"101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f\"\n",
			bad_values[i]);
		assert_bad_prototype_config(text);
	}
}
END_TEST

START_TEST(test_load_prototype_rejects_bad_auth_domain)
{
	char overlong[REFFS_CONFIG_MAX_AUTH_DOMAIN + 1];
	const char *store = "00112233445566778899aabbccddeeff";
	const char *token =
		"000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";

	memset(overlong, 'a', sizeof(overlong) - 1);
	overlong[sizeof(overlong) - 1] = '\0';
	assert_bad_prototype_identity(NULL, store, token);
	assert_bad_prototype_identity("", store, token);
	assert_bad_prototype_identity(overlong, store, token);
}
END_TEST

START_TEST(test_load_prototype_rejects_bad_binding_token)
{
	const char *bad_values[] = {
		NULL,
		"",
		"000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e",
		"000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f00",
		"000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1g",
	};
	const char *store = "00112233445566778899aabbccddeeff";

	for (size_t i = 0; i < sizeof(bad_values) / sizeof(bad_values[0]); i++)
		assert_bad_prototype_identity("client.example", store,
					      bad_values[i]);
}
END_TEST

START_TEST(test_load_prototype_rejects_absent_store_uuid)
{
	assert_bad_prototype_identity(
		"client.example", NULL,
		"000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
}
END_TEST

START_TEST(test_load_prototype_rejects_second_data_server)
{
	char text[8192];
	char *second;

	snprintf(text, sizeof(text), "%s\n%s", prototype_config_prefix,
		 prototype_config_prefix);
	second = strstr(text + strlen(prototype_config_prefix), "id = 7");
	ck_assert_ptr_nonnull(second);
	second[5] = '8';
	assert_bad_prototype_config(text);
}
END_TEST

/* ------------------------------------------------------------------ */
/* load -- [[proxy_mds]] entries                                        */
/* ------------------------------------------------------------------ */

START_TEST(test_load_proxy_mds_single)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml("[[proxy_mds]]\n"
				"id   = 1\n"
				"port = 4098\n"
				"bind = \"127.0.0.1\"\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_uint_eq(cfg.nproxy_mds, 1);
	ck_assert_uint_eq(cfg.proxy_mds[0].id, 1);
	ck_assert_uint_eq(cfg.proxy_mds[0].port, 4098);
	ck_assert_str_eq(cfg.proxy_mds[0].bind, "127.0.0.1");

	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_load_proxy_mds_multiple)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml("[[proxy_mds]]\n"
				"id   = 1\n"
				"port = 4098\n"
				"\n"
				"[[proxy_mds]]\n"
				"id   = 2\n"
				"port = 4099\n"
				"bind = \"::1\"\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_uint_eq(cfg.nproxy_mds, 2);
	ck_assert_uint_eq(cfg.proxy_mds[0].id, 1);
	ck_assert_uint_eq(cfg.proxy_mds[0].port, 4098);
	ck_assert_str_eq(cfg.proxy_mds[0].bind, "*");
	ck_assert_uint_eq(cfg.proxy_mds[1].id, 2);
	ck_assert_uint_eq(cfg.proxy_mds[1].port, 4099);
	ck_assert_str_eq(cfg.proxy_mds[1].bind, "::1");

	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_load_proxy_mds_none)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml("[server]\nrole = \"mds\"\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_uint_eq(cfg.nproxy_mds, 0);

	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_load_proxy_mds_upstream_defaults)
{
	/*
	 * A [[proxy_mds]] entry that omits mds_port / mds_probe must
	 * get the standard NFS + probe ports (2049, 20490) so that the
	 * MDS-client session in a later phase can open sockets without
	 * admin ceremony for the common case.
	 */
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml("[[proxy_mds]]\n"
				"id      = 1\n"
				"port    = 4098\n"
				"address = \"10.1.1.5\"\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_uint_eq(cfg.nproxy_mds, 1);
	ck_assert_str_eq(cfg.proxy_mds[0].address, "10.1.1.5");
	ck_assert_uint_eq(cfg.proxy_mds[0].mds_port, 2049);
	ck_assert_uint_eq(cfg.proxy_mds[0].mds_probe, 20490);

	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_load_proxy_mds_upstream_explicit)
{
	/*
	 * Explicit mds_port / mds_probe override the defaults, letting
	 * the PS point at an MDS running on non-standard ports (useful
	 * for container deployments that multiplex multiple MDSes on
	 * one host).
	 */
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml("[[proxy_mds]]\n"
				"id        = 2\n"
				"port      = 4099\n"
				"address   = \"fd00::5\"\n"
				"mds_port  = 12049\n"
				"mds_probe = 30490\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_uint_eq(cfg.nproxy_mds, 1);
	ck_assert_str_eq(cfg.proxy_mds[0].address, "fd00::5");
	ck_assert_uint_eq(cfg.proxy_mds[0].mds_port, 12049);
	ck_assert_uint_eq(cfg.proxy_mds[0].mds_probe, 30490);

	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_load_proxy_mds_upstream_absent)
{
	/*
	 * Missing address leaves the field empty string.  Later phases
	 * treat empty address as "upstream unconfigured" rather than
	 * failing reffsd startup, so the listener can still come up and
	 * serve an empty proxy namespace.  This keeps an unconfigured
	 * upstream distinct from a malformed proxy_mds entry.
	 */
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml("[[proxy_mds]]\n"
				"id   = 1\n"
				"port = 4098\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_uint_eq(cfg.nproxy_mds, 1);
	ck_assert_str_eq(cfg.proxy_mds[0].address, "");
	ck_assert_uint_eq(cfg.proxy_mds[0].mds_port, 2049);
	ck_assert_uint_eq(cfg.proxy_mds[0].mds_probe, 20490);

	unlink(path);
	free(path);
}
END_TEST

/* ------------------------------------------------------------------ */
/* load -- [[proxy_mds]] TLS fields                                    */
/* ------------------------------------------------------------------ */

START_TEST(test_load_proxy_mds_tls_omitted_stays_off)
{
	/*
	 * Default for an entry that omits all tls_* keys: tls_mode
	 * stays at OFF (= 0) and the cert/key/ca paths are empty.
	 * Existing configurations and dev/smoke topologies that have no
	 * cert configured must keep working without edits.
	 */
	struct reffs_config cfg;

	reffs_config_defaults(&cfg);

	char *path = write_toml("[[proxy_mds]]\n"
				"id      = 1\n"
				"port    = 4098\n"
				"address = \"10.1.1.5\"\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_uint_eq(cfg.nproxy_mds, 1);
	ck_assert_int_eq((int)cfg.proxy_mds[0].tls_mode,
			 (int)REFFS_PROXY_TLS_OFF);
	ck_assert_str_eq(cfg.proxy_mds[0].tls_cert, "");
	ck_assert_str_eq(cfg.proxy_mds[0].tls_key, "");
	ck_assert_str_eq(cfg.proxy_mds[0].tls_ca, "");

	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_load_proxy_mds_trust_opt_in)
{
	struct reffs_config cfg;
	char *path;

	reffs_config_defaults(&cfg);
	path = write_toml("[[proxy_mds]]\n"
			  "id = 3\n"
			  "port = 4098\n"
			  "address = \"10.1.1.5\"\n"
			  "ffv2_trust_stateid = true\n");
	ck_assert_ptr_nonnull(path);
	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_uint_eq(cfg.nproxy_mds, 1);
	ck_assert(cfg.proxy_mds[0].ffv2_trust_stateid);
	unlink(path);
	free(path);

	reffs_config_defaults(&cfg);
	path = write_toml("[[proxy_mds]]\n"
			  "id = 3\n"
			  "port = 4098\n"
			  "address = \"10.1.1.5\"\n");
	ck_assert_ptr_nonnull(path);
	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert(!cfg.proxy_mds[0].ffv2_trust_stateid);
	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_load_proxy_mds_tls_cert_implies_starttls)
{
	/*
	 * Setting tls_cert + tls_key without an explicit tls_mode
	 * defaults the mode to STARTTLS -- the RFC 9289 default
	 * for upgrading an NFS port that still accepts plain
	 * compounds.  CA path is optional (verify-self-signed
	 * topologies leave it empty).
	 */
	struct reffs_config cfg;

	reffs_config_defaults(&cfg);

	char *path = write_toml("[[proxy_mds]]\n"
				"id       = 3\n"
				"port     = 4098\n"
				"address  = \"10.1.1.5\"\n"
				"tls_cert = \"/etc/reffs/ps.crt\"\n"
				"tls_key  = \"/etc/reffs/ps.key\"\n"
				"tls_ca   = \"/etc/reffs/ca.crt\"\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_uint_eq(cfg.nproxy_mds, 1);
	ck_assert_int_eq((int)cfg.proxy_mds[0].tls_mode,
			 (int)REFFS_PROXY_TLS_STARTTLS);
	ck_assert_str_eq(cfg.proxy_mds[0].tls_cert, "/etc/reffs/ps.crt");
	ck_assert_str_eq(cfg.proxy_mds[0].tls_key, "/etc/reffs/ps.key");
	ck_assert_str_eq(cfg.proxy_mds[0].tls_ca, "/etc/reffs/ca.crt");

	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_load_proxy_mds_tls_mode_direct)
{
	/*
	 * Explicit tls_mode = "direct" picks tls_direct_connect over
	 * the AUTH_TLS NULL probe, used when a TLS-fronted proxy
	 * (haproxy, nginx) wraps the MDS port.
	 */
	struct reffs_config cfg;

	reffs_config_defaults(&cfg);

	char *path = write_toml("[[proxy_mds]]\n"
				"id       = 4\n"
				"port     = 4098\n"
				"address  = \"10.1.1.5\"\n"
				"tls_cert = \"/etc/reffs/ps.crt\"\n"
				"tls_key  = \"/etc/reffs/ps.key\"\n"
				"tls_ca   = \"/etc/reffs/ca.crt\"\n"
				"tls_mode = \"direct\"\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_int_eq((int)cfg.proxy_mds[0].tls_mode,
			 (int)REFFS_PROXY_TLS_DIRECT);
	ck_assert_str_eq(cfg.proxy_mds[0].tls_ca, "/etc/reffs/ca.crt");

	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_load_proxy_mds_tls_cert_without_ca_rejected)
{
	/*
	 * mTLS without a CA bundle silently disables MDS server-cert
	 * verification.  In production that is a downgrade vector.
	 * Require an explicit tls_insecure_no_verify=true opt-in so a
	 * forgotten tls_ca line in production fails closed; the smoke /
	 * self-signed-MDS topology sets the flag and is exercised by
	 * test_load_proxy_mds_tls_cert_no_verify_ok.
	 */
	struct reffs_config cfg;

	reffs_config_defaults(&cfg);

	char *path = write_toml("[[proxy_mds]]\n"
				"id       = 6\n"
				"port     = 4098\n"
				"address  = \"10.1.1.5\"\n"
				"tls_cert = \"/etc/reffs/ps.crt\"\n"
				"tls_key  = \"/etc/reffs/ps.key\"\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), -EINVAL);

	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_load_proxy_mds_tls_cert_no_verify_ok)
{
	/*
	 * Explicit tls_insecure_no_verify=true makes the cert-without-
	 * CA combination valid -- the smoke / self-signed-MDS path.
	 * tls_ca stays empty; mds_session_clnt_open_tls drops to
	 * no_verify=1 only because the operator named the flag.
	 */
	struct reffs_config cfg;

	reffs_config_defaults(&cfg);

	char *path =
		write_toml("[[proxy_mds]]\n"
			   "id                       = 7\n"
			   "port                     = 4098\n"
			   "address                  = \"10.1.1.5\"\n"
			   "tls_cert                 = \"/etc/reffs/ps.crt\"\n"
			   "tls_key                  = \"/etc/reffs/ps.key\"\n"
			   "tls_insecure_no_verify   = true\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert(cfg.proxy_mds[0].tls_insecure_no_verify);
	ck_assert_str_eq(cfg.proxy_mds[0].tls_ca, "");

	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_load_proxy_mds_tls_half_config_rejected)
{
	/*
	 * Half-configured mTLS (cert without key, or key without cert)
	 * is a config error: the SSL handshake cannot complete and an
	 * opaque PS-startup failure would frustrate operators.  Catch
	 * the asymmetry at parse time with -EINVAL.
	 */
	struct reffs_config cfg;

	reffs_config_defaults(&cfg);

	char *path = write_toml("[[proxy_mds]]\n"
				"id       = 5\n"
				"port     = 4098\n"
				"address  = \"10.1.1.5\"\n"
				"tls_cert = \"/etc/reffs/ps.crt\"\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), -EINVAL);

	unlink(path);
	free(path);
}
END_TEST

/* ------------------------------------------------------------------ */
/* load -- [[allowed_ps]] entries                                      */
/* ------------------------------------------------------------------ */

START_TEST(test_load_allowed_ps_single)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml("[[allowed_ps]]\n"
				"principal = \"host/ps.example.com@REALM\"\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_uint_eq(cfg.nallowed_ps, 1);
	ck_assert_str_eq(cfg.allowed_ps[0].principal,
			 "host/ps.example.com@REALM");

	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_load_allowed_ps_multiple)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml("[[allowed_ps]]\n"
				"principal = \"host/ps1.example.com@REALM\"\n"
				"\n"
				"[[allowed_ps]]\n"
				"principal = \"host/ps2.example.com@REALM\"\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_uint_eq(cfg.nallowed_ps, 2);
	ck_assert_str_eq(cfg.allowed_ps[0].principal,
			 "host/ps1.example.com@REALM");
	ck_assert_str_eq(cfg.allowed_ps[1].principal,
			 "host/ps2.example.com@REALM");

	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_load_allowed_ps_tls_cert_fingerprint)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml(
		"[[allowed_ps]]\n"
		"tls_cert_fingerprint = \"AB:CD:EF:01:23:45:67:89:AB:CD:EF\"\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_uint_eq(cfg.nallowed_ps, 1);
	ck_assert_str_eq(cfg.allowed_ps[0].tls_cert_fingerprint,
			 "AB:CD:EF:01:23:45:67:89:AB:CD:EF");
	ck_assert_str_eq(cfg.allowed_ps[0].principal, "");

	unlink(path);
	free(path);
}
END_TEST

START_TEST(test_load_allowed_ps_none)
{
	/*
	 * Default-deny: a config without any [[allowed_ps]] block
	 * yields nallowed_ps=0; the runtime check rejects every
	 * registration.
	 */
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);

	char *path = write_toml("[server]\nrole = \"mds\"\n");
	ck_assert_ptr_nonnull(path);

	ck_assert_int_eq(reffs_config_load(&cfg, path), 0);
	ck_assert_uint_eq(cfg.nallowed_ps, 0);

	unlink(path);
	free(path);
}
END_TEST

/* ------------------------------------------------------------------ */
/* load -- bad file path                                                */
/* ------------------------------------------------------------------ */

START_TEST(test_load_missing_file)
{
	struct reffs_config cfg;
	reffs_config_defaults(&cfg);
	ck_assert_int_eq(reffs_config_load(&cfg, "/tmp/reffs_no_such_file_xyz"),
			 -1);
}
END_TEST

/* ------------------------------------------------------------------ */
/* helpers -- reffs_role_str                                            */
/* ------------------------------------------------------------------ */

START_TEST(test_role_str)
{
	ck_assert_str_eq(reffs_role_str(REFFS_ROLE_STANDALONE), "standalone");
	ck_assert_str_eq(reffs_role_str(REFFS_ROLE_MDS), "mds");
	ck_assert_str_eq(reffs_role_str(REFFS_ROLE_DS), "ds");
	ck_assert_str_eq(reffs_role_str(REFFS_ROLE_COMBINED), "combined");
	ck_assert_str_eq(reffs_role_str(REFFS_ROLE_DS_ERASURE), "ds_erasure");
}
END_TEST

/* ------------------------------------------------------------------ */
/* helpers -- reffs_role_exchgid_flags                                  */
/* ------------------------------------------------------------------ */

START_TEST(test_role_exchgid_flags)
{
	ck_assert_uint_eq(reffs_role_exchgid_flags(REFFS_ROLE_STANDALONE),
			  EXCHGID4_FLAG_USE_NON_PNFS);
	ck_assert_uint_eq(reffs_role_exchgid_flags(REFFS_ROLE_MDS),
			  EXCHGID4_FLAG_USE_PNFS_MDS);
	ck_assert_uint_eq(reffs_role_exchgid_flags(REFFS_ROLE_DS),
			  EXCHGID4_FLAG_USE_PNFS_DS);
	ck_assert_uint_eq(reffs_role_exchgid_flags(REFFS_ROLE_COMBINED),
			  EXCHGID4_FLAG_USE_PNFS_MDS |
				  EXCHGID4_FLAG_USE_PNFS_DS);
	ck_assert_uint_eq(reffs_role_exchgid_flags(REFFS_ROLE_DS_ERASURE),
			  EXCHGID4_FLAG_USE_ERASURE_DS);
}
END_TEST

/* ------------------------------------------------------------------ */

Suite *config_suite(void)
{
	Suite *s = suite_create("config");

	TCase *tc_defaults = tcase_create("defaults");
	tcase_add_test(tc_defaults, test_defaults_port);
	tcase_add_test(tc_defaults, test_defaults_probe_port);
	tcase_add_test(tc_defaults, test_defaults_role);
	tcase_add_test(tc_defaults, test_defaults_minor_versions);
	tcase_add_test(tc_defaults, test_defaults_grace_period);
	tcase_add_test(tc_defaults, test_defaults_chunk_lifecycle_delay_counts);
	tcase_add_test(tc_defaults, test_defaults_tls_off);
	tcase_add_test(tc_defaults, test_defaults_backend_ram);
	tcase_add_test(tc_defaults, test_defaults_log_level_info);
	tcase_add_test(tc_defaults, test_defaults_one_export);
	tcase_add_test(tc_defaults, test_defaults_iouring_sizes);
	tcase_add_test(tc_defaults, test_defaults_register_with_rpcbind_true);
	suite_add_tcase(s, tc_defaults);

	TCase *tc_load = tcase_create("load");
	tcase_add_test(tc_load, test_load_empty_file);
	tcase_add_test(tc_load, test_load_server_port);
	tcase_add_test(tc_load, test_load_server_chunk_lifecycle_delay_counts);
	tcase_add_test(tc_load, test_load_server_probe_port);
	tcase_add_test(tc_load, test_load_server_role_mds);
	tcase_add_test(tc_load, test_load_server_role_ds_erasure);
	tcase_add_test(tc_load, test_load_server_tls);
	tcase_add_test(tc_load, test_load_server_register_with_rpcbind_true);
	tcase_add_test(tc_load, test_load_server_register_with_rpcbind_false);
	tcase_add_test(tc_load, test_load_server_log_level_debug);
	tcase_add_test(tc_load, test_load_server_minor_versions);
	tcase_add_test(tc_load, test_load_backend_posix);
	tcase_add_test(tc_load, test_load_export_basic);
	tcase_add_test(tc_load, test_load_export_multiple_flavors);
	tcase_add_test(tc_load, test_load_export_multi_rule);
	tcase_add_test(tc_load, test_config_default_coding_absent);
	tcase_add_test(tc_load, test_config_default_coding_passthrough);
	tcase_add_test(tc_load, test_config_default_coding_mirrored);
	tcase_add_test(tc_load,
		       test_config_default_coding_single_copy_replicated);
	tcase_add_test(tc_load, test_config_default_coding_xor_parity_shape);
	tcase_add_test(tc_load, test_config_default_coding_mirrored_invalid);
	tcase_add_test(tc_load, test_config_default_coding_rs_4_2);
	tcase_add_test(tc_load, test_config_default_coding_mojette_sys_8_2);
	tcase_add_test(tc_load, test_config_default_coding_invalid_encoding);
	tcase_add_test(tc_load, test_config_default_coding_invalid_format);
	tcase_add_test(tc_load, test_config_default_coding_max_k_m);
	tcase_add_test(tc_load, test_load_data_server_single);
	tcase_add_test(tc_load, test_load_data_server_multiple);
	tcase_add_test(tc_load, test_load_data_server_none);
	tcase_add_test(tc_load, test_load_data_server_mount_port);
	tcase_add_test(tc_load, test_load_prototype_registration);
	tcase_add_test(tc_load, test_load_prototype_chunk_size_bounds);
	tcase_add_test(tc_load, test_load_prototype_full_width_pnfs_clientid);
	tcase_add_test(tc_load, test_load_prototype_rejects_missing_identity);
	tcase_add_test(tc_load,
		       test_load_prototype_rejects_bad_hex_lengths_and_digits);
	tcase_add_test(tc_load, test_load_prototype_rejects_bad_auth_domain);
	tcase_add_test(tc_load, test_load_prototype_rejects_bad_binding_token);
	tcase_add_test(tc_load, test_load_prototype_rejects_absent_store_uuid);
	tcase_add_test(tc_load, test_load_prototype_rejects_second_data_server);
	tcase_add_test(tc_load, test_load_proxy_mds_single);
	tcase_add_test(tc_load, test_load_proxy_mds_multiple);
	tcase_add_test(tc_load, test_load_proxy_mds_none);
	tcase_add_test(tc_load, test_load_proxy_mds_upstream_defaults);
	tcase_add_test(tc_load, test_load_proxy_mds_upstream_explicit);
	tcase_add_test(tc_load, test_load_proxy_mds_upstream_absent);
	tcase_add_test(tc_load, test_load_proxy_mds_tls_omitted_stays_off);
	tcase_add_test(tc_load, test_load_proxy_mds_trust_opt_in);
	tcase_add_test(tc_load, test_load_proxy_mds_tls_cert_implies_starttls);
	tcase_add_test(tc_load, test_load_proxy_mds_tls_mode_direct);
	tcase_add_test(tc_load, test_load_proxy_mds_tls_half_config_rejected);
	tcase_add_test(tc_load,
		       test_load_proxy_mds_tls_cert_without_ca_rejected);
	tcase_add_test(tc_load, test_load_proxy_mds_tls_cert_no_verify_ok);
	tcase_add_test(tc_load, test_load_allowed_ps_single);
	tcase_add_test(tc_load, test_load_allowed_ps_multiple);
	tcase_add_test(tc_load, test_load_allowed_ps_tls_cert_fingerprint);
	tcase_add_test(tc_load, test_load_allowed_ps_none);
	tcase_add_test(tc_load, test_load_missing_file);
	suite_add_tcase(s, tc_load);

	TCase *tc_helpers = tcase_create("helpers");
	tcase_add_test(tc_helpers, test_role_str);
	tcase_add_test(tc_helpers, test_role_exchgid_flags);
	suite_add_tcase(s, tc_helpers);

	return s;
}

int main(void)
{
	return reffs_test_run_suite(config_suite(), NULL, NULL);
}
