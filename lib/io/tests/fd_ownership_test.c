/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

/*
 * Socket fd-number ownership tests (reffs #100).
 *
 * A connection's fd number must stay open until every counted io_context
 * on its conn_info slot has been destroyed, and must be closed exactly
 * once.  Otherwise the kernel can hand the number to accept() or open()
 * while a stale context still submits I/O with it, and replies or file
 * data land in the wrong socket or file.
 *
 * These tests use real socketpair() fds so fcntl(F_GETFD) can observe
 * whether the number is still open.  No io_uring ring, no threads.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

#include <check.h>

#include "reffs/io.h"
#include "reffs/rpc.h"

#include "io_internal.h"

/* Made-up number for slot-only tests; never opened or closed. */
#define FD_FAKE 401

static bool fd_is_open(int fd)
{
	return fcntl(fd, F_GETFD) != -1;
}

static void setup(void)
{
	io_conn_init();
	ck_assert_int_eq(io_context_init(), 0);
}

static void teardown(void)
{
	io_conn_cleanup();
}

START_TEST(test_close_deferred_until_drain)
{
	/*
	 * With a read in flight, teardown must not release the number:
	 * the read SQE still refers to it, and a reused number would let
	 * later I/O for this connection reach whoever took it.  The
	 * number is closed when the last counted context goes away.
	 */
	int sv[2];

	ck_assert_int_eq(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
	ck_assert_ptr_nonnull(
		io_conn_register(sv[0], CONN_CONNECTED, CONN_ROLE_SERVER));

	struct io_context *ic = io_context_create(OP_TYPE_READ, sv[0], NULL, 0);

	ck_assert_ptr_nonnull(ic);

	io_socket_close(sv[0], ECONNRESET);
	ck_assert(fd_is_open(sv[0]));

	io_context_destroy(ic);
	ck_assert(!fd_is_open(sv[0]));

	close(sv[1]);
}
END_TEST

START_TEST(test_second_close_spares_reused_number)
{
	/*
	 * Teardown runs once per failing CQE, so a connection can be
	 * closed two or three times.  Once the number has been reused,
	 * a repeated close must not touch the new owner.
	 */
	int a[2], b[2];

	ck_assert_int_eq(socketpair(AF_UNIX, SOCK_STREAM, 0, a), 0);
	ck_assert_ptr_nonnull(
		io_conn_register(a[0], CONN_CONNECTED, CONN_ROLE_SERVER));

	/* Idle connection: closes immediately. */
	io_socket_close(a[0], ECONNRESET);
	ck_assert(!fd_is_open(a[0]));
	close(a[1]);

	/* Lowest-free allocation hands the same number to the new pair. */
	ck_assert_int_eq(socketpair(AF_UNIX, SOCK_STREAM, 0, b), 0);
	ck_assert_int_eq(b[0], a[0]);

	io_socket_close(a[0], ECONNRESET);
	ck_assert(fd_is_open(b[0]));

	close(b[0]);
	close(b[1]);
}
END_TEST

START_TEST(test_stale_read_spares_reused_number)
{
	/*
	 * A read armed for a connection that has closed must neither attach
	 * to the connection that reused its number, which would split that
	 * connection's byte stream, nor tear it down.  Every backend refuses
	 * before touching the ring, so none is needed here.
	 */
	int a[2], b[2];

	ck_assert_int_eq(socketpair(AF_UNIX, SOCK_STREAM, 0, a), 0);
	ck_assert_ptr_nonnull(
		io_conn_register(a[0], CONN_CONNECTED, CONN_ROLE_SERVER));
	uint32_t old_gen = io_conn_generation(a[0]);

	io_socket_close(a[0], ECONNRESET);
	close(a[1]);

	ck_assert_int_eq(socketpair(AF_UNIX, SOCK_STREAM, 0, b), 0);
	ck_assert_int_eq(b[0], a[0]);

	struct conn_info *ci =
		io_conn_register(b[0], CONN_CONNECTED, CONN_ROLE_SERVER);

	ck_assert_ptr_nonnull(ci);

	ck_assert_int_lt(io_request_read_op_gen(b[0], old_gen, NULL, NULL), 0);
	ck_assert_int_eq(ci->ci_read_count, 0);
	ck_assert_int_eq(ci->ci_state, CONN_CONNECTED);
	ck_assert(fd_is_open(b[0]));

	io_socket_close(b[0], ECONNRESET);
	close(b[1]);
}
END_TEST

START_TEST(test_context_refused_on_closing_slot)
{
	/*
	 * A connection being torn down must not get new I/O.  The counted
	 * op is what keeps the number reserved, so a context whose op
	 * could not be counted must not be handed out at all.
	 */
	int sv[2];

	ck_assert_int_eq(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
	ck_assert_ptr_nonnull(
		io_conn_register(sv[0], CONN_CONNECTED, CONN_ROLE_SERVER));

	struct io_context *rd = io_context_create(OP_TYPE_READ, sv[0], NULL, 0);

	ck_assert_ptr_nonnull(rd);

	io_socket_close(sv[0], ECONNRESET);

	struct io_context *wr =
		io_context_create(OP_TYPE_WRITE, sv[0], NULL, 0);

	ck_assert_ptr_null(wr);

	io_context_destroy(rd);
	close(sv[1]);
}
END_TEST

START_TEST(test_write_try_start_unregistered)
{
	/*
	 * A reply for a connection that is gone or closing must not be
	 * submitted: the number may already belong to another socket or
	 * to a data file.  The gate refuses rather than granting.
	 */
	struct io_context ic = { 0 };

	ck_assert_int_eq(io_conn_write_try_start(FD_FAKE, &ic),
			 IO_WRITE_GATE_REFUSED);

	int sv[2];

	ck_assert_int_eq(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
	ck_assert_ptr_nonnull(
		io_conn_register(sv[0], CONN_CONNECTED, CONN_ROLE_SERVER));

	struct io_context *rd = io_context_create(OP_TYPE_READ, sv[0], NULL, 0);

	ck_assert_ptr_nonnull(rd);
	io_socket_close(sv[0], ECONNRESET);

	struct io_context wr = { 0 };

	ck_assert_int_eq(io_conn_write_try_start(sv[0], &wr),
			 IO_WRITE_GATE_REFUSED);

	io_context_destroy(rd);
	close(sv[1]);
}
END_TEST

START_TEST(test_stale_ic_does_not_touch_new_generation)
{
	/*
	 * After a force drain the slot can be reused for the same number.
	 * A context from the old connection that is destroyed late must
	 * not decrement the new connection's counters; otherwise the new
	 * slot drains early and its fd is closed under live I/O.
	 */
	int sv[2];

	ck_assert_int_eq(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
	ck_assert_ptr_nonnull(
		io_conn_register(sv[0], CONN_CONNECTED, CONN_ROLE_SERVER));

	struct io_context *stale =
		io_context_create(OP_TYPE_READ, sv[0], NULL, 0);

	ck_assert_ptr_nonnull(stale);

	io_socket_close(sv[0], ECONNRESET);
	/* Closing deadline -1: any CLOSING slot counts as wedged. */
	io_conn_check_timeouts(3600, -1);

	struct conn_info *ci =
		io_conn_register(sv[0], CONN_CONNECTED, CONN_ROLE_SERVER);

	ck_assert_ptr_nonnull(ci);

	struct io_context *fresh =
		io_context_create(OP_TYPE_READ, sv[0], NULL, 0);

	ck_assert_ptr_nonnull(fresh);
	ck_assert_int_eq(ci->ci_read_count, 1);

	io_context_destroy(stale);
	ck_assert_int_eq(ci->ci_read_count, 1);

	io_context_destroy(fresh);
	ck_assert_int_eq(ci->ci_read_count, 0);

	close(sv[0]);
	close(sv[1]);
}
END_TEST

START_TEST(test_register_live_same_fd_collides)
{
	/*
	 * Registering a number that a live slot already owns means the
	 * number was closed and reused behind conn_info's back.  Treat it
	 * as a collision rather than zeroing the live slot's counters.
	 */
	struct conn_info *ci =
		io_conn_register(FD_FAKE, CONN_CONNECTED, CONN_ROLE_SERVER);

	ck_assert_ptr_nonnull(ci);
	ck_assert_int_eq(io_conn_add_read_op(FD_FAKE), 0);

	ck_assert_ptr_null(
		io_conn_register(FD_FAKE, CONN_CONNECTED, CONN_ROLE_SERVER));
	ck_assert_int_eq(ci->ci_read_count, 1);

	ck_assert_int_eq(io_conn_remove_read_op(FD_FAKE), 0);
	ck_assert_int_eq(io_conn_unregister(FD_FAKE), 0);
}
END_TEST

START_TEST(test_listener_not_closed_by_socket_close)
{
	/*
	 * An accept error (EMFILE under fd pressure) must not close the
	 * listening socket; reffsd would stop accepting and later close
	 * the number again at shutdown.
	 */
	int fd = socket(AF_INET, SOCK_STREAM, 0);

	ck_assert_int_ge(fd, 0);
	ck_assert_ptr_nonnull(io_listener_register(fd, 0));

	io_socket_close(fd, EMFILE);
	ck_assert(fd_is_open(fd));

	struct conn_info *ci = io_conn_get(fd);

	ck_assert_ptr_nonnull(ci);
	ck_assert_int_eq(ci->ci_state, CONN_LISTENING);

	close(fd);
}
END_TEST

START_TEST(test_force_drain_keeps_fd_open)
{
	/*
	 * A force-drained slot may still have a wedged context holding the
	 * number.  Leaking the fd is preferred to letting the number be
	 * reused under it.
	 */
	int sv[2];

	ck_assert_int_eq(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
	ck_assert_ptr_nonnull(
		io_conn_register(sv[0], CONN_CONNECTED, CONN_ROLE_SERVER));

	struct io_context *ic = io_context_create(OP_TYPE_READ, sv[0], NULL, 0);

	ck_assert_ptr_nonnull(ic);

	io_socket_close(sv[0], ECONNRESET);
	io_conn_check_timeouts(3600, -1);

	ck_assert(fd_is_open(sv[0]));
	ck_assert_ptr_null(io_conn_get(sv[0]));

	/* The wedged context finally completes: still no close. */
	io_context_destroy(ic);
	ck_assert(fd_is_open(sv[0]));

	close(sv[0]);
	close(sv[1]);
}
END_TEST

START_TEST(test_reply_gen_mismatch_dropped)
{
	/*
	 * A worker can finish a request after its connection closed and
	 * the number went to a new connection.  The reply is bound to the
	 * generation the request arrived on and must be dropped, not sent
	 * to the new peer.  A reply with no generation is dropped too.
	 */
	int a[2], b[2];
	char buf[8];

	ck_assert_int_eq(socketpair(AF_UNIX, SOCK_STREAM, 0, a), 0);
	ck_assert_ptr_nonnull(
		io_conn_register(a[0], CONN_CONNECTED, CONN_ROLE_SERVER));
	uint32_t old_gen = io_conn_generation(a[0]);

	ck_assert_uint_ne(old_gen, 0);
	io_socket_close(a[0], ECONNRESET);
	close(a[1]);

	ck_assert_int_eq(socketpair(AF_UNIX, SOCK_STREAM, 0, b), 0);
	ck_assert_int_eq(b[0], a[0]);
	ck_assert_ptr_nonnull(
		io_conn_register(b[0], CONN_CONNECTED, CONN_ROLE_SERVER));
	ck_assert_uint_ne(io_conn_generation(b[0]), old_gen);

	struct rpc_trans rt = { 0 };

	rt.rt_fd = b[0];
	rt.rt_reply_len = 8;
	rt.rt_reply = calloc(1, rt.rt_reply_len);
	ck_assert_ptr_nonnull(rt.rt_reply);

	rt.rt_conn_gen = old_gen;
	ck_assert_int_eq(io_rpc_trans_cb(&rt), ENOTCONN);
	rt.rt_conn_gen = 0;
	ck_assert_int_eq(io_rpc_trans_cb(&rt), ENOTCONN);

	ck_assert_int_eq(recv(b[1], buf, sizeof(buf), MSG_DONTWAIT), -1);
	ck_assert_int_eq(errno, EAGAIN);

	free(rt.rt_reply);
	io_socket_close(b[0], ECONNRESET);
	close(b[1]);
}
END_TEST

static Suite *fd_ownership_suite(void)
{
	Suite *s = suite_create("fd_ownership");
	TCase *tc = tcase_create("core");

	tcase_add_checked_fixture(tc, setup, teardown);
	tcase_add_test(tc, test_close_deferred_until_drain);
	tcase_add_test(tc, test_second_close_spares_reused_number);
	tcase_add_test(tc, test_stale_read_spares_reused_number);
	tcase_add_test(tc, test_context_refused_on_closing_slot);
	tcase_add_test(tc, test_write_try_start_unregistered);
	tcase_add_test(tc, test_stale_ic_does_not_touch_new_generation);
	tcase_add_test(tc, test_register_live_same_fd_collides);
	tcase_add_test(tc, test_listener_not_closed_by_socket_close);
	tcase_add_test(tc, test_force_drain_keeps_fd_open);
	tcase_add_test(tc, test_reply_gen_mismatch_dropped);
	suite_add_tcase(s, tc);
	return s;
}

int main(void)
{
	int failed;
	Suite *s = fd_ownership_suite();
	SRunner *sr = srunner_create(s);

	srunner_run_all(sr, CK_NORMAL);
	failed = srunner_ntests_failed(sr);
	srunner_free(sr);
	return failed ? 1 : 0;
}
