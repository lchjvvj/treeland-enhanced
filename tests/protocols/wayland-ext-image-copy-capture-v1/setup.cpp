// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only
#include "server-bridge.h"
#include "core/waylandserver.h"
#include <wbackend.h>
#include <wlr_all.h>

void protocol_test_setup(WaylandServer *server)
{
    add_headless_output(server->backend(), false);
}

// There is no client request to suspend capture. Drive the same native
// manager as SessionCaptureProtocol; the client observes the actual frames.
extern "C" void set_capture_paused(void *data)
{
    auto &paused = *static_cast<int *>(data);
    auto *server = native_server(WaylandServer::instance());
    for (auto *interface : server->interfaceList()) {
        if (interface->interfaceName() != "ext_image_copy_capture_manager_v1")
            continue;
        auto *manager = interface->nativeInterface<wlr_ext_image_copy_capture_manager_v1>();
        if (manager) {
            wlr_ext_image_copy_capture_manager_v1_set_paused(manager, paused);
            return;
        }
    }
    paused = -1;
}
