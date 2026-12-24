/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef NX2_EGL_TRACK_H
#define NX2_EGL_TRACK_H

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* Order-preserving registry of opaque host EGL handles allocated for guest
 * contexts, pbuffer surfaces, and sync fences so process teardown can destroy
 * any objects leaked by killed guest processes before eglTerminate(). */
struct nx2_egl_handle_list {
	void **items;
	size_t len;
	size_t cap;
};

struct nx2_egl_tracker {
	struct nx2_egl_handle_list syncs;
	struct nx2_egl_handle_list ctxs;
	struct nx2_egl_handle_list surfs;
};

typedef void (*nx2_egl_wait_client_fn)(void);
typedef int (*nx2_egl_destroy_fn)(void *dpy, void *handle);

static inline void nx2_egl_list_reset(struct nx2_egl_handle_list *l)
{
	if (!l)
		return;
	free(l->items);
	l->items = NULL;
	l->len = 0;
	l->cap = 0;
}

static inline int nx2_egl_list_add(struct nx2_egl_handle_list *l, void *h)
{
	if (!l || !h)
		return -1;
	for (size_t i = 0; i < l->len; i++) {
		if (l->items[i] == h)
			return 0;
	}
	if (l->len == l->cap) {
		size_t next = l->cap ? l->cap * 2 : 16;
		void **p = (void **)realloc(l->items, next * sizeof(*p));
		if (!p)
			return -1;
		l->items = p;
		l->cap = next;
	}
	l->items[l->len++] = h;
	return 0;
}

static inline int nx2_egl_list_remove(struct nx2_egl_handle_list *l, const void *h)
{
	if (!l || !h)
		return 0;
	for (size_t i = 0; i < l->len; i++) {
		if (l->items[i] == h) {
			if (i + 1 < l->len)
				memmove(&l->items[i], &l->items[i + 1], (l->len - i - 1) * sizeof(l->items[0]));
			l->len--;
			return 1;
		}
	}
	return 0;
}

static inline void *nx2_egl_list_pop(struct nx2_egl_handle_list *l)
{
	if (!l || !l->len)
		return NULL;
	return l->items[--l->len];
}

static inline void nx2_egl_tracker_reset(struct nx2_egl_tracker *tr)
{
	if (!tr)
		return;
	nx2_egl_list_reset(&tr->syncs);
	nx2_egl_list_reset(&tr->ctxs);
	nx2_egl_list_reset(&tr->surfs);
}

static inline size_t nx2_egl_drain_list(struct nx2_egl_handle_list *l, void *dpy, nx2_egl_destroy_fn destroy,
					size_t *failed)
{
	size_t n = 0;
	for (void *h; (h = nx2_egl_list_pop(l)) != NULL; ) {
		n++;
		if (destroy && !destroy(dpy, h) && failed)
			(*failed)++;
	}
	nx2_egl_list_reset(l);
	return n;
}

/* Destroy leaked guest EGL objects strictly in reverse-dependency order
 * (syncs -> contexts -> surfaces) before terminating the host EGLDisplay. */
static inline size_t nx2_egl_tracker_drain(struct nx2_egl_tracker *tr, void *dpy,
					   nx2_egl_wait_client_fn wait_fn,
					   nx2_egl_destroy_fn destroy_sync,
					   nx2_egl_destroy_fn destroy_ctx,
					   nx2_egl_destroy_fn destroy_surf,
					   size_t *out_failed)
{
	size_t total = 0, failed = 0;
	if (!tr) {
		if (out_failed)
			*out_failed = 0;
		return 0;
	}
	if ((tr->syncs.len || tr->ctxs.len) && wait_fn)
		wait_fn();
	total += nx2_egl_drain_list(&tr->syncs, dpy, destroy_sync, &failed);
	total += nx2_egl_drain_list(&tr->ctxs, dpy, destroy_ctx, &failed);
	total += nx2_egl_drain_list(&tr->surfs, dpy, destroy_surf, &failed);
	nx2_egl_tracker_reset(tr);
	if (out_failed)
		*out_failed = failed;
	return total;
}

#endif
