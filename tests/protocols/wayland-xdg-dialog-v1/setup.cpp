// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only
#include "wayland-xdg-dialog-v1.h"
#include "server-bridge.h"
#include "core/rootsurfacecontainer.h"
#include "core/shellhandler.h"
#include "core/waylandserver.h"
#include "surface/surfacewrapper.h"
#include "workspace/workspace.h"

#include <wbackend.h>
#include <wsurface.h>

namespace {
QPointer<SurfaceWrapper> g_wrapper;
QPointer<SurfaceWrapper> g_background;

bool ownsFocus(SurfaceWrapper *wrapper)
{
    auto *server = WaylandServer::instance();
    auto *seat = server->rootContainer()->getSeatContainer(server->seat());
    return wrapper && wrapper->isActivated() && !wrapper->isMinimized()
        && server->activatedSurface() == wrapper && seat && seat->keyboardFocusSurface() == wrapper
        && server->workspace()->current()->latestActiveSurface() == wrapper;
}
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

// E-level read: report whether the captured production SurfaceWrapper is modal.
// Treeland flips this via SurfaceWrapper::setModal() in response to the
// WXdgDialogManagerV1::surfaceModalChanged signal that fires on a client
// xdg_dialog_v1.set_modal request.
void xdg_dialog_read_server_state(void *data)
{
    auto *state = static_cast<struct xdg_dialog_server_state *>(data);
    state->valid = (g_wrapper != nullptr);
    state->modal = (g_wrapper && g_wrapper->modal()) ? 1 : 0;
}

void xdg_dialog_show_desktop(void *data)
{
    if (!ownsFocus(g_wrapper))
        return;
    g_background = g_wrapper;
    WaylandServer::instance()->setShowDesktopState(ShowDesktop::State::Show);
    *static_cast<int *>(data) = !g_background->isVisible() && !g_background->isMinimized();
}

void xdg_dialog_activate_parent(void *data)
{
    auto *server = WaylandServer::instance();
    auto *parent = g_wrapper ? g_wrapper->parentSurface() : nullptr;
    if (!parent || !g_wrapper->modal() || !g_wrapper->surface() || g_wrapper->surface()->mapped()
        || !g_background || g_background->subSurfaces().size() != 1
        || server->showDesktopState() != ShowDesktop::State::Show || parent->isVisible())
        return;

    // The dialog already belongs to the parent, but has not attached its first buffer.
    const QPointer<SurfaceWrapper> pending = g_background->subSurfaces().first();
    server->activateSurface(parent);
    *static_cast<int *>(data) = server->showDesktopState() == ShowDesktop::State::Normal
        && ownsFocus(parent) && parent->isVisible() && !g_wrapper->isMinimized()
        && pending && !pending->isMinimized()
        && g_background && g_background->isMinimized() && !g_background->isActivated();
}

void xdg_dialog_check_restore(void *data)
{
    auto *server = WaylandServer::instance();
    if (!ownsFocus(g_wrapper) || !g_background)
        return;
    server->setShowDesktopState(ShowDesktop::State::Show);
    server->setShowDesktopState(ShowDesktop::State::Normal);
    *static_cast<int *>(data) = ownsFocus(g_wrapper) && g_wrapper->isVisible()
        && g_background->isMinimized();
}

void xdg_dialog_check_invalidation(void *data)
{
    auto *server = WaylandServer::instance();
    // Invalidating the new target during deactivation must leave the old owner intact.
    server->forceActivateSurface(g_background);
    if (!ownsFocus(g_background))
        return;
    QObject::connect(g_background, &SurfaceWrapper::isActivatedChanged, g_wrapper,
                     [] { g_wrapper->minimize(false); }, Qt::SingleShotConnection);
    server->activateSurface(g_wrapper->parentSurface());
    if (!ownsFocus(g_background) || !g_wrapper->isMinimized()
        || !g_wrapper->parentSurface()->isMinimized())
        return;

    // The ordinary modal/parent restore linkage still applies outside Show Desktop.
    server->forceActivateSurface(g_wrapper->parentSurface());
    if (!ownsFocus(g_wrapper) || !g_wrapper->parentSurface()->isVisible())
        return;
    server->setShowDesktopState(ShowDesktop::State::Show);
    server->forceActivateSurface(g_wrapper->parentSurface());
    *static_cast<int *>(data) = ownsFocus(g_wrapper) && g_wrapper->parentSurface()->isVisible()
        && g_background->isMinimized();
}

void xdg_dialog_check_redirect(void *data)
{
    auto *server = WaylandServer::instance();
    // An activatedSurfaceChanged handler can synchronously choose another window.
    server->forceActivateSurface(g_background);
    if (!ownsFocus(g_background))
        return;
    bool redirected = false;
    const auto redirect = QObject::connect(server, &WaylandServer::activatedSurfaceChanged, server,
                                          [server, &redirected] {
                                              redirected = server->activatedSurface() == g_wrapper;
                                              server->activateSurface(g_background);
                                          }, Qt::SingleShotConnection);
    server->activateSurface(g_wrapper->parentSurface());
    QObject::disconnect(redirect);
    if (!redirected || !ownsFocus(g_background) || g_wrapper->isActivated())
        return;

    // The new owner may also be minimized before keyboard focus has transferred.
    QObject::connect(server, &WaylandServer::activatedSurfaceChanged, g_wrapper,
                     [] { g_wrapper->minimize(false); }, Qt::SingleShotConnection);
    server->activateSurface(g_wrapper->parentSurface());
    *static_cast<int *>(data) = ownsFocus(g_background) && g_wrapper->isMinimized();
}
