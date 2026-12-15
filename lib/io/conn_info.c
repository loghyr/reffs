/*
 * SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Connection-info bookkeeping: per-fd hash of pending I/O op counts,
 * state transitions, timeout sweeps, and the per-fd write
 * serialization gate.  Backend-agnostic -- no io_uring or kqueue
 * dependencies -- so both backends share a single implementation.
 *
 * Extracted from lib/io/connect.c (which retains the io_uring-specific
 * connect-operation logic).
 */

#ifdef HAVE_CONFIG_H
#include "config.h" // IWYU pragma: keep
#endif

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <openssl/ssl.h>
#include <openssl/sha.h>
#include <openssl/x509.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "reffs/log.h"
#include "reffs/io.h"
#include "reffs/network.h"
#include "trace/io.h"

#include "io_internal.h"

/* Array to track connection states, keyed by (fd % MAX_CONNECTIONS). */
static struct conn_info *connections[MAX_CONNECTIONS];
static pthread_mutex_t conn_mutex = PTHREAD_MUTEX_INITIALIZER;

/*
 * Per-SSL I/O serialisation lock.
 *
 * Memory safety for ci_ssl is established separately; this lock serialises the
 * SSL state machine itself.  An ex_data index minted once at
 * io_conn_init() time tags each conn_info-owned SSL with a
 * reffs_ssl_io_lock that the install/lock/unlock/drop helpers
 * consult.  The free callback runs when OpenSSL's own SSL refcount
 * finally reaches zero, so the lock outlives every use-ref taken
 * by io_conn_ssl_acquire.
 */
struct reffs_ssl_io_lock {
	pthread_mutex_t rsil_mu;
};

static int reffs_ssl_io_lock_index = -1;

/* Drain helper (definition below); forward declared
 * here because the remove_*_op paths call it before its definition. */
static int conn_drain_if_idle_locked(struct conn_info *ci);

/*
 * Close a number conn_info owned, after the slot has drained.  Called
 * with conn_mutex NOT held.  The socket was already shut down when the
 * connection entered CONN_CLOSING.  No-op for fd < 0.
 */
static void conn_close_number(int fd)
{
	if (fd < 0)
		return;
	TRACE("Closing %d", fd);
	close(fd);
}

static void ssl_io_lock_free(void *parent __attribute__((unused)), void *ptr,
			     CRYPTO_EX_DATA *ad __attribute__((unused)),
			     int idx __attribute__((unused)),
			     long argl __attribute__((unused)),
			     void *argp __attribute__((unused)))
{
	struct reffs_ssl_io_lock *lock = ptr;

	if (!lock)
		return;
	/*
	 * OpenSSL invokes this callback when the SSL's ref count reaches
	 * zero, so no other thread can still be using the lock by
	 * happens-before through the SSL ref counter.  But ThreadSanitizer
	 * does not always track the OpenSSL atomic refcount as a
	 * synchronisation primitive, and when the heap reuses this struct's
	 * memory for the next SSL's lock it cannot distinguish the new
	 * object from the old.  Re-lock and unlock the mutex here: the
	 * pthread_mutex_lock acquire forms an explicit happens-before with
	 * every prior pthread_mutex_unlock on this address (including
	 * across threads), which is the synchronisation TSAN can see.
	 * Uncontended at this point, so the cost is one cache miss.
	 */
	pthread_mutex_lock(&lock->rsil_mu);
	pthread_mutex_unlock(&lock->rsil_mu);
	pthread_mutex_destroy(&lock->rsil_mu);
	free(lock);
}

int io_conn_init(void)
{
	pthread_mutex_lock(&conn_mutex);
	memset(connections, 0, sizeof(connections));
	/*
	 * OpenSSL ex_data indices are global to the library, not the
	 * SSL_CTX; mint once per process and reuse across every
	 * io_conn_init() the test suite issues.  The free callback
	 * lives in this TU so the destroy is in lock-step with the
	 * acquisition discipline.
	 */
	if (reffs_ssl_io_lock_index < 0) {
		reffs_ssl_io_lock_index = SSL_get_ex_new_index(
			0, NULL, NULL, NULL, ssl_io_lock_free);
		if (reffs_ssl_io_lock_index < 0) {
			pthread_mutex_unlock(&conn_mutex);
			LOG("SSL_get_ex_new_index failed");
			return -1;
		}
	}
	pthread_mutex_unlock(&conn_mutex);
	return 0;
}

struct conn_info *io_conn_register(int fd, enum conn_state initial_state,
				   enum conn_role role)
{
	struct conn_info *ci = NULL;

	pthread_mutex_lock(&conn_mutex);

	int idx = fd % MAX_CONNECTIONS;
	if (connections[idx] && connections[idx]->ci_state == CONN_CLOSING) {
		/*
		 * A prior connection on this slot
		 * is still draining in-flight CQEs.  Refuse to reuse the
		 * slot now -- if we did, a stale completion for the old
		 * connection would land on the new one and corrupt state.
		 * The accept path is expected to retry; if no retry exists
		 * the kernel's next accept() will give us the same fd and
		 * we'll succeed once the drain completes.
		 */
		pthread_mutex_unlock(&conn_mutex);
		return NULL;
	}
	if (connections[idx] && connections[idx]->ci_fd == fd) {
		/*
		 * A live slot already owns this number, so it was closed and
		 * reused without going through conn_info.  Reusing the slot
		 * would zero the counts that keep the old connection's
		 * contexts accounted for; refuse instead.
		 */
		LOG("fd=%d already registered (state=%s); refusing to re-register",
		    fd, io_conn_state_to_str(connections[idx]->ci_state));
	} else if (!connections[idx] ||
		   connections[idx]->ci_state == CONN_UNUSED) {
		uint32_t saved_gen =
			connections[idx] ? connections[idx]->ci_generation : 0;
		if (!connections[idx]) {
			connections[idx] = malloc(sizeof(struct conn_info));
			if (!connections[idx]) {
				pthread_mutex_unlock(&conn_mutex);
				return NULL;
			}
		}

		ci = connections[idx];
		memset(ci, 0, sizeof(struct conn_info));
		/* 0 means "no connection" to generation checks. */
		ci->ci_generation = saved_gen + 1 ? saved_gen + 1 : 1;
		ci->ci_fd = fd;
		/*
		 * ci_bs stays NULL on fresh registration; the buffer state
		 * is lazy-allocated by io_buffer_state_create() on the first
		 * plain-NFS read.  The NULL state is load-bearing for the
		 * TLS-ClientHello discriminant at the `is_tls_client_hello` probe in io_handle_read.
		 * (The memset above already zeroed ci_bs; this comment
		 * documents the invariant the caller relies on.)
		 */
	} else {
		LOG("Connection slot collision for fd=%d", fd);
	}

	if (ci) {
		ci->ci_state = initial_state;
		ci->ci_role = role;
		ci->ci_last_activity = time(NULL);

		ci->ci_read_count = 0;
		ci->ci_write_count = 0;
		ci->ci_accept_count = 0;
		ci->ci_connect_count = 0;

		ci->ci_write_active = false;
		ci->ci_write_pending_head = NULL;
		ci->ci_write_pending_tail = NULL;
	}

	pthread_mutex_unlock(&conn_mutex);
	return ci;
}

struct conn_info *io_conn_get(int fd)
{
	struct conn_info *ci = NULL;
	pthread_mutex_lock(&conn_mutex);

	int idx = fd % MAX_CONNECTIONS;
	/*
	 * A slot in CONN_CLOSING is unregistered
	 * from the caller's point of view; only in-flight count
	 * bookkeeping (io_conn_remove_*_op / io_conn_write_done) is allowed
	 * to touch it, and those use the internal *_locked helpers below.
	 */
	if (connections[idx] && connections[idx]->ci_fd == fd &&
	    connections[idx]->ci_state != CONN_CLOSING) {
		ci = connections[idx];
	}

	pthread_mutex_unlock(&conn_mutex);
	return ci;
}

struct conn_info *io_listener_register(int fd, uint32_t listener_id)
{
	struct conn_info *ci;

	pthread_mutex_lock(&conn_mutex);
	ci = connections[fd % MAX_CONNECTIONS];
	if (ci && ci->ci_fd == fd && ci->ci_is_listener) {
		ci->ci_listener_id = listener_id;
		pthread_mutex_unlock(&conn_mutex);
		return ci;
	}
	pthread_mutex_unlock(&conn_mutex);

	ci = io_conn_register(fd, CONN_LISTENING, CONN_ROLE_SERVER);
	if (!ci)
		return NULL;

	pthread_mutex_lock(&conn_mutex);
	ci->ci_listener_id = listener_id;
	ci->ci_is_listener = true;
	pthread_mutex_unlock(&conn_mutex);
	return ci;
}

/*
 * The slot registered for fd, closing or not, if its generation is gen
 * (0 matches any).  For per-connection lookups on behalf of a request,
 * which may outlive the connection's counted contexts.
 */
static struct conn_info *conn_owner_locked(int fd, uint32_t gen)
{
	if (fd < 0)
		return NULL;

	struct conn_info *ci = connections[fd % MAX_CONNECTIONS];

	if (!ci || ci->ci_fd != fd)
		return NULL;
	if (gen && ci->ci_generation != gen)
		return NULL;
	return ci;
}

uint32_t io_conn_listener_id_gen(int fd, uint32_t gen)
{
	uint32_t id = 0;

	pthread_mutex_lock(&conn_mutex);
	struct conn_info *ci = conn_owner_locked(fd, gen);
	if (ci)
		id = ci->ci_listener_id;
	pthread_mutex_unlock(&conn_mutex);
	return id;
}

uint32_t io_conn_listener_id(int fd)
{
	return io_conn_listener_id_gen(fd, 0);
}

void io_conn_set_listener_id(int fd, uint32_t listener_id)
{
	pthread_mutex_lock(&conn_mutex);
	int idx = fd % MAX_CONNECTIONS;
	if (connections[idx] && connections[idx]->ci_fd == fd)
		connections[idx]->ci_listener_id = listener_id;
	pthread_mutex_unlock(&conn_mutex);
}

void io_conn_update_state(int fd)
{
	pthread_mutex_lock(&conn_mutex);

	int idx = fd % MAX_CONNECTIONS;
	if (connections[idx] && connections[idx]->ci_fd == fd) {
		enum conn_state old_state = connections[idx]->ci_state;
		enum conn_state new_state;

		if (connections[idx]->ci_read_count > 0) {
			if (connections[idx]->ci_write_count > 0) {
				new_state = CONN_READWRITE;
			} else {
				new_state = CONN_READING;
			}
		} else if (connections[idx]->ci_write_count > 0) {
			new_state = CONN_WRITING;
		} else if (connections[idx]->ci_accept_count > 0) {
			new_state = CONN_ACCEPTING;
		} else if (connections[idx]->ci_connect_count > 0) {
			new_state = CONN_CONNECTING;
		} else if (old_state == CONN_ERROR ||
			   old_state == CONN_DISCONNECTING ||
			   old_state == CONN_UNUSED) {
			new_state = old_state;
		} else {
			new_state = CONN_CONNECTED;
		}

		if (old_state != new_state) {
			trace_io_connection_state_change(
				fd, old_state, new_state, __func__, __LINE__);
			connections[idx]->ci_state = new_state;
		}
	}

	pthread_mutex_unlock(&conn_mutex);
}

/*
 * Op-count bookkeeping.  Each counted io_context (READ, WRITE, ACCEPT,
 * CONNECT) holds one count on its slot from creation to destruction; the
 * counts are what keep a CONN_CLOSING slot -- and its fd number -- from
 * draining while a context can still submit I/O with that number.
 */
static void conn_count_add_locked(struct conn_info *ci, enum op_type op)
{
	int fd = ci->ci_fd;
	enum conn_state old_state = ci->ci_state;
	enum conn_state new_state = old_state;

	switch (op) {
	case OP_TYPE_READ:
		ci->ci_read_count++;
		new_state = ci->ci_write_count > 0 ? CONN_READWRITE :
						     CONN_READING;
		break;
	case OP_TYPE_WRITE:
		ci->ci_write_count++;
		trace_io_connection_count(fd, ci->ci_write_count, __func__,
					  __LINE__);
		new_state = ci->ci_read_count > 0 ? CONN_READWRITE :
						    CONN_WRITING;
		break;
	case OP_TYPE_ACCEPT:
		ci->ci_accept_count++;
		trace_io_connection_count(fd, ci->ci_accept_count, __func__,
					  __LINE__);
		new_state = CONN_ACCEPTING;
		break;
	case OP_TYPE_CONNECT:
		ci->ci_connect_count++;
		trace_io_connection_count(fd, ci->ci_connect_count, __func__,
					  __LINE__);
		new_state = CONN_CONNECTING;
		break;
	default:
		return;
	}

	ci->ci_last_activity = time(NULL);
	if (old_state != new_state) {
		trace_io_connection_state_change(fd, old_state, new_state,
						 __func__, __LINE__);
		ci->ci_state = new_state;
	}
}

/*
 * Draining slots skip the live-state transitions: a CONN_CLOSING slot is
 * heading to CONN_UNUSED, which conn_drain_if_idle_locked completes.
 */
static void conn_count_remove_locked(struct conn_info *ci, enum op_type op)
{
	int fd = ci->ci_fd;
	enum conn_state old_state = ci->ci_state;
	enum conn_state new_state = old_state;
	int *count;
	const char *name;

	switch (op) {
	case OP_TYPE_READ:
		count = &ci->ci_read_count;
		name = "read";
		break;
	case OP_TYPE_WRITE:
		count = &ci->ci_write_count;
		name = "write";
		break;
	case OP_TYPE_ACCEPT:
		count = &ci->ci_accept_count;
		name = "accept";
		break;
	case OP_TYPE_CONNECT:
		count = &ci->ci_connect_count;
		name = "connect";
		break;
	default:
		return;
	}

	if (*count <= 0) {
		LOG("Warning: Attempt to remove %s op when count is zero for fd=%d",
		    name, fd);
		goto out;
	}

	(*count)--;
	trace_io_connection_count(fd, *count, __func__, __LINE__);

	switch (op) {
	case OP_TYPE_READ:
	case OP_TYPE_WRITE:
		if (old_state == CONN_CLOSING)
			break;
		if (ci->ci_read_count > 0)
			new_state = ci->ci_write_count > 0 ? CONN_READWRITE :
							     CONN_READING;
		else if (ci->ci_write_count > 0)
			new_state = CONN_WRITING;
		else
			new_state = CONN_CONNECTED;
		break;
	case OP_TYPE_ACCEPT:
		if (ci->ci_accept_count == 0 && old_state == CONN_ACCEPTING)
			new_state = CONN_LISTENING;
		break;
	case OP_TYPE_CONNECT:
		if (ci->ci_connect_count == 0 && old_state == CONN_CONNECTING)
			new_state = CONN_CONNECTED;
		break;
	default:
		break;
	}

	if (old_state != new_state) {
		trace_io_connection_state_change(fd, old_state, new_state,
						 __func__, __LINE__);
		ci->ci_state = new_state;
	}
out:
	ci->ci_last_activity = time(NULL);
}

/*
 * A live slot for fd: registered for exactly this number and not
 * draining (a drained slot has ci_fd == -1).  want_gen 0 accepts whichever
 * connection currently owns fd; that is only safe for a caller already
 * holding a counted context on it.
 */
static struct conn_info *conn_live_locked(int fd, uint32_t want_gen)
{
	struct conn_info *ci = connections[fd % MAX_CONNECTIONS];

	if (!ci || ci->ci_fd != fd || ci->ci_state == CONN_CLOSING)
		return NULL;
	if (want_gen && ci->ci_generation != want_gen)
		return NULL;
	return ci;
}

int io_conn_op_add(int fd, enum op_type op, uint32_t want_gen,
		   uint32_t *gen_out)
{
	int ret = -1;

	pthread_mutex_lock(&conn_mutex);
	struct conn_info *ci = conn_live_locked(fd, want_gen);
	if (ci) {
		conn_count_add_locked(ci, op);
		if (gen_out)
			*gen_out = ci->ci_generation;
		ret = 0;
	}
	pthread_mutex_unlock(&conn_mutex);
	return ret;
}

int io_conn_op_remove(int fd, enum op_type op, uint32_t gen)
{
	int ret = -1;
	int close_fd = -1;

	pthread_mutex_lock(&conn_mutex);
	struct conn_info *ci = connections[fd % MAX_CONNECTIONS];
	if (ci && ci->ci_fd == fd && (!gen || ci->ci_generation == gen)) {
		conn_count_remove_locked(ci, op);
		close_fd = conn_drain_if_idle_locked(ci);
		ret = 0;
	}
	pthread_mutex_unlock(&conn_mutex);

	conn_close_number(close_fd);
	return ret;
}

int io_conn_add_read_op(int fd)
{
	return io_conn_op_add(fd, OP_TYPE_READ, 0, NULL);
}

int io_conn_remove_read_op(int fd)
{
	return io_conn_op_remove(fd, OP_TYPE_READ, 0);
}

int io_conn_add_write_op(int fd)
{
	return io_conn_op_add(fd, OP_TYPE_WRITE, 0, NULL);
}

int io_conn_remove_write_op(int fd)
{
	return io_conn_op_remove(fd, OP_TYPE_WRITE, 0);
}

int io_conn_add_accept_op(int fd)
{
	return io_conn_op_add(fd, OP_TYPE_ACCEPT, 0, NULL);
}

int io_conn_remove_accept_op(int fd)
{
	return io_conn_op_remove(fd, OP_TYPE_ACCEPT, 0);
}

int io_conn_add_connect_op(int fd)
{
	return io_conn_op_add(fd, OP_TYPE_CONNECT, 0, NULL);
}

int io_conn_remove_connect_op(int fd)
{
	return io_conn_op_remove(fd, OP_TYPE_CONNECT, 0);
}

int io_conn_set_error(int fd, int error_code)
{
	int ret = -1;
	pthread_mutex_lock(&conn_mutex);

	int idx = fd % MAX_CONNECTIONS;
	if (connections[idx] && connections[idx]->ci_fd == fd) {
		trace_io_connection_state_change(fd, connections[idx]->ci_state,
						 CONN_ERROR, __func__,
						 __LINE__);

		connections[idx]->ci_state = CONN_ERROR;
		connections[idx]->ci_error = error_code;
		connections[idx]->ci_last_activity = time(NULL);
		ret = 0;
	}

	pthread_mutex_unlock(&conn_mutex);
	return ret;
}

bool io_conn_is_state(int fd, enum conn_state state)
{
	bool result = false;
	pthread_mutex_lock(&conn_mutex);

	int idx = fd % MAX_CONNECTIONS;
	if (connections[idx] && connections[idx]->ci_fd == fd) {
		result = (connections[idx]->ci_state == state);
	}

	pthread_mutex_unlock(&conn_mutex);
	return result;
}

/*
 * conn_ssl_detach_locked -- detach the SSL object and clear the TLS
 * flags on a slot, with conn_mutex already held by the caller.
 *
 * Returns the detached SSL (the caller MUST drop the slot's ref via
 * conn_ssl_drop() *after* releasing conn_mutex -- SSL_shutdown /
 * SSL_free must never run under the process-wide conn_mutex), or NULL
 * if the slot had no SSL.  Idempotent: a second call returns NULL.
 */
static SSL *conn_ssl_detach_locked(struct conn_info *ci)
{
	SSL *ssl = ci->ci_ssl;

	ci->ci_ssl = NULL;
	ci->ci_tls_enabled = false;
	ci->ci_tls_handshaking = false;
	return ssl;
}

/*
 * conn_ssl_drop -- drop the slot's ref on an SSL object.  SSL objects
 * carry their own atomic refcount; SSL_free decrements it and frees at
 * zero, so an outstanding use-ref (io_conn_ssl_acquire) keeps the
 * object alive past this call.  SSL_shutdown queues the close_notify
 * the same way the pre-refcount teardown did.  NULL-tolerant.  Must be
 * called with conn_mutex NOT held.
 *
 * SSL_shutdown writes the close_notify record into libssl state, so
 * it MUST NOT run concurrent with a worker SSL_write or the event
 * loop SSL_read on the same SSL.  Take the per-SSL
 * io_lock first: outstanding use-ref holders that have entered an
 * SSL_ or BIO_ call hold the lock; we wait for them to finish before
 * issuing the shutdown.
 */
static void conn_ssl_drop(SSL *ssl)
{
	if (!ssl)
		return;
	io_conn_ssl_io_lock(ssl);
	SSL_shutdown(ssl);
	io_conn_ssl_io_unlock(ssl);
	SSL_free(ssl);
}

void io_conn_destroy(struct conn_info *ci)
{
	if (!ci)
		return;

	pthread_mutex_lock(&conn_mutex);
	SSL *ssl = conn_ssl_detach_locked(ci);
	pthread_mutex_unlock(&conn_mutex);

	conn_ssl_drop(ssl);
	free(ci);
}

/*
 * conn_drain_if_idle_locked -- if a slot in CONN_CLOSING has drained
 * (no in-flight read/write/accept/connect ops, write gate idle),
 * complete its transition to CONN_UNUSED so it can be reused.  This
 * complements io_conn_unregister, which now
 * leaves the slot in CONN_CLOSING so stale CQEs land on the correct
 * conn_info rather than corrupting whatever connection has reused
 * the fd in the meantime.  Caller holds conn_mutex.
 */
/*
 * io_buffer_state_get -- look up the per-connection record-reassembly
 * buffer for fd.  Takes conn_mutex internally.  Returns NULL if the
 * connection isn't registered, the fd doesn't match the slot, or the
 * slot is in CONN_CLOSING (the latter mirrors io_conn_get -- a
 * draining slot is logically unregistered from the user-facing API,
 * even though stale CQEs may still find it via the *_locked
 * accessors).
 *
 * The returned bs pointer is safe to dereference outside conn_mutex
 * for the duration of the CQE handler that called this: as long as
 * the caller holds at least one in-flight op on the fd (its read or
	 * write CQE counter is non-zero), conn_drain_if_idle_locked cannot
	 * fire and the bs will not be freed.
 */
struct buffer_state *io_buffer_state_get(int fd)
{
	struct buffer_state *bs = NULL;

	pthread_mutex_lock(&conn_mutex);
	int idx = fd % MAX_CONNECTIONS;
	if (connections[idx] && connections[idx]->ci_fd == fd &&
	    connections[idx]->ci_state != CONN_CLOSING) {
		bs = connections[idx]->ci_bs;
	}
	pthread_mutex_unlock(&conn_mutex);
	return bs;
}

/*
 * io_buffer_state_create -- lazy-allocate the per-connection record
 * reassembly buffer for fd.  Idempotent: if ci_bs is already set,
 * return the existing pointer.  Refuses (returns NULL) for an
 * unregistered fd, a slot-mismatch, or a CONN_CLOSING slot.
 *
 * Allocates the buffer_state head and its 2*BUFFER_SIZE accumulator
 * under conn_mutex; on allocation failure leaves ci_bs NULL and
 * returns NULL.  Callers (currently only io_handle_read) MUST gate
 * on a prior io_buffer_state_get returning NULL -- the
 * NULL-on-fresh-register state is load-bearing for the
 * TLS-ClientHello discriminant at the `is_tls_client_hello` probe in io_handle_read.
 */
struct buffer_state *io_buffer_state_create(int fd)
{
	struct buffer_state *bs = NULL;

	pthread_mutex_lock(&conn_mutex);
	int idx = fd % MAX_CONNECTIONS;
	struct conn_info *ci = connections[idx];
	if (!ci || ci->ci_fd != fd || ci->ci_state == CONN_CLOSING) {
		pthread_mutex_unlock(&conn_mutex);
		return NULL;
	}
	if (ci->ci_bs) {
		/*
		 * Idempotent: a prior call already allocated the bs.
		 * This can happen if two CQE handlers for the same fd
		 * race on first-read; the second to enter sees ci_bs
		 * non-NULL and reuses it.
		 */
		bs = ci->ci_bs;
		pthread_mutex_unlock(&conn_mutex);
		return bs;
	}

	bs = malloc(sizeof(struct buffer_state));
	if (!bs) {
		pthread_mutex_unlock(&conn_mutex);
		return NULL;
	}
	bs->bs_fd = fd;
	bs->bs_capacity = BUFFER_SIZE * 2;
	bs->bs_data = malloc(bs->bs_capacity);
	bs->bs_filled = 0;
	bs->bs_record.rs_last_fragment = false;
	bs->bs_record.rs_fragment_len = 0;
	bs->bs_record.rs_data = NULL;
	bs->bs_record.rs_total_len = 0;
	bs->bs_record.rs_capacity = 0;
	bs->bs_record.rs_position = 0;

	if (!bs->bs_data) {
		free(bs);
		pthread_mutex_unlock(&conn_mutex);
		return NULL;
	}
	ci->ci_bs = bs;
	pthread_mutex_unlock(&conn_mutex);
	return bs;
}

static void conn_free_bs_locked(struct conn_info *ci)
{
	if (ci->ci_bs) {
		free(ci->ci_bs->bs_data);
		free(ci->ci_bs->bs_record.rs_data);
		free(ci->ci_bs);
		ci->ci_bs = NULL;
	}
}

/*
 * Returns the fd number the caller must close via conn_close_number()
 * after dropping conn_mutex, or -1.  The number is closed only here, once
 * no counted context remains, so it cannot be handed to accept() or open()
 * while anything can still submit I/O with it.
 */
static int conn_drain_if_idle_locked(struct conn_info *ci)
{
	int close_fd = -1;

	if (ci->ci_state != CONN_CLOSING)
		return -1;
	if (ci->ci_read_count || ci->ci_write_count || ci->ci_accept_count ||
	    ci->ci_connect_count)
		return -1;
	if (ci->ci_write_active)
		return -1;
	if (ci->ci_close_on_drain) {
		close_fd = ci->ci_fd;
		ci->ci_close_on_drain = false;
	}
	/*
	 * Publish CONN_UNUSED + ci_fd = -1 BEFORE freeing ci_bs.  A late
	 * stale-CQE handler that took conn_mutex between these writes and
	 * the bs free would match on ci_fd == fd in an *_locked accessor
	 * and access freed memory.  With this ordering, once we publish
	 * ci_fd = -1, no fd-keyed lookup matches this slot, so the bs is
	 * logically unreachable for the rest of this critical section.
	 *
	 * The free runs under the same conn_mutex acquisition (the caller
	 * holds it for the entire drain transition).
	 */
	ci->ci_state = CONN_UNUSED;
	ci->ci_fd = -1;
	conn_free_bs_locked(ci);
	return close_fd;
}

int io_conn_unregister(int fd)
{
	int ret = -1;
	int close_fd = -1;
	struct io_context *drain_head = NULL;
	SSL *dead_ssl = NULL;

	pthread_mutex_lock(&conn_mutex);

	int idx = fd % MAX_CONNECTIONS;
	if (connections[idx] && connections[idx]->ci_fd == fd) {
		TRACE("Unregistering connection fd=%d (state=%s, role=%s)", fd,
		      io_conn_state_to_str(connections[idx]->ci_state),
		      io_conn_role_to_str(connections[idx]->ci_role));

		/*
		 * Detach the SSL under conn_mutex; SSL_shutdown / SSL_free
		 * happen below, after the lock is released.
		 */
		dead_ssl = conn_ssl_detach_locked(connections[idx]);

		/*
		 * Drain the pending write queue before transitioning state.
		 * Extract under conn_mutex but call io_context_destroy()
		 * outside it (destroy takes conn_mutex internally --
		 * sequential, not nested -- safe).
		 */
		drain_head = connections[idx]->ci_write_pending_head;
		connections[idx]->ci_write_pending_head = NULL;
		connections[idx]->ci_write_pending_tail = NULL;
		connections[idx]->ci_write_active = false;

		/*
		 * Mark the slot CONN_CLOSING but
		 * keep ci_fd and the in-flight counters.  Stale CQEs
		 * landing on this fd will still find this slot (rather
		 * than a freshly-reused one) and naturally decrement the
		 * counters via the *_remove_op / io_conn_write_done paths,
		 * which call conn_drain_if_idle_locked to transition to
		 * CONN_UNUSED once everything quiesces.  io_conn_register
		 * refuses to reuse a CONN_CLOSING slot, so a new accept
		 * on the same fd number waits for the old conn to drain.
		 */
		connections[idx]->ci_state = CONN_CLOSING;
		close_fd = conn_drain_if_idle_locked(connections[idx]);
		ret = 0;
	} else {
		LOG("Failed to unregister connection fd=%d - not found or mismatch",
		    fd);
	}

	pthread_mutex_unlock(&conn_mutex);

	conn_ssl_drop(dead_ssl);
	conn_close_number(close_fd);

	while (drain_head) {
		struct io_context *next = drain_head->ic_write_next;
		drain_head->ic_write_next = NULL;
		io_context_destroy(drain_head);
		drain_head = next;
	}

	return ret;
}

bool io_conn_has_read_ops(int fd)
{
	bool has_ops = false;
	pthread_mutex_lock(&conn_mutex);

	int idx = fd % MAX_CONNECTIONS;
	if (connections[idx] && connections[idx]->ci_fd == fd) {
		has_ops = (connections[idx]->ci_read_count > 0);
	}

	pthread_mutex_unlock(&conn_mutex);
	return has_ops;
}

bool io_conn_has_write_ops(int fd)
{
	bool has_ops = false;
	pthread_mutex_lock(&conn_mutex);

	int idx = fd % MAX_CONNECTIONS;
	if (connections[idx] && connections[idx]->ci_fd == fd) {
		has_ops = (connections[idx]->ci_write_count > 0);
	}

	pthread_mutex_unlock(&conn_mutex);
	return has_ops;
}

void io_conn_cleanup(void)
{
	pthread_mutex_lock(&conn_mutex);

	for (int i = 0; i < MAX_CONNECTIONS; i++) {
		if (connections[i]) {
			/*
			 * Detach then drop the SSL.  conn_ssl_drop() runs
			 * under conn_mutex here, which io_conn_ssl_clear()
			 * deliberately avoids -- acceptable only because
			 * io_conn_cleanup() runs single-threaded at process
			 * shutdown, so there is no other connection's
			 * bookkeeping for the held lock to stall.
			 */
			SSL *ssl = conn_ssl_detach_locked(connections[i]);
			conn_ssl_drop(ssl);

			/*
			 * Free any lazy-allocated buffer state still attached
			 * to this conn_info.  In the normal lifecycle this is
			 * freed at the CONN_CLOSING -> CONN_UNUSED transition
			 * in conn_drain_if_idle_locked, but at process
			 * shutdown we get here with live connections that
			 * never drained.  io_net_state_fini used to walk a
			 * parallel conn_buffers[] array for the same effect;
			 * after buffer state moved onto conn_info, the
			 * bs lives on conn_info and is freed here.
			 */
			if (connections[i]->ci_bs) {
				free(connections[i]->ci_bs->bs_data);
				free(connections[i]->ci_bs->bs_record.rs_data);
				free(connections[i]->ci_bs);
				connections[i]->ci_bs = NULL;
			}

			free(connections[i]);
			connections[i] = NULL;
		}
	}

	pthread_mutex_unlock(&conn_mutex);
}

int io_socket_close_gen(int fd, uint32_t gen, int error)
{
	struct io_context *drain_head = NULL;
	SSL *dead_ssl = NULL;
	int close_fd;

	if (fd <= 0)
		return -EBADF;

	pthread_mutex_lock(&conn_mutex);

	struct conn_info *ci = conn_live_locked(fd, gen);
	if (!ci || ci->ci_is_listener) {
		/*
		 * Already closing, never registered, reused by another
		 * connection, or a listener.  The number is not ours to close.
		 */
		pthread_mutex_unlock(&conn_mutex);
		TRACE("fd=%d gen=%u: no live connection to close", fd, gen);
		return -ENOENT;
	}

	TRACE("Tearing down fd=%d gen=%u (state=%s, role=%s, error=%d)", fd,
	      ci->ci_generation, io_conn_state_to_str(ci->ci_state),
	      io_conn_role_to_str(ci->ci_role), error);
	trace_io_connection_state_change(fd, ci->ci_state, CONN_CLOSING,
					 __func__, __LINE__);

	ci->ci_error = error;
	dead_ssl = conn_ssl_detach_locked(ci);

	drain_head = ci->ci_write_pending_head;
	ci->ci_write_pending_head = NULL;
	ci->ci_write_pending_tail = NULL;
	ci->ci_write_active = false;

	ci->ci_state = CONN_CLOSING;
	ci->ci_close_on_drain = true;

	/*
	 * Shut down while we still own the number, under conn_mutex so a
	 * concurrent drain cannot close it first.  This makes in-flight
	 * read SQEs complete (EOF or ECONNRESET); close(fd) alone would not,
	 * since each SQE holds its own reference on the struct file.  The
	 * return is ignored: a peer that already went away gives ENOTCONN.
	 */
	shutdown(fd, SHUT_RDWR);

	close_fd = conn_drain_if_idle_locked(ci);

	pthread_mutex_unlock(&conn_mutex);

	conn_ssl_drop(dead_ssl);

	while (drain_head) {
		struct io_context *next = drain_head->ic_write_next;
		drain_head->ic_write_next = NULL;
		io_context_destroy(drain_head);
		drain_head = next;
	}

	conn_close_number(close_fd);
	return 0;
}

int io_socket_close(int fd, int error)
{
	return io_socket_close_gen(fd, 0, error);
}

void io_socket_close_unregistered(int fd)
{
	if (fd <= 0)
		return;
	TRACE("Closing unregistered %d", fd);
	close(fd);
}

bool io_conn_is_listener(int fd)
{
	bool ret;

	pthread_mutex_lock(&conn_mutex);
	struct conn_info *ci = conn_live_locked(fd, 0);
	ret = ci && ci->ci_is_listener;
	pthread_mutex_unlock(&conn_mutex);
	return ret;
}

uint32_t io_conn_generation(int fd)
{
	uint32_t gen = 0;

	pthread_mutex_lock(&conn_mutex);
	struct conn_info *ci = conn_live_locked(fd, 0);
	if (ci)
		gen = ci->ci_generation;
	pthread_mutex_unlock(&conn_mutex);
	return gen;
}

const char *io_conn_state_to_str(enum conn_state state)
{
	switch (state) {
	case CONN_UNUSED:
		return "UNUSED";
	case CONN_LISTENING:
		return "LISTENING";
	case CONN_ACCEPTING:
		return "ACCEPTING";
	case CONN_ACCEPTED:
		return "ACCEPTED";
	case CONN_CONNECTING:
		return "CONNECTING";
	case CONN_CONNECTED:
		return "CONNECTED";
	case CONN_READING:
		return "READING";
	case CONN_WRITING:
		return "WRITING";
	case CONN_READWRITE:
		return "READWRITE";
	case CONN_DISCONNECTING:
		return "DISCONNECTING";
	case CONN_ERROR:
		return "ERROR";
	case CONN_CLOSING:
		return "CLOSING";
	default:
		return "UNKNOWN";
	}
}

const char *io_conn_role_to_str(enum conn_role role)
{
	switch (role) {
	case CONN_ROLE_UNKNOWN:
		return "UNKNOWN";
	case CONN_ROLE_CLIENT:
		return "CLIENT";
	case CONN_ROLE_SERVER:
		return "SERVER";
	case CONN_ROLE_ACCEPTED:
		return "ACCEPTED";
	default:
		return "INVALID";
	}
}

void io_conn_dump(int fd)
{
	struct conn_info *ci = io_conn_get(fd);
	if (!ci) {
		LOG("No connection info for fd=%d", fd);
		return;
	}

	char peer_addr[INET6_ADDRSTRLEN] = { 0 };
	char local_addr[INET6_ADDRSTRLEN] = { 0 };
	uint16_t peer_port = 0, local_port = 0;
	time_t now = time(NULL);

	if (ci->ci_peer_len > 0) {
		addr_to_string((const struct sockaddr_storage *)&ci->ci_peer,
			       peer_addr, INET6_ADDRSTRLEN, &peer_port);
	}

	if (ci->ci_local_len > 0) {
		addr_to_string((const struct sockaddr_storage *)&ci->ci_local,
			       local_addr, INET6_ADDRSTRLEN, &local_port);
	}

	trace_io_active_connections(ci, peer_addr, peer_port, local_addr,
				    local_port, now, __func__, __LINE__);
}

void io_conn_dump_all(void)
{
	pthread_mutex_lock(&conn_mutex);

	TRACE("=== Active Connections ===");
	int active_count = 0;

	time_t now = time(NULL);

	for (int i = 0; i < MAX_CONNECTIONS; i++) {
		if (connections[i] && connections[i]->ci_state != CONN_UNUSED) {
			active_count++;
			struct conn_info *ci = connections[i];

			char peer_addr[INET6_ADDRSTRLEN] = { 0 };
			char local_addr[INET6_ADDRSTRLEN] = { 0 };
			uint16_t peer_port = 0, local_port = 0;

			if (ci->ci_peer_len > 0) {
				addr_to_string((const struct sockaddr_storage
							*)&ci->ci_peer,
					       peer_addr, INET6_ADDRSTRLEN,
					       &peer_port);
			}

			if (ci->ci_local_len > 0) {
				addr_to_string((const struct sockaddr_storage
							*)&ci->ci_local,
					       local_addr, INET6_ADDRSTRLEN,
					       &local_port);
			}

			trace_io_active_connections(ci, peer_addr, peer_port,
						    local_addr, local_port, now,
						    __func__, __LINE__);
		}
	}

	TRACE("Total active connections: %d", active_count);
	TRACE("==========================");

	pthread_mutex_unlock(&conn_mutex);
}

int io_conn_check_timeouts(time_t idle_timeout_seconds,
			   time_t closing_timeout_seconds)
{
	time_t now = time(NULL);
	/*
	 * Collect timed-out connections as (fd, generation) under
	 * conn_mutex, then tear each down with io_socket_close_gen() after
	 * releasing it, so no close or shutdown runs under the global lock.
	 * The generation makes the teardown a no-op if the connection went
	 * away and the number was reused in between.
	 */
	struct {
		int fd;
		uint32_t gen;
	} *to_close = NULL;
	int n_to_close = 0;
	int n_force_drained = 0;

	pthread_mutex_lock(&conn_mutex);

	for (int i = 0; i < MAX_CONNECTIONS; i++) {
		struct conn_info *ci = connections[i];

		if (!ci || ci->ci_state == CONN_UNUSED || ci->ci_fd < 0)
			continue;

		time_t idle = now - ci->ci_last_activity;

		/*
		 * CONN_CLOSING slots get their own, much shorter deadline
		 * (closing_timeout_seconds): a healthy drain finishes in
		 * milliseconds, so a slot still CLOSING seconds later is
		 * wedged -- a count was taken and the matching decrement
		 * never ran.  Free the slot for reuse, but leave the fd
		 * open: a wedged context may still submit I/O with that
		 * number, and leaking one fd is better than letting
		 * accept() or open() hand the number to someone else.
		 */
		if (ci->ci_state == CONN_CLOSING) {
			if (idle <= closing_timeout_seconds)
				continue;
			LOG("Connection fd=%d stuck in CLOSING for %ld seconds (counts: r=%d w=%d a=%d c=%d, write_active=%d); force-draining%s",
			    ci->ci_fd, (long)idle, ci->ci_read_count,
			    ci->ci_write_count, ci->ci_accept_count,
			    ci->ci_connect_count, ci->ci_write_active,
			    ci->ci_close_on_drain ? ", leaving fd open" : "");
			ci->ci_read_count = 0;
			ci->ci_write_count = 0;
			ci->ci_accept_count = 0;
			ci->ci_connect_count = 0;
			ci->ci_write_active = false;
			ci->ci_close_on_drain = false;
			ci->ci_state = CONN_UNUSED;
			ci->ci_fd = -1;
			conn_free_bs_locked(ci);
			n_force_drained++;
			continue;
		}

		/*
		 * Listener sockets are exempt from the idle sweep: a
		 * listener with no incoming connections is idle by
		 * definition, not stale, and closing it would silently
		 * stop the server accepting on that service.  CONN_LISTENING
		 * is an idle listener; CONN_ACCEPTING is a listener with an
		 * accept SQE armed (ci_last_activity is only refreshed when
		 * an accept is (re-)armed, so a quiet listener's timestamp
		 * ages indefinitely).
		 */
		if (ci->ci_is_listener || ci->ci_state == CONN_LISTENING ||
		    ci->ci_state == CONN_ACCEPTING)
			continue;

		/* Live connection: close it if idle past the idle deadline. */
		if (idle <= idle_timeout_seconds)
			continue;
		if (!to_close) {
			to_close = malloc(MAX_CONNECTIONS * sizeof(*to_close));
			if (!to_close)
				continue;
		}
		LOG("Connection fd=%d timed out (%ld seconds inactive)",
		    ci->ci_fd, (long)idle);
		to_close[n_to_close].fd = ci->ci_fd;
		to_close[n_to_close].gen = ci->ci_generation;
		n_to_close++;
	}

	pthread_mutex_unlock(&conn_mutex);

	for (int i = 0; i < n_to_close; i++)
		io_socket_close_gen(to_close[i].fd, to_close[i].gen, ETIMEDOUT);
	free(to_close);

	return n_to_close + n_force_drained;
}

/*
 * io_conn_write_try_start -- claim the per-fd write serialization gate.
 *
 * Gate free: take it and return IO_WRITE_GATE_START; the caller submits.
 * Gate held: append ic to ci_write_pending and return IO_WRITE_GATE_QUEUED;
 * the caller must not touch ic again -- io_conn_write_done() hands it on.
 * fd not a live connection, or not the one ic was created on (ic_conn_gen,
 * 0 matches any): return IO_WRITE_GATE_REFUSED; the caller
 * destroys ic.  Submitting anyway could write into whatever file or socket
 * has since been given the number.
 */
enum io_write_gate io_conn_write_try_start(int fd, struct io_context *ic)
{
	enum io_write_gate gate = IO_WRITE_GATE_REFUSED;

	pthread_mutex_lock(&conn_mutex);

	struct conn_info *ci = conn_live_locked(fd, ic->ic_conn_gen);
	if (ci) {
		if (!ci->ci_write_active) {
			ci->ci_write_active = true;
			ic->ic_write_gen = ci->ci_generation;
			gate = IO_WRITE_GATE_START;
		} else {
			ic->ic_write_next = NULL;
			if (!ci->ci_write_pending_head) {
				ci->ci_write_pending_head = ic;
				ci->ci_write_pending_tail = ic;
			} else {
				ci->ci_write_pending_tail->ic_write_next = ic;
				ci->ci_write_pending_tail = ic;
			}
			gate = IO_WRITE_GATE_QUEUED;
		}
	}

	pthread_mutex_unlock(&conn_mutex);
	return gate;
}

/*
 * io_conn_write_done -- release the per-fd write gate after a write completes.
 *
 * gen must match ci->ci_generation.  A mismatch means a stale write CQE
 * arrived for a connection that has already been closed and whose fd was
 * reused by a new connection.  In that case the gate belongs to the new
 * connection and must not be touched; return NULL silently.
 *
 * If there are queued writers, dequeue the head, mark it WRITE_OWNED,
 * stamp its ic_write_gen, and return it.  ci_write_active remains true.
 *
 * If the queue is empty, clear ci_write_active and return NULL.
 */
struct io_context *io_conn_write_done(int fd, uint32_t gen)
{
	struct io_context *next_ic = NULL;
	int close_fd = -1;

	pthread_mutex_lock(&conn_mutex);

	int idx = fd % MAX_CONNECTIONS;
	if (connections[idx] && connections[idx]->ci_fd == fd &&
	    connections[idx]->ci_generation == gen) {
		struct conn_info *ci = connections[idx];
		if (ci->ci_write_pending_head) {
			next_ic = ci->ci_write_pending_head;
			ci->ci_write_pending_head = next_ic->ic_write_next;
			next_ic->ic_write_next = NULL;
			if (!ci->ci_write_pending_head)
				ci->ci_write_pending_tail = NULL;
			next_ic->ic_state |= IO_CONTEXT_WRITE_OWNED;
			next_ic->ic_write_gen = ci->ci_generation;
		} else {
			ci->ci_write_active = false;
		}
		/*
		 * The write gate just emptied
		 * may have been the last in-flight op on a CLOSING slot.
		 */
		close_fd = conn_drain_if_idle_locked(ci);
	}

	pthread_mutex_unlock(&conn_mutex);
	conn_close_number(close_fd);
	return next_ic;
}

bool io_conn_is_tls_enabled_gen(int fd, uint32_t gen)
{
	bool enabled = false;

	pthread_mutex_lock(&conn_mutex);
	struct conn_info *ci = conn_owner_locked(fd, gen);
	if (ci)
		enabled = ci->ci_tls_enabled;
	pthread_mutex_unlock(&conn_mutex);

	return enabled;
}

bool io_conn_is_tls_enabled(int fd)
{
	return io_conn_is_tls_enabled_gen(fd, 0);
}

int io_conn_get_peer_cert_fingerprint(int fd, char *out_buf, size_t out_buf_len)
{
	return io_conn_get_peer_cert_fingerprint_gen(fd, 0, out_buf,
						     out_buf_len);
}

int io_conn_get_peer_cert_fingerprint_gen(int fd, uint32_t gen, char *out_buf,
					  size_t out_buf_len)
{
	if (!out_buf || out_buf_len == 0)
		return -EINVAL;
	/* SHA-256 colon-hex: 32 bytes * 2 hex chars + 31 colons + NUL = 96 */
	if (out_buf_len < 96)
		return -ENOSPC;

	out_buf[0] = '\0';

	X509 *cert = NULL;

	/*
	 * Pull the X509 reference INSIDE the locked
	 * window.  SSL_get_peer_certificate ref-bumps the X509 (we
	 * X509_free below to balance), but SSL itself is NOT
	 * refcounted by that call -- pulling a raw SSL pointer out of
	 * the conn table and using it after unlock would race with a
	 * concurrent SSL_free in io_conn_unregister / handlers.c
	 * teardown paths (UAF).  So read-and-extract under the lock,
	 * drop the lock, then operate on the (independently
	 * refcounted) X509 alone.
	 */
	pthread_mutex_lock(&conn_mutex);
	struct conn_info *ci = conn_owner_locked(fd, gen);

	if (ci && ci->ci_tls_enabled && ci->ci_ssl)
		cert = SSL_get_peer_certificate(ci->ci_ssl);
	pthread_mutex_unlock(&conn_mutex);

	if (!cert)
		return -ENOENT;

	/* Serialize cert to DER, hash, hex-format. */
	int der_len = i2d_X509(cert, NULL);
	int ret = 0;

	if (der_len <= 0) {
		ret = -ENOENT;
		goto out;
	}

	unsigned char *der = malloc(der_len);

	if (!der) {
		ret = -ENOMEM;
		goto out;
	}
	unsigned char *p = der;

	if (i2d_X509(cert, &p) <= 0) {
		free(der);
		ret = -ENOENT;
		goto out;
	}

	unsigned char hash[SHA256_DIGEST_LENGTH];

	SHA256(der, der_len, hash);
	free(der);

	/* Format as colon-separated uppercase hex. */
	for (int i = 0; i < SHA256_DIGEST_LENGTH; i++) {
		snprintf(out_buf + i * 3, 4, "%02X%s", hash[i],
			 (i == SHA256_DIGEST_LENGTH - 1) ? "" : ":");
	}

out:
	X509_free(cert);
	return ret;
}

void io_conn_set_tls_handshaking_gen(int fd, uint32_t gen, bool handshaking)
{
	pthread_mutex_lock(&conn_mutex);
	struct conn_info *ci = conn_owner_locked(fd, gen);
	if (ci)
		ci->ci_tls_handshaking = handshaking;
	pthread_mutex_unlock(&conn_mutex);
}

void io_conn_set_tls_handshaking(int fd, bool handshaking)
{
	io_conn_set_tls_handshaking_gen(fd, 0, handshaking);
}

/*
 * TLS SSL-object lifecycle.  See reffs/io.h for
 * the contract.  The SSL object's own atomic refcount is the lifecycle
 * counter: the slot holds one ref, each io_conn_ssl_acquire() adds a
 * use-ref, and the object frees when the last ref is dropped.
 */
void io_conn_ssl_install(int fd, SSL *ssl)
{
	SSL *orphan = NULL;

	/*
	 * Attach the per-SSL io_lock now, while we still own the +1 ref
	 * SSL_new() handed us and before publishing into the slot.  If
	 * the allocation or attach fails we still install the SSL --
	 * io_conn_ssl_io_lock/_unlock are NULL-tolerant -- and rely on
	 * the in-flight write-gate to bound contention; logged so an
	 * operator can spot persistent allocation pressure.
	 */
	if (ssl && reffs_ssl_io_lock_index >= 0 &&
	    !SSL_get_ex_data(ssl, reffs_ssl_io_lock_index)) {
		struct reffs_ssl_io_lock *lock = calloc(1, sizeof(*lock));
		if (lock) {
			pthread_mutex_init(&lock->rsil_mu, NULL);
			if (SSL_set_ex_data(ssl, reffs_ssl_io_lock_index,
					    lock) == 0) {
				pthread_mutex_destroy(&lock->rsil_mu);
				free(lock);
				LOG("SSL_set_ex_data failed; SSL on fd=%d will run unserialised",
				    fd);
			}
		} else {
			LOG("OOM allocating reffs_ssl_io_lock for fd=%d", fd);
		}
	}

	pthread_mutex_lock(&conn_mutex);
	int idx = fd % MAX_CONNECTIONS;
	if (connections[idx] && connections[idx]->ci_fd == fd) {
		struct conn_info *ci = connections[idx];
		/*
		 * A fresh handshake should never find an SSL already
		 * installed; detach any stale one defensively so it
		 * cannot leak.
		 */
		orphan = ci->ci_ssl;
		ci->ci_ssl = ssl;
		ci->ci_tls_handshaking = true;
		ci->ci_tls_enabled = false;
		ci->ci_handshake_final_pending = false;
	} else {
		/*
		 * fd vanished between SSL_new() and install -- the +1 we
		 * were handed has no slot to live in.
		 */
		orphan = ssl;
	}
	pthread_mutex_unlock(&conn_mutex);

	conn_ssl_drop(orphan);
}

SSL *io_conn_ssl_acquire(int fd)
{
	SSL *ssl = NULL;

	pthread_mutex_lock(&conn_mutex);
	int idx = fd % MAX_CONNECTIONS;
	/*
	 * ci_ssl is detached in io_conn_unregister
	 * before the state moves to CONN_CLOSING, so the ssl pointer
	 * is already NULL here in practice; the explicit state check
	 * is defence in depth in case a future caller re-installs an
	 * SSL on a draining slot.
	 */
	if (connections[idx] && connections[idx]->ci_fd == fd &&
	    connections[idx]->ci_state != CONN_CLOSING &&
	    connections[idx]->ci_ssl) {
		ssl = connections[idx]->ci_ssl;
		SSL_up_ref(ssl);
	}
	pthread_mutex_unlock(&conn_mutex);
	return ssl;
}

void io_conn_ssl_release(SSL *ssl)
{
	/*
	 * Drop a use-ref.  Not SSL_shutdown -- a use-ref holder finishing
	 * with the object is a refcount event, not a protocol event; the
	 * close_notify is queued once by conn_ssl_drop() at teardown.
	 */
	if (ssl)
		SSL_free(ssl);
}

void io_conn_ssl_clear(int fd)
{
	SSL *ssl = NULL;

	pthread_mutex_lock(&conn_mutex);
	int idx = fd % MAX_CONNECTIONS;
	if (connections[idx] && connections[idx]->ci_fd == fd)
		ssl = conn_ssl_detach_locked(connections[idx]);
	pthread_mutex_unlock(&conn_mutex);

	conn_ssl_drop(ssl);
}

bool io_conn_tls_snapshot(int fd, bool *tls_enabled, bool *handshaking)
{
	bool found = false;

	pthread_mutex_lock(&conn_mutex);
	int idx = fd % MAX_CONNECTIONS;
	/*
	 * Treat a CONN_CLOSING slot as gone --
	 * callers (notably io_rpc_trans_cb) use this snapshot as the
	 * gate for "is the connection still tracked", and the slot is
	 * not tracked from a fresh op's point of view once it has
	 * entered the drain state.
	 */
	if (connections[idx] && connections[idx]->ci_fd == fd &&
	    connections[idx]->ci_state != CONN_CLOSING) {
		if (tls_enabled)
			*tls_enabled = connections[idx]->ci_tls_enabled;
		if (handshaking)
			*handshaking = connections[idx]->ci_tls_handshaking;
		found = true;
	}
	pthread_mutex_unlock(&conn_mutex);
	return found;
}

void io_conn_tls_set_state(int fd, bool tls_enabled, bool handshaking)
{
	pthread_mutex_lock(&conn_mutex);
	int idx = fd % MAX_CONNECTIONS;
	if (connections[idx] && connections[idx]->ci_fd == fd) {
		connections[idx]->ci_tls_enabled = tls_enabled;
		connections[idx]->ci_tls_handshaking = handshaking;
	}
	pthread_mutex_unlock(&conn_mutex);
}

/*
 * Per-SSL I/O serialisation.  The lock is
 * attached to the SSL itself via ex_data, so its life matches the
 * SSL's life and slot reuse cannot poison it.  NULL-tolerant on the
 * SSL pointer and on a missing ex_data lock (only logged once at
 * install time): callers must always be safe to invoke even if the
 * lock allocation failed, otherwise an OOM at install time would
 * turn into a deadlock here.
 */
void io_conn_ssl_io_lock(SSL *ssl)
{
	if (!ssl || reffs_ssl_io_lock_index < 0)
		return;
	struct reffs_ssl_io_lock *lock =
		SSL_get_ex_data(ssl, reffs_ssl_io_lock_index);
	if (lock)
		pthread_mutex_lock(&lock->rsil_mu);
}

void io_conn_ssl_io_unlock(SSL *ssl)
{
	if (!ssl || reffs_ssl_io_lock_index < 0)
		return;
	struct reffs_ssl_io_lock *lock =
		SSL_get_ex_data(ssl, reffs_ssl_io_lock_index);
	if (lock)
		pthread_mutex_unlock(&lock->rsil_mu);
}
