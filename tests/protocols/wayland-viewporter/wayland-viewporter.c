/*
 * Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
 * SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only
 *
 * Test the wp_viewporter global created by wlr_viewporter_create in
 * Treeland's WaylandServer.
 *
 * Coverage level V: the client maps a real xdg_toplevel, creates
 * a wp_viewport for its surface, sets a destination rectangle (320×240), and
 * commits.  The test then reads back the production wlr_surface current
 * viewport state over the server bridge and verifies has_dst is set with the
 * correct destination dimensions, proving the viewport request reached the real
 * compositor surface pipeline rather than merely surviving without a protocol
 * error. Then change only the fractional crop and check actual output pixels.
 */

#include "wayland-viewporter.h"
#include "client-connection.h"
#include "server-bridge-api.h"
#include "xdg-toplevel-client.h"
#include "viewporter-client-protocol.h"

#include <string.h>
#include <errno.h>
#include <unistd.h>

static int read_server(struct viewporter_server_state *state) {
	return TEST_READ_SERVER(viewporter_read_server_state, state,
		"viewporter: failed to read server state");
}

static void frame_done(void *data, struct wl_callback *callback, uint32_t time) {
	(void)time;
	wl_callback_destroy(callback);
	*(int *)data = 1;
}

static int sample_frame(struct wl_display *display, struct wl_surface *surface,
			struct viewporter_pixel *pixel) {
	static const struct wl_callback_listener listener = { .done = frame_done };
	int done = 0;
	struct wl_callback *callback = wl_surface_frame(surface);
	if (!callback || wl_callback_add_listener(callback, &listener, &done) < 0)
		return 1;
	wl_surface_commit(surface);
	while (!done) {
		if (wl_display_dispatch(display) < 0)
			return 1;
	}
	return TEST_READ_SERVER(viewporter_read_pixel, pixel, "viewporter: output read failed");
}

typedef uint32_t split_image[8][16];

static struct wl_buffer *make_buffer(struct wl_shm *shm, const split_image *pixels, uint32_t format) {
	FILE *file = tmpfile();
	if (!file)
		return NULL;
	struct wl_shm_pool *pool = NULL;
	if (fwrite(pixels, sizeof(*pixels), 1, file) == 1 && fflush(file) == 0)
		pool = wl_shm_create_pool(shm, fileno(file), sizeof(*pixels));
	fclose(file);
	if (!pool)
		return NULL;
	struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, 16, 8, sizeof((*pixels)[0]), format);
	wl_shm_pool_destroy(pool);
	return buffer;
}

static int set_live(int live) {
	int value = live;
	if (invoke_on_server_thread(viewporter_set_live, &value) && value == live)
		return 0;
	TEST_ERROR("viewporter: failed to switch live state to %d\n", live);
	return 1;
}

static int check_frozen_crop(struct wl_display *display, struct xdg_toplevel_client *tc,
			     struct wp_viewport *viewport) {
	if (set_live(0))
		return 1;
	// Same format and size as the last update: wlroots would normally
	// upload SHM into the existing texture. Change the crop as well.
	split_image pixels;
	for (int y = 0; y < 8; ++y)
		for (int x = 0; x < 16; ++x)
			pixels[y][x] = x < 8 ? 0xff00ffff : 0xffff00ff;
	struct wl_buffer *buffer = make_buffer(tc->shm, &pixels, WL_SHM_FORMAT_ARGB8888);
	if (!buffer)
		return 1;
	wl_surface_attach(tc->surface, buffer, 0, 0);
	wl_surface_damage(tc->surface, 0, 0, 320, 240);
	wp_viewport_set_source(viewport, wl_fixed_from_double(8.25), wl_fixed_from_double(0.25),
			       wl_fixed_from_int(7), wl_fixed_from_int(7));
	wl_surface_commit(tc->surface);
	wl_buffer_destroy(buffer);
	struct viewporter_pixel pixel;
	if (wl_display_roundtrip(display) < 0
	    || TEST_READ_SERVER(viewporter_redraw, &pixel, "viewporter: frozen redraw failed"))
		return 1;
	if (!pixel.visible || pixel.rgb != 0x00ff00 || pixel.second_rgb != 0xffff00) {
		TEST_ERROR("viewporter: frozen visible=%d pixels=%06x,%06x\n",
			   pixel.visible, pixel.rgb, pixel.second_rgb);
		return 1;
	}
	// Resume twice without another attach. Neither transition may swap
	// the old buffer back into the scene.
	for (int i = 0; i < 2; ++i) {
		if ((i && set_live(0)) || set_live(1) || sample_frame(display, tc->surface, &pixel))
			return 1;
		if (!pixel.visible || pixel.rgb != 0xff00ff || pixel.second_rgb != 0xff00ff) {
			TEST_ERROR("viewporter: resume %d visible=%d pixels=%06x,%06x\n",
				   i, pixel.visible, pixel.rgb, pixel.second_rgb);
			return 1;
		}
	}
	return 0;
}

static int check_cropped_updates(struct wl_display *display, struct xdg_toplevel_client *tc,
				 struct wp_viewport *viewport) {
	// One immutable, split-colour buffer. After the first frame neither
	// wl_surface.attach nor damage can trigger a crop update.
	split_image pixels;
	for (int y = 0; y < 8; ++y)
		for (int x = 0; x < 16; ++x)
			pixels[y][x] = x < 8 ? 0xffff0000 : 0xff0000ff;
	struct wl_buffer *buffer = make_buffer(tc->shm, &pixels, WL_SHM_FORMAT_XRGB8888);
	if (!buffer)
		return 1;
	wl_surface_attach(tc->surface, buffer, 0, 0);
	wl_surface_damage(tc->surface, 0, 0, 320, 240);
	int failed = 0;
	for (int i = 0; i < 3; ++i) {
		wp_viewport_set_source(viewport, wl_fixed_from_double(i == 1 ? 8.25 : 0.25),
				       wl_fixed_from_double(0.25), wl_fixed_from_int(7), wl_fixed_from_int(7));
		struct viewporter_pixel pixel = {0};
		// Wait for the opening animation only. Every subsequent crop must
		// be visible on its very first frame callback.
		for (int n = 0; n < (i ? 1 : 120); ++n) {
			failed = sample_frame(display, tc->surface, &pixel);
			if (failed || pixel.visible)
				break;
		}
		if (failed || !pixel.visible || pixel.rgb != (i == 1 ? 0x0000ffu : 0xff0000u)) {
			TEST_ERROR("viewporter: crop %d visible=%d rgb=%06x\n", i, pixel.visible, pixel.rgb);
			failed = 1;
			break;
		}
	}
	wl_buffer_destroy(buffer);

	// Switching SHM format forces a new texture instead of an in-place upload.
	// The first callback must already see the new image, even if import had
	// to be retried. The next commit changes only the opposite quadrant.
	for (int i = 0; !failed && i < 2; ++i) {
		for (int y = 1 + 3 * i; y < 4 + 3 * i; ++y)
			for (int x = 1 + 3 * i; x < 4 + 3 * i; ++x)
				pixels[y][x] = i ? 0xffffff00 : 0xff00ff00;
		buffer = make_buffer(tc->shm, &pixels, WL_SHM_FORMAT_ARGB8888);
		if (!buffer)
			return 1;
		wl_surface_attach(tc->surface, buffer, 0, 0);
		wl_surface_damage(tc->surface, i * 160, i * 120, 180, 135);
		struct viewporter_pixel pixel = {0};
		failed = sample_frame(display, tc->surface, &pixel);
		wl_buffer_destroy(buffer);
		if (failed || !pixel.visible || pixel.rgb != 0x00ff00
		    || pixel.second_rgb != (i ? 0xffff00u : 0xff0000u)) {
			TEST_ERROR("viewporter: update %d visible=%d pixels=%06x,%06x\n",
				   i, pixel.visible, pixel.rgb, pixel.second_rgb);
			return 1;
		}
	}
	return failed;
}

int protocol_test_run(const char *socket_name) {
	struct client_connection conn;
	if (!client_connect(&conn, socket_name)) {
		TEST_ERROR("viewporter: connect failed\n");
		return 1;
	}

	struct xdg_toplevel_client tc;
	if (!xdg_toplevel_client_create_with_solid_buffer(&conn, &tc, 64, 64, 0xffff0000u)) {
		TEST_ERROR("viewporter: create toplevel failed\n");
		client_disconnect(&conn);
		return 1;
	}

	struct wp_viewporter *viewporter =
		client_bind(&conn, wp_viewporter_interface.name, &wp_viewporter_interface, wp_viewporter_interface.version);
	if (viewporter == NULL) {
		TEST_ERROR("viewporter: failed to bind wp_viewporter: %s\n", strerror(errno));
		xdg_toplevel_client_destroy(&tc);
		client_disconnect(&conn);
		return 1;
	}

	struct wp_viewport *viewport = wp_viewporter_get_viewport(viewporter, tc.surface);
	if (viewport == NULL) {
		TEST_ERROR("viewporter: get_viewport returned NULL\n");
		wp_viewporter_destroy(viewporter);
		xdg_toplevel_client_destroy(&tc);
		client_disconnect(&conn);
		return 1;
	}

	int failed = 0;

	/* Apply a destination rectangle: scale the 64×64 buffer to 320×240. */
	wp_viewport_set_destination(viewport, 320, 240);
	wl_surface_commit(tc.surface);
	wl_display_roundtrip(conn.display);

	/* E-level: the real production surface viewport must have dst 320×240. */
	struct viewporter_server_state srv;
	if (read_server(&srv)) {
		failed = 1;
	} else if (!srv.valid) {
		TEST_ERROR("viewporter: no mapped SurfaceWrapper captured\n");
		failed = 1;
	} else if (!srv.has_dst) {
		TEST_ERROR("viewporter: viewport has_dst is false after set_destination\n");
		failed = 1;
	} else if (srv.dst_width != 320 || srv.dst_height != 240) {
		TEST_ERROR("viewporter: expected dst 320×240, got %d×%d\n",
			srv.dst_width, srv.dst_height);
		failed = 1;
	}

	if (!failed)
		failed = check_cropped_updates(conn.display, &tc, viewport);
	if (!failed)
		failed = check_frozen_crop(conn.display, &tc, viewport);
	wp_viewport_destroy(viewport);
	wp_viewporter_destroy(viewporter);
	xdg_toplevel_client_destroy(&tc);
	client_disconnect(&conn);
	return failed;
}
