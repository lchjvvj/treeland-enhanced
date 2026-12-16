// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include "focuscontroller.h"
#include "session/sessionmanager.h"
#include "session/session.h"
#include "session/sessionprotocols.h"
#include "waylandserver.h"
#include "showdesktop/showdesktop.h"
#include "modules/activation-token/activationtokenmanagerinterfacev1.h"
#include "rootsurfacecontainer.h"
#include "seat/seatmanager.h"
#include "surface/surfacewrapper.h"
#include "workspace/workspace.h"
#include "common/treelandlogging.h"

#include <wserver.h>
#ifndef DISABLE_XWAYLAND
#include <wxwayland.h>
#endif
#include <wsurfaceitem.h>
#include <wxdgpopupsurface.h>
#include <woutputrenderwindow.h>

#include <wlr_all.h>

#include <QDateTime>
#include <QPointer>

namespace {
bool canActivate(WaylandServer *server, SurfaceWrapper *surface)
{
    auto *workspace = server->workspace();
    auto *current = workspace ? workspace->current() : nullptr;
    return surface && !surface->isAboutToRemove() && !surface->isMinimized()
        && surface->hasActiveCapability() && surface->acceptKeyboardFocus()
        && server->sessionManager()->isActiveWindow(surface)
        && current && surface->showOnWorkspace(current->id());
}

} // namespace

FocusController::FocusController(WaylandServer *server)
    : QObject(server)
    , m_server(server)
{}

void FocusController::activateSurface(SurfaceWrapper *wrapper,
                             Qt::FocusReason reason,
                             WSeat *seat,
                             bool raise)
{
    if (wrapper && !m_server->sessionManager()->isActiveWindow(wrapper))
        return;
    if (wrapper && wrapper->session()
        && wrapper->session()->workspace() != m_server->workspace()
        && wrapper->workspaceId() != -1)
        return;
    if (wrapper && wrapper->isIMCandidatePanel())
        return;

    if (wrapper && !wrapper->acceptKeyboardFocus()) {
        if (raise) {
            wrapper->stackToLast();
        }

        return;
    }

    // Plain activation: if the deepest modal is minimized, refuse to activate the parent
    // entirely. The user must explicitly unminimize the modal first (e.g., click it).
    SurfaceWrapper *originalWrapper = wrapper;
    if (wrapper) {
        if (SurfaceWrapper *modal = wrapper->findModal()) {
            if (modal != wrapper) {
                if (modal->workspaceId() != wrapper->workspaceId()
                    && wrapper->workspaceId() != -1) {
                    m_server->workspace()->moveSurfaceTo(modal, wrapper->workspaceId());
                }

                if (modal->isMinimized()) {
                    qCCritical(lcTlShell) << "Refusing to activate parent with minimized modal"
                                          << "parent =" << wrapper << "modal =" << modal;
                    return;
                }

                originalWrapper->stackToLast();
                wrapper = modal;
            }
        }
    }

    if (m_server->blockActivateSurface() && wrapper && wrapper->type() != SurfaceWrapper::Type::LockScreen) {
        if (wrapper->hasActiveCapability()) {
            m_server->workspace()->pushActivedSurface(wrapper);
        }
        return;
    }

    if (!wrapper || wrapper->hasActiveCapability()) {
        if (!setActivatedSurface(wrapper, seat, raise, reason))
            return;
    } else {
        qCCritical(lcTlShell)
            << "Trying to activate a surface which doesn't have ActiveCapability!";
    }

    if (!wrapper || wrapper->hasFocusCapability()) {
        requestKeyboardFocus(wrapper, reason, seat);
    }
}

void FocusController::forceActivateSurface(SurfaceWrapper *wrapper, Qt::FocusReason reason, WSeat *seat)
{
    if (!wrapper) {
        qCCritical(lcTlShell) << "Don't force activate to empty surface! do you want `WaylandServer::activeSurface(nullptr)`?";
        return;
    }
    if (!m_server->sessionManager()->isActiveWindow(wrapper))
        return;
    if (!wrapper->shellSurface()) {
        qCWarning(lcTlShell) << "Try to force activate a destroyed surface!";
        return;
    }

    // Forced activation: the modal's minimized state is irrelevant — the caller explicitly
    // requested this surface. However, if the parent itself is minimized, it must be restored
    // here because the modal (which may already be unminimized) won't trigger parent linkage.
    SurfaceWrapper *originalWrapper = wrapper;
    const bool restoreAnimation =
        !(reason == Qt::TabFocusReason || reason == Qt::BacktabFocusReason);
    if (SurfaceWrapper *modal = wrapper->findModal()) {
        if (modal != wrapper) {
            if (modal->workspaceId() != wrapper->workspaceId() && wrapper->workspaceId() != -1) {
                m_server->workspace()->moveSurfaceTo(modal, wrapper->workspaceId());
            }
            if (originalWrapper->isMinimized()) {
                originalWrapper->restoreFromMinimized(restoreAnimation);
            }
            originalWrapper->stackToLast();
            wrapper = modal;
        }
    }

    const QPointer<SurfaceWrapper> target = wrapper;
    m_server->restoreFromShowDesktop(target);
    if (!target || target->isAboutToRemove())
        return;

    if (target->isMinimized()) {
        target->restoreFromMinimized(restoreAnimation);
    }

    if (!target || target->isAboutToRemove() || !target->surface() || !target->surface()->mapped()) {
        qCWarning(lcTlShell) << "Can't activate unmapped surface: " << target.data();
        return;
    }

    if (!target->showOnWorkspace(m_server->workspace()->current()->id()))
        m_server->workspace()->switchTo(m_server->workspace()->modelIndexOfSurface(target));
    if (target && !target->isAboutToRemove())
        activateSurface(target, reason, seat);
}

SurfaceWrapper *FocusController::keyboardFocusSurface() const
{
    auto item = m_server->window()->activeFocusItem();
    if (!item) {
        return nullptr;
    }

    auto surface = qobject_cast<WSurfaceItem *>(item->parent());
    if (!surface) {
        return nullptr;
    }

    return qobject_cast<SurfaceWrapper *>(surface->parent());
}

SurfaceWrapper *FocusController::activatedSurface() const
{
    if (!m_server->rootContainer())
        return nullptr;

    auto *seatContainer = m_server->rootContainer()->getSeatContainerOrDefault(m_server->seat());
    return seatContainer ? seatContainer->activatedSurface() : nullptr;
}

bool FocusController::setActivatedSurface(SurfaceWrapper *newActivateSurface, WSeat *seat,
                                          bool raise, Qt::FocusReason reason)
{
    if (newActivateSurface && !canActivate(m_server, newActivateSurface))
        return false;
    if (!m_server->rootContainer()) {
        qCWarning(lcTlCore) << "Cannot set activated surface: root surface container is null";
        return false;
    }

    WSeat *targetSeat = seat ? seat : m_server->seat();
    const QPointer<SeatSurfaceManager> seatContainer =
        m_server->rootContainer()->getSeatContainerOrDefault(targetSeat);
    if (!seatContainer) {
        qCWarning(lcTlCore) << "Cannot set activated surface: no seat container for seat"
                            << targetSeat;
        return false;
    }

    const QPointer<SurfaceWrapper> target = newActivateSurface;
    const QPointer<SurfaceWrapper> previous = seatContainer->activatedSurface();
    const bool wasShowingDesktop = target && m_server->showDesktopState() == ShowDesktop::State::Show;
    bool unchanged = previous == target && !wasShowingDesktop;
#ifndef DISABLE_XWAYLAND
    // Focus fallback deliberately leaves the window in place. A later
    // click on its exposed part must still raise it in both stacks.
    if (unchanged && raise && reason == Qt::MouseFocusReason && target
        && target->type() == SurfaceWrapper::Type::XWayland && !target->isXWaylandBypassManager())
        unchanged = false;
#endif
    if (unchanged)
        return true;
    const bool clearing = !newActivateSurface;
    const bool isPrimarySeat = targetSeat == m_server->seat();
    const auto valid = [&] {
        // A deleted target is not a request to clear activation.
        return seatContainer && (clearing || canActivate(m_server, target));
    };
    const auto current = [&] {
        return valid() && seatContainer->activatedSurface() == target;
    };

    if (raise && target) {
        target->stackToLast();
        if (!valid() || seatContainer->activatedSurface() != previous)
            return false;
#ifndef DISABLE_XWAYLAND
        target->raiseXWaylandStacking();
#endif
    }

    if (wasShowingDesktop)
        m_server->cancelShowDesktop(target);

    // Minimizing the old window can clear the seat synchronously. A different
    // non-null owner, however, is a newer activation and must win.
    const QPointer<SurfaceWrapper> old = seatContainer ? seatContainer->activatedSurface() : nullptr;
    if (old != target && (!old || old == previous) && valid()) {
        const bool deactivate = isPrimarySeat && old && old->isActivated();
        if (deactivate)
            old->setActivate(false);
        if (valid() && seatContainer->activatedSurface() == old) {
            seatContainer->setActivatedSurface(target, reason);
        } else if (deactivate && seatContainer && seatContainer->activatedSurface() == old
                   && canActivate(m_server, old)) {
            old->setActivate(true);
        }
    }

    // Restore the other seats even if this request was superseded or invalidated.
    if (wasShowingDesktop)
        m_server->restoreShowDesktopFocus();

    // Both activatedSurfaceChanged and focus restoration can re-enter activation.
    // Only the winning request may update history, the client and keyboard focus.
    if (!current()) {
        // Inactivation clears the seat without choosing a fallback if the new
        // window lost its capability before it received keyboard focus.
        if (!clearing && seatContainer && !seatContainer->activatedSurface() && old
            && seatContainer->keyboardFocusSurface() == old && !canActivate(m_server, target))
            setActivatedSurface(old, targetSeat, /*raise=*/false);
        return false;
    }
    if (target && target != old) {
        Q_ASSERT(target->hasActiveCapability());
        m_server->workspace()->pushActivedSurface(target);
        if (isPrimarySeat)
            target->setActivate(true);
        if (!current())
            return false;
    }

    return true;
}

void FocusController::onRenderWindowActiveFocusItemChanged()
{
    if (!keyboardFocusSurface()) {
        // Keyboard focus moved to a non-client window (e.g. internal QML component).
        // Notify all seats to clear the keyboard focus surface.
        const auto seats = m_server->seatManager()->seats();
        for (auto *seat : seats) {
            if (auto *seatContainer = m_server->rootContainer()->getSeatContainer(seat)) {
                if (seatContainer->keyboardFocusSurface())
                    seatContainer->setKeyboardFocusSurface(nullptr);
            }
        }
    }
}

void FocusController::requestKeyboardFocus(SurfaceWrapper *wrapper, Qt::FocusReason reason, WSeat *seat)
{
    if (wrapper && !m_server->sessionManager()->isActiveWindow(wrapper))
        return;
    if (wrapper) {
        // Pop up through parent hierarchy until we find a non-popup surface or grabbed popup
        while (wrapper) {
            auto *popupSurface = qobject_cast<WXdgPopupSurface *>(wrapper->shellSurface());
            if (!popupSurface)
                break;
            if (popupSurface->handle()->seat)
                break;
            wrapper = wrapper->parentSurface();
        }
        if (!wrapper || !wrapper->hasFocusCapability()) {
            qCDebug(lcTlShell) << "Request keyboard focus for surface without focus capability!"
                                 << "surface =" << wrapper;
            return;
        }
    }

    if (!seat)
        seat = m_server->seat();

    // Delegate to SeatSurfaceManager which handles keyboardFocusPriority checks,
    // Qt focus management, Wayland focus, multi-seat arbitration, and interaction metadata.
    auto *seatContainer = m_server->rootContainer()->getSeatContainer(seat);
    Q_ASSERT(seatContainer);
    seatContainer->setKeyboardFocusSurface(wrapper, reason);
}

WSeat *FocusController::getLastInteractingSeat(SurfaceWrapper *surface) const
{
    if (!surface) {
        return nullptr;
    }

    auto lastSeatVariant = surface->property("lastInteractingSeat");
    if (lastSeatVariant.isValid()) {
        auto seat = lastSeatVariant.value<WSeat*>();
        if (m_server->seatManager()->seats().contains(seat)) {
            return seat;
        }
    }
    return nullptr;
}

void FocusController::updateSurfaceSeatInteraction(SurfaceWrapper *surface, WSeat *seat)
{
    if (!surface || !seat)
        return;

    surface->setProperty("lastInteractingSeat", QVariant::fromValue(seat));
    surface->setProperty("lastInteractionTime", QDateTime::currentMSecsSinceEpoch());
}

void FocusController::registerSession(Session *session)
{
    auto *activation = new ActivationManagerInterfaceV1(
        [this, owner = QPointer<Session>(session)](WSurface *surface, WSeat *seat) {
            return owner && surface && owner->ownsClient(surface->waylandClient())
                && canTransferActivation(surface, seat);
        });
    session->attachInterface(activation);
    connect(activation, &ActivationManagerInterfaceV1::activateRequested,
            this, &FocusController::onActivationRequested);

    // Token source for dde-application-manager
    session->attachInterface(new ActivationTokenManagerInterfaceV1(activation));
}
bool FocusController::canTransferActivation(WSurface *surface, WSeat *seat) const
{
    // Determine whether the surface can transfer activation for the same seat
    // that produced the serial in set_serial.
    if (!seat || !seat->isValid()) {
        return false;
    }

    auto wrapper = m_server->rootContainer()->getSurface(surface);
    if (!wrapper || !m_server->sessionManager()->isActiveWindow(wrapper)) {
        return false;
    }

    if (seat->keyboardFocusSurface() == surface) {
        return true;
    }

    if (seat->pointerFocusSurface() == surface) {
        return true;
    }

    if (wrapper->isActivated() && getLastInteractingSeat(wrapper) == seat) {
        return true;
    }

    return false;
}
void FocusController::onActivationRequested(const QString &token,
                                           ActivationManagerInterfaceV1::TokenDisposition disposition,
                                           WSurface *wsurface, WSeat *seat,
                                           WSurface *originatingSurface)
{
    auto wrapper = m_server->rootContainer()->getSurface(wsurface);
    if (!wrapper) {
        qCWarning(lcTlCore) << "Activation request for unknown surface!";
        return;
    }

    auto *activation = qobject_cast<ActivationManagerInterfaceV1 *>(sender());
    if (!activation || !activation->ownsSocket()
        || !activation->ownsClient(wsurface->waylandClient()))
        return;
    if (originatingSurface && !activation->ownsClient(originatingSurface->waylandClient()))
        return;
    auto *transitions = wrapper->session() ? wrapper->session()->protocols()->windowTransitions() : nullptr;
    if (transitions && transitions->hasPendingWindowTransitionRect(token)) {
        if (!originatingSurface) {
            // Without an originating surface the rect cannot be mapped to
            // global coordinates, so it will never be used. Close it now
            // instead of waiting for the pending sweep.
            qCDebug(lcTlWindowTransition) << "Window transition rect discarded: token has no"
                                          << "originating surface"
                                          << "appId:" << wrapper->appId();
            transitions->discardPendingRect(token);
        } else if (wsurface->mapped()) {
            qCDebug(lcTlWindowTransition) << "Window transition rect discarded: target surface"
                                          << "is already mapped (client activation arrived too late)"
                                          << "appId:" << wrapper->appId();
            // Discard the pending rect object if any.
            transitions->discardPendingRect(token);
        } else {
            auto *originWrapper = m_server->rootContainer()->getSurface(originatingSurface);
            if (originWrapper) {
                bool associated = transitions->associatePendingRect(
                    token, wrapper->windowTransition(), originWrapper->windowTransition());
                if (!associated) {
                    qCDebug(lcTlWindowTransition)
                        << "Window transition rect was destroyed"
                        << "before activation, using default animation"
                        << "appId:" << wrapper->appId();
                }
            } else {
                qCDebug(lcTlWindowTransition)
                    << "Window transition: originating surface wrapper"
                    << "not found, skipping"
                    << "appId:" << wrapper->appId();
                // Discard the pending rect object.
                transitions->discardPendingRect(token);
            }
        }
    }

    // Don't use hasActiveCapability() here — it also checks UnMinimized,
    // but minimized windows should be allowed to activate (which unminimizes them).
    if (!wsurface->mapped()) {
        if (disposition == ActivationManagerInterfaceV1::TokenDisposition::Active)
            wrapper->setPendingActivation(seat);
        else
            qCWarning(lcTlCore) << "Activation request for unmapped surface!";
        return;
    }

    if (!wrapper->hasInitializeContainer()) {
        qCWarning(lcTlCore) << "Activation request for surface without initialized container:"
                           << "container =" << wrapper->container();
        return;
    }

    switch (disposition) {
    case ActivationManagerInterfaceV1::TokenDisposition::Active:
        forceActivateSurface(wrapper, Qt::OtherFocusReason, seat);
        break;
    case ActivationManagerInterfaceV1::TokenDisposition::Attention:
        wrapper->setAttention(true);
        break;
    case ActivationManagerInterfaceV1::TokenDisposition::Invalid:
        // Use a relaxed policy: fallback to attention if the token is invalid
        wrapper->setAttention(true);
        break;
    }
}
