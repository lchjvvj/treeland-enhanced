/*
 * Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
 * SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only
 */
#ifndef EXT_BACKGROUND_EFFECT_TEST_H
#define EXT_BACKGROUND_EFFECT_TEST_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BACKGROUND_EFFECT_MAX_RECTS 8

struct background_effect_rect {
	int x;
	int y;
	int width;
	int height;
};

/*
 * Snapshot of the real mapped SurfaceWrapper's ext-background-effect-v1 blur
 * state, read on the compositor (Qt) thread.  The region is exposed after the
 * protocol-mandated clip to the surface size, so rects outside the surface do
 * not appear and an offset/full-size rect cannot masquerade as full coverage.
 */
struct background_effect_server_state {
	int valid; /* a mapped SurfaceWrapper was captured */
	int blur_enabled; /* SurfaceWrapper::blur() (clipped region is non-empty) */
	int covers_surface; /* clipped region equals the whole surface */
	int total_rect_count; /* full clipped count before the snapshot cap */
	int rect_count; /* number of clipped rects copied into rects[] below */
	int rendered; /* a compositor frame was rendered by the last callback */
	struct background_effect_rect rects[BACKGROUND_EFFECT_MAX_RECTS];
};

/* Defined in setup.cpp; runs on the compositor thread via
 * invoke_on_server_thread() and fills *data with the blur region state. */
void background_effect_read_server_state(void *data);
void background_effect_render_once(void *data);
void background_effect_set_enabled(void *data);
void background_effect_set_level(void *data);

#ifdef __cplusplus
}
#endif

#endif /* EXT_BACKGROUND_EFFECT_TEST_H */
