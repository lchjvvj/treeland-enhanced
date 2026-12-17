// Copyright (C) 2023-2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include "woutputhelper.h"
#include "wsgdamage_p.h"
#include "wayliblogging.h"
#include "wrenderhelper.h"
#include "woutput.h"
#include "woutputviewport.h"
#include "wpointer.h"
#include "platformplugin/types.h"
#include "private/wglobal_p.h"

#include <wlr_all.h>

#include <platformplugin/qwlrootswindow.h>
#include <platformplugin/qwlrootsintegration.h>
#include <platformplugin/qwlrootscreen.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include <QWindow>
#include <QQuickWindow>
#include <algorithm>
#include <optional>
#include <vector>
#ifndef QT_NO_OPENGL
#include <QOpenGLContext>
#endif
#include <private/qquickwindow_p.h>

WAYLIB_SERVER_BEGIN_NAMESPACE

class Q_DECL_HIDDEN WOutputHelperPrivate : public WObjectPrivate
{
public:
    WOutputHelperPrivate(WOutput *output, WOutputHelper *qq, bool c /*contentIsDirty*/)
        : WObjectPrivate(qq)
        , output(output)
        , outputWindow(new QW::Window)
        , contentIsDirty(c)
        , forceModeset(true)
    {
        wlr_output_state_init(&state);

        outputWindow->QObject::setParent(qq);
        outputWindow->setScreen(QWlrootsIntegration::instance()->getScreenFrom(output)->screen());
        outputWindow->create();

        QObject::connect(output, &WOutput::modeChanged, qq, [this] {
            if (renderHelper && this->output)
                renderHelper->setSize(this->output->size());
        }, Qt::QueuedConnection); // reset buffer on later, because it's rendering
        QObject::connect(output, &WOutput::beforeDestroy, qq, &WOutputHelper::invalidate);
    }

    ~WOutputHelperPrivate() {
        wlr_output_state_finish(&state);
    }

    inline wlr_output *qwoutput() const {
        return output->handle();
    }

    inline wlr_renderer *renderer() const {
        return output->renderer();
    }

    inline QWlrootsOutputWindow *qpaWindow() const {
        return static_cast<QWlrootsOutputWindow*>(outputWindow->handle());
    }

    void setContentIsDirty(bool newValue);

    wlr_buffer *acquireBuffer(wlr_swapchain **sc);

    inline void update() {
        if (!output)
            return;
        setContentIsDirty(true);
        wlr_output_schedule_frame(qwoutput());
    }

    W_DECLARE_PUBLIC(WOutputHelper)
    WOutput *output;
    wlr_output_state state;
    wlr_output_layer_state_array layersCache;
    std::vector<WBufferUnlockPtr> layerBuffers;
    bool layersActive = false;
    bool retryLayersInSoftware = false;
    QWindow *outputWindow;
    WRenderHelper *renderHelper = nullptr;

    uint contentIsDirty:1;
    // The first commit of a helper must resynchronize the kernel CRTC mode.
    // After a VT switch, fbcon may leave the CRTC on a different mode than the
    // output's cached current_mode. A buffer/color-only commit then contains an
    // implicit mode change without DRM_MODE_ATOMIC_ALLOW_MODESET, which the
    // kernel rejects with EINVAL ("requires full modeset").
    uint forceModeset:1;
    // Set while one post-commit resync is in flight, so a kernel that refuses
    // the requested mode cannot turn every commit into another modeset.
    bool modeResyncPending = false;

    bool kernelModeMismatch() const;
    bool queryKernelMode(int *width, int *height, int *refresh) const;

    struct CommitJobEntry {
        std::function<void(bool, WOutputHelper::ExtraState)> jobWithState;
    };
    QList<CommitJobEntry> beforeCommitJobs;
    QList<CommitJobEntry> afterCommitJobs;

    // External state (mode/scale/transform/enabled) separate from internal (buffer/damage)
    WOutputHelper::ExtraState extraState = nullptr;

    // ExtraState is shared and can be edited in place by a commit job.
    // Remember values, not its address, before recording the primary pass.
    struct FrameConfig {
        uint32_t sequence, format, fields;
        const wlr_output_mode *mode;
        int width, height, refresh;
        float scale;
        wl_output_transform transform;
        bool enabled;
        const wlr_color_transform *color;
        WOutputViewport *viewport;
        QQuickItem *input;
        QRectF source, target;
        qreal dpr;
        QMatrix4x4 transformMatrix;
        WGlobal::ColorLoadPolicy load;
        bool captureLocked, softwareCursorLocked, disableHardwareLayers, ignoreSoftwareLayers;
        bool operator==(const FrameConfig &) const = default;
    };
    std::optional<FrameConfig> frameConfig;

    FrameConfig currentConfig(WOutputViewport *viewport) const
    {
        const auto *out = qwoutput();
        const auto *s = extraState.get();
        const uint32_t fields = s ? s->committed : 0;
        const bool mode = fields & WLR_OUTPUT_STATE_MODE;
        const bool custom = mode && s->mode_type == WLR_OUTPUT_STATE_MODE_CUSTOM;
        return {out->commit_seq, out->render_format, fields,
                mode ? (custom ? nullptr : s->mode) : out->current_mode,
                custom ? s->custom_mode.width : out->width,
                custom ? s->custom_mode.height : out->height,
                custom ? s->custom_mode.refresh : out->refresh,
                fields & WLR_OUTPUT_STATE_SCALE ? s->scale : out->scale,
                fields & WLR_OUTPUT_STATE_TRANSFORM ? s->transform : out->transform,
                fields & WLR_OUTPUT_STATE_ENABLED ? s->enabled : out->enabled,
                fields & WLR_OUTPUT_STATE_COLOR_TRANSFORM ? s->color_transform : nullptr,
                viewport, viewport->input(), viewport->effectiveSourceRect(), viewport->targetRect(),
                viewport->devicePixelRatio(), viewport->renderMatrix(), viewport->colorLoadPolicy(),
                out->attach_render_locks > 0, out->software_cursor_locks > 0,
                viewport->disableHardwareLayers(), viewport->ignoreSoftwareLayers()};
    }
};

void WOutputHelperPrivate::setContentIsDirty(bool newValue)
{
    if (contentIsDirty == newValue)
        return;
    contentIsDirty = newValue;
    Q_EMIT q_func()->contentIsDirtyChanged();
}

wlr_buffer *WOutputHelperPrivate::acquireBuffer(wlr_swapchain **sc)
{
    // This legacy path has no callers on the Vulkan renderer. Its swapchain
    // replacement destroys the old swapchain immediately, which can race with
    // GPU work (this frame's command buffer) still referencing its buffers.
    // The primary rendering path uses WOutput::configurePrimarySwapchain with
    // deferred replacement instead, so fail safely here rather than
    // introducing an untested retire mechanism.
    if (WRenderHelper::isVulkanRenderer(output->renderer())) {
        qCWarning(lcWlOutputHelper)
            << "acquireBuffer is not supported with the Vulkan renderer"
            << "output" << output;
        return nullptr;
    }

    // Allocate the swapchain for the staged mode, if any, so a mode change
    // and the frame that commits it end up in the same output state.
    bool ok = wlr_output_configure_primary_swapchain(qwoutput(),
                                                     extraState ? extraState.get() : &state,
                                                     sc);
    if (!ok)
        return nullptr;
    return wlr_swapchain_acquire(*sc);
}

bool WOutputHelperPrivate::queryKernelMode(int *width, int *height, int *refresh) const
{
    if (!output)
        return false;

    wlr_output *wlrOutput = qwoutput();
    if (!wlrOutput || !wlr_output_is_drm(wlrOutput) || !wlrOutput->backend)
        return false;

    const int drmFd = wlr_backend_get_drm_fd(wlrOutput->backend);
    if (drmFd < 0)
        return false;

    drmModeConnector *connector = drmModeGetConnector(drmFd, wlr_drm_connector_get_id(wlrOutput));
    if (!connector)
        return false;
    if (connector->connection != DRM_MODE_CONNECTED || connector->encoder_id == 0) {
        drmModeFreeConnector(connector);
        return false;
    }

    drmModeEncoder *encoder = drmModeGetEncoder(drmFd, connector->encoder_id);
    const uint32_t crtcId = encoder ? encoder->crtc_id : 0;
    if (encoder)
        drmModeFreeEncoder(encoder);
    drmModeFreeConnector(connector);
    if (crtcId == 0)
        return false;

    drmModeCrtc *crtc = drmModeGetCrtc(drmFd, crtcId);
    if (!crtc)
        return false;

    const bool valid = crtc->mode_valid;
    *width = crtc->mode.hdisplay;
    *height = crtc->mode.vdisplay;
    *refresh = crtc->mode.vrefresh;
    drmModeFreeCrtc(crtc);
    return valid;
}

bool WOutputHelperPrivate::kernelModeMismatch() const
{
    if (!output)
        return false;

    wlr_output *wlrOutput = qwoutput();
    if (!wlrOutput)
        return false;

    int kernelWidth = 0;
    int kernelHeight = 0;
    int kernelRefresh = 0;
    if (!queryKernelMode(&kernelWidth, &kernelHeight, &kernelRefresh))
        return false;

    if (wlrOutput->current_mode) {
        if (kernelWidth != wlrOutput->current_mode->width
            || kernelHeight != wlrOutput->current_mode->height) {
            return true;
        }
        if (kernelRefresh > 0 && wlrOutput->current_mode->refresh > 0
            && qAbs(wlrOutput->current_mode->refresh - kernelRefresh * 1000) > 1000) {
            return true;
        }
        return false;
    }

    return kernelWidth != wlrOutput->width || kernelHeight != wlrOutput->height;
}

WOutputHelper::WOutputHelper(WOutput *output, bool contentIsDirty, QObject *parent)
    : QObject(parent)
    , WObject(*new WOutputHelperPrivate(output, this, contentIsDirty))
{
}

WOutputHelper::WOutputHelper(WOutput *output, QObject *parent)
    : WOutputHelper(output, true, parent)
{

}

WOutput *WOutputHelper::output() const
{
    W_DC(WOutputHelper);
    return d->output;
}

QWindow *WOutputHelper::outputWindow() const
{
    W_DC(WOutputHelper);
    return d->outputWindow;
}

WRenderHelper::RenderTarget WOutputHelper::acquireRenderTarget(QQuickRenderControl *rc,
                                                               wlr_swapchain **swapchain)
{
    W_D(WOutputHelper);

    wlr_buffer *buffer = d->acquireBuffer(swapchain ? swapchain : &d->qwoutput()->swapchain);
    if (!buffer)
        return {};

    if (!d->renderHelper) {
        d->renderHelper = new WRenderHelper(d->renderer(), this);
        d->renderHelper->setSize(d->output->size());
    }
    auto rt = d->renderHelper->acquireRenderTarget(rc, buffer);
    if (rt.isNull()) {
        wlr_buffer_unlock(buffer);
        return {};
    }

    return rt;
}

WRenderHelper::RenderTarget WOutputHelper::lastRenderTarget()
{
    W_DC(WOutputHelper);
    if (!d->renderHelper)
        return {};

    return d->renderHelper->lastRenderTarget();
}

void WOutputHelper::setBuffer(wlr_buffer *buffer)
{
    W_D(WOutputHelper);
    wlr_output_state_set_buffer(&d->state, buffer);
}

wlr_buffer *WOutputHelper::buffer() const
{
    W_DC(WOutputHelper);
    return d->state.buffer;
}

QSize WOutputHelper::pendingSize() const
{
    W_DC(WOutputHelper);
    if (!d->output)
        return {};
    if (d->extraState && (d->extraState->committed & WLR_OUTPUT_STATE_MODE)) {
        if (d->extraState->mode_type == WLR_OUTPUT_STATE_MODE_FIXED && d->extraState->mode)
            return QSize(d->extraState->mode->width, d->extraState->mode->height);
        if (d->extraState->mode_type == WLR_OUTPUT_STATE_MODE_CUSTOM) {
            return QSize(d->extraState->custom_mode.width,
                         d->extraState->custom_mode.height);
        }
    }
    return d->output->size();
}

void WOutputHelper::setDamage(const pixman_region32 *damage)
{
    W_D(WOutputHelper);
    wlr_output_state_set_damage(&d->state, damage);
}

const pixman_region32 *WOutputHelper::damage() const
{
    W_DC(WOutputHelper);
    return &d->state.damage;
}

// wlroots requires an entry for every existing layer, including planes
// disabled by clipping, a capture lock, or a switch to software composition.
static void completeLayerState(wlr_output *output, wlr_output_layer_state_array &layers)
{
    if (layers.size() == wl_list_length(&output->layers))
        return;
    wlr_output_layer *layer;
    wl_list_for_each(layer, &output->layers, link) {
        if (std::none_of(layers.cbegin(), layers.cend(),
                         [layer](const auto &state) { return state.layer == layer; })) {
            wlr_output_layer_state disabled = {};
            disabled.layer = layer;
            layers.append(disabled);
        }
    }
}

void WOutputHelper::setLayers(const wlr_output_layer_state_array &layers)
{
    W_D(WOutputHelper);

    d->layersCache = layers;
    if (!layers.isEmpty() || d->layersActive)
        completeLayerState(d->qwoutput(), d->layersCache);
    d->layerBuffers.clear();
    if (!d->layersCache.isEmpty()) {
        // wlr_output_state_set_layers borrows both the array and its buffers.
        for (const auto &layer : std::as_const(d->layersCache)) {
            if (layer.buffer)
                d->layerBuffers.emplace_back(wlr_buffer_lock(layer.buffer));
        }
        wlr_output_state_set_layers(&d->state, d->layersCache.data(), d->layersCache.size());
    } else {
        d->state.layers = nullptr;
        d->state.layers_len = 0;
        d->state.committed &= (~WLR_OUTPUT_STATE_LAYERS);
    }
}

bool WOutputHelper::hasHardwareLayers() const
{
    W_DC(WOutputHelper);
    return !d->layersCache.isEmpty();
}

bool WOutputHelper::retryingLayersInSoftware() const
{
    W_DC(WOutputHelper);
    return d->retryLayersInSoftware;
}

bool WOutputHelper::hasExtraState() const
{
    W_DC(WOutputHelper);
    return bool(d->extraState);
}

void WOutputHelper::setWaitTimeline(wlr_drm_syncobj_timeline *timeline,
                                    quint64 point)
{
    W_D(WOutputHelper);
    if (!timeline) {
        clearWaitTimeline();
        return;
    }
    wlr_output_state_set_wait_timeline(&d->state, timeline, point);
}

void WOutputHelper::clearWaitTimeline()
{
    W_D(WOutputHelper);
    wlr_drm_syncobj_timeline_unref(d->state.wait_timeline);
    d->state.wait_timeline = nullptr;
    d->state.committed &= ~WLR_OUTPUT_STATE_WAIT_TIMELINE;
}

bool WOutputHelper::commit()
{
    return prepareCommit() && commitPrepared(nullptr, nullptr);
}

void WOutputHelper::snapshotFrameConfig(WOutputViewport *viewport)
{
    W_D(WOutputHelper);
    d->frameConfig = d->currentConfig(viewport);
}

bool WOutputHelper::prepareCommit()
{
    W_D(WOutputHelper);
    if (!d->output)
        return false;

    // Jobs may change the scene, unplug a producer, or detach this output.
    // Let the caller revalidate the image and its dependencies before submit.
    QList<WOutputHelperPrivate::CommitJobEntry> beforeJobs;
    beforeJobs.swap(d->beforeCommitJobs);
    for (const auto &entry : beforeJobs) {
        entry.jobWithState(true, d->extraState);
        if (!d->output)
            return false;
    }
    if (d->frameConfig && *d->frameConfig != d->currentConfig(d->frameConfig->viewport)) {
        // The state and its completion jobs belong to the replacement frame.
        // The caller drops this image and schedules a new render.
        qCDebug(lcWlOutputHelper) << "Replanning changed output configuration" << d->output->name();
        return false;
    }
    return true;
}

bool WOutputHelper::commitPrepared(wlr_buffer *expected, bool *accepted)
{
    W_D(WOutputHelper);
    if (accepted)
        *accepted = false;
    if (!d->output || (expected && d->state.buffer != expected))
        return false;

    wlr_output_state state = d->state;
    wlr_output_state_init(&d->state);

    bool mergeOk = true;
    if (Q_UNLIKELY(d->extraState)) {
        // Merge the externally staged state (mode/enabled/scale/transform/...)
        // with the frame that was just rendered instead of replacing it. The
        // old code dropped the buffer, so a mode change was committed without
        // a matching frame and the previous (wrongly sized) framebuffer stayed
        // on screen until the next commit.
        wlr_output_state stagedState;
        wlr_output_state_init(&stagedState);
        if (Q_LIKELY(wlr_output_state_copy(&stagedState, d->extraState.get()))) {
            const bool enabled = (stagedState.committed & WLR_OUTPUT_STATE_ENABLED)
                ? stagedState.enabled
                : d->qwoutput()->enabled;
            if (enabled) {
                if (state.committed & WLR_OUTPUT_STATE_BUFFER)
                    wlr_output_state_set_buffer(&stagedState, state.buffer);
                if (state.committed & WLR_OUTPUT_STATE_DAMAGE)
                    wlr_output_state_set_damage(&stagedState, &state.damage);
                if ((state.committed & WLR_OUTPUT_STATE_LAYERS) && state.layers_len > 0) {
                    wlr_output_state_set_layers(&stagedState, state.layers,
                                                state.layers_len);
                }
                if ((state.committed & WLR_OUTPUT_STATE_WAIT_TIMELINE)
                    && (stagedState.committed & WLR_OUTPUT_STATE_BUFFER)) {
                    wlr_output_state_set_wait_timeline(&stagedState,
                        state.wait_timeline, state.wait_point);
                }
            }
            wlr_output_state_finish(&state);
            state = stagedState;
        } else {
            wlr_output_state_finish(&stagedState);
            mergeOk = false;
        }
    }

    // Mode and enabled changes require a full modeset; the wlroots setters set
    // this flag already, but keep it explicit for callers that fill the state
    // directly. The kernel CRTC may also have been left on a different mode by
    // fbcon, so the flag is forced after a failed commit.
    if (state.committed & (WLR_OUTPUT_STATE_MODE | WLR_OUTPUT_STATE_ENABLED))
        state.allow_reconfiguration = true;
    if (Q_UNLIKELY(d->forceModeset))
        state.allow_reconfiguration = true;

    const bool modesetCommit = state.allow_reconfiguration;
    const bool enabledAfterCommit = (state.committed & WLR_OUTPUT_STATE_ENABLED)
        ? state.enabled
        : d->qwoutput()->enabled;

    const bool submitting = enabledAfterCommit && (state.committed & WLR_OUTPUT_STATE_BUFFER)
        && state.buffer == expected && expected;
    // A before-commit job may have changed the pending mode. Never attach
    // an image planned for a different framebuffer size.
    const bool sizeOk = !submitting || pendingSize() == QSize(expected->width, expected->height);
    if (modesetCommit || (state.committed & (WLR_OUTPUT_STATE_TRANSFORM | WLR_OUTPUT_STATE_SCALE)))
        state.committed &= ~WLR_OUTPUT_STATE_DAMAGE;
    const bool failCommit = submitting && (modesetCommit
        ? d->extraState && WSGBatchRenderer::failDamageStage("modeset")
        : WSGBatchRenderer::failDamageStage("commit"));
    const bool activePlanes = (state.committed & WLR_OUTPUT_STATE_LAYERS) && !d->layerBuffers.empty();
    // A native commit can synchronously stage another configuration. Only
    // answer the jobs for the state that actually went to the backend.
    ExtraState committedExtraState = std::move(d->extraState);
    QList<WOutputHelperPrivate::CommitJobEntry> afterJobs;
    afterJobs.swap(d->afterCommitJobs);
    const bool ok = mergeOk && sizeOk && !failCommit && wlr_output_commit_state(d->qwoutput(), &state);
    if (!d->output) {
        wlr_output_state_finish(&state);
        for (const auto &entry : afterJobs)
            entry.jobWithState(false, committedExtraState);
        return false;
    }
    // A successful test is not a guarantee: the backend can fail the real
    // commit, or accept the primary without every requested overlay. Never
    // retry the same plane assignment until a complete base has been shown.
    const bool layersOk = !activePlanes || (ok && std::all_of(
        state.layers, state.layers + state.layers_len,
        [](const auto &layer) { return !layer.buffer || layer.accepted; }));
    if (!layersOk)
        d->retryLayersInSoftware = true;
    else if (ok && (submitting || !enabledAfterCommit))
        d->retryLayersInSoftware = false;
    if (ok && (!enabledAfterCommit || (state.committed & WLR_OUTPUT_STATE_LAYERS)))
        d->layersActive = enabledAfterCommit && !d->layerBuffers.empty();
    if (accepted)
        *accepted = ok && layersOk && submitting;
    if (!ok) {
        qCCritical(lcWlOutputHelper, "commit failed on output %s", d->qwoutput()->name);
    } else if (!layersOk) {
        qCWarning(lcWlOutputHelper) << "Overlay rejected at commit, retrying in software on" << d->output->name();
    }
    wlr_output_state_finish(&state);

    if (ok) {
        d->forceModeset = false;
        if (modesetCommit && enabledAfterCommit) {
            if (!d->kernelModeMismatch()) {
                d->modeResyncPending = false;
            } else if (!d->modeResyncPending) {
                // The commit was accepted but the kernel CRTC still runs at a
                // different mode. Retry once with ALLOW_MODESET and the frame
                // that was just rendered; do not loop if the mode is refused.
                qCWarning(lcWlOutputHelper) << "Kernel CRTC mode of output" << d->output->name()
                                            << "does not match" << d->output->size()
                                            << "- retrying with a full modeset";
                d->modeResyncPending = true;
                d->forceModeset = true;
                wlr_output_schedule_frame(d->qwoutput());
            } else {
                qCCritical(lcWlOutputHelper) << "Kernel CRTC mode of output" << d->output->name()
                                             << "still does not match after a full modeset";
                d->modeResyncPending = false;
            }
        }
    } else if (!committedExtraState) {
        // A plain redraw after a VT switch can encounter the fbcon mode.
        // Resync the committed mode only. Rejected configurations are final.
        d->forceModeset = true;
        if (!d->modeResyncPending) {
            d->modeResyncPending = true;
            wlr_output_schedule_frame(d->qwoutput());
        }
    }

    for (const auto &entry : afterJobs) {
        entry.jobWithState(ok, committedExtraState);
    }
    return ok && layersOk;
}

void WOutputHelper::rejectPendingCommit()
{
    W_D(WOutputHelper);
    // No image reached commitPrepared(). Drop the staged geometry before
    // callbacks read back the mode, and leave any replacement jobs alone.
    ExtraState rejected = std::move(d->extraState);
    d->beforeCommitJobs.clear();
    QList<WOutputHelperPrivate::CommitJobEntry> jobs;
    jobs.swap(d->afterCommitJobs);
    for (const auto &entry : jobs)
        entry.jobWithState(false, rejected);
}

void WOutputHelper::scheduleCommitJob(CommitJobWithState job, CommitStage stage)
{
    W_D(WOutputHelper);
    WOutputHelperPrivate::CommitJobEntry entry;
    entry.jobWithState = job;

    if (stage == BeforeCommitStage) {
        d->beforeCommitJobs.append(entry);
    } else {
        d->afterCommitJobs.append(entry);
    }
}

bool WOutputHelper::setExtraState(ExtraState state)
{
    W_D(WOutputHelper);

    if (!state) {
        d->extraState.reset();
        return true;
    }
    if (!d->output)
        return false;

    // Only allow specific state flags for external configuration
    const uint32_t allowedFlags = WLR_OUTPUT_STATE_MODE |
                                  WLR_OUTPUT_STATE_SCALE |
                                  WLR_OUTPUT_STATE_TRANSFORM |
                                  WLR_OUTPUT_STATE_ENABLED |
                                  WLR_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED |
                                  WLR_OUTPUT_STATE_COLOR_TRANSFORM;

    if (state->committed & ~allowedFlags) {
        qCWarning(lcWlOutputHelper) << "WOutputHelper::setExtraState: contains unsupported flags:"
                   << Qt::hex << (state->committed & ~allowedFlags);
        return false;
    }

    if ((state->committed & allowedFlags) == 0) {
        qCWarning(lcWlOutputHelper) << "WOutputHelper::setExtraState: no valid state changes";
        return false;
    }

    d->extraState = state;
    return true;
}

WOutputHelper::ExtraState WOutputHelper::extraState() const
{
    W_DC(WOutputHelper);
    return d->extraState;
}

void WOutputHelper::forceModeset()
{
    W_D(WOutputHelper);
    d->forceModeset = true;
}

bool WOutputHelper::kernelModeOutOfSync() const
{
    W_DC(WOutputHelper);
    return d->kernelModeMismatch();
}

bool WOutputHelper::testCommit()
{
    W_D(WOutputHelper);
    return wlr_output_test_state(d->qwoutput(), &d->state);
}

bool WOutputHelper::testCommit(wlr_buffer *buffer, wlr_output_layer_state_array &layers,
                               wlr_drm_syncobj_timeline *probeTimeline, quint64 probePoint)
{
    W_D(WOutputHelper);
    // Deep-copy: a shallow assign would share gamma_lut / other heap fields
    // with d->state, and set_buffer() could unlock a buffer still owned by
    // the helper's pending state.
    wlr_output_state state;
    wlr_output_state_init(&state);
    if (!wlr_output_state_copy(&state, &d->state)) {
        wlr_output_state_finish(&state);
        return false;
    }

    if (buffer)
        wlr_output_state_set_buffer(&state, buffer);
    const auto count = layers.size();
    if (!layers.isEmpty()) {
        completeLayerState(d->qwoutput(), layers);
        wlr_output_state_set_layers(&state, layers.data(), layers.size());
    }
    // wlroots rejects a wait timeline on a state without a primary buffer.
    // Layer acceptance also runs before a state-only cursor frame has a
    // buffer; skip the probe then, because that frame cannot take the async
    // path anyway. When a buffer is present the probe still validates that
    // every accepted layer plane can take IN_FENCE_FD.
    if (probeTimeline && (state.committed & WLR_OUTPUT_STATE_BUFFER))
        wlr_output_state_set_wait_timeline(&state, probeTimeline, probePoint);

    bool ok = wlr_output_test_state(d->qwoutput(), &state);
    // finish() unlocks any buffer we attached above.
    wlr_output_state_finish(&state);
    layers.resize(count);
    return ok;
}

bool WOutputHelper::contentIsDirty() const
{
    W_DC(WOutputHelper);
    return d->contentIsDirty;
}

bool WOutputHelper::needsFrame() const
{
    W_DC(WOutputHelper);
    return d->output ? d->output->handle()->needs_frame : false;
}

bool WOutputHelper::framePending() const
{
    W_DC(WOutputHelper);
    return d->output ? d->output->handle()->frame_pending : false;
}

void WOutputHelper::invalidate()
{
    W_D(WOutputHelper);
    d->frameConfig.reset();
    if (d->output) {
        d->output->disconnect(this);
        d->output = nullptr;
        rejectPendingCommit();
    }
}

void WOutputHelper::resetState()
{
    W_D(WOutputHelper);
    d->frameConfig.reset();
    d->setContentIsDirty(false);

    // The layer array and its buffer locks are borrowed until state finish.
    wlr_output_state_finish(&d->state);
    wlr_output_state_init(&d->state);
    d->layersCache.clear();
    d->layerBuffers.clear();
}

void WOutputHelper::update()
{
    W_D(WOutputHelper);
    d->update();
}

void WOutputHelper::scheduleFrame()
{
    W_D(WOutputHelper);
    if (!d->output)
        return;
    wlr_output_schedule_frame(d->qwoutput());
}

bool WOutputHelper::willBeEnabled() const
{
    W_DC(WOutputHelper);
    // Check pending enabled state in priority order:
    // 1. extraState (external configuration from setExtraState)
    // 2. internal state (from setScale/setTransform)
    // 3. current state (from output->isEnabled())
    if (d->extraState && (d->extraState->committed & WLR_OUTPUT_STATE_ENABLED)) {
        return d->extraState->enabled;
    }
    if (d->state.committed & WLR_OUTPUT_STATE_ENABLED) {
        return d->state.enabled;
    }
    return d->output ? d->output->isEnabled() : false;
}

WAYLIB_SERVER_END_NAMESPACE

#include "moc_woutputhelper.cpp"
