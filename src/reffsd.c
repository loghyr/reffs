/*
 * SPDX-FileCopyrightText: 2025 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifdef HAVE_CONFIG_H
#include "config.h" // IWYU pragma: keep
#endif

#include <getopt.h>
#include <limits.h>
#include <sys/stat.h>
#ifdef __FreeBSD__
#include <sys/sysctl.h>
#endif
#include <netinet/in.h>
#include <rpc/pmap_clnt.h>
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <openssl/rand.h>

#include "ec_client.h" /* mds_session_send_proxy_registration */
#include "mntv3_xdr.h"
#include "nfsv3_xdr.h"
#include "nfsv42_xdr.h"
#include "nlm4_prot.h"
#include "nlm_prot.h"
#include "probe1_xdr.h"
#include "reffs/fs.h"
#include "reffs/idmap.h"
#include "reffs/identity_map.h"
#include "reffs/log.h"
#include "reffs/io.h"
#include "reffs/mount3.h"
#include "nfs3.h"
#include "reffs/nfs4.h"
#include "nlm.h"
#include "reffs/ns.h"
#include "nsm.h"
#include "reffs/probe1.h"
#include "reffs/rcu.h"
#include "reffs/ring.h"
#include "reffs/sb_registry.h"
#include "reffs/rpc.h"
#include "reffs/evictor.h"
#include "reffs/server.h"
#include "reffs/coding_spec.h"
#include "reffs/super_block.h"
#include "reffs/trace/common.h"
#include "reffs/trace/lifecycle.h"
#include "reffs/trace/types.h"
#include "reffs/types.h"
#include "sm_inter.h"
#include "reffs/client.h"
#include "reffs/dstore.h"
#include "reffs/runway.h"
#include "reffs/settings.h"
#include "ds_renewal.h"
#include "ec_client.h"
#include "ps_discovery.h"
#include "ps_renewal.h"
#include "ps_sb.h"
#include "ps_shortcircuit.h"
#include "ps_state.h"

/* GSS context cache -- declared in gss_context.h. */
void gss_context_set_state_dir(const char *dir);

/*
 * Context threaded through ps_state_exports_for_each to the per-
 * export SB allocator.  Tallies per-listener so TRACE after the
 * iteration reports ok/fail counts.
 */
struct ps_discovery_sb_ctx {
	const struct ps_listener_state *pls;
	unsigned int config_index; /* original cfg.proxy_mds[] index, for logs */
	unsigned int ok;
	unsigned int fail;
};

static void ps_discovery_sb_alloc_cb(const struct ps_export *ex, void *ctx_)
{
	struct ps_discovery_sb_ctx *ctx = ctx_;
	int ar = ps_sb_alloc_for_export(ctx->pls, ex->ple_path, ex->ple_fh,
					ex->ple_fh_len);

	if (ar < 0) {
		LOG("proxy_mds[%u]: ps_sb_alloc_for_export(%s) failed: %s",
		    ctx->config_index, ex->ple_path, strerror(-ar));
		ctx->fail++;
	} else {
		ctx->ok++;
	}
}

#define NFS_PORT 2049

/*
 * Sanitizer option callbacks: compiled in only when the sanitizer is active.
 * These are weak symbols consulted before main() and before the ASAN_OPTIONS /
 * UBSAN_OPTIONS environment variables, so they act as a built-in default.
 *
 * detect_leaks=0  -- pthread stacks produce process-lifetime LSan
 *                   false positives we cannot fix.  When [server]
 *                   register_with_rpcbind = true (the default),
 *                   pmap_set() (TIRPC) is an additional source --
 *                   the setting lets soak/CI runs opt out via
 *                   register_with_rpcbind = false.
 * halt_on_error=0 -- continue after the first error so the full run is visible
 *                   in the log rather than stopping at the first finding.
 */
#ifdef ASAN_ENABLED
const char *__asan_default_options(void)
{
	return "detect_leaks=0:halt_on_error=0";
}
#endif

#ifdef UBSAN_ENABLED
const char *__ubsan_default_options(void)
{
	return "halt_on_error=0";
}
#endif

// Global flag for clean shutdown
volatile sig_atomic_t running = 1;

// Signal handler -- async-signal-safe: sets flag + writes eventfd
static void signal_handler(int __attribute__((unused)) sig)
{
	running = 0;
	io_handler_signal_shutdown();
}

struct backend_thread_args {
	volatile sig_atomic_t *running;
	struct ring_context *rc;
};

static void *backend_thread_fn(void *arg)
{
	struct backend_thread_args *a = arg;
	io_backend_main_loop(a->running, a->rc);
	return NULL;
}

static void usage(const char *prog)
{
	printf("Usage: %s [options]\n", prog);
	printf("Options:\n");
	printf("  -h  --help                   Print this usage and exit\n");
	printf("  -r  --rpc_dump               Dump RPC msg bodies\n");
	printf("  -C  --config=path            Load configuration from TOML file\n");
	printf("  -p  --port=id                Serve NFS traffic from this \"port\"\n");
	printf("  -f  --file=fname             Save tracing data to this file \"fname\"\n");
	printf("  -b  --backend=type           Storage backend (ram, posix, rocksdb)\n");
	printf("  -B  --backend-path=path      Path for POSIX backend\n");
	printf("  -i  --case-insensitive       Enable case-insensitive name lookups\n");
	printf("  -S  --state-path=path        Path for storing state\n");
	printf("  -c  --category=cat           Enable tracing for a category\n");
	printf("                                     0 - General\n");
	printf("                                     1 - IO\n");
	printf("                                     2 - RPC\n");
	printf("                                     3 - NFS\n");
	printf("                                     4 - NLM\n");
	printf("                                     5 - FS\n");
	printf("                                     6 - LOG\n");
	printf("                                     7 - Security\n");
	printf("                                     8 - Lifecycle\n");
}

static struct option long_opts[] = {
	{ "category", required_argument, 0, 'c' },
	{ "config", required_argument, 0, 'C' },
	{ "file", required_argument, 0, 'f' },
	{ "help", no_argument, 0, 'h' },
	{ "case-insensitive", no_argument, 0, 'i' },
	{ "rpc_dump", no_argument, 0, 'r' },
	{ "port", required_argument, 0, 'p' },
	{ "backend", required_argument, 0, 'b' },
	{ "backend-path", required_argument, 0, 'B' },
	{ "state-path", required_argument, 0, 'S' },
	{ NULL, 0, NULL, 0 },
};

int main(int argc, char *argv[])

{
	int lsnr_ipv4_nfs_fd = -1;
	int lsnr_ipv6_nfs_fd = -1;
	int lsnr_ipv4_probe_fd = -1;
	int lsnr_ipv6_probe_fd = -1;
	int lsnr_ipv4_proxy_fd[REFFS_CONFIG_MAX_PROXY_MDS];
	int lsnr_ipv6_proxy_fd[REFFS_CONFIG_MAX_PROXY_MDS];

	for (unsigned int i = 0; i < REFFS_CONFIG_MAX_PROXY_MDS; i++) {
		lsnr_ipv4_proxy_fd[i] = -1;
		lsnr_ipv6_proxy_fd[i] = -1;
	}

	int exit_code = 0;
	int port = NFS_PORT;
	int opt;

	struct ring_context *rc = NULL;
	struct ring_context *rc_backend = NULL;
	bool rc_backend_inited = false;
	pthread_t backend_thread;
	bool backend_thread_started = false;

	char *trace_file = "./reffsd.log";

	struct server_state *ss = NULL;
	bool startup_abort = false;

	/*
	 * static: 1024 data-server entries make this ~5 MiB (4.4 KiB
	 * per reffs_data_server_config x 1024, plus other fields) --
	 * far too big for the stack.
	 */
	static struct reffs_config cfg;
	const char *config_file = NULL;

	/* CLI overrides: -1/NULL means "not set on command line, use config" */
	int cli_port = -1;
	enum reffs_storage_type cli_storage_type =
		(enum reffs_storage_type) - 1;
	char *cli_backend_path = NULL;
	char *cli_state_path = NULL;

	char *opts = "p:hriC:c:f:b:B:S:";
	enum reffs_text_case case_mode = reffs_text_case_sensitive;

#ifdef HAVE_JEMALLOC
#ifdef HAVE_VM
	/* Release virtual address space immediately on free */
	mallctl("dirty_decay_ms", NULL, NULL, &(ssize_t){ 0 }, sizeof(ssize_t));
	mallctl("muzzy_decay_ms", NULL, NULL, &(ssize_t){ 0 }, sizeof(ssize_t));
#endif
#endif

	// Initialize userspace RCU
	rcu_init();

	while ((opt = getopt_long(argc, argv, opts, long_opts, NULL)) != -1) {
		switch (opt) {
		case 'C':
			config_file = optarg;
			break;
		case 'p': {
			char *endptr;
			long val = strtol(optarg, &endptr, 10);
			if (*endptr != '\0' || val <= 0 || val > 65535) {
				fprintf(stderr, "Invalid port: %s\n", optarg);
				return 1;
			}
			cli_port = (int)val;
			break;
		}
		case 'b':
			if (strcasecmp(optarg, "posix") == 0)
				cli_storage_type = REFFS_STORAGE_POSIX;
			else if (strcasecmp(optarg, "rocksdb") == 0)
				cli_storage_type = REFFS_STORAGE_ROCKSDB;
			else
				cli_storage_type = REFFS_STORAGE_RAM;
			break;
		case 'B':
			cli_backend_path = optarg;
			break;
		case 'i':
			case_mode = reffs_text_case_insensitive;
			break;
		case 'S':
			cli_state_path = optarg;
			break;
		case 'c': {
			char *endptr;
			long tracing = strtol(optarg, &endptr, 10);
			if (*endptr == '\0' && tracing >= 0 &&
			    tracing < REFFS_TRACE_CAT_ALL) {
				reffs_trace_enable_category((int)tracing);
			} else {
				fprintf(stderr,
					"Invalid tracing category: %s\n",
					optarg);
				return 1;
			}
			break;
		}
		case 'f':
			trace_file = optarg;
			break;
		case 'r':
			rpc_enable_packet_logging();
			break;
		case 'h':
			usage(argv[0]);
			return 0;
		}
	}

	/* Load config (defaults first, then file if given) */
	reffs_config_defaults(&cfg);
	if (config_file && reffs_config_load(&cfg, config_file) < 0)
		return 1;

	/* CLI args override config file */
	if (cli_port >= 0)
		cfg.port = (uint16_t)cli_port;
	if ((int)cli_storage_type >= 0)
		cfg.backend_type = (enum reffs_backend_type)cli_storage_type;
	if (cli_backend_path)
		strncpy(cfg.backend_path, cli_backend_path,
			sizeof(cfg.backend_path) - 1);
	if (cli_state_path)
		strncpy(cfg.state_file, cli_state_path,
			sizeof(cfg.state_file) - 1);

	port = cfg.port;

	setvbuf(stdout, NULL, _IOLBF, 0);

	/* Use trace_file from config if not overridden by CLI. */
	if (cfg.trace_file[0] && strcmp(trace_file, "./reffsd.log") == 0)
		trace_file = cfg.trace_file;
	reffs_trace_init(trace_file);

	{
		const char *roles[] = { "standalone", "mds", "ds", "combined" };
		const char *role = cfg.role < 4 ? roles[cfg.role] : "unknown";
		LOG("reffsd %s (git %s) starting -- role=%s port=%d",
		    PACKAGE_VERSION, REFFS_GIT_VERSION, role, cfg.port);
	}

#ifdef __FreeBSD__
	/*
	 * FreeBSD POSIX AIO limits are configurable via sysctl.  The
	 * kqueue backend uses aio_read / aio_write for file I/O; under
	 * concurrent NFS load with many inflight ops the defaults can
	 * be hit silently, with aio_* returning EAGAIN until in-flight
	 * ops complete.
	 *
	 * FreeBSD 15 ships two relevant limits:
	 *
	 *   vfs.aio.max_aio_per_proc    per-process concurrent AIO ops
	 *   vfs.aio.max_aio_queue       system-wide queued AIO ops
	 *
	 * Defaults on FreeBSD 15 RELEASE are 32 and 1024 respectively --
	 * far below what a concurrent NFS workload wants.  Warn at
	 * startup so operators can raise before hitting the ceiling.
	 *
	 * Older sysctl names (kern.maxaio, kern.maxaiopp) are not
	 * present on FreeBSD 15 and are not probed.
	 */
	{
		const struct {
			const char *name;
			unsigned int recommended;
		} probes[] = {
			{ "vfs.aio.max_aio_per_proc", 256 },
			{ "vfs.aio.max_aio_queue", 4096 },
		};
		for (size_t i = 0; i < sizeof(probes) / sizeof(probes[0]);
		     i++) {
			unsigned int value = 0;
			size_t len = sizeof(value);
			if (sysctlbyname(probes[i].name, &value, &len, NULL,
					 0) != 0) {
				TRACE("FreeBSD %s not probeable: %s",
				      probes[i].name, strerror(errno));
				continue;
			}
			if (value < probes[i].recommended) {
				LOG("FreeBSD %s=%u is below recommended %u for "
				    "high-load NFS; raise via `sysctl -w %s=%u` "
				    "(or add to /etc/sysctl.conf for persistence) if you "
				    "see EAGAIN storms under concurrent file I/O",
				    probes[i].name, value,
				    probes[i].recommended, probes[i].name,
				    probes[i].recommended);
			} else {
				TRACE("FreeBSD %s=%u (>= %u)", probes[i].name,
				      value, probes[i].recommended);
			}
		}
	}
#endif

	/*
	 * If the config specifies trace_categories, it is authoritative:
	 * disable all defaults, then enable only the listed categories.
	 * CLI -c flags still add on top.
	 */
	if (cfg.trace_categories) {
		for (int i = 0; i < REFFS_TRACE_CAT_ALL; i++) {
			if (cfg.trace_categories & (1U << i))
				reffs_trace_enable_category(i);
			else
				reffs_trace_disable_category(i);
		}
	}
	reffs_fs_set_storage((enum reffs_storage_type)cfg.backend_type,
			     cfg.backend_path[0] ? cfg.backend_path : NULL);

	sigset_t mask;

	sigemptyset(&mask);
	sigaddset(&mask, SIGINT);
	sigaddset(&mask, SIGTERM);

	// Block signals in main thread temporarily
	pthread_sigmask(SIG_BLOCK, &mask, NULL);

	// Ignore SIGPIPE
	signal(SIGPIPE, SIG_IGN);

	// Setup signal handlers
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = signal_handler;
	sigemptyset(&sa.sa_mask);
	sigaddset(&sa.sa_mask, SIGINT);
	sigaddset(&sa.sa_mask, SIGTERM);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);

	ss = server_state_init(cfg.state_file, port, case_mode,
			       (enum reffs_storage_type)cfg.backend_type);
	if (!ss) {
		LOG("server_state_init failed for backend=%d",
		    cfg.backend_type);
		return 1;
	}
	trace_lifecycle_startup(__func__, __LINE__, cfg.backend_type,
				ss->ss_persist.sps_boot_seq,
				ss->ss_persist.sps_clean_shutdown);
	ss->ss_exchgid_flags = reffs_role_exchgid_flags(cfg.role);
	ss->ss_fence_uid_min = cfg.fence_uid_min;
	ss->ss_fence_uid_max = cfg.fence_uid_max;
	ss->ss_layout_width = cfg.layout_width;
	ss->ss_stripe_width = cfg.stripe_width;
	atomic_store_explicit(&ss->ss_test_chunk_write_delay_count,
			      cfg.test_chunk_write_delay_count,
			      memory_order_relaxed);
	atomic_store_explicit(&ss->ss_test_chunk_finalize_delay_count,
			      cfg.test_chunk_finalize_delay_count,
			      memory_order_relaxed);
	atomic_store_explicit(&ss->ss_test_chunk_commit_delay_count,
			      cfg.test_chunk_commit_delay_count,
			      memory_order_relaxed);
	strncpy(ss->ss_nfs4_domain, cfg.nfs4_domain,
		sizeof(ss->ss_nfs4_domain) - 1);

	/*
	 * Populate the global server_state flavor list from the first export's
	 * first client rule (used as fallback when no per-sb rules are set).
	 */
	if (cfg.nexports > 0 && cfg.exports[0].nrules > 0 &&
	    cfg.exports[0].rules[0].nflavors > 0) {
		memcpy(ss->ss_flavors, cfg.exports[0].rules[0].flavors,
		       cfg.exports[0].rules[0].nflavors *
			       sizeof(ss->ss_flavors[0]));
		ss->ss_nflavors = cfg.exports[0].rules[0].nflavors;
	} else {
		ss->ss_flavors[0] = REFFS_AUTH_SYS;
		ss->ss_nflavors = 1;
	}

	/*
	 * Snapshot [[allowed_ps]] -- restart-only allowlist for
	 * PROXY_REGISTRATION.  Default-deny if absent.
	 */
	for (unsigned int i = 0;
	     i < cfg.nallowed_ps && i < REFFS_CONFIG_MAX_ALLOWED_PS; i++) {
		strncpy(ss->ss_allowed_ps[i], cfg.allowed_ps[i].principal,
			REFFS_CONFIG_MAX_PRINCIPAL - 1);
		ss->ss_allowed_ps[i][REFFS_CONFIG_MAX_PRINCIPAL - 1] = '\0';
		/* TLS-fingerprint identity column. */
		strncpy(ss->ss_allowed_ps_tls_fingerprint[i],
			cfg.allowed_ps[i].tls_cert_fingerprint,
			REFFS_CONFIG_MAX_TLS_FINGERPRINT - 1);
		ss->ss_allowed_ps_tls_fingerprint
			[i][REFFS_CONFIG_MAX_TLS_FINGERPRINT - 1] = '\0';
	}
	ss->ss_nallowed_ps = cfg.nallowed_ps;

	rc = ring_context_alloc();
	rc_backend = ring_context_alloc();
	if (!rc || !rc_backend) {
		LOG("ring_context_alloc failed");
		exit_code = 1;
		goto out;
	}

	// Initialize IO handler
	if (io_handler_init(rc, cfg.tls_cert, cfg.tls_key,
			    cfg.tls_ca[0] != '\0' ? cfg.tls_ca : NULL) < 0) {
		LOG("io_handler_init failed");
		exit_code = 1;
		goto out;
	}

	// Initialize backend file-I/O ring
	if (io_backend_init(rc_backend) < 0) {
		LOG("io_backend_init failed");
		io_handler_fini(rc);
		exit_code = 1;
		goto out;
	}
	rc_backend_inited = true;
	io_backend_set_global(rc_backend);

	// Set up protocol handlers
	if (nfs4_protocol_register()) {
		LOG("nfs4_protocol_register failed");
		exit_code = 1;
		goto out;
	}
	/*
	 * Install the persistence backend on the
	 * migration_record table and reload any in-flight migrations
	 * from a previous boot.  No-op for RAM-backed servers
	 * (ss_persist_ops is always set, but ss_persist_ctx is NULL
	 * with no state_dir, and the flatfile backend treats NULL ctx
	 * as a no-op).
	 */
	nfs4_migration_persist_init(ss->ss_persist_ops, ss->ss_persist_ctx);
	if (idmap_init(cfg.nfs4_domain))
		TRACE("idmap_init failed, using numeric owner strings");

	/* Identity domain + mapping tables (persistent krb5-->unix). */
	identity_domain_init();
	identity_map_init();
	if (ss->ss_state_dir) {
		identity_domain_load(ss->ss_state_dir);
		identity_map_load(ss->ss_state_dir);
		gss_context_set_state_dir(ss->ss_state_dir);
	}
	if (ss->ss_exchgid_flags & EXCHGID4_FLAG_USE_PNFS_MDS)
		nfs4_attr_enable_layouts();

	if (nfs3_protocol_register()) {
		LOG("nfs3_protocol_register failed");
		exit_code = 1;
		goto out;
	}

	if (mount3_protocol_register()) {
		LOG("mount3_protocol_register failed");
		exit_code = 1;
		goto out;
	}

	if (nlm4_protocol_register()) {
		LOG("nlm4_protocol_register failed");
		exit_code = 1;
		goto out;
	}

	if (nlm_protocol_register()) {
		LOG("nlm_protocol_register failed");
		exit_code = 1;
		goto out;
	}

	if (sm_protocol_register()) {
		LOG("sm_protocol_register failed");
		exit_code = 1;
		goto out;
	}

	if (probe1_protocol_register()) {
		LOG("probe1_protocol_register failed");
		exit_code = 1;
		goto out;
	}

	exit_code = reffs_ns_init_with_state(cfg.state_file);
	if (exit_code == 0) {
		struct super_block *root_sb = super_block_find(1);
		if (root_sb) {
			/* Root sb is always mounted in the server. */
			root_sb->sb_lifecycle = SB_MOUNTED;

			/* Apply cache tuning from [cache] config. */
			root_sb->sb_inode_lru_max = cfg.inode_cache_max;
			root_sb->sb_dirent_lru_max = cfg.dirent_cache_max;

			/*
			 * Apply the first export's client rules to the root sb.
			 * Converts reffs_client_rule_config -> sb_client_rule
			 * and calls super_block_set_client_rules(), which also
			 * recomputes sb_all_flavors for WRONGSEC/SECINFO.
			 */
			if (cfg.nexports > 0 && cfg.exports[0].nrules > 0) {
				struct sb_client_rule rules[SB_MAX_CLIENT_RULES];
				unsigned int nr = cfg.exports[0].nrules;

				if (nr > SB_MAX_CLIENT_RULES)
					nr = SB_MAX_CLIENT_RULES;
				for (unsigned int ri = 0; ri < nr; ri++) {
					const struct reffs_client_rule_config
						*rc = &cfg.exports[0].rules[ri];
					struct sb_client_rule *sr = &rules[ri];

					memset(sr, 0, sizeof(*sr));
					strncpy(sr->scr_match, rc->match,
						SB_CLIENT_MATCH_MAX - 1);
					sr->scr_rw = rc->rw;
					sr->scr_root_squash = rc->root_squash;
					sr->scr_all_squash = rc->all_squash;
					memcpy(sr->scr_flavors, rc->flavors,
					       rc->nflavors *
						       sizeof(sr->scr_flavors
								      [0]));
					sr->scr_nflavors = rc->nflavors;
				}
				super_block_set_client_rules(root_sb, rules,
							     nr);
			}

			int recover_ret = reffs_fs_recover(root_sb);
			if (recover_ret) {
				LOG("Root namespace recovery failed: %d",
				    recover_ret);
				startup_abort = true;
				exit_code = 1;
				super_block_put(root_sb);
				goto out;
			}
			trace_lifecycle_recovery(
				__func__, __LINE__,
				(unsigned long)root_sb->sb_id,
				(unsigned long)root_sb->sb_next_ino);
			super_block_put(root_sb);
		} else {
			LOG("root sb not found after ns_init");
		}
	} else {
		LOG("reffs_ns_init failed: %d", exit_code);
		startup_abort = true;
	}
	if (exit_code)
		goto out;

	/*
	 * Create a listener-scoped root super_block for each configured
	 * `[[proxy_mds]]` entry.  Each proxy listener gets its own empty
	 * root namespace (sb_id=1 within its listener_id) so PUTROOTFH on
	 * the proxy port resolves to something rather than returning
	 * NFS4ERR_SERVERFAULT.  Must run before the network accept loop
	 * arms -- workers consult super_block_find_for_listener() at
	 * PUTFH/PUTROOTFH.
	 *
	 * Also populate the per-listener PS state registry so future
	 * op handlers can resolve c_listener_id -> upstream binding.
	 */
	if (ps_state_init() < 0) {
		LOG("ps_state_init failed");
		exit_code = 1;
		goto out;
	}
	for (unsigned int i = 0; i < cfg.nproxy_mds; i++) {
		uint32_t lid = cfg.proxy_mds[i].id;

		if (lid == 0)
			continue; /* skip-reason already logged below */
		if (reffs_ns_init_proxy_listener(lid) < 0) {
			LOG("proxy_mds[%u] (listener_id=%u): root sb init failed",
			    i, lid);
			exit_code = 1;
			goto out;
		}
		if (ps_state_register(&cfg.proxy_mds[i]) < 0) {
			LOG("proxy_mds[%u] (listener_id=%u): ps_state_register failed",
			    i, lid);
			exit_code = 1;
			goto out;
		}
		/*
		 * Install function
		 * pointers on the freshly-registered pls so the EC
		 * pipeline can bypass loopback RPC for mirrors that
		 * resolve to one of our own bound addresses.  Cast away
		 * const because ps_state_find returns a read-only view;
		 * ps_shortcircuit_install is the single legitimate
		 * mutator, called once at startup before any worker can
		 * observe the new slot.
		 */
		ps_shortcircuit_install(
			(struct ps_listener_state *)ps_state_find(lid));
	}

	/*
	 * Open an NFSv4.2 client session from reffsd to each configured
	 * upstream MDS.  Non-fatal: a create failure (MDS down at
	 * startup) logs and leaves the listener's session NULL; the
	 * proxy namespace stays dark until someone drives session
	 * recovery or reffsd is restarted.
	 *
	 * Empty address is intentional -- skip quietly, consistent with
	 * the tolerance the config parser gives to proxy_mds entries
	 * without an upstream.
	 */
	for (unsigned int i = 0; i < cfg.nproxy_mds; i++) {
		const struct reffs_proxy_mds_config *pmc = &cfg.proxy_mds[i];
		struct mds_session *ms;
		int r;

		if (pmc->id == 0 || pmc->address[0] == '\0')
			continue;

		ms = calloc(1, sizeof(*ms));
		if (!ms) {
			LOG("proxy_mds[%u]: mds_session calloc failed", i);
			exit_code = 1;
			goto out;
		}

		r = ps_session_prepare_upstream_identity(ms, pmc->id,
						pmc->ffv2_trust_stateid);
		if (r < 0) {
			LOG("proxy_mds[%u]: upstream client identity refused: %s",
			    i, strerror(-r));
			free(ms);
			continue;
		}

		/*
		 * The TLS path: mds_session_create_tls
		 * routes through tls_starttls / tls_direct_connect +
		 * mds_tls_xprt_create when tls_cert + tls_key are set.
		 * When both are empty it falls back to the plain-TCP
		 * path that mds_session_create has always taken.  Both
		 * branches end with a working CLIENT* + EXCHANGE_ID +
		 * CREATE_SESSION on `ms`; downstream PROXY_REGISTRATION
		 * picks up the TLS peer fingerprint via the per-fd
		 * accessor on the MDS side (see lib/nfs4/server/
		 * compound.c c_tls_fingerprint wiring).
		 */
		r = mds_session_create_tls(ms, pmc->address, pmc->mds_port,
					   pmc->tls_cert, pmc->tls_key,
					   pmc->tls_ca, (int)pmc->tls_mode,
					   pmc->tls_insecure_no_verify);
		if (r < 0) {
			LOG("proxy_mds[%u] (listener_id=%u, upstream=%s): mds_session_create_tls failed: %s -- listener stays dark",
			    i, pmc->id, pmc->address, strerror(-r));
			free(ms);
			continue;
		}

		/*
		 * Tag the session so worker forwarders that observe a
		 * session-killer wire status can wake the PS renewal thread
		 * via ps_listener_kick_reconnect (see ec_client.h
		 * ms_kick_listener_id and lib/nfs4/ps/ps_proxy_ops.c
		 * ps_proxy_send_with_kick).  Set BEFORE publishing the
		 * session into the listener slot so a fast worker arriving
		 * via the rwlock cannot see an untagged session.
		 */
		atomic_store_explicit(&ms->ms_kick_listener_id, pmc->id,
				      memory_order_relaxed);

		if (ps_state_set_session(pmc->id, ms) < 0) {
			LOG("proxy_mds[%u]: ps_state_set_session unexpectedly failed",
			    i);
			mds_session_destroy(ms);
			free(ms);
			exit_code = 1;
			goto out;
		}
		TRACE("proxy_mds[%u]: mds session open to %s", pmc->id,
		      pmc->address);

		/*
		 * Send PROXY_REGISTRATION on the
		 * freshly-opened MDS session so the PS picks up the
		 * registered-PS attribute (`nc_is_registered_ps`) on the
		 * MDS-side client record.  Subsequent namespace-discovery
		 * ops (LOOKUP / GETFH / etc.) use the registered-client bypass.
		 *
		 * registration_id: random 16 bytes per PS-process lifetime.
		 * Persistent registration identifiers are not implemented;
		 * today a PS restart triggers the squat guard's NFS4ERR_DELAY for
		 * one lease period, after which it succeeds.
		 *
		 * Non-fatal on PS failure: log and continue.  An MDS
		 * without [[allowed_ps]] configured (or with the PS not
		 * on the list) returns -EPERM; the PS keeps running but
		 * without bypass, which is the correct behavior for an
		 * unregistered NFSv4 client.
		 */
		uint8_t registration_id[16];

		if (RAND_bytes(registration_id, sizeof(registration_id)) != 1) {
			LOG("proxy_mds[%u]: RAND_bytes for registration_id failed",
			    i);
		} else {
			int prr_ret = mds_session_send_proxy_registration(
				ms, registration_id, sizeof(registration_id));
			if (prr_ret == 0) {
				TRACE("proxy_mds[%u]: PROXY_REGISTRATION OK",
				      pmc->id);
			} else {
				LOG("proxy_mds[%u]: PROXY_REGISTRATION failed: %s -- PS will operate without registered-PS privilege",
				    pmc->id, strerror(-prr_ret));
			}
			/*
			 * Stash the id on the listener state so the renewal
			 * thread's reconnect path (lib/nfs4/ps/ps_renewal.c)
			 * re-issues PROXY_REGISTRATION with the SAME cookie
			 * after a session-killer wire status -- the upstream
			 * MDS recognises that as a renewal and refreshes the
			 * lease without making us wait out the squat-guard
			 * window.  Stash unconditionally (even on send-failure
			 * above): a later reconnect may succeed where the
			 * boot send did not (transient -EAGAIN, etc.).
			 */
			ps_state_set_registration_id(pmc->id, registration_id,
						     sizeof(registration_id));
		}

		/*
		 * Fetch the MDS's root FH so later LOOKUP / forwarding
		 * paths have an anchor.  Non-fatal on failure -- the
		 * session stays up but pls_mds_root_fh_len is 0, which
		 * op handlers must treat as "discovery incomplete".
		 */
		uint8_t root_fh[PS_MAX_FH_SIZE];
		uint32_t root_fh_len = 0;
		int dret = ps_discovery_fetch_root_fh(
			ms, root_fh, sizeof(root_fh), &root_fh_len);
		if (dret < 0) {
			LOG("proxy_mds[%u] (listener_id=%u): root FH discovery failed: %s",
			    i, pmc->id, strerror(-dret));
			continue;
		}

		ps_state_set_mds_root_fh(pmc->id, root_fh, root_fh_len);
		TRACE("proxy_mds[%u]: MDS root FH cached (len=%u)", pmc->id,
		      root_fh_len);

		/*
		 * Enumerate the upstream's exports via MOUNT3 EXPORT and
		 * cache each (path, upstream FH) pair on the listener.
		 * Non-fatal on failure -- the listener stays up with an
		 * empty exports table; client PUTFHs into unpopulated
		 * paths get NFS4ERR_STALE until a future on-demand
		 * re-discovery trigger or reffsd restart resolves the
		 * condition.  ps_discovery_run holds the per-listener
		 * discovery mutex across its body (see
		 * lib/nfs4/ps/ps_state.c), so future LOOKUP-triggered
		 * re-runs will serialize safely against this startup
		 * invocation.
		 */
		const struct ps_listener_state *pls = ps_state_find(pmc->id);

		if (!pls) {
			LOG("proxy_mds[%u]: ps_state_find unexpectedly returned NULL after register",
			    i);
			continue;
		}

		int rret = ps_discovery_run(pls);

		if (rret < 0) {
			LOG("proxy_mds[%u] (listener_id=%u): export discovery failed: %s",
			    i, pmc->id, strerror(-rret));
			continue;
		}

		/*
		 * Allocate and mount one proxy SB per discovered export so
		 * client LOOKUP crossings into `/foo` on this listener's
		 * :port traverse into a dedicated SB carrying the upstream
		 * FH as its proxy binding.  Per-export failures are logged
		 * and skipped (a single broken export must not drop every
		 * other path on the same upstream); ps_sb_alloc_for_export
		 * already serializes against other mounts on this listener
		 * via super_block_check_path_conflict.
		 */
		struct ps_discovery_sb_ctx sb_ctx = {
			.pls = pls,
			.config_index = i,
			.ok = 0,
			.fail = 0,
		};

		ps_state_exports_for_each(pmc->id, ps_discovery_sb_alloc_cb,
					  &sb_ctx);
		TRACE("proxy_mds[%u]: mounted %u proxy SBs (%u failed)",
		      pmc->id, sb_ctx.ok, sb_ctx.fail);
		/*
		 * Without this a listener where every discovered export
		 * failed to mount would look indistinguishable (to an
		 * admin tailing the log) from one that genuinely
		 * discovered zero exports -- reffsd comes up looking
		 * successful but serves NFS4ERR_STALE to every PUTFH.
		 * LOG (not TRACE) because an operator needs to act.
		 */
		if (sb_ctx.ok == 0 && sb_ctx.fail > 0)
			LOG("proxy_mds[%u] (listener_id=%u): ALL %u discovered exports failed to mount",
			    i, pmc->id, sb_ctx.fail);
	}

	/*
	 * Load persisted exports from the registry.
	 * The probe protocol is the sole authority for creating exports.
	 * [[export]] config entries beyond index 0 are ignored -- use
	 * reffs-probe.py sb-create to manage exports at runtime.
	 */
	if (ss->ss_persist_ops) {
		int rret =
			ss->ss_persist_ops->registry_load(ss->ss_persist_ctx);
		if (rret && rret != -ENOENT) {
			LOG("registry_load failed: %d; refusing startup", rret);
			startup_abort = true;
			exit_code = 1;
			goto out;
		}
		/* Orphan detection still uses state_dir directly */
		if (ss->ss_state_dir)
			sb_registry_detect_orphans(ss->ss_state_dir);
	}

	/*
	 * Combined/MDS mode: create a separate DS super_block for
	 * local data store files, isolated from the MDS namespace.
	 *
	 * On restart, registry_load() already restored this sb from disk.
	 * Detect that case with super_block_find() to avoid a duplicate.
	 * Ref-count discipline:
	 *   - new sb (first boot): alloc ref = 1; do NOT put here;
	 *     release_all_fs_dirents() drops it at shutdown.
	 *   - existing sb (restart): find ref bumps to 2; put once here
	 *     to return to 1 (the alloc ref held by the registry load).
	 */
	if (cfg.role == REFFS_ROLE_COMBINED && cfg.ds_backend_path[0]) {
		bool ds_sb_new = false;
		struct super_block *ds_sb = super_block_find(SUPER_BLOCK_DS_ID);

		if (!ds_sb) {
			/* posix_sb_alloc creates sb_2/ under ds_path. */
			ds_sb = super_block_alloc(
				SUPER_BLOCK_DS_ID, "/ds",
				(enum reffs_storage_type)cfg.backend_type,
				cfg.ds_backend_path);
			if (!ds_sb) {
				LOG("Failed to create DS super_block");
				exit_code = 1;
				goto out;
			}
			uuid_generate(ds_sb->sb_uuid);
			int root_ret = super_block_dirent_create(
				ds_sb, NULL, reffs_life_action_birth);
			if (root_ret) {
				LOG("Failed to create DS root: %d", root_ret);
				startup_abort = true;
				exit_code = 1;
				goto out;
			}
			ds_sb_new = true;
		}

		int recover_ret = reffs_fs_recover(ds_sb);
		if (recover_ret) {
			LOG("DS namespace recovery failed: %d", recover_ret);
			startup_abort = true;
			exit_code = 1;
			if (!ds_sb_new)
				super_block_put(ds_sb);
			goto out;
		}

		if (!ds_sb_new)
			super_block_put(ds_sb); /* drop find ref */

		TRACE("DS super_block %lu at %s",
		      (unsigned long)SUPER_BLOCK_DS_ID, cfg.ds_backend_path);
	}

	/*
	 * MDS mode: initialize dstore hash table, connect to each
	 * configured data server via MOUNT, and obtain root FHs.
	 */
	if (cfg.role == REFFS_ROLE_MDS || cfg.role == REFFS_ROLE_COMBINED) {
		if (dstore_init() < 0) {
			LOG("Failed to create dstore hash table");
			exit_code = 1;
			goto out;
		}
		if (cfg.ndata_servers > 0) {
			int load_ret = dstore_load_config(&cfg);

			if (dstore_startup_result(&cfg, load_ret) < 0) {
				LOG("Fixed-inventory data store startup failed");
				exit_code = 1;
				goto out;
			}
			if (load_ret < 0)
				TRACE("Warning: some data stores unavailable");

			/* Pre-create file runway on each dstore. */
			for (unsigned int i = 0; i < cfg.ndata_servers; i++) {
				struct dstore *ds =
					dstore_find(cfg.data_servers[i].id);
				if (!ds || !dstore_is_available(ds)) {
					dstore_put(ds);
					continue;
				}
				if (ds->ds_prototype_config.fixed_inventory) {
					dstore_put(ds);
					continue;
				}
				atomic_store_explicit(
					&ds->ds_runway,
					runway_create(
						ds,
						cfg.runway_size ?
							cfg.runway_size :
							RUNWAY_DEFAULT_SIZE),
					memory_order_release);
				dstore_put(ds);
			}
		}

		/*
		 * Apply pNFS layout config from [[export]] to the root sb.
		 * The root export is always sb_id=1 and is excluded from the
		 * registry save, so layout_types and dstores must be applied
		 * from the TOML config on every startup.
		 *
		 * layout_types = ["ffv1"]  -- enables flex files on root "/"
		 * dstores      = [1]       -- binds dstore 1 (loopback DS)
		 */
		if (cfg.nexports > 0 && cfg.exports[0].layout_types != 0) {
			struct super_block *rs = super_block_find(1);

			if (rs) {
				rs->sb_layout_types =
					cfg.exports[0].layout_types;
				if (cfg.exports[0].ndstores > 0) {
					unsigned int nd =
						cfg.exports[0].ndstores;

					if (nd > SB_MAX_DSTORES)
						nd = SB_MAX_DSTORES;
					rs->sb_ndstores = nd;
					memcpy(rs->sb_dstore_ids,
					       cfg.exports[0].dstores,
					       nd * sizeof(rs->sb_dstore_ids[0]));
				}
				/*
				 * default_coding, same reasoning: the root
				 * superblock is created by ns_init rather
				 * than by the probe protocol, so nothing
				 * else ever applies the TOML key to it.
				 * Until this it was parsed, validated, and
				 * dropped -- an operator could write
				 * default_coding into the config and get no
				 * error and no effect.
				 *
				 * Routed through the validating setter, not
				 * a struct assignment, so the config path
				 * and the probe path accept exactly the
				 * same specs.  A spec that fails validation
				 * here already failed the TOML parser, so
				 * this should not fire -- say so if it
				 * does rather than starting with a policy
				 * the operator did not write.
				 */
				if (!reffs_coding_spec_is_unset(
					    &cfg.exports[0].default_coding)) {
					int cret = super_block_set_default_coding(
						rs,
						&cfg.exports[0].default_coding);

					if (cret)
						LOG("root export: default_coding rejected (%d) -- not applied",
						    cret);
				}
				TRACE("root export: layout_types=0x%x ndstores=%u encoding=%u",
				      rs->sb_layout_types, rs->sb_ndstores,
				      (unsigned)rs->sb_default_coding
					      .cs_encoding_type);
				super_block_put(rs);
			} else {
				LOG("root sb not found after ns_init: pNFS layout config not applied");
			}
		} else if (cfg.ndata_servers > 0) {
			/*
			 * data_server entries configured but no export sets
			 * layout_types -- the per-export layout-policy gate
			 * will deny every LAYOUTGET.  Likely a stale config
			 * predating that gate; surface it loudly.
			 */
			LOG("config: %u data_server entries but no "
			    "export has layout_types -- LAYOUTGET will "
			    "deny all clients (add layout_types = "
			    "[\"ffv1\", \"ffv2\"] to enable pNFS)",
			    cfg.ndata_servers);
		}
	}

	// Create worker threads (cfg.workers honours the TOML "workers" setting;
	// defaults to nproc, clamped to MAX_WORKER_THREADS in the config parser)
	if (create_worker_threads(&running, cfg.workers) < 0) {
		exit_code = 1;
		goto out;
	}

	pthread_sigmask(SIG_UNBLOCK, &mask, NULL);

	// Setup NFS listener (native listener_id = 0)
	lsnr_ipv4_nfs_fd = io_lsnr_setup_ipv4(port);
	if (lsnr_ipv4_nfs_fd < 0) {
		LOG("Failed to setup listener on port %d", port);
		exit_code = 1;
		goto out;
	}

	io_listener_register(lsnr_ipv4_nfs_fd, 0);
	io_add_listener(lsnr_ipv4_nfs_fd);
	io_request_accept_op(lsnr_ipv4_nfs_fd, NULL, rc);

	lsnr_ipv6_nfs_fd = io_lsnr_setup_ipv6(port);
	if (lsnr_ipv6_nfs_fd < 0) {
		LOG("Failed to setup listener on port %d", port);
		exit_code = 1;
		goto out;
	}

	io_listener_register(lsnr_ipv6_nfs_fd, 0);
	io_add_listener(lsnr_ipv6_nfs_fd);
	io_request_accept_op(lsnr_ipv6_nfs_fd, NULL, rc);

	/*
	 * [server] probe_port overrides the XDR-default PROBE_PORT so
	 * two reffsd instances on the same host can pick non-conflicting
	 * admin ports.  Default in parse_server sets it to PROBE_PORT.
	 */
	lsnr_ipv4_probe_fd = io_lsnr_setup_ipv4(cfg.probe_port);
	if (lsnr_ipv4_probe_fd < 0) {
		LOG("Failed to setup listener on port %d", cfg.probe_port);
		exit_code = 1;
		goto out;
	}

	io_listener_register(lsnr_ipv4_probe_fd, 0);
	io_add_listener(lsnr_ipv4_probe_fd);
	io_request_accept_op(lsnr_ipv4_probe_fd, NULL, rc);

	lsnr_ipv6_probe_fd = io_lsnr_setup_ipv6(cfg.probe_port);
	if (lsnr_ipv6_probe_fd < 0) {
		LOG("Failed to setup listener on port %d", cfg.probe_port);
		exit_code = 1;
		goto out;
	}

	io_listener_register(lsnr_ipv6_probe_fd, 0);
	io_add_listener(lsnr_ipv6_probe_fd);
	io_request_accept_op(lsnr_ipv6_probe_fd, NULL, rc);

	/*
	 * [[proxy_mds]] listeners.  Each entry gets its own IPv4+IPv6 pair
	 * on the configured port, tagged with listener_id = cfg.id so that
	 * FHs minted on this listener are scoped to it at PUTFH/PUTROOTFH.
	 */
	for (unsigned int i = 0; i < cfg.nproxy_mds; i++) {
		const struct reffs_proxy_mds_config *pmc = &cfg.proxy_mds[i];

		if (pmc->id == 0) {
			LOG("proxy_mds[%u]: id 0 is reserved for the native listener -- skipping",
			    i);
			continue;
		}
		if (pmc->port == 0) {
			LOG("proxy_mds[%u] (id=%u): missing port -- skipping",
			    i, pmc->id);
			continue;
		}

		lsnr_ipv4_proxy_fd[i] = io_lsnr_setup_ipv4(pmc->port);
		if (lsnr_ipv4_proxy_fd[i] < 0) {
			LOG("Failed to setup proxy_mds[%u] IPv4 listener on port %u",
			    i, pmc->port);
			exit_code = 1;
			goto out;
		}
		io_listener_register(lsnr_ipv4_proxy_fd[i], pmc->id);
		io_add_listener(lsnr_ipv4_proxy_fd[i]);
		io_request_accept_op(lsnr_ipv4_proxy_fd[i], NULL, rc);

		lsnr_ipv6_proxy_fd[i] = io_lsnr_setup_ipv6(pmc->port);
		if (lsnr_ipv6_proxy_fd[i] < 0) {
			LOG("Failed to setup proxy_mds[%u] IPv6 listener on port %u",
			    i, pmc->port);
			exit_code = 1;
			goto out;
		}
		io_listener_register(lsnr_ipv6_proxy_fd[i], pmc->id);
		io_add_listener(lsnr_ipv6_proxy_fd[i]);
		io_request_accept_op(lsnr_ipv6_proxy_fd[i], NULL, rc);

		TRACE("proxy_mds[%u]: listener_id=%u bound on port %u", i,
		      pmc->id, pmc->port);
	}

	/*
	 * Start the PS upstream-session keepalive thread.  Each
	 * [[proxy_mds]] listener owns a long-lived NFSv4.2 session to
	 * its upstream MDS; without periodic SEQUENCE renewals the MDS
	 * expires the session after one lease period (~90s) of
	 * inactivity, and the next forwarded client op fails with
	 * NFS4ERR_BADSESSION.  See lib/nfs4/ps/ps_renewal.h.
	 *
	 * Pick interval = lease / 3 so a single missed tick leaves time
	 * for two more before the lease expires; cap at the default-
	 * lease-derived 30s for low-config-touch deployments.  Skip
	 * entirely when no [[proxy_mds]] is configured -- spawning a
	 * thread that would walk an empty listener table on every tick
	 * is pure waste.
	 */
	if (cfg.nproxy_mds > 0) {
		uint32_t interval = server_lease_time(ss) / 3;

		if (interval == 0)
			interval = 30;
		int prret = ps_renewal_start(interval);

		if (prret < 0)
			LOG("ps_renewal_start failed: %d (PS upstream sessions "
			    "may expire under low traffic)",
			    prret);
		else
			TRACE("ps_renewal: keepalive thread running, "
			      "interval=%us",
			      interval);
	}

	/*
	 * Start the MDS-to-DS session keepalive thread.  Same
	 * motivation as the PS keep-alive above: each NFSv4 dstore
	 * holds a long-lived MDS-to-DS session for control-plane
	 * fan-out (fence / chmod / getattr / reflected GETATTR) and
	 * InBand I/O proxy; without periodic SEQUENCE renewals the DS
	 * expires the session and the next fan-out fails with
	 * NFS4ERR_BADSESSION -- exactly the chunk-collision Track 2
	 * Criterion 1 cascade observed on bench-4.
	 *
	 * Interval: TOML [mds] ds_session_renewal_interval_sec overrides
	 * the default of server_lease_time(ss) / 3.  An explicit 0 in
	 * config disables the keep-alive entirely (opt-out for
	 * deployments without NFSv4 dstores or for benchmark isolation).
	 * Skip start if no dstores are configured -- mirrors the PS
	 * "no [[proxy_mds]]" short-circuit above.
	 */
	if ((cfg.role == REFFS_ROLE_MDS || cfg.role == REFFS_ROLE_COMBINED) &&
	    cfg.ndata_servers > 0) {
		uint32_t interval = cfg.mds.ds_session_renewal_interval_sec;

		if (interval == 0 &&
		    !cfg.mds.ds_session_renewal_explicit_zero) {
			interval = server_lease_time(ss) / 3;
			if (interval < 30)
				interval = 30;
		}

		int drret = ds_renewal_start(interval);

		if (drret < 0)
			LOG("ds_renewal_start failed: %d (MDS-to-DS sessions "
			    "may expire under low fan-out traffic)",
			    drret);
		else if (interval > 0)
			TRACE("ds_renewal: keepalive thread running, "
			      "interval=%us",
			      interval);
	}

	/*
	 * Skip rpcbind registration entirely when [server]
	 * register_with_rpcbind = false.  NFSv4 uses well-known port 2049
	 * (RFC 8881 S1.5) and does not need rpcbind; only NFSv3 MOUNT
	 * auto-discovery clients do.  The ~22 round-trips here can
	 * cause readiness-race flakes when rpcbind is slow or
	 * contended.
	 */
	if (cfg.register_with_rpcbind) {
		/* aggressive cleanup of old registrations */
		for (int v = 1; v <= 4; v++) {
			pmap_unset(NLM_PROG, v);
		}
		pmap_unset(SM_PROG, SM_VERS);
		pmap_unset(MOUNT_PROGRAM, MOUNT_V3);
		pmap_unset(NFS3_PROGRAM, NFS_V3);
		pmap_unset(NFS4_PROGRAM, NFS_V4);

		/* NFSv4 */
		if (pmap_set(NFS4_PROGRAM, NFS_V4, IPPROTO_TCP, port)) {
			TRACE("Registered NFSv4 TCP on port %d", port);
		} else {
			LOG("Failed to register NFSv4 TCP");
		}

		/* NFSv3 */
		if (pmap_set(NFS3_PROGRAM, NFS_V3, IPPROTO_TCP, port)) {
			TRACE("Registered NFSv3 TCP on port %d", port);
		} else {
			LOG("Failed to register NFSv3 TCP");
		}
		if (pmap_set(NFS3_PROGRAM, NFS_V3, IPPROTO_UDP, port)) {
			TRACE("Registered NFSv3 UDP on port %d", port);
		} else {
			LOG("Failed to register NFSv3 UDP");
		}

		/* MOUNTv3 */
		if (pmap_set(MOUNT_PROGRAM, MOUNT_V3, IPPROTO_TCP, port)) {
			TRACE("Registered MOUNTv3 TCP on port %d", port);
		} else {
			LOG("Failed to register MOUNTv3 TCP");
		}
		if (pmap_set(MOUNT_PROGRAM, MOUNT_V3, IPPROTO_UDP, port)) {
			TRACE("Registered MOUNTv3 UDP on port %d", port);
		} else {
			LOG("Failed to register MOUNTv3 UDP");
		}

		/* NLMv4 */
		if (pmap_set(NLM_PROG, NLM4_VERS, IPPROTO_TCP, port)) {
			TRACE("Registered NLMv4 TCP on port %d", port);
		} else {
			LOG("Failed to register NLMv4 TCP");
		}
		if (pmap_set(NLM_PROG, NLM4_VERS, IPPROTO_UDP, port)) {
			TRACE("Registered NLMv4 UDP on port %d", port);
		} else {
			LOG("Failed to register NLMv4 UDP");
		}

		/* NLMv3 */
		if (pmap_set(NLM_PROG, NLM_VERSX, IPPROTO_TCP, port)) {
			TRACE("Registered NLMv3 TCP on port %d", port);
		} else {
			LOG("Failed to register NLMv3 TCP");
		}
		if (pmap_set(NLM_PROG, NLM_VERSX, IPPROTO_UDP, port)) {
			TRACE("Registered NLMv3 UDP on port %d", port);
		} else {
			LOG("Failed to register NLMv3 UDP");
		}

		/* NLMv1 */
		if (pmap_set(NLM_PROG, NLM_VERS, IPPROTO_TCP, port)) {
			TRACE("Registered NLMv1 TCP on port %d", port);
		} else {
			LOG("Failed to register NLMv1 TCP");
		}
		if (pmap_set(NLM_PROG, NLM_VERS, IPPROTO_UDP, port)) {
			TRACE("Registered NLMv1 UDP on port %d", port);
		} else {
			LOG("Failed to register NLMv1 UDP");
		}

		/* NSM */
		if (pmap_set(SM_PROG, SM_VERS, IPPROTO_TCP, port)) {
			TRACE("Registered NSM TCP on port %d", port);
		} else {
			LOG("Failed to register NSM TCP");
		}
		if (pmap_set(SM_PROG, SM_VERS, IPPROTO_UDP, port)) {
			TRACE("Registered NSM UDP on port %d", port);
		} else {
			LOG("Failed to register NSM UDP");
		}
	} else {
		TRACE("rpcbind registration disabled "
		      "(register_with_rpcbind = false)");
	}

	// Spawn backend file-I/O ring thread
	struct backend_thread_args bta = { .running = &running,
					   .rc = rc_backend };
	if (pthread_create(&backend_thread, NULL, backend_thread_fn, &bta) !=
	    0) {
		LOG("Failed to create backend io_uring thread");
		exit_code = 1;
		goto out;
	}
	backend_thread_started = true;

	// Run the main IO processing loop

	LOG("reffsd ready: serving on port %d", port);
	io_handler_main_loop(&running, rc);

	/*
	 * Shutdown ordering:
	 *
	 * 1. Close listener sockets FIRST -- stop accepting new connections.
	 *    The kernel TCP backlog drains (RST to pending clients).
	 * 2. Join worker threads -- drain in-flight requests.
	 * 3. Join backend thread -- flush backend I/O.
	 * 4. Unregister from portmapper (informational).
	 * 5. Persist state / close databases.
	 *
	 * Closing listeners before joining workers prevents new work from
	 * arriving while we wait for workers to finish.
	 */
	trace_lifecycle_shutdown(__func__, __LINE__,
				 "closing listener sockets");
	if (lsnr_ipv4_probe_fd >= 0) {
		close(lsnr_ipv4_probe_fd);
		lsnr_ipv4_probe_fd = -1;
	}
	if (lsnr_ipv4_nfs_fd >= 0) {
		close(lsnr_ipv4_nfs_fd);
		lsnr_ipv4_nfs_fd = -1;
	}
	if (lsnr_ipv6_probe_fd >= 0) {
		close(lsnr_ipv6_probe_fd);
		lsnr_ipv6_probe_fd = -1;
	}
	if (lsnr_ipv6_nfs_fd >= 0) {
		close(lsnr_ipv6_nfs_fd);
		lsnr_ipv6_nfs_fd = -1;
	}
	for (unsigned int i = 0; i < REFFS_CONFIG_MAX_PROXY_MDS; i++) {
		if (lsnr_ipv4_proxy_fd[i] >= 0) {
			close(lsnr_ipv4_proxy_fd[i]);
			lsnr_ipv4_proxy_fd[i] = -1;
		}
		if (lsnr_ipv6_proxy_fd[i] >= 0) {
			close(lsnr_ipv6_proxy_fd[i]);
			lsnr_ipv6_proxy_fd[i] = -1;
		}
	}

	trace_lifecycle_shutdown(__func__, __LINE__,
				 "draining worker and backend threads");
	io_handler_fini(rc);

	pthread_join(backend_thread, NULL);
	backend_thread_started = false;

	trace_lifecycle_shutdown(__func__, __LINE__, "main loop exited");

out:
	if (backend_thread_started) {
		pthread_join(backend_thread, NULL);
		backend_thread_started = false;
	}

	if (cfg.register_with_rpcbind) {
		pmap_unset(NLM_PROG, NLM4_VERS);
		pmap_unset(NLM_PROG, NLM_VERSX);
		pmap_unset(NLM_PROG, NLM_VERS);
		pmap_unset(SM_PROG, SM_VERS);
		pmap_unset(MOUNT_PROGRAM, MOUNT_V3);
		pmap_unset(NFS3_PROGRAM, NFS_V3);
		pmap_unset(NFS4_PROGRAM, NFS_V4);
	}

	if (rc_backend_inited)
		io_backend_fini(rc_backend);

	ring_context_free(rc);
	ring_context_free(rc_backend);

	pthread_sigmask(SIG_UNBLOCK, &mask, NULL);

	TRACE("Final io_context statistics: created=%" PRIu64 ", freed=%" PRIu64
	      ", difference=%" PRIu64,
	      io_context_get_created(), io_context_get_freed(),
	      io_context_get_created() - io_context_get_freed());

	/*
	 * Two shutdown modes:
	 *
	 * Quick (default): persist state, skip full inode/dirent teardown,
	 * exit immediately.  Treats shutdown like a power cut -- recovery
	 * on restart handles the rest.  This is production behavior.  Any
	 * open MDS-facing sessions from [[proxy_mds]] are NOT drained
	 * here: the upstream MDS will see TCP RST and recover the lease
	 * on its own timer, just like it would on a real power cut.
	 * Adding wire-visible DESTROY_SESSION on this path would risk
	 * hanging shutdown on an unreachable upstream.
	 *
	 * Graceful (REFFS_GRACEFUL_SHUTDOWN=1): full teardown of all inodes,
	 * dirents, RCU callbacks.  Maximizes ASAN/LSAN coverage.  Used for
	 * CI unit tests and development.  Can take 60+ seconds under load.
	 */
	const char *graceful_env = getenv("REFFS_GRACEFUL_SHUTDOWN");
	bool graceful = graceful_env && graceful_env[0] == '1';

	if (graceful) {
		trace_lifecycle_shutdown(__func__, __LINE__,
					 "graceful shutdown: full teardown");

		/*
		 * PS-state tear-down runs BEFORE ns_fini: the registry has
		 * no sb references, so ordering against sb teardown doesn't
		 * matter, but putting it here keeps the "first things first"
		 * rule -- PS-layer state is the newest stuff and clears
		 * cleanly before we touch fs-layer state.
		 *
		 * Drain any open upstream sessions before clearing the
		 * registry -- ps_state_fini is non-destructive on attached
		 * mds_sessions, so ownership sits with us here.
		 *
		 * Stop the renewal thread first so it can't race the
		 * session teardown by trying to send SEQUENCE on a
		 * mds_session_destroy'd ms_clnt.  ps_renewal_stop joins
		 * the worker before returning.
		 */
		ps_renewal_stop();

		for (unsigned int i = 0; i < cfg.nproxy_mds; i++) {
			uint32_t lid = cfg.proxy_mds[i].id;
			const struct ps_listener_state *pls;

			if (lid == 0)
				continue;
			pls = ps_state_find(lid);
			if (!pls || !pls->pls_session)
				continue;
			mds_session_destroy(pls->pls_session);
			free(pls->pls_session);
			ps_state_set_session(lid, NULL);
		}
		ps_state_fini();

		/*
		 * reffs_ns_fini calls super_block_drain which does its own
		 * rcu_barrier after unhashing all inodes.  One final barrier
		 * after ns_fini ensures all inode_free_rcu callbacks complete.
		 */
		reffs_ns_fini();
		rcu_barrier();

		probe1_protocol_deregister();
		sm_protocol_deregister();
		nlm4_protocol_deregister();
		nlm_protocol_deregister();
		mount3_protocol_deregister();
		nfs3_protocol_deregister();
		idmap_fini();
		nfs4_protocol_deregister();

		if (cfg.role == REFFS_ROLE_MDS ||
		    cfg.role == REFFS_ROLE_COMBINED) {
			/*
			 * Stop the MDS-to-DS keep-alive thread BEFORE
			 * dstore_fini, by symmetry with the ps_renewal_stop
			 * call above: ds_renewal_stop joins the worker so
			 * the next dstore_collect_all snapshot cannot
			 * outlive the dstore hash table.  Idempotent and
			 * safe even when the thread was never started.
			 */
			ds_renewal_stop();
			dstore_fini();
		}
		client_unload_all_clients();

		if (startup_abort)
			server_state_abort_startup(ss);
		else
			server_state_fini(ss);
	} else {
		trace_lifecycle_shutdown(
			__func__, __LINE__,
			"quick shutdown: persist state and exit");

		/*
		 * Persist critical state so restart recovery works:
		 * - server_state (boot_seq, slot_next, UUID)
		 * - sb registry (export table)
		 * Skip inode/dirent teardown -- recovery rebuilds from disk.
		 */
		if (ss) {
			if (startup_abort)
				server_state_abort_startup(ss);
			else
				server_state_persist_quick(ss);

			/* Persist identity tables (krb5-->unix mappings). */
			if (!startup_abort && ss->ss_state_dir) {
				identity_domain_persist(ss->ss_state_dir);
				identity_map_persist(ss->ss_state_dir);
			}
		}

		/*
		 * Stop the evictor before exit so it doesn't race with
		 * process teardown.
		 */
		evictor_fini();
	}

	trace_lifecycle_shutdown(__func__, __LINE__, "shutdown complete");
	return exit_code;
}
