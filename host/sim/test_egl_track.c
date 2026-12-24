/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../horizon/egl_track.h"
#include <stdint.h>
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)

struct event {
	int kind; /* 0 = wait, 1 = sync, 2 = ctx, 3 = surf */
	void *dpy;
	void *handle;
};

static struct event log_ev[256];
static size_t log_n;
static void *expect_dpy;
static void *fail_handle;

static void record_wait(void)
{
	if (log_n < 256)
		log_ev[log_n++] = (struct event){ 0, NULL, NULL };
}

static int record_sync(void *dpy, void *h)
{
	if (log_n < 256)
		log_ev[log_n++] = (struct event){ 1, dpy, h };
	return h != fail_handle;
}

static int record_ctx(void *dpy, void *h)
{
	if (log_n < 256)
		log_ev[log_n++] = (struct event){ 2, dpy, h };
	return h != fail_handle;
}

static int record_surf(void *dpy, void *h)
{
	if (log_n < 256)
		log_ev[log_n++] = (struct event){ 3, dpy, h };
	return h != fail_handle;
}

int main(void)
{
	struct nx2_egl_tracker tr = {0};
	size_t failed = 99;
	expect_dpy = (void *)(uintptr_t)0x1234;

	/* Empty drain skips wait_fn and reports zero failures. */
	log_n = 0;
	CHECK(nx2_egl_tracker_drain(&tr, expect_dpy, record_wait, record_sync, record_ctx, record_surf, &failed) == 0);
	CHECK(failed == 0 && log_n == 0);

	/* Invalid/duplicate inserts and removals preserve insertion order. */
	CHECK(nx2_egl_list_add(&tr.ctxs, NULL) == -1);
	void *c1 = (void *)(uintptr_t)0x101;
	void *c2 = (void *)(uintptr_t)0x102;
	void *c3 = (void *)(uintptr_t)0x103;
	void *s1 = (void *)(uintptr_t)0x201;
	void *s2 = (void *)(uintptr_t)0x202;
	void *y1 = (void *)(uintptr_t)0x301;
	void *y2 = (void *)(uintptr_t)0x302;

	CHECK(nx2_egl_list_add(&tr.ctxs, c1) == 0);
	CHECK(nx2_egl_list_add(&tr.ctxs, c1) == 0);
	CHECK(tr.ctxs.len == 1);
	CHECK(nx2_egl_list_add(&tr.ctxs, c2) == 0);
	CHECK(nx2_egl_list_add(&tr.ctxs, c3) == 0);
	CHECK(nx2_egl_list_remove(&tr.ctxs, (void *)(uintptr_t)0x999) == 0);
	CHECK(nx2_egl_list_remove(&tr.ctxs, c2) == 1);
	CHECK(tr.ctxs.len == 2);

	CHECK(nx2_egl_list_add(&tr.surfs, s1) == 0);
	CHECK(nx2_egl_list_add(&tr.surfs, s2) == 0);
	CHECK(nx2_egl_list_add(&tr.syncs, y1) == 0);
	CHECK(nx2_egl_list_add(&tr.syncs, y2) == 0);

	fail_handle = c1;
	log_n = 0;
	size_t n = nx2_egl_tracker_drain(&tr, expect_dpy, record_wait, record_sync, record_ctx, record_surf, &failed);
	CHECK(n == 6 && failed == 1 && log_n == 7);
	CHECK(log_ev[0].kind == 0);
	CHECK(log_ev[1].kind == 1 && log_ev[1].handle == y2 && log_ev[1].dpy == expect_dpy);
	CHECK(log_ev[2].kind == 1 && log_ev[2].handle == y1);
	CHECK(log_ev[3].kind == 2 && log_ev[3].handle == c3);
	CHECK(log_ev[4].kind == 2 && log_ev[4].handle == c1);
	CHECK(log_ev[5].kind == 3 && log_ev[5].handle == s2);
	CHECK(log_ev[6].kind == 3 && log_ev[6].handle == s1);
	CHECK(tr.syncs.len == 0 && tr.ctxs.len == 0 && tr.surfs.len == 0);

	/* Dynamic growth past initial inline capacity (16) and clean second drain. */
	fail_handle = NULL;
	for (uintptr_t i = 1; i <= 80; i++) {
		CHECK(nx2_egl_list_add(&tr.surfs, (void *)(0x1000 + i)) == 0);
		if (i <= 40)
			CHECK(nx2_egl_list_add(&tr.ctxs, (void *)(0x2000 + i)) == 0);
	}
	for (uintptr_t i = 1; i <= 20; i++)
		CHECK(nx2_egl_list_remove(&tr.ctxs, (void *)(0x2000 + i)) == 1);
	log_n = 0;
	n = nx2_egl_tracker_drain(&tr, expect_dpy, record_wait, record_sync, record_ctx, record_surf, &failed);
	CHECK(n == 100 && failed == 0);
	CHECK(nx2_egl_tracker_drain(&tr, expect_dpy, record_wait, record_sync, record_ctx, record_surf, &failed) == 0);
	return 0;
}
