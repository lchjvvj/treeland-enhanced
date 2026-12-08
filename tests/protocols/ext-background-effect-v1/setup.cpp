// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only
#include "ext-background-effect-v1.h"
#include "server-bridge.h"
#include "core/shellhandler.h"
#include "core/waylandserver.h"
#include "desktop/desktopenvironment.h"
#include "surface/surfacewrapper.h"
#include "treelanduserconfig.hpp"

#include <QCoreApplication>
#include <QEventLoop>
#include <QMetaObject>
#include <QVariantMap>

#include <wbackend.h>
#include <woutputrenderwindow.h>

#include <algorithm>

namespace {
// The real mapped XdgToplevel SurfaceWrapper created by the client.
SurfaceWrapper *g_wrapper = nullptr;

void flushUserConfig(TreelandUserConfig *config)
{
    if (!config || !config->config())
        return;
    // Drain queued setValue calls and their D-Bus valueChanged echoes on DConfig::globalThread()
    // so rapid back-to-back toggles in the test cannot be clobbered by an earlier echo.
    QMetaObject::invokeMethod(config->config(), [] {}, Qt::BlockingQueuedConnection);
    QMetaObject::invokeMethod(config->config(), [] {}, Qt::BlockingQueuedConnection);
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
}
}

extern "C" bool protocol_test_ready(WaylandServer *server)
{
    const auto desktops = server->desktopEnvironments();
    return !desktops.isEmpty()
        && std::all_of(desktops.cbegin(), desktops.cend(), [](DesktopEnvironment *desktop) {
               return desktop && desktop->config() && desktop->config()->isInitializeSucceeded();
           });
}

void protocol_test_setup(WaylandServer *server)
{
    add_headless_output(server->backend(), false);

    QObject::connect(server->shellHandler(),
                     &ShellHandler::surfaceWrapperAdded,
                     server,
                     [](SurfaceWrapper *wrapper) {
                         if (wrapper->type() == SurfaceWrapper::Type::XdgToplevel)
                             g_wrapper = wrapper;
                     });
}

// E-level read: report the captured production SurfaceWrapper's committed
// ext-background-effect-v1 blur state, synced from the protocol surface
// state on every wl_surface.commit. The surface item exposes the region
// clipped to the surface size, which is what the compositor renders.
void background_effect_read_server_state(void *data)
{
    auto *state = static_cast<struct background_effect_server_state *>(data);
    state->valid = 0;
    state->blur_enabled = 0;
    state->covers_surface = 0;
    state->total_rect_count = 0;
    state->rect_count = 0;

    if (!g_wrapper)
        return;

    auto *surfaceItem = g_wrapper->surfaceItem();
    if (!surfaceItem)
        return;

    state->valid = 1;
    state->blur_enabled = g_wrapper->blur() ? 1 : 0;
    state->covers_surface = surfaceItem->backgroundBlurCoversSurface() ? 1 : 0;

    const QVariantList rects = surfaceItem->backgroundBlurRegionRects();
    state->total_rect_count = int(rects.size());
    const int count = int(std::min<qsizetype>(rects.size(), BACKGROUND_EFFECT_MAX_RECTS));
    state->rect_count = count;
    for (int i = 0; i < count; ++i) {
        const QVariantMap rect = rects.at(i).toMap();
        state->rects[i].x = rect.value(QStringLiteral("x")).toInt();
        state->rects[i].y = rect.value(QStringLiteral("y")).toInt();
        state->rects[i].width = rect.value(QStringLiteral("width")).toInt();
        state->rects[i].height = rect.value(QStringLiteral("height")).toInt();
    }
}

// Force one real compositor frame after the region changed. This exercises the
// production SurfaceContent/Blur QML path (including the region mask layer)
// instead of only reading the cached protocol geometry.
void background_effect_render_once(void *data)
{
    auto *state = static_cast<struct background_effect_server_state *>(data);
    state->rendered = 0;

    auto *server = WaylandServer::instance();
    if (!server || !server->window())
        return;

    server->window()->render();
    state->rendered = 1;
}

void background_effect_set_enabled(void *data)
{
    if (!g_wrapper || !g_wrapper->desktop())
        return;
    auto *config = g_wrapper->desktop()->config();
    if (!config)
        return;
    flushUserConfig(config);
    config->setEffectBackground(*static_cast<const int *>(data) != 0);
    flushUserConfig(config);
}

void background_effect_set_level(void *data)
{
    if (!g_wrapper || !g_wrapper->desktop())
        return;
    auto *config = g_wrapper->desktop()->config();
    if (!config)
        return;
    flushUserConfig(config);
    config->setEffectLevel(QString::fromUtf8(static_cast<const char *>(data)));
    flushUserConfig(config);
}
