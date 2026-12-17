// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only
#include "wayland-viewporter.h"
#include "server-bridge.h"
#include "core/shellhandler.h"
#include "core/waylandserver.h"
#include "output/output.h"
#include "surface/surfacewrapper.h"

#include <wbackend.h>
#include <wbufferdumper.h>
#include <wlr_all.h>
#include <woutputrenderwindow.h>
#include <woutputviewport.h>
#include <wrenderhelper.h>
#include <wsurface.h>
#include <wsurfaceitem.h>

#include <QTest>

namespace {
// The real mapped XdgToplevel SurfaceWrapper created by the client.
QPointer<SurfaceWrapper> g_wrapper;
}

void viewporter_read_pixel(void *data)
{
    if (!g_wrapper || !g_wrapper->isVisible() || g_wrapper->isWindowAnimationRunning()
        || g_wrapper->opacity() != 1 || !g_wrapper->ownsOutput() || !g_wrapper->surfaceItem())
        return;

    auto *view = g_wrapper->ownsOutput()->screenViewport();
    auto *item = g_wrapper->surfaceItem()->contentItem();
    if (!view || !view->lastBuffer() || !item)
        return;
    auto *pixel = static_cast<struct viewporter_pixel *>(data);
    pixel->visible = 1;
    QImage image;
    if (WBufferDumper::dumpBufferToImage(view->lastBuffer(), view->output()->renderer(), image)
        != WBufferDumper::DumpResult::Success)
        return;
    const QPointF probe(item->width() / 3, item->height() / 3);
    const auto point = (view->mapToOutput(item, probe) * view->devicePixelRatio()).toPoint();
    if (image.valid(point))
        pixel->rgb = image.pixelColor(point).rgb() & 0xffffff;
    const auto second = (view->mapToOutput(item, probe * 2) * view->devicePixelRatio()).toPoint();
    if (image.valid(second))
        pixel->second_rgb = image.pixelColor(second).rgb() & 0xffffff;
}

void viewporter_set_live(void *data)
{
    auto *live = static_cast<int *>(data);
    auto *item = g_wrapper ? g_wrapper->surfaceItem() : nullptr;
    auto *content = item ? item->findItemContent() : nullptr;
    if (!content) {
        *live = -1;
        return;
    }
    item->setFlags(item->flags().setFlag(WSurfaceItem::NonLive, !*live));
    *live = content->live();
}

void viewporter_redraw(void *data)
{
    // A frozen surface doesn't request frames. Make the compositor repaint
    // from its scene graph so old framebuffer pixels cannot mask a leak.
    auto *view = g_wrapper && g_wrapper->ownsOutput() ? g_wrapper->ownsOutput()->screenViewport() : nullptr;
    auto *content = view && g_wrapper->surfaceItem() ? g_wrapper->surfaceItem()->findItemContent() : nullptr;
    if (!content || content->live())
        return;
    auto *window = WaylandServer::instance()->window();
    auto *output = view->output()->handle();
    const auto seq = output->commit_seq;
    content->update();
    window->invalidateOutputContents();
    window->render(view, true);
    if (output->commit_seq != seq)
        viewporter_read_pixel(data);
}

extern "C" bool protocol_test_preflight()
{
    return qgetenv("VIEWPORTER_TEST_RENDERER") != "vulkan" || WRenderHelper::hasVulkanSupport();
}

void protocol_test_setup(WaylandServer *server)
{
    add_headless_output(server->backend(), false);

    // WRenderHelper consumes and unsets WLR_RENDERER during initialization.
    const auto renderer = qgetenv("VIEWPORTER_TEST_RENDERER");
    if (!renderer.isEmpty()) {
        auto expected = QSGRendererInterface::OpenGL;
        if (renderer == "vulkan")
            expected = QSGRendererInterface::Vulkan;
        QCOMPARE(QQuickWindow::graphicsApi(), expected);
    }

    QObject::connect(server->shellHandler(),
                     &ShellHandler::surfaceWrapperAdded,
                     server,
                     [](SurfaceWrapper *wrapper) {
                         if (wrapper->type() == SurfaceWrapper::Type::XdgToplevel)
                             g_wrapper = wrapper;
                     });
}

// E-level read: report the captured production SurfaceWrapper's wl_surface
// viewport destination state.  wp_viewport.set_destination is double-buffered
// state applied on commit, so wlr_surface::current.viewport must reflect the
// client's requested destination rectangle.
void viewporter_read_server_state(void *data)
{
    // QTest checks expected messages at the end of each slot. Register
    // this one in protocol(), before the client changes the SHM format.
    if (qEnvironmentVariableIsSet("VIEWPORTER_TEST_RENDERER"))
        QTest::ignoreMessage(QtWarningMsg, "Injecting damage failure client-import");

    auto *state = static_cast<struct viewporter_server_state *>(data);
    state->valid = 0;
    state->has_dst = 0;
    state->dst_width = 0;
    state->dst_height = 0;

    if (!g_wrapper)
        return;

    auto *wsurface = g_wrapper->surface();
    if (!wsurface)
        return;

    state->valid = 1;

    auto *wlr_surf = wsurface->handle();
    if (wlr_surf) {
        state->has_dst = wlr_surf->current.viewport.has_dst ? 1 : 0;
        state->dst_width = wlr_surf->current.viewport.dst_width;
        state->dst_height = wlr_surf->current.viewport.dst_height;
    }
}
