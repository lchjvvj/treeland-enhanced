// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-3.0-only

#include "server-bridge.h"
#include "core/waylandserver.h"

#ifdef TREELAND_PROTOCOL_EXPECT_DRM_GAMMA
#include <wlr_all.h>

#include <cstdio>
#include <unistd.h>

extern "C" bool protocol_test_preflight()
{
    // The private bus's login1 service runs on the compositor thread. It
    // implements ListSessions, not device leasing: a synchronous libseat
    // call to it during backend creation would block its own dispatcher.
    // Probe the same real seatd session the DRM backend will use.
    qputenv("LIBSEAT_BACKEND", "seatd");
    if (qEnvironmentVariableIsEmpty("SEATD_SOCK") && access("/run/seatd.sock", F_OK) != 0
        && access("/run/dde-seatd.sock", F_OK) == 0)
        qputenv("SEATD_SOCK", "/run/dde-seatd.sock");

    auto *loop = wl_event_loop_create();
    if (!loop)
        std::abort();
    auto *session = wlr_session_create(loop);
    const bool available = session != nullptr;
    if (session)
        wlr_session_destroy(session);
    else
        std::fprintf(stderr, "wlr-gamma-control: cannot open DRM seat via %s; skipped\n",
                     qEnvironmentVariable("SEATD_SOCK", "/run/seatd.sock").toLocal8Bit().constData());
    wl_event_loop_destroy(loop);
    return available;
}
#endif

void protocol_test_setup(WaylandServer *server)
{
#ifndef TREELAND_PROTOCOL_EXPECT_DRM_GAMMA
    // wlroots headless outputs advertise gamma size zero. That is the CI
    // capability boundary this protocol test deliberately observes.
    add_headless_output(server->backend(), false);
#else
    // The opt-in runner supplies WLR_BACKENDS=drm. Do not add a headless
    // output: only the physical DRM output can advertise a hardware LUT.
    (void)server;
#endif
}
