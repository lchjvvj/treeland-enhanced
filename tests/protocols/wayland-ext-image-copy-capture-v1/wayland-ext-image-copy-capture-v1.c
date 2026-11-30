/*
 * Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
 * SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only
 *
 * Exercise the output source factory and independent captures of a mapped window.
 */

#define _GNU_SOURCE
#include "client-connection.h"
#include "server-bridge-api.h"
#include "xdg-toplevel-client.h"
#include "ext-foreign-toplevel-list-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include <errno.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern void set_capture_paused(void *data);

typedef struct ext_image_copy_capture_session_v1 session;
typedef struct ext_image_copy_capture_frame_v1 frame;
struct capture {
	session *session;
	uint32_t width, height;
	int argb, done, failed, ready, full, changed, rejected;
};
enum capture_case { NORMAL, PAUSED, WRONG_SIZE };

static void toplevel(void *data, struct ext_foreign_toplevel_list_v1 *list,
		struct ext_foreign_toplevel_handle_v1 *handle) {
	(void)list;
	*(struct ext_foreign_toplevel_handle_v1 **)data = handle;
}

static void buffer_size(void *data, session *s, uint32_t w, uint32_t h) {
	(void)s;
	struct capture *c = data;
	c->width = w;
	c->height = h;
}

static void shm_format(void *data, session *s, uint32_t format) {
	(void)s;
	if (format == WL_SHM_FORMAT_ARGB8888)
		((struct capture *)data)->argb = 1;
}

static void done(void *data, session *s) {
	(void)s;
	((struct capture *)data)->done = 1;
}

static void stopped(void *data, session *s) {
	(void)s;
	((struct capture *)data)->failed = 1;
}

static void damage(void *data, frame *f, int32_t x, int32_t y, int32_t w, int32_t h) {
	(void)f;
	struct capture *c = data;
	c->changed |= w > 0 && h > 0;
	c->full |= x == 0 && y == 0 && w == (int32_t)c->width && h == (int32_t)c->height;
}

static void transform(void *data, frame *f, uint32_t value) {
	(void)f;
	if (value != WL_OUTPUT_TRANSFORM_NORMAL)
		((struct capture *)data)->failed = 1;
}

static void presentation_time(void *data, frame *f, uint32_t hi, uint32_t lo, uint32_t ns) {
	(void)f;
	(void)hi;
	(void)lo;
	if (ns >= 1000000000)
		((struct capture *)data)->failed = 1;
}

static void ready(void *data, frame *f) {
	(void)f;
	((struct capture *)data)->ready++;
}

static void failed(void *data, frame *f, uint32_t reason) {
	(void)f;
	if (reason == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS) {
		((struct capture *)data)->rejected++;
		return;
	}
	TEST_ERROR("toplevel capture failed: %u\n", reason);
	((struct capture *)data)->failed = 1;
}

static int capture_window(struct wl_display *display, struct xdg_toplevel_client *window,
		struct capture *c, enum capture_case test) {
	static const struct ext_image_copy_capture_frame_v1_listener listener = {
		.transform = transform, .damage = damage, .presentation_time = presentation_time,
		.ready = ready, .failed = failed,
	};
	const int bytes = (int)(c->width * c->height * 4);
	const int fd = memfd_create("capture", MFD_CLOEXEC);
	if (fd < 0)
		return 0;
	uint32_t *pixels = ftruncate(fd, bytes) == 0
		? mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
	if (pixels == MAP_FAILED) {
		close(fd);
		return 0;
	}
	memset(pixels, 0x55, bytes);
	struct wl_shm_pool *pool = wl_shm_create_pool(window->shm, fd, bytes);
	close(fd);
	const uint32_t width = c->width - (test == WRONG_SIZE);
	struct wl_buffer *target = wl_shm_pool_create_buffer(pool, 0, width, c->height,
	                                                     c->width * 4, WL_SHM_FORMAT_ARGB8888);
	wl_shm_pool_destroy(pool);
	c->ready = c->changed = c->full = c->rejected = 0;
	frame *f = ext_image_copy_capture_session_v1_create_frame(c->session);
	ext_image_copy_capture_frame_v1_add_listener(f, &listener, c);
	ext_image_copy_capture_frame_v1_attach_buffer(f, target);
	ext_image_copy_capture_frame_v1_damage_buffer(f, 0, 0, width, c->height);
	ext_image_copy_capture_frame_v1_capture(f);
	// Only paused frames need a source change. The initial full damage
	// must survive rejection, and resume must wake each client by itself.
	if (test == PAUSED) {
		wl_surface_attach(window->surface, window->buffer, 0, 0);
		wl_surface_damage(window->surface, 0, 0, 1, 1);
		wl_surface_commit(window->surface);
	}
	while (!c->ready && !c->failed && !c->rejected) {
		if (wl_display_dispatch(display) < 0)
			c->failed = 1;
	}
	int ok = !c->failed && c->ready == (test != WRONG_SIZE) && c->rejected == (test == WRONG_SIZE)
	         && (test == NORMAL ? c->full : !c->changed);
	for (uint32_t y = 0; ok && y < c->height; ++y) {
		for (uint32_t x = 0; x < c->width; ++x) {
			const uint32_t pixel = pixels[y * c->width + x];
			if (test != NORMAL ? pixel != 0x55555555 :
			    (x > c->width / 4 && x < 3 * c->width / 4 && y > c->height / 4
			     && y < 3 * c->height / 4 && pixel != 0xffff0000)) {
				TEST_ERROR("capture case=%d: (%u,%u) = %08x\n", test, x, y, pixel);
				ok = 0;
				break;
			}
		}
	}
	ext_image_copy_capture_frame_v1_destroy(f);
	wl_buffer_destroy(target);
	munmap(pixels, bytes);
	return ok;
}

static int capture_pause_resume(struct client_connection *conn,
		struct ext_image_copy_capture_manager_v1 *manager) {
	static const struct ext_foreign_toplevel_list_v1_listener list_events = { .toplevel = toplevel };
	static const struct ext_image_copy_capture_session_v1_listener session_events = {
		.buffer_size = buffer_size, .shm_format = shm_format, .done = done, .stopped = stopped,
	};
	struct ext_foreign_toplevel_list_v1 *list = client_bind(conn,
		ext_foreign_toplevel_list_v1_interface.name, &ext_foreign_toplevel_list_v1_interface, 1);
	struct ext_foreign_toplevel_image_capture_source_manager_v1 *factory = client_bind(conn,
		ext_foreign_toplevel_image_capture_source_manager_v1_interface.name,
		&ext_foreign_toplevel_image_capture_source_manager_v1_interface, 1);
	if (!list || !factory)
		return 0;
	struct ext_foreign_toplevel_handle_v1 *handle = NULL;
	ext_foreign_toplevel_list_v1_add_listener(list, &list_events, &handle);
	struct xdg_toplevel_client window;
	if (!xdg_toplevel_client_create_with_solid_buffer(conn, &window, 160, 120, 0xffff0000)
	    || wl_display_roundtrip(conn->display) < 0 || !handle)
		return 0;
	struct ext_image_capture_source_v1 *source =
		ext_foreign_toplevel_image_capture_source_manager_v1_create_source(factory, handle);
	struct capture captures[2] = { 0 };
	for (int i = 0; i < 2; ++i) {
		captures[i].session = ext_image_copy_capture_manager_v1_create_session(manager, source, 0);
		ext_image_copy_capture_session_v1_add_listener(captures[i].session, &session_events, &captures[i]);
	}
	ext_image_capture_source_v1_destroy(source);
	int ok = wl_display_roundtrip(conn->display) >= 0;
	for (int i = 0; i < 2; ++i) {
		struct capture *c = &captures[i];
		ok &= c->done && c->argb && !c->failed && c->width >= 160 && c->width <= 4096
		      && c->height >= 120 && c->height <= 4096;
	}
	if (ok)
		ok = capture_window(conn->display, &window, &captures[0], WRONG_SIZE);
	for (int step = 0; ok && step < 3; ++step) {
		const int paused = step == 1;
		int state = paused;
		ok = invoke_on_server_thread(set_capture_paused, &state) && state == paused;
		for (int i = 0; ok && i < 2; ++i)
			ok = capture_window(conn->display, &window, &captures[i], paused ? PAUSED : NORMAL);
		if (!ok)
			TEST_ERROR("capture: phase %d failed\n", step);
	}
	for (int i = 0; i < 2; ++i)
		ext_image_copy_capture_session_v1_destroy(captures[i].session);
	ext_foreign_toplevel_handle_v1_destroy(handle);
	ext_foreign_toplevel_list_v1_destroy(list);
	ext_foreign_toplevel_image_capture_source_manager_v1_destroy(factory);
	xdg_toplevel_client_destroy(&window);
	return ok && wl_display_roundtrip(conn->display) >= 0;
}

int protocol_test_run(const char *socket_name) {
	struct client_connection conn;
	if (!client_connect(&conn, socket_name)) {
		TEST_ERROR("ext-image-copy-capture: connect failed\n");
		return 1;
	}

	struct ext_output_image_capture_source_manager_v1 *src_mgr =
		client_bind(&conn, ext_output_image_capture_source_manager_v1_interface.name, &ext_output_image_capture_source_manager_v1_interface, ext_output_image_capture_source_manager_v1_interface.version);
	struct ext_image_copy_capture_manager_v1 *cap_mgr = client_bind(&conn,
		ext_image_copy_capture_manager_v1_interface.name, &ext_image_copy_capture_manager_v1_interface, ext_image_copy_capture_manager_v1_interface.version);
	if (src_mgr == NULL || cap_mgr == NULL) {
		TEST_ERROR("ext-image-copy-capture: failed to bind managers: %s\n", strerror(errno));
		client_disconnect(&conn);
		return 1;
	}

	wl_display_roundtrip(conn.display);

	/* Verify that create_source(wl_output) returns a non-NULL source object.
	 * We create and immediately destroy the source without starting a capture
	 * session, because creating a session in headless mode can deadlock in
	 * wlr_output_configure_primary_swapchain (see issue #1407). */
	struct wl_output *output = client_bind_last(&conn, wl_output_interface.name,
	                                            &wl_output_interface, wl_output_interface.version);
	if (output == NULL) {
		TEST_ERROR("ext-image-copy-capture: no wl_output global\n");
		ext_image_copy_capture_manager_v1_destroy(cap_mgr);
		ext_output_image_capture_source_manager_v1_destroy(src_mgr);
		client_disconnect(&conn);
		return 1;
	}

	struct ext_image_capture_source_v1 *source =
		ext_output_image_capture_source_manager_v1_create_source(src_mgr, output);
	if (source == NULL) {
		TEST_ERROR("ext-image-copy-capture: create_source returned NULL\n");
		wl_output_destroy(output);
		ext_image_copy_capture_manager_v1_destroy(cap_mgr);
		ext_output_image_capture_source_manager_v1_destroy(src_mgr);
		client_disconnect(&conn);
		return 1;
	}

	ext_image_capture_source_v1_destroy(source);
	wl_output_destroy(output);
	const int ok = capture_pause_resume(&conn, cap_mgr);
	ext_image_copy_capture_manager_v1_destroy(cap_mgr);
	ext_output_image_capture_source_manager_v1_destroy(src_mgr);
	client_disconnect(&conn);
	return !ok;
}
