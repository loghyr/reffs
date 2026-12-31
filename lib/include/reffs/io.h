/*
 * SPDX-FileCopyrightText: 2025 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef _REFFS_IO_H
#define _REFFS_IO_H

#include <signal.h>
#include <stdint.h>
#include <pthread.h>
#include <stdbool.h>
#include <sys/socket.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>

#include <sched.h>
#include <urcu.h>
#include <urcu/rculfhash.h>
#include <urcu/ref.h>

#include "reffs/ring.h"
#include "reffs/task.h"
#include "reffs/network.h"
#include "reffs/tls.h"

// Maximum size for a single write
#define IO_MAX_WRITE_SIZE (1024 * 1024)

#define BUFFER_SIZE 4096

#ifdef HAVE_IO_URING_STRESS
#define QUEUE_DEPTH 128
#else
#define QUEUE_DEPTH 2048
#endif

#define NUM_LISTENERS 1
/* Keep in sync with REFFS_MAX_WORKER_THREADS in settings.h */
#define MAX_WORKER_THREADS 64
#define MAX_PENDING_REQUESTS 256
#define MAX_CONNECTIONS 65536 // Maximum number of concurrent client connections
#define MAX_LISTENERS 1024

/*
 * A conn_info slot stuck in CONN_CLOSING longer than this is wedged
 * -- a healthy drain completes in milliseconds -- and is force-
 * drained back to CONN_UNUSED by io_conn_check_timeouts.  Five
 * seconds is three orders of magnitude past a healthy drain, so it
 * cannot false-positive a drain merely in progress.
 */
#define CONN_CLOSING_FORCE_DRAIN_SECS 5

#define IO_URING_WAIT_SEC (1)
#define IO_URING_WAIT_NSEC (0)

#define IO_URING_WAIT_US \
	((IO_URING_WAIT_SEC * 1000000) + (IO_URING_WAIT_NSEC / 1000))

#define REFFS_IO_RETRY_US (1000) // 1ms for ring contention retries

#define REFFS_IO_MAX_RETRIES (3)
#define REFFS_IO_RING_RETRIES (100) // Aggressive retries for SQE acquisition

/* Queue depth for the backend file-I/O ring (separate from network ring). */
#define BACKEND_QUEUE_DEPTH 512

// Opcodes for different packet types
enum op_type {
	OP_TYPE_ACCEPT = 1,
	OP_TYPE_READ = 2,
	OP_TYPE_WRITE = 3,
	OP_TYPE_CONNECT = 4,
	OP_TYPE_RPC_REQ = 5,
	OP_TYPE_HEARTBEAT = 6,
	OP_TYPE_ALL = 7,
	OP_TYPE_BACKEND_PREAD = 8, /* async pread via backend ring */
	OP_TYPE_BACKEND_PWRITE = 9, /* async pwrite via backend ring */
};

struct rpc_trans;

/*
 * IO operation context -- opaque to callers outside lib/io/.  The full
 * definition lives in lib/io/io_internal.h; diagnostic callers use
 * io_context_probe_snapshot() below to get a POD copy instead of
 * reaching into fields.  Mirrors struct conn_info (commit 9cfa366e)
 * and ring_context (see reffs/ring.h).
 */
struct io_context;

/* IO_CONTEXT_* state flag bits -- shared with the probe1 wire format
 * (see lib/probe1/probe1_xdr.x), so they stay in the public header
 * even though struct io_context itself is opaque.  The static_asserts
 * in probe1_server.c keep wire and internal values in lockstep.
 */
#define IO_CONTEXT_ENTRY_STATE_ACTIVE (1ULL << 0)
#define IO_CONTEXT_ENTRY_STATE_MARKED_DESTROYED (1ULL << 1)
#define IO_CONTEXT_ENTRY_STATE_PENDING_FREE (1ULL << 2)
#define IO_CONTEXT_DIRECT_TLS_DATA (1ULL << 3)
#define IO_CONTEXT_TLS_BIO_PROCESSED (1ULL << 4)
#define IO_CONTEXT_SUBMITTED_EAGAIN (1ULL << 5)
/*
 * Set when io_conn_write_try_start() grants this context the write gate for
 * its fd.  Cleared only when io_conn_write_done() passes the gate to the
 * next queued context.  Prevents concurrent 1MB write SQEs on the same
 * socket fd from interleaving TCP segments and corrupting large reads.
 *
 * Any code that propagates this flag to a continuation io_context (e.g. the
 * partial-write path in io_handle_write) MUST also copy ic_write_gen so that
 * io_conn_write_done() can validate the generation and release the gate.
 */
#define IO_CONTEXT_WRITE_OWNED (1ULL << 6)

/*
 * Buffer-state structs used by the record-marker reassembly layer.
 * Full definitions are in lib/io/io_internal.h; external callers
 * only pass pointers through the public API.
 */
struct record_state;
struct buffer_state;

/*
 * Idle-timeout for live (CONN_CONNECTED) sockets that have NOT
 * had any application-level read / write activity, as seen by
 * io_conn_check_timeouts.
 *
 * The timeout was raised from 60 s, which was inherited from a generic
 * "idle TCP"
 * heuristic; for an NFS-server connection that is too aggressive.
 * The Linux kernel NFS client legitimately leaves the connection
 * quiet for many seconds between RPCs -- userspace mount.nfs4
 * does its own work between the initial RPC NULL probe and
 * EXCHANGE_ID, lease renewals are minutes apart, and a session
 * waiting for a callback round-trip looks just like an idle
 * connection at the byte level.  Track 2 N=8 reproduced the
 * regression: kernel mount.nfs4 sent its NULL probe, took 2+
 * minutes setting up the next RPC, and the server reaped the
 * connection at 60 s -- the client surfaced "mount(2): Input
 * /output error".
 *
 * 600 s (10 min) is a compromise between "never idle-close an
 * NFS connection" (which is what the Linux kernel NFS server
 * does) and keeping a real safety net for genuinely abandoned
 * slots.  No production NFS RPC sequence has a 10-minute gap by
 * design; anything longer is dead and worth closing.  If the
 * bench surfaces a future scenario that legitimately exceeds
 * this, raise further or switch to TCP-keepalive observation
 * (option 2 in the design).
 */
#define CONNECTION_TIMEOUT_SECONDS 600
#define CONNECTION_TIMEOUT_CHECK_INTERVAL 10 // Check every 10 seconds

// Connection states
enum conn_state {
	CONN_UNUSED = 0, // Socket slot not in use
	CONN_LISTENING, // Server socket listening for connections
	CONN_ACCEPTING, // Server socket in the midst of accepting connection
	CONN_ACCEPTED, // Client connection just accepted
	CONN_CONNECTING, // Client-initiated connection in progress
	CONN_CONNECTED, // Successfully connected (both client and server)
	CONN_READING, // Socket reading in progress
	CONN_WRITING, // Socket writing in progress
	CONN_READWRITE, // Socket with both read and write in progress
	CONN_DISCONNECTING, // In the process of disconnecting
	CONN_ERROR, // Connection in error state
	/*
	 * Slot unregistered but in-flight ops (read/write/accept/connect
	 * counts, write gate) have not yet drained.  Set by
	 * io_conn_unregister; transitions to CONN_UNUSED once every count
	 * decrements to zero and the write gate is idle.  Lookups via
	 * io_conn_get / io_conn_tls_snapshot fail while CLOSING so callers
	 * see the slot as gone, but the underlying counters keep being
	 * decremented by stale CQEs landing -- which is the whole point:
	 * a slot must not be reused for a new fd until those CQEs drain,
	 * otherwise an old completion would corrupt the new connection's
	 * state.  io_conn_register on a CLOSING slot returns NULL so the
	 * accept path can retry.
	 */
	CONN_CLOSING
};

enum conn_role {
	CONN_ROLE_UNKNOWN = 0,
	CONN_ROLE_CLIENT, // Client-initiated connection
	CONN_ROLE_SERVER, // Server listener
	CONN_ROLE_ACCEPTED // Server-accepted client connection
};

/*
 * struct conn_info is opaque to callers outside lib/io/.  The full
 * definition lives in lib/io/io_internal.h; reach into fields only
 * via the io_conn_* accessors below.  Mirrors the ring_context
 * opacity pattern -- see reffs/ring.h.
 */
struct conn_info;

/* ------------------------------------------------------------------ */
/* Network ring (existing)                                            */
/* ------------------------------------------------------------------ */
/*
 * tls_cert, tls_key, tls_ca may be NULL -- falls back to env vars
 * then /etc/tlshd/ defaults.
 */
int io_handler_init(struct ring_context *rc, const char *tls_cert,
		    const char *tls_key, const char *tls_ca);
void io_handler_fini(struct ring_context *rc);
void io_handler_main_loop(volatile sig_atomic_t *running,
			  struct ring_context *rc);
void io_handler_stop(void);
void io_handler_signal_shutdown(void);

/*
 * Backend-agnostic shutdown of lib/io/net_state.c state (request
 * table, pending buffers).  Backends must call this from their
 * io_handler_fini after draining in-flight operations.
 */
void io_net_state_fini(void);

/* ------------------------------------------------------------------ */
/* Backend file-I/O ring                                              */
/* ------------------------------------------------------------------ */
int io_backend_init(struct ring_context *rc);
void io_backend_fini(struct ring_context *rc);
void io_backend_main_loop(volatile sig_atomic_t *running,
			  struct ring_context *rc);

int io_request_backend_pread(int fd, void *buf, size_t len, off_t offset,
			     struct rpc_trans *rt, struct ring_context *rc);
int io_request_backend_pwrite(int fd, const void *buf, size_t len, off_t offset,
			      struct rpc_trans *rt, struct ring_context *rc);

void io_backend_set_global(struct ring_context *rc);
struct ring_context *io_backend_get_global(void);

struct ring_context *io_network_get_global(void);

int io_lsnr_setup_ipv4(int port);
int io_lsnr_setup_ipv6(int port);
int *io_lsnr_setup(int port);

int io_request_accept_op(int fd, struct connection_info *ci,
			 struct ring_context *rc);
int io_request_read_op(int fd, struct connection_info *ci,
		       struct ring_context *rc);
int io_request_write_op(int fd, char *buf, int len, uint64_t state,
			struct connection_info *ci, struct ring_context *rc);

/*
 * Re-submit a write on an existing io_context.  Used by rpc_trans_writer
 * to submit the next chunk of an ongoing reply without reallocating the
 * ic.  Each backend issues the appropriate primitive (io_uring_prep_write
 * on liburing, kevent(EV_ADD|EV_ONESHOT, EVFILT_WRITE) on kqueue).
 *
 * Caller must have ic->ic_buffer valid and ic->ic_position pointing at
 * the next byte to send.  The primitive computes chunk_size (clamped
 * to IO_MAX_WRITE_SIZE) and sets ic->ic_expected_len before submitting.
 *
 * Returns 0 on successful submission, -errno on permanent failure
 * (ic is destroyed and the socket is closed in the failure path).
 */
int io_resubmit_write(struct io_context *ic, struct ring_context *rc);

/*
 * Re-submit a read on an existing io_context.  Symmetric to
 * io_resubmit_write: reuses ic->ic_buffer (size BUFFER_SIZE) to
 * submit the next read on ic->ic_fd without reallocating.  Called
 * by io_handle_read's "get_more" path; preserves the ic-reuse
 * perf optimization on the hot read path across both backends.
 *
 * Returns 0 on successful submission, -errno on permanent failure.
 */
int io_resubmit_read(struct io_context *ic, struct ring_context *rc);

int create_worker_threads(volatile sig_atomic_t *running,
			  unsigned int nworkers);
void wait_for_worker_threads(void);

void io_mark_main_thread(void);
void add_task(struct task *task);

// Buffers
//
// The per-connection record-reassembly buffer is lazy-allocated on
// the first plain-NFS read via io_buffer_state_create(fd) and freed
// at the CONN_CLOSING -> CONN_UNUSED transition in conn_info.c.  The
// previous io_client_fd_register / io_client_fd_unregister pair is
// gone; the buffer state lives on struct conn_info as ci_bs.
bool io_buffer_append(struct buffer_state *bs, const char *data, size_t len);
struct buffer_state *io_buffer_state_create(int fd);
struct buffer_state *io_buffer_state_get(int fd);

// Handlers
int io_handle_accept(struct io_context *ic, int client_fd,
		     struct ring_context *rc);
int io_handle_connect(struct io_context *ic, int result,
		      struct ring_context *rc);
int io_handle_read(struct io_context *ic, int bytes_read,
		   struct ring_context *rc);
int io_handle_write(struct io_context *ic, int bytes_written,
		    struct ring_context *rc);

// Context handling
struct io_context *io_context_create(enum op_type op_type, int fd, void *buffer,
				     size_t buffer_len);
void io_context_destroy(struct io_context *ic);
void io_context_update_time(struct io_context *ic);

void io_context_list_active(bool list_em);
void io_context_release_active(void);
void io_context_check_stalled(void);
void io_context_release_destroyed(void);

int io_context_init(void);
int io_context_fini(void);

uint64_t io_context_get_created(void);
uint64_t io_context_get_freed(void);
void io_context_log_stats(void);

void *io_worker_thread(void *arg);
void wake_worker_threads(void);

int io_rpc_trans_cb(struct rpc_trans *rt);

int io_register_request(struct rpc_trans *rt);
struct rpc_trans *io_find_request_by_xid(uint32_t xid);
struct rpc_trans *io_take_request_by_xid(uint32_t xid);
int io_unregister_request(uint32_t xid);

int io_send_request(struct rpc_trans *rt);

static inline const char *io_op_type_to_str(enum op_type op)
{
	switch (op) {
	case OP_TYPE_ACCEPT:
		return "ACCEPT";
	case OP_TYPE_READ:
		return "READ";
	case OP_TYPE_WRITE:
		return "WRITE";
	case OP_TYPE_CONNECT:
		return "CONNECT";
	case OP_TYPE_RPC_REQ:
		return "RPC_REQ";
	case OP_TYPE_HEARTBEAT:
		return "HEARTBEAT";
	case OP_TYPE_ALL:
		return "ALL";
	case OP_TYPE_BACKEND_PREAD:
		return "BACKEND_PREAD";
	case OP_TYPE_BACKEND_PWRITE:
		return "BACKEND_PWRITE";
	}

	return "unknown";
}

// Connection tracking functions
int io_conn_init(void);
struct conn_info *io_conn_register(int fd, enum conn_state initial_state,
				   enum conn_role role);
struct conn_info *io_conn_get(int fd);
void io_conn_update_state(int fd);
bool io_conn_is_state(int fd, enum conn_state state);
int io_conn_unregister(int fd);
void io_conn_cleanup(void);
const char *io_conn_state_to_str(enum conn_state state);
const char *io_conn_role_to_str(enum conn_role role);
/*
 * Sweep the connection table.  idle_timeout_seconds bounds live
 * (CONN_CONNECTED / READING / ...) connections inactive that long
 * -- they are closed.  closing_timeout_seconds bounds slots stuck
 * in CONN_CLOSING: a slot whose drain has not completed in that
 * long is force-drained back to CONN_UNUSED so its fd-keyed table
 * slot can be reused.
 * Returns the count of connections closed plus slots force-drained.
 */
int io_conn_check_timeouts(time_t idle_timeout_seconds,
			   time_t closing_timeout_seconds);

/*
 * Socket teardown.  A registered connection owns its fd number until its
 * slot drains: io_socket_close() moves a live connection to CONN_CLOSING
 * and shuts the socket down, and the number is closed only when the last
 * counted io_context on it is destroyed.  Calls on a slot that is already
 * closing, unused, a listener, or owned by another fd are no-ops, so a
 * repeated teardown cannot close a number that has since been reused.
 *
 * io_socket_close() acts on whatever live connection owns fd; use it only
 * while holding a counted context on that connection.  Callers holding
 * nothing use io_socket_close_gen() with the generation they observed.
 * io_socket_close_unregistered() closes an fd conn_info never tracked.
 */
int io_socket_close(int fd, int error);
int io_socket_close_gen(int fd, uint32_t gen, int error);
void io_socket_close_unregistered(int fd);

/* True if fd is a live socket registered with io_listener_register(). */
bool io_conn_is_listener(int fd);

/* Generation of the live connection on fd, or 0 if there is none. */
uint32_t io_conn_generation(int fd);
void io_add_listener(int fd);

/*
 * Register `fd` as a listening socket tagged with `listener_id` so
 * every connection accepted on this fd inherits the tag.  Native
 * listeners call this with id 0; proxy-server listeners use the
 * id from their [[proxy_mds]] config entry.
 *
 * Idempotent: if the fd is already registered as a listener, the
 * listener_id is updated.  Must be called before io_request_accept_op() arms the
 * first accept.
 */
struct conn_info *io_listener_register(int fd, uint32_t listener_id);

/*
 * Return the listener_id that this fd (accepted or listening) is
 * associated with.  Returns 0 if fd is unknown -- the native
 * listener's id, which is the safe default for callers that do not
 * care about proxy scoping.
 */
uint32_t io_conn_listener_id(int fd);

/*
 * The _gen variants below answer only for the connection with generation
 * gen (0: whichever owns fd), closing or not.  Use them on behalf of a
 * request (rt_conn_gen): its connection may have closed and the number
 * been reused by another connection with different TLS or listener state.
 */
uint32_t io_conn_listener_id_gen(int fd, uint32_t gen);

/*
 * Set the listener_id on an already-registered fd (used by the
 * accept handler to propagate the tag from the listening fd to the
 * accepted client fd).  Takes conn_mutex -- readers via
 * io_conn_listener_id() will observe the update once the lock is
 * released.
 */
void io_conn_set_listener_id(int fd, uint32_t listener_id);

void io_conn_dump(int fd);
void io_conn_dump_all(void);

struct io_context_stats {
	uint64_t ics_created;
	uint64_t ics_freed;
	uint64_t ics_active_cancelled;
	uint64_t ics_active_destroyed;
	uint64_t ics_cancelled_freed;
	uint64_t ics_destroyed_freed;
};

void io_context_stats(struct io_context_stats *ics);

// New reference counting API
int io_conn_add_read_op(int fd);
int io_conn_remove_read_op(int fd);
int io_conn_add_write_op(int fd);
int io_conn_remove_write_op(int fd);
int io_conn_add_accept_op(int fd);
int io_conn_remove_accept_op(int fd);
int io_conn_add_connect_op(int fd);
int io_conn_remove_connect_op(int fd);
int io_conn_set_error(int fd, int error_code);

// Helper functions for operation tracking
bool io_conn_has_read_ops(int fd);
bool io_conn_has_write_ops(int fd);

/*
 * Accessors for callers outside lib/io/ that used to reach into
 * struct conn_info directly.  Return false / no-op if fd has no
 * registered connection.
 */
bool io_conn_is_tls_enabled(int fd);
bool io_conn_is_tls_enabled_gen(int fd, uint32_t gen);
void io_conn_set_tls_handshaking(int fd, bool handshaking);
void io_conn_set_tls_handshaking_gen(int fd, uint32_t gen, bool handshaking);

/*
 * Extract the SHA-256 fingerprint of the TLS
 * peer's certificate (DER-encoded), formatted as colon-separated
 * uppercase hex.  Used by compound_alloc() to populate
 * compound->c_tls_fingerprint for PROXY_REGISTRATION's mTLS
 * allowlist match.
 *
 * Returns 0 on success, -ENOENT when the connection is not over
 * TLS / no peer cert was presented / OpenSSL not compiled in,
 * -EINVAL on bad arguments, -ENOSPC when out_buf is too small
 * (requires 96 bytes for SHA-256 colon-hex + NUL).
 */
int io_conn_get_peer_cert_fingerprint(int fd, char *out_buf,
				      size_t out_buf_len);
int io_conn_get_peer_cert_fingerprint_gen(int fd, uint32_t gen, char *out_buf,
					  size_t out_buf_len);

/*
 * TLS lifecycle for a connection's SSL object.
 *
 * struct conn_info is a stable slot, but ci_ssl is installed by the
 * event-loop thread and freed by the heartbeat thread (io_socket_close
 * -> io_conn_unregister) and by io_handle_read error paths, while
 * worker threads issue SSL_write on the same object.  Reaching into
 * ci_ssl through an io_conn_get() pointer races that teardown -- a
 * use-after-free on the SSL and a data race on the field itself.
 *
 * These accessors make ci_ssl access memory-safe by leaning on the
 * SSL object's own atomic refcount (SSL_up_ref / SSL_free):
 *
 *   io_conn_ssl_install -- hand a freshly SSL_new()'d object to the
 *       slot.  The +1 ref it arrives with becomes the slot's ref.
 *       Also marks the connection as handshaking.  If the fd is no
 *       longer registered the object is freed instead.
 *   io_conn_ssl_acquire -- take a use-ref under conn_mutex and return
 *       the SSL, or NULL if fd has no SSL.  MUST pair with _release.
 *   io_conn_ssl_release -- drop a use-ref taken by _acquire.
 *   io_conn_ssl_clear   -- drop the slot's ref and clear the TLS
 *       flags.  Idempotent.  An outstanding use-ref keeps the SSL
 *       memory alive until its holder releases.
 *
 * io_conn_tls_snapshot reads the TLS flags as a consistent pair under
 * conn_mutex (returns false if fd is not registered).
 * io_conn_tls_set_state writes them as a pair.
 */
void io_conn_ssl_install(int fd, SSL *ssl);
SSL *io_conn_ssl_acquire(int fd);
void io_conn_ssl_release(SSL *ssl);
void io_conn_ssl_clear(int fd);
bool io_conn_tls_snapshot(int fd, bool *tls_enabled, bool *handshaking);
void io_conn_tls_set_state(int fd, bool tls_enabled, bool handshaking);

/*
 * Per-SSL I/O serialisation gate.
 *
 * Memory safety for ci_ssl is handled by io_conn_ssl_acquire/_release,
 * but OpenSSL's SSL_read / SSL_write / SSL_accept / BIO_* are not safe
 * to call concurrently on one SSL: the event-loop thread issues
 * SSL_read on the read path, a worker issues SSL_write under the per-
 * fd write gate, and io_conn_unregister's SSL_shutdown can race both.
 * Testing confirmed this hazard fires under sustained
 * IOR write load (the MDS sends an unprompted close_notify ~6 s in).
 *
 * io_conn_ssl_io_lock takes a per-SSL mutex bound to the SSL's life
 * via SSL_set_ex_data; io_conn_ssl_io_unlock releases it.  Always
 * call lock/unlock between io_conn_ssl_acquire and io_conn_ssl_release,
 * around every SSL_read / SSL_write / SSL_accept / BIO_read /
 * BIO_write / BIO_flush on a slot-owned SSL.  The conn_ssl_drop
 * teardown helper takes the same lock before SSL_shutdown so it
 * cannot race a still-running worker.  Safe to call with ssl == NULL
 * (no-op); the lock is attached eagerly at io_conn_ssl_install time.
 *
 * Lock ordering: per-SSL io_lock is ALWAYS taken outside conn_mutex.
 * Callers acquire the SSL first (which briefly takes conn_mutex
 * internally and drops it), THEN take the io_lock.
 */
void io_conn_ssl_io_lock(SSL *ssl);
void io_conn_ssl_io_unlock(SSL *ssl);

/*
 * Per-fd write serialization gate.
 *
 * io_conn_write_try_start() -- atomically claim the write gate for fd.
 *   IO_WRITE_GATE_START:   the gate was free; the caller may submit.
 *   IO_WRITE_GATE_QUEUED:  the gate was held; ic is queued and the caller
 *                          must not touch it again.
 *   IO_WRITE_GATE_REFUSED: fd is not a live connection; the caller must
 *                          destroy ic and must not submit -- the number
 *                          may already belong to another file or socket.
 *
 * io_conn_write_done() -- release the gate and return the next queued
 *   io_context (with WRITE_OWNED set), or NULL if the queue is empty.
 *   The gate remains active (ci_write_active == true) when a next ic is
 *   returned, so the caller simply calls rpc_trans_writer(next_ic, rc).
 */
/*
 * QUEUED is 0 and START is 1, the values of the old bool return.  REFUSED
 * is non-zero too, so never test the result for truth: compare it with
 * IO_WRITE_GATE_START or switch on it.
 */
enum io_write_gate {
	IO_WRITE_GATE_QUEUED = 0,
	IO_WRITE_GATE_START = 1,
	IO_WRITE_GATE_REFUSED = 2,
};

enum io_write_gate io_conn_write_try_start(int fd, struct io_context *ic);
struct io_context *io_conn_write_done(int fd, uint32_t gen);

void io_check_for_listener_restart(int fd, struct connection_info *ci,
				   struct ring_context *rc);

// Heartbeat code:
int io_heartbeat_init(struct ring_context *rc);
int io_schedule_heartbeat(struct ring_context *rc);
int io_handle_heartbeat(struct io_context *ic, int result,
			struct ring_context *rc);
void io_heartbeat_update_completions(uint64_t count);
int *io_heartbeat_get_listeners(int *num);
uint32_t io_heartbeat_period_get(void);
uint32_t io_heartbeat_period_set(uint32_t seconds);

/*
 * Diagnostic snapshot of an io_context (used by probe1 to dump active
 * contexts without reaching into the opaque struct).  Fields mirror
 * the relevant subset of struct io_context as of the probe call;
 * no pointers into the live state, safe to retain after the call.
 */
struct io_context_snapshot {
	enum op_type op_type;
	int fd;
	uint32_t id;
	uint32_t xid;
	size_t buffer_len;
	size_t position;
	size_t expected_len;
	uint64_t state;
	uint64_t count;
	time_t action_time;
	struct connection_info ci;
};

/*
 * Capture a point-in-time snapshot of all io_contexts whose fd (if
 * non-zero), op_type (if not OP_TYPE_ALL), and state mask match.
 * Returns an array of *out_count entries on success, or NULL if no
 * context matches or allocation fails.  Free with
 * io_context_probe_snapshot_free().
 */
struct io_context_snapshot *io_context_probe_snapshot(int fd, enum op_type op,
						      uint64_t state_mask,
						      int *out_count);
void io_context_probe_snapshot_free(struct io_context_snapshot *arr);

#endif /* _REFFS_IO_H */
