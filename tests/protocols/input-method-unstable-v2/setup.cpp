// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include "server-bridge.h"
#include "server-bridge-api.h"
#include "core/waylandserver.h"
#include "rootsurfacecontainer.h"
#include "surface/surfacewrapper.h"
#include "workspace/workspace.h"

#include <wbackend.h>
#include <wseat.h>

#include <cstdio>

namespace {
struct ActivateToplevelData {
    int index = 0;
    bool activated = false;
};

void activateToplevel(void *data)
{
    auto *request = static_cast<ActivateToplevelData *>(data);
    auto *server = WaylandServer::instance();
    auto *seat = server ? server->seat() : nullptr;
    if (!server || !seat)
        return;

    int index = 0;
    const auto surfaces = server->rootSurfaceContainer()->surfaces();
    for (auto *wrapper : surfaces) {
        if (wrapper->type() != SurfaceWrapper::Type::XdgToplevel)
            continue;
        if (index++ != request->index)
            continue;
        server->activateSurface(wrapper, Qt::ActiveWindowFocusReason, seat);
        request->activated = true;
        return;
    }
}
}

extern "C" int protocol_test_activate_toplevel(int index)
{
    ActivateToplevelData data;
    data.index = index;
    if (!invoke_on_server_thread(activateToplevel, &data))
        return 0;
    return data.activated ? 1 : 0;
}

struct DialogStacking {
    bool detached;
    bool ok = false;
};

static void restackNestedDialogs(void *data)
{
    auto &test = *static_cast<DialogStacking *>(data);
    auto *server = WaylandServer::instance();
    QList<SurfaceWrapper *> windows;
    for (auto *surface : server->rootSurfaceContainer()->surfaces()) {
        if (surface->type() == SurfaceWrapper::Type::XdgToplevel)
            windows.append(surface);
    }
    if (windows.size() != 4) {
        fprintf(stderr, "Expected four mapped toplevels\n");
        return;
    }
    auto *owner = windows[0];
    auto *dialog = windows[1];
    auto *sibling = windows[2];
    auto *nested = windows[3];
    if (dialog->parentSurface() != owner || sibling->parentSurface() != (test.detached ? nullptr : owner)
        || nested->parentSurface() != dialog) {
        fprintf(stderr, "Missing dialog parent links\n");
        return;
    }

    if (test.detached) {
        // An independent window must go below the whole family, including
        // the owner, even when the anchor has nested children.
        sibling->stackToLast();
        sibling->stackBefore(owner);
        const auto items = server->workspace()->childItems();
        test.ok = items.indexOf(sibling) >= 0 && items.indexOf(sibling) < items.indexOf(owner)
            && items.indexOf(owner) < items.indexOf(dialog) && items.indexOf(dialog) < items.indexOf(nested);
        if (!test.ok)
            fprintf(stderr, "Expected detached order: sibling, owner, dialog, nested\n");
        return;
    }

    // Raising or lowering the sibling must move it past the whole dialog
    // subtree. The next owner restack must preserve that same order.
    sibling->stackToLast();
    owner->stackToLast();
    const auto raised = server->workspace()->childItems();
    if (raised.indexOf(owner) < 0 || raised.indexOf(owner) >= raised.indexOf(dialog)
        || raised.indexOf(dialog) >= raised.indexOf(nested)
        || raised.indexOf(nested) >= raised.indexOf(sibling)
        || owner->stackLastSurface() != sibling) {
        fprintf(stderr, "Expected raise order: owner, dialog, nested, sibling\n");
        return;
    }
    sibling->stackToFirst();
    owner->stackToLast();
    const auto lowered = server->workspace()->childItems();
    test.ok = lowered.indexOf(owner) >= 0
        && lowered.indexOf(owner) < lowered.indexOf(sibling)
        && lowered.indexOf(sibling) < lowered.indexOf(dialog)
        && lowered.indexOf(dialog) < lowered.indexOf(nested)
        && owner->stackLastSurface() == nested;
    if (!test.ok)
        fprintf(stderr, "Expected lower order: owner, sibling, dialog, nested\n");
}

extern "C" int protocol_test_nested_dialog_stacking(int detached)
{
    DialogStacking test{ .detached = detached != 0 };
    return invoke_on_server_thread(restackNestedDialogs, &test) && test.ok;
}

void protocol_test_setup(WaylandServer *server)
{
    add_headless_output(server->backend(), false);
}
