/*
 * Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
 * SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only
 *
 * Test the ext_background_effect_manager_v1 global created by Treeland's
 * Helper (direct wlr_ext_background_effect_manager_v1_create call).
 *
 * Coverage level E (end-to-end): the client binds the manager, checks the
 * blur capability, maps a real xdg_toplevel, attaches a background effect
 * object and drives the double-buffered blur region through
 * set/commit/remove/re-enable/destroy cycles.  After every commit the test
 * reads back the production SurfaceWrapper blur region over the server
 * bridge, proving the requests reach the real compositor surface pipeline
 * and that the region survives repeated commits (double-buffered state is
 * kept, not cleared, between commits).
 */

#include "ext-background-effect-v1.h"
#include "client-connection.h"
#include "server-bridge-api.h"
#include "xdg-toplevel-client.h"
#include "ext-background-effect-v1-client-protocol.h"

#include <stdint.h>
#include <string.h>

static int read_server(struct background_effect_server_state *state) {
	return TEST_READ_SERVER(background_effect_read_server_state, state,
		"background-effect: failed to read server state");
}

/* Waits until a mapped SurfaceWrapper was captured, bounded by roundtrips. */
static int wait_server_wrapper(struct client_connection *conn,
		struct background_effect_server_state *state) {
	for (int i = 0; i < 50; ++i) {
		if (read_server(state))
			return 0;
		if (state->valid)
			return 1;
		if (wl_display_roundtrip(conn->display) < 0)
			return 0;
	}
	return state->valid;
}

static int expect_blur(struct background_effect_server_state *state) {
	return state->valid && state->blur_enabled;
}

static int expect_no_blur(struct background_effect_server_state *state) {
	return state->valid && !state->blur_enabled;
}

static void set_blur_region(struct ext_background_effect_surface_v1 *effect,
		struct wl_compositor *compositor, int x, int y, int width, int height) {
	struct wl_region *region = wl_compositor_create_region(compositor);
	wl_region_add(region, x, y, width, height);
	ext_background_effect_surface_v1_set_blur_region(effect, region);
	/* set_blur_region has copy semantics, safe to destroy immediately. */
	wl_region_destroy(region);
}

static void set_blur_region_rects(struct ext_background_effect_surface_v1 *effect,
		struct wl_compositor *compositor, const int rects[][4], int count) {
	struct wl_region *region = wl_compositor_create_region(compositor);
	for (int i = 0; i < count; ++i)
		wl_region_add(region, rects[i][0], rects[i][1], rects[i][2], rects[i][3]);
	ext_background_effect_surface_v1_set_blur_region(effect, region);
	wl_region_destroy(region);
}

static void set_blur_region_empty(struct ext_background_effect_surface_v1 *effect,
		struct wl_compositor *compositor) {
	struct wl_region *region = wl_compositor_create_region(compositor);
	ext_background_effect_surface_v1_set_blur_region(effect, region);
	wl_region_destroy(region);
}

static void set_blur_region_grid(struct ext_background_effect_surface_v1 *effect,
		struct wl_compositor *compositor, int columns, int rows) {
	struct wl_region *region = wl_compositor_create_region(compositor);
	for (int y = 0; y < rows; ++y) {
		for (int x = 0; x < columns; ++x)
			wl_region_add(region, x * 8, y * 8, 4, 4);
	}
	ext_background_effect_surface_v1_set_blur_region(effect, region);
	wl_region_destroy(region);
}

static int has_rect(const struct background_effect_server_state *state,
		int x, int y, int width, int height) {
	for (int i = 0; i < state->rect_count; ++i) {
		if (state->rects[i].x == x && state->rects[i].y == y
				&& state->rects[i].width == width
				&& state->rects[i].height == height)
			return 1;
	}
	return 0;
}

static int expect_rects(const struct background_effect_server_state *state,
		int count, int covers_surface) {
	return state->valid && state->rect_count == count
		&& state->covers_surface == covers_surface;
}

/* Drives one real compositor frame so the QML blur/mask path is rendered. */
static int render_once(struct background_effect_server_state *state) {
	return invoke_on_server_thread(background_effect_render_once, state)
		&& state->rendered;
}

static void handle_capabilities(void *data,
		struct ext_background_effect_manager_v1 *manager, uint32_t flags) {
	(void)manager;
	*(uint32_t *)data = flags;
}

/* The manager interface has no other events in version 1. */
static const struct ext_background_effect_manager_v1_listener manager_listener = {
	.capabilities = handle_capabilities,
};

int protocol_test_run(const char *socket_name) {
	struct client_connection conn;
	if (!client_connect(&conn, socket_name)) {
		TEST_ERROR("background-effect: connect failed\n");
		return 1;
	}

	int failed = 0;
	uint32_t capabilities = 0;
	struct background_effect_server_state srv;
	memset(&srv, 0, sizeof(srv));

	struct ext_background_effect_manager_v1 *manager =
		client_bind(&conn, ext_background_effect_manager_v1_interface.name,
			&ext_background_effect_manager_v1_interface, 1);
	if (manager == NULL) {
		TEST_ERROR("background-effect: failed to bind ext_background_effect_manager_v1\n");
		client_disconnect(&conn);
		return 1;
	}

	/* manager.bind: capabilities must arrive on bind and contain blur. */
	ext_background_effect_manager_v1_add_listener(manager, &manager_listener, &capabilities);
	if (wl_display_roundtrip(conn.display) < 0) {
		TEST_ERROR("background-effect: roundtrip after bind failed\n");
		client_disconnect(&conn);
		return 1;
	}
	if (capabilities != EXT_BACKGROUND_EFFECT_MANAGER_V1_CAPABILITY_BLUR) {
		TEST_ERROR("background-effect: expected capabilities %u, got %u\n",
			EXT_BACKGROUND_EFFECT_MANAGER_V1_CAPABILITY_BLUR, capabilities);
		failed = 1;
	}

	struct xdg_toplevel_client tc;
	if (!failed
			&& !xdg_toplevel_client_create_with_solid_buffer(&conn, &tc, 128, 128, 0xff00ff00u)) {
		TEST_ERROR("background-effect: create toplevel failed\n");
		failed = 1;
	}

	struct ext_background_effect_surface_v1 *effect = NULL;
	if (!failed) {
		effect = ext_background_effect_manager_v1_get_background_effect(manager, tc.surface);
		if (effect == NULL) {
			TEST_ERROR("background-effect: get_background_effect failed\n");
			failed = 1;
		}
	}

	/* set_blur_region + commit: a non-empty region enables blur and its
	 * geometry reaches the compositor unchanged (no scaling, no origin
	 * confusion). */
	if (!failed) {
		set_blur_region(effect, tc.compositor, 10, 10, 40, 40);
		wl_surface_commit(tc.surface);
		wl_display_roundtrip(conn.display);
		if (!wait_server_wrapper(&conn, &srv) || !expect_blur(&srv)
				|| !expect_rects(&srv, 1, 0)
				|| !has_rect(&srv, 10, 10, 40, 40)) {
			TEST_ERROR("background-effect: expected blur rect 10,10 40x40, got valid=%d enabled=%d count=%d covers=%d\n",
				srv.valid, srv.blur_enabled, srv.rect_count, srv.covers_surface);
			failed = 1;
		}
	}

	/* Force a real compositor frame with the partial region mask active. */
	if (!failed) {
		if (!render_once(&srv)) {
			TEST_ERROR("background-effect: compositor render with region mask failed\n");
			failed = 1;
		}
	}

	/* Double-buffered state: a commit without set_blur_region must keep blur
	 * enabled and keep the same geometry (the pending region is not cleared
	 * by the move to current). */
	if (!failed) {
		wl_surface_commit(tc.surface);
		wl_display_roundtrip(conn.display);
		if (read_server(&srv) || !expect_blur(&srv)
				|| !expect_rects(&srv, 1, 0)
				|| !has_rect(&srv, 10, 10, 40, 40)) {
			TEST_ERROR("background-effect: blur lost after plain commit (valid=%d blur_enabled=%d count=%d)\n",
				srv.valid, srv.blur_enabled, srv.rect_count);
			failed = 1;
		}
	}

	if (!failed) {
		int enabled = 0;
		if (!invoke_on_server_thread(background_effect_set_enabled, &enabled)
				|| read_server(&srv) || !expect_no_blur(&srv)) {
			TEST_ERROR("background-effect: DConfig did not disable blur\n");
			failed = 1;
		}
	}
	if (!failed) {
		set_blur_region(effect, tc.compositor, 0, 0, 64, 64);
		wl_surface_commit(tc.surface);
		wl_display_roundtrip(conn.display);
		if (read_server(&srv) || !expect_no_blur(&srv)) {
			TEST_ERROR("background-effect: blur enabled while DConfig disabled it\n");
			failed = 1;
		}
	}
	if (!failed) {
		int enabled = 1;
		if (!invoke_on_server_thread(background_effect_set_enabled, &enabled)
				|| read_server(&srv) || !expect_blur(&srv)) {
			TEST_ERROR("background-effect: DConfig did not re-enable blur\n");
			failed = 1;
		}
	}
	if (!failed) {
		if (!invoke_on_server_thread(background_effect_set_level, (void *)"low")
				|| read_server(&srv) || !expect_no_blur(&srv)) {
			TEST_ERROR("background-effect: effectLevel=low did not disable blur\n");
			failed = 1;
		}
	}
	if (!failed) {
		if (!invoke_on_server_thread(background_effect_set_level, (void *)"medium")
				|| read_server(&srv) || !expect_blur(&srv)) {
			TEST_ERROR("background-effect: effectLevel=medium did not enable blur\n");
			failed = 1;
		}
	}
	if (!failed) {
		if (!invoke_on_server_thread(background_effect_set_level, (void *)"high")
				|| read_server(&srv) || !expect_blur(&srv)) {
			TEST_ERROR("background-effect: effectLevel=high did not enable blur\n");
			failed = 1;
		}
	}

	/* Multiple disjoint rectangles are exposed individually; nothing is
	 * collapsed into a single bounding box. */
	if (!failed) {
		const int rects[][4] = { { 10, 10, 20, 20 }, { 60, 60, 20, 20 } };
		set_blur_region_rects(effect, tc.compositor, rects, 2);
		wl_surface_commit(tc.surface);
		wl_display_roundtrip(conn.display);
		if (read_server(&srv) || !expect_blur(&srv)
				|| !expect_rects(&srv, 2, 0)
				|| !has_rect(&srv, 10, 10, 20, 20)
				|| !has_rect(&srv, 60, 60, 20, 20)) {
			TEST_ERROR("background-effect: multi-rect region not preserved (count=%d covers=%d)\n",
				srv.rect_count, srv.covers_surface);
			failed = 1;
		}
	}
	if (!failed) {
		if (!render_once(&srv)) {
			TEST_ERROR("background-effect: compositor render with multi-rect mask failed\n");
			failed = 1;
		}
	}

	/* The protocol requires the compositor to clip the region to the surface
	 * size. The 128x128 surface clips this request to 100,100 28x28. */
	if (!failed) {
		set_blur_region(effect, tc.compositor, 100, 100, 100, 100);
		wl_surface_commit(tc.surface);
		wl_display_roundtrip(conn.display);
		if (read_server(&srv) || !expect_blur(&srv)
				|| !expect_rects(&srv, 1, 0)
				|| !has_rect(&srv, 100, 100, 28, 28)) {
			TEST_ERROR("background-effect: region not clipped to surface (count=%d covers=%d)\n",
				srv.rect_count, srv.covers_surface);
			failed = 1;
		}
	}

	/* A negative origin is clipped to the surface's top-left corner too. */
	if (!failed) {
		set_blur_region(effect, tc.compositor, -10, -10, 40, 40);
		wl_surface_commit(tc.surface);
		wl_display_roundtrip(conn.display);
		if (read_server(&srv) || !expect_blur(&srv)
				|| !expect_rects(&srv, 1, 0)
				|| !has_rect(&srv, 0, 0, 30, 30)) {
			TEST_ERROR("background-effect: negative-origin region not clipped (count=%d covers=%d)\n",
				srv.rect_count, srv.covers_surface);
			failed = 1;
		}
	}

	/* An explicit empty region is not the same as NULL but must still
	 * disable blur. */
	if (!failed) {
		set_blur_region_empty(effect, tc.compositor);
		wl_surface_commit(tc.surface);
		wl_display_roundtrip(conn.display);
		if (read_server(&srv) || !expect_no_blur(&srv)
				|| !expect_rects(&srv, 0, 0)) {
			TEST_ERROR("background-effect: empty region enabled blur (enabled=%d count=%d)\n",
				srv.blur_enabled, srv.rect_count);
			failed = 1;
		}
	}

	/* A region entirely outside the surface clips to empty and must not
	 * enable blur anywhere. */
	if (!failed) {
		set_blur_region(effect, tc.compositor, 200, 200, 10, 10);
		wl_surface_commit(tc.surface);
		wl_display_roundtrip(conn.display);
		if (read_server(&srv) || !expect_no_blur(&srv)
				|| !expect_rects(&srv, 0, 0)) {
			TEST_ERROR("background-effect: off-surface region still enabled blur (enabled=%d count=%d)\n",
				srv.blur_enabled, srv.rect_count);
			failed = 1;
		}
	}
	if (!failed) {
		if (!render_once(&srv)) {
			TEST_ERROR("background-effect: compositor render after blur removal failed\n");
			failed = 1;
		}
	}

	/* NULL region removes the effect on the next commit. */
	if (!failed) {
		ext_background_effect_surface_v1_set_blur_region(effect, NULL);
		wl_surface_commit(tc.surface);
		wl_display_roundtrip(conn.display);
		if (read_server(&srv) || !expect_no_blur(&srv)
				|| !expect_rects(&srv, 0, 0)) {
			TEST_ERROR("background-effect: blur not removed by NULL region\n");
			failed = 1;
		}
	}

	/* Re-enable with a region covering the whole surface: the mask can be
	 * skipped, and the compositor reports full coverage explicitly. */
	if (!failed) {
		set_blur_region(effect, tc.compositor, 0, 0, 128, 128);
		wl_surface_commit(tc.surface);
		wl_display_roundtrip(conn.display);
		if (read_server(&srv) || !expect_blur(&srv)
				|| !expect_rects(&srv, 1, 1)
				|| !has_rect(&srv, 0, 0, 128, 128)) {
			TEST_ERROR("background-effect: full-surface region not reported as covering (count=%d covers=%d)\n",
				srv.rect_count, srv.covers_surface);
			failed = 1;
		}
	}
	if (!failed) {
		if (!render_once(&srv)) {
			TEST_ERROR("background-effect: compositor render with full-surface blur failed\n");
			failed = 1;
		}
	}

	/* Rapid set/commit cycles without interleaved roundtrips must settle on
	 * the last committed region and stay renderable. */
	if (!failed) {
		for (int i = 0; i < 8; ++i) {
			set_blur_region(effect, tc.compositor, i * 8, i * 4, 32, 32);
			wl_surface_commit(tc.surface);
		}
		wl_display_roundtrip(conn.display);
		if (read_server(&srv) || !expect_blur(&srv)
				|| !expect_rects(&srv, 1, 0)
				|| !has_rect(&srv, 56, 28, 32, 32)) {
			TEST_ERROR("background-effect: rapid region updates did not settle (enabled=%d count=%d)\n",
				srv.blur_enabled, srv.rect_count);
			failed = 1;
		}
	}
	if (!failed) {
		if (!render_once(&srv)) {
			TEST_ERROR("background-effect: compositor render after rapid updates failed\n");
			failed = 1;
		}
	}

	/* Pathological regions are bounded before they reach QML.  The test's
	 * snapshot copies at most BACKGROUND_EFFECT_MAX_RECTS entries, so inspect
	 * the full count reported by the production accessor. */
	if (!failed) {
		set_blur_region_grid(effect, tc.compositor, 10, 10);
		wl_surface_commit(tc.surface);
		wl_display_roundtrip(conn.display);
		if (read_server(&srv) || !expect_blur(&srv)
				|| srv.total_rect_count < 1 || srv.total_rect_count > 64) {
			TEST_ERROR("background-effect: pathological region was not bounded (enabled=%d total=%d count=%d)\n",
				srv.blur_enabled, srv.total_rect_count, srv.rect_count);
			failed = 1;
		}
	}
	if (!failed) {
		if (!render_once(&srv)) {
			TEST_ERROR("background-effect: compositor render with bounded region failed\n");
			failed = 1;
		}
	}

	/* Destroying the effect object removes the effect on the next commit. */
	if (!failed) {
		ext_background_effect_surface_v1_destroy(effect);
		effect = NULL;
		wl_surface_commit(tc.surface);
		wl_display_roundtrip(conn.display);
		if (read_server(&srv) || !expect_no_blur(&srv)) {
			TEST_ERROR("background-effect: blur not removed after effect destroy\n");
			failed = 1;
		}
	}

	/* A second get_background_effect on the same surface must raise the
	 * background_effect_exists protocol error (fatal, so run it last). */
	if (!failed) {
		effect = ext_background_effect_manager_v1_get_background_effect(manager, tc.surface);
		if (effect == NULL) {
			TEST_ERROR("background-effect: re-attach after destroy failed\n");
			failed = 1;
		} else {
			ext_background_effect_manager_v1_get_background_effect(manager, tc.surface);
			if (wl_display_roundtrip(conn.display) >= 0) {
				TEST_ERROR("background-effect: expected a protocol error for duplicate effect object\n");
				failed = 1;
			} else {
				const struct wl_interface *error_interface = NULL;
				uint32_t error_id = 0;
				uint32_t code = wl_display_get_protocol_error(conn.display,
					&error_interface, &error_id);
				if (code != EXT_BACKGROUND_EFFECT_MANAGER_V1_ERROR_BACKGROUND_EFFECT_EXISTS) {
					TEST_ERROR("background-effect: expected background_effect_exists error, got %u\n", code);
					failed = 1;
				}
			}
		}
	}

	if (effect)
		ext_background_effect_surface_v1_destroy(effect);
	ext_background_effect_manager_v1_destroy(manager);
	xdg_toplevel_client_destroy(&tc);
	client_disconnect(&conn);
	return failed;
}
