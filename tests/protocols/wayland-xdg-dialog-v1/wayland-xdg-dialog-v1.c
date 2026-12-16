/*
 * Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
 * SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only
 *
 * Test the xdg_wm_dialog_v1 global served by Treeland (WXdgDialogManagerV1).
 * The interface has no events; the client attaches a dialog object to a real
 * mapped xdg_toplevel and marks it modal.
 *
 * Coverage level E (end-to-end): the test does not merely assert the resource
 * survives without a protocol error.  It reads the production SurfaceWrapper's
 * modal flag back over the server bridge (SurfaceWrapper::modal(), which
 * Treeland flips via SurfaceWrapper::setModal() in response to the
 * WXdgDialogManagerV1::surfaceModalChanged signal fired by set_modal) and
 * verifies it transitions false -> true, proving the request reaches the real
 * compositor object.
 */

#include "wayland-xdg-dialog-v1.h"
#include "client-connection.h"
#include "server-bridge-api.h"
#include "xdg-toplevel-client.h"
#include "xdg-dialog-v1-client-protocol.h"

#include <string.h>
#include <errno.h>

static int read_modal(struct xdg_dialog_server_state *state) {
	memset(state, 0, sizeof(*state));
	if (invoke_on_server_thread(xdg_dialog_read_server_state, state) == 0) {
		TEST_ERROR("xdg-dialog: failed to read server state\n");
		return 1;
	}
	return 0;
}

static int check_on_server(server_thread_callback check) {
	int ok = 0;
	return invoke_on_server_thread(check, &ok) && ok;
}

static int test_show_desktop(struct client_connection *conn, struct xdg_wm_dialog_v1 *manager,
		struct xdg_toplevel *parent) {
	struct xdg_toplevel_client background = {0}, pending = {0}, child = {0};
	struct xdg_dialog_v1 *dialog = NULL;
	int failed = 1;
	if (!xdg_toplevel_client_create(conn, &background) || !check_on_server(xdg_dialog_show_desktop)) {
		TEST_ERROR("xdg-dialog: failed to hide the active background window\n");
		goto out;
	}
	/* Minimizing the background must not drag its new, unmapped child along. */
	if (!xdg_toplevel_client_create_pending(conn, &pending))
		goto out;
	xdg_toplevel_set_parent(pending.toplevel, background.toplevel);
	if (!xdg_toplevel_client_create_pending(conn, &child))
		goto out;
	xdg_toplevel_set_parent(child.toplevel, parent);
	dialog = xdg_wm_dialog_v1_get_xdg_dialog(manager, child.toplevel);
	if (!dialog)
		goto out;
	xdg_dialog_v1_set_modal(dialog);
	if (wl_display_roundtrip(conn->display) < 0 || !check_on_server(xdg_dialog_activate_parent)) {
		TEST_ERROR("xdg-dialog: activating the parent mishandled an unmapped modal\n");
		goto out;
	}
	if (!xdg_toplevel_client_complete_map(conn, &child) || !check_on_server(xdg_dialog_check_restore)) {
		TEST_ERROR("xdg-dialog: inconsistent focus after modal map or desktop toggle\n");
		goto out;
	}
	if (!check_on_server(xdg_dialog_check_invalidation)) {
		TEST_ERROR("xdg-dialog: failed to retain focus or restore the modal group after invalidation\n");
		goto out;
	}
	if (!check_on_server(xdg_dialog_check_redirect)) {
		TEST_ERROR("xdg-dialog: inconsistent focus after a reentrant activation change\n");
		goto out;
	}
	failed = 0;
out:
	if (dialog)
		xdg_dialog_v1_destroy(dialog);
	xdg_toplevel_client_destroy(&child);
	xdg_toplevel_client_destroy(&pending);
	xdg_toplevel_client_destroy(&background);
	return failed;
}

int protocol_test_run(const char *socket_name) {
	struct client_connection conn;
	if (!client_connect(&conn, socket_name)) {
		TEST_ERROR("xdg-dialog: connect failed\n");
		return 1;
	}

	/*
	 * Create and map a real xdg_toplevel first so the production
	 * SurfaceWrapper exists before set_modal is processed.
	 */
	struct xdg_toplevel_client tc;
	if (!xdg_toplevel_client_create_pending(&conn, &tc)) {
		TEST_ERROR("xdg-dialog: create_pending failed\n");
		client_disconnect(&conn);
		return 1;
	}
	if (!xdg_toplevel_client_complete_map(&conn, &tc)) {
		TEST_ERROR("xdg-dialog: complete_map failed\n");
		xdg_toplevel_client_destroy(&tc);
		client_disconnect(&conn);
		return 1;
	}
	wl_display_roundtrip(conn.display);

	int failed = 0;

	/* Baseline: the freshly-mapped toplevel is not modal. */
	struct xdg_dialog_server_state before;
	if (read_modal(&before)) {
		xdg_toplevel_client_destroy(&tc);
		client_disconnect(&conn);
		return 1;
	}
	if (!before.valid) {
		TEST_ERROR("xdg-dialog: no mapped SurfaceWrapper captured\n");
		failed = 1;
	} else if (before.modal) {
		TEST_ERROR("xdg-dialog: wrapper already modal before set_modal\n");
		failed = 1;
	}

	struct xdg_wm_dialog_v1 *manager = NULL;
	struct xdg_dialog_v1 *dialog = NULL;
	if (!failed) {
		manager = client_bind(&conn, xdg_wm_dialog_v1_interface.name, &xdg_wm_dialog_v1_interface, xdg_wm_dialog_v1_interface.version);
		if (manager == NULL) {
			TEST_ERROR("xdg-dialog: failed to bind xdg_wm_dialog_v1: %s\n", strerror(errno));
			failed = 1;
		}
	}
	if (!failed) {
		dialog = xdg_wm_dialog_v1_get_xdg_dialog(manager, tc.toplevel);
		if (dialog == NULL) {
			TEST_ERROR("xdg-dialog: get_xdg_dialog returned NULL\n");
			failed = 1;
		}
	}
	if (!failed) {
		xdg_dialog_v1_set_modal(dialog);
		wl_display_roundtrip(conn.display);

		/* E-level: the real SurfaceWrapper must now be modal. */
		struct xdg_dialog_server_state after;
		if (read_modal(&after)) {
			failed = 1;
		} else if (!after.modal) {
			TEST_ERROR("xdg-dialog: SurfaceWrapper::modal() is false after set_modal\n");
			failed = 1;
		}
	}

	if (!failed) {
		xdg_dialog_v1_unset_modal(dialog);
		failed = test_show_desktop(&conn, manager, tc.toplevel);
	}
	if (dialog != NULL)
		xdg_dialog_v1_destroy(dialog);
	if (manager != NULL)
		xdg_wm_dialog_v1_destroy(manager);
	xdg_toplevel_client_destroy(&tc);
	client_disconnect(&conn);
	return failed;
}
