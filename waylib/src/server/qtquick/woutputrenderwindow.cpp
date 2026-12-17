// Copyright (C) 2023-2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include "woutputrenderwindow.h"
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <utility>
#include "woutput.h"
#include "woutputhelper.h"
#include "wrenderhelper.h"
#include "wbackend.h"
#include "woutputviewport.h"
#include "woutputviewport_p.h"
#include "wqmlhelper_p.h"
#include "woutputlayer.h"
#include "wpresentation.h"
#include "wbufferrenderer_p.h"
#include "wquickcursor.h"
#include "wquicktextureproxy.h"
#include "wsgtextureprovider.h"
#include "wsurface.h"
#include "wpointer.h"
#include "wscoplistener.h"
#include "weventjunkman.h"
#include "winputdevice.h"
#include "wseat.h"
#include "wayliblogging.h"
#include "wsgcontext_p.h"
#include "wsgdamage_p.h"
#include "wtools.h"
#include "utils/private/wvulkantrace_p.h"

#include "platformplugin/qwlrootsintegration.h"
#include "platformplugin/qwlrootscreen.h"
#include "platformplugin/qwlrootswindow.h"
#include "platformplugin/types.h"

#include <wlr_all.h>

#include <QAnimationDriver>
#include <QOffscreenSurface>
#include <QElapsedTimer>
#include <QQuickGraphicsConfiguration>
#include <QQuickRenderControl>
#include <QOpenGLFunctions>
#include <QRunnable>
#include <QSet>
#include <QSharedPointer>
#include <QTimer>
#include <algorithm>
#include <memory>
#include <vector>
#include <cstring>

#include <private/qsgrenderer_p.h>
#include <private/qsgsoftwarerenderer_p.h>
#include <private/qquickanimatorcontroller_p.h>
#include "private/wprivateaccessor_p.h"
#include <private/qquickwindow_p.h>
#include <private/qquickrendercontrol_p.h>
#include <private/qquickwindow_p.h>
#include <private/qrhi_p.h>
#include <private/qsgrhisupport_p.h>
#include <private/qquicktranslate_p.h>
#include <private/qquickitem_p.h>
#include <private/qsgabstractrenderer_p.h>
#include <private/qsgrenderer_p.h>
#include <private/qpainter_p.h>
#include <private/qquickitem_p.h>
#include <private/qquickrectangle_p.h>

#include <drm_fourcc.h>
#include <limits>

#if QT_VERSION < QT_VERSION_CHECK(6, 12, 0)
#error "Waylib requires Qt 6.12 or newer"
#endif

using QQuickAnimCtrl_AnimRoots_t = QHash<QAbstractAnimationJob *, QSharedPointer<QAbstractAnimationJob>>;
W_DECLARE_PRIVATE_MEMBER(QQuickAnimCtrl_m_animationRoots_tag, QQuickAnimatorController, m_animationRoots, QQuickAnimCtrl_AnimRoots_t);

using QQuickAnimCtrl_RunningAnimators_t = QSet<QQuickAnimatorJob *>;
W_DECLARE_PRIVATE_MEMBER(QQuickAnimCtrl_m_runningAnimators_tag, QQuickAnimatorController, m_runningAnimators, QQuickAnimCtrl_RunningAnimators_t);

W_DECLARE_PRIVATE_MEMBER(QQuickAnimCtrl_m_window_tag, QQuickAnimatorController, m_window, QQuickWindow*);

WAYLIB_SERVER_BEGIN_NAMESPACE

// Call it before any wlroots render to clean up the GL state in Qt.
// If you don't do this, there will be tearing, flickering and other graphics problems
inline static void resetGlState()
{
#ifndef QT_NO_OPENGL
    // Clear OpenGL state for wlroots, the states is set by Qt, But it is will
    // effect to wlroots's gles renderer.
    if (WRenderHelper::getGraphicsApi() == QSGRendererInterface::OpenGL) {
        // If not reset, you will get a warning from Mesa(enable MESA_DEBUG):
        // Mesa: warning: Received negative int32 vertex buffer offset. (driver limitation)
        glBindBuffer(GL_ARRAY_BUFFER, GL_NONE);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, GL_NONE);
        glDisable(GL_DEPTH_TEST);
    }
#endif
}

class Q_DECL_HIDDEN BufferRendererProxy : public WQuickTextureProxy
{
public:
    BufferRendererProxy(QQuickItem *parent = nullptr)
        : WQuickTextureProxy(parent) {}

    inline WBufferRenderer *renderer() const {
        auto r = qobject_cast<WBufferRenderer*>(sourceItem());
        if (sourceItem())
            Q_ASSERT(r);
        return r;
    }

    void setRenderer(WBufferRenderer *renderer) {
        auto oldRenderer = this->renderer();
        if (oldRenderer == renderer)
            return;
        if (oldRenderer)
            oldRenderer->unlockCacheBuffer(this);
        if (renderer)
            renderer->lockCacheBuffer(this);
        setSourceItem(renderer);
    }

private:
    using WQuickTextureProxy::setSourceItem;
};

class OutputLayer;
class Q_DECL_HIDDEN OutputHelper : public WOutputHelper
{
    friend class WOutputRenderWindowPrivate;
public:
    struct Q_DECL_HIDDEN LayerData {
        LayerData(OutputLayer *l, wlr_output_layer *layer)
            : layer(l)
            , wlrLayer(layer)
            , contentsIsDirty(true)
            , invalidGeometryLogged(false)
        {

        }
        ~LayerData() {
            if (renderer) {
                QObject::disconnect(rendererConnection);
                renderer->deleteLater();
            }

            if (wlrLayer) {
                wlr_output_layer_destroy(wlrLayer);
                wlrLayer = nullptr;
            }
        }

        OutputLayer *layer;
        wlr_output_layer * wlrLayer;
        QPointer<WBufferRenderer> renderer;
        QMetaObject::Connection rendererConnection;

        bool readyForSampling() const {
            auto *provider = renderer->wTextureProvider();
            // Vulkan can retain the previous texture on an import failure.
            // It must match the image chosen for this layer, too.
            return provider && provider->texture() && provider->wlrBuffer() == renderer->lastBuffer();
        }

        // dirty state
        uint contentsIsDirty:1;
        // Set once a skipped frame reports its invalid geometry, so a client
        // that keeps an empty cursor surface cannot flood the log at frame rate.
        uint invalidGeometryLogged:1;
        // end

        QRectF mapRect;
        QRectF noClipMapRect;
        QRect mapToOutput;
        QSize pixelSize;
        QMatrix4x4 renderMatrix;
        qreal bufferDpr = 0;

        inline void clearCachedGeometry() {
            mapRect = QRectF();
            noClipMapRect = QRectF();
        }

        // for proxy
        LayerData *mapFromLayer = nullptr; // check mapFrom before use
        QPointer<OutputHelper> mapFrom;
        QPointer<QQuickItem> mapTo;
    };

    OutputHelper(WOutputViewport *output, WOutputRenderWindow *parent, bool contentIsDirty)
        : WOutputHelper(output->output(), contentIsDirty, parent)
        , m_output(output)
    {

    }

    ~OutputHelper()
    {
        if (!m_layerProxys.isEmpty() || m_output || m_output2 || m_layerPorxyContainer
                || m_cursorRenderer || m_cursorLayerProxy)
            qFatal("Before destroying OutputHelper, ensure call invalidate method.");
    }

    inline void init() {
        // TODO: pre update scale after WOutputHelper::setScale
        QObject::connect(outputViewport()->output(), &WOutput::scaleChanged, this, &OutputHelper::updateSceneDPR);
        QObject::connect(outputViewport()->output(), &WOutput::enabledChanged, this, &OutputHelper::updateSceneDPR);
        QObject::connect(outputViewport(), &WOutputViewport::devicePixelRatioChanged, this, [this] {
            // The plane's allocation can stay the same while the rasterized
            // cursor changes size. Do not reuse it even for a direct move.
            m_cursorDirty = true;
            update();
        });
        m_present.init(&output()->events.present, this, &OutputHelper::present);
        m_destroy.init(&output()->events.destroy, this, &OutputHelper::discardFeedback);
        if (WSGBatchRenderer::damageMode() != WSGBatchRenderer::DamageMode::Off
            && WRenderHelper::getGraphicsApi() != QSGRendererInterface::Software)
            m_damage.init(&output()->events.damage, this, &OutputHelper::outputDamaged);
    }

    void outputDamaged(wlr_output_event_damage *event)
    {
        // Already buffer-local, independent of the scene's DPR/transform.
        // Hardware cursor moves only request a state commit, not this event.
        if (event->damage && pixman_region32_not_empty(event->damage)) {
            if (pixman_region32_n_rects(event->damage) > WSGBatchRenderer::DamageHistory::MaxRects)
                bufferRenderer()->addOutputDamage(QRect(QPoint(), pendingSize()));
            else
                bufferRenderer()->addOutputDamage(WTools::fromPixmanRegion(event->damage));
            if (!renderWindow()->inRendering()) {
                update();
            } else if (!std::exchange(m_damageDeferred, true)) {
                // commit clears needs_frame, then resetState clears the
                // dirty bit. Re-arm after both unless a primary pass in
                // this frame already picked up the new damage.
                connect(renderWindow(), &WOutputRenderWindow::renderEnd, this, [this] {
                    if (std::exchange(m_damageDeferred, false))
                        update();
                }, Qt::SingleShotConnection);
            }
        }
    }

    void discardFeedback()
    {
        m_present.disconnect();
        m_destroy.disconnect();
        m_damage.disconnect();
        m_feedback.clear();
    }

    void present(wlr_output_event_present *event)
    {
        auto feedback = m_feedback.take(event->commit_seq);
        qCDebug(lcWlPresentation) << "Output presentation" << output()->name << event->commit_seq
                                  << event->presented << feedback.size();
        if (!event->presented || feedback.isEmpty())
            return;

        wlr_presentation_event presented;
        wlr_presentation_event_from_output(&presented, event);
        presented.flags &= ~WLR_OUTPUT_PRESENT_ZERO_COPY;
        for (const auto &item : std::as_const(feedback)) {
            if (wl_list_empty(&item->resources))
                continue;
            auto result = presented;
            auto *resource = wl_resource_from_link(item->resources.next);
            if (wl_resource_get_version(resource) == 1
                && event->output->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED)
                result.refresh = 0;
            wlr_presentation_feedback_send_presented(item.get(), &result);
        }
    }

    inline wlr_output *output() const {
        return outputViewport()->output()->handle();
    }

    inline WOutputRenderWindow *renderWindow() const {
        return static_cast<WOutputRenderWindow*>(parent());
    }
    inline WOutputRenderWindowPrivate *renderWindowD() const;

    inline WOutputViewport *outputViewport() const {
        return m_output;
    }

    inline WBufferRenderer *bufferRenderer() const {
        return WOutputViewportPrivate::get(m_output)->bufferRenderer;
    }

    inline WBufferRenderer *bufferRenderer2() const {
        Q_ASSERT(m_output2);
        return WOutputViewportPrivate::get(m_output2)->bufferRenderer;
    }

    inline const QList<LayerData*> &layers() const {
        return m_layers;
    }

    inline void invalidate() {
        clearRetry();
        discardFeedback();
        clearHardwareCursor();
        m_output->disconnect(this);
        WOutputHelper::invalidate();
        m_output = nullptr;
        cleanLayerCompositor();
        cleanCursorRender();
        qDeleteAll(m_layers);
        m_layers.clear();
    }

    inline qreal devicePixelRatio() const {
        return m_output->devicePixelRatio();
    }

    void updateSceneDPR();

    int indexOfLayer(OutputLayer *layer) const;
    LayerData *getLayer(OutputLayer *layer) const;
    bool attachLayer(OutputLayer *layer);
    void detachLayer(OutputLayer *layer);
    void layerPlanChanged();
    void sortLayers();
    void cleanLayerCompositor();
    void cleanCursorRender();

    inline wlr_buffer *beginRender(WBufferRenderer *renderer,
                                 const QSize &pixelSize, uint32_t format,
                                 WBufferRenderer::RenderFlags flags,
                                 WGlobal::ColorLoadPolicy mode = WGlobal::ColorLoadPolicy::DontCare);
    inline bool render(WBufferRenderer *renderer, int sourceIndex, const QMatrix4x4 &renderMatrix,
                       const QRectF &sourceRect, const QRectF &viewportRect,
                       std::optional<bool> preserveColorContents = std::nullopt);

    static bool visualizeLayers() {
        static bool on = qEnvironmentVariableIsSet("WAYLIB_VISUALIZE_LAYERS");
        return on;
    }

    wlr_buffer *renderLayer(LayerData *layer, bool *needsEndBuffer, bool *failed);
    WBufferRenderer *afterRender();
    WBufferRenderer *compositeLayers(const QList<LayerData*> layers, bool forceShadowRenderer);
    bool needsPrimary() const
    {
        // Capture needs a buffer even on a static scene. A cursor lock can
        // also change independently of both QML and the attach-render lock.
        return contentIsDirty() || hasExtraState() || output()->attach_render_locks > 0
            || retryingLayersInSoftware() || m_retryLayerComposite
            || (!m_layers.isEmpty() && m_softwareCursorLocked != (output()->software_cursor_locks > 0));
    }
    bool prepareFrameCommit();
    bool commit(WBufferRenderer *buffer);
    bool dependencyBlocked = false;
    WBufferRenderer *abortComposite(WBufferRenderer *renderer);
    void clearRetry()
    {
        retryTimer.stop();
        retryState.reset();
        retryCount = 0;
    }
    void retryRender()
    {
        if (retryState != extraState()) {
            clearRetry();
            retryState = extraState();
        }
        if (retryTimer.isActive())
            return;
        // Never leave an unpaced path from the animation driver back into
        // wl_event_loop_dispatch_idle. Only retry local redraws and replans.
        if (retryCount < 3)
            retryTimer.start(8 << retryCount++);
        else if (retryState)
            renderFailed();
        else
            retryTimer.start(retryCooldownMs);
    }
    void renderFailed()
    {
        if (!hasExtraState()) {
            retryRender();
            return;
        }
        // The requested mode has no complete image. Finish the GPU pass
        // before restoring the committed geometry. Never resubmit this mode.
        clearRetry();
        connect(renderWindow(), &WOutputRenderWindow::renderEnd, this, [this, failed = extraState()] {
            if (m_output && extraState() == failed) {
                invalidateContents();
                rejectPendingCommit();
                update();
            }
        }, Qt::SingleShotConnection);
    }
    void retryTimeout()
    {
        if (!m_output || !WOutputHelper::output())
            return;
        if (retryState != extraState()) {
            clearRetry();
            return;
        }
        if (retryTimer.interval() == retryCooldownMs && !contentIsDirty())
            return;
        // wlroots never emits a frame event for a disabled output.
        if (!output()->enabled && hasExtraState())
            renderWindow()->render(m_output, true);
        else
            update();
    }
    bool waitingForRetry() const { return retryTimer.isActive() && retryState == extraState(); }
    bool frameCurrent() const { return m_output && !m_frameRevoked; }
    void invalidateContents()
    {
        // A recorded image may still be locked by the GPU frame or output
        // state. Revoke it now, but let the normal finish path release it.
        m_frameRevoked = true;
        m_lastCommitBuffer = nullptr;
        bufferRenderer()->invalidateOutput();
        if (m_output2)
            bufferRenderer2()->invalidateOutput();
        for (auto *layer : std::as_const(m_layers))
            layer->contentsIsDirty = true;
        // Invalidating a failed producer also drops the mirrors that sampled
        // it. That does not make the rejected cursor image worth trying again.
        // Its own scene, scale and hotspot changes still mark it dirty.
        if (!m_hardwareCursorCommitBroken)
            m_cursorDirty = true;
    }
    bool tryToHardwareCursor(LayerData *layer);
    void clearHardwareCursor();
    bool moveHardwareCursorForPosition(WQuickCursor *cursorItem);
    void deferHardwareCursorCommit(wlr_buffer *buffer, const QPoint &hotSpot);
    void flushPendingHardwareCursor();
    void cancelPendingHardwareCursor();
    // A cursor-plane move only updates the backend's cursor position.  DRM
    // programs the cursor plane during the next output commit, so the move has
    // to force a state-only commit even when no scene content was rendered.
    bool hasPendingHardwareCursorCommit() const {
        return m_hardwareCursorCommitPending;
    }
    void clearPendingHardwareCursorCommit() {
        m_hardwareCursorCommitPending = false;
    }
    bool cursorContentChangedThisFrame() const {
        return m_cursorContentChangedThisFrame;
    }
    bool cursorInFenceSupported() {
        if (!m_cursorInFenceKnown) {
            m_cursorInFenceSupported = wlr_output_cursor_in_fence_supported(output());
            if (m_cursorInFenceSupported)
                m_cursorInFenceKnown = true;
        }
        return m_cursorInFenceSupported;
    }
    void beginOutputFrame() {
        m_frameRevoked = false;
        m_cursorContentChangedThisFrame = false;
    }

private:
    WOutputViewport *m_output = nullptr;
    QList<LayerData*> m_layers;
    QPointer<WBufferRenderer> m_lastCommitBuffer;
    bool m_frameRevoked = false;
    bool m_damageDeferred = false;
    bool m_retryLayerComposite = false;
    static constexpr int retryCooldownMs = 500;
    QTimer retryTimer;
    ExtraState retryState = nullptr;
    int retryCount = 0;
    WScopedListener m_present, m_destroy, m_damage;
    QHash<quint32, QVector<std::shared_ptr<wlr_presentation_feedback>>> m_feedback;
    // only for render cursor
    QPointer<WBufferRenderer> m_cursorRenderer;
    BufferRendererProxy *m_cursorLayerProxy = nullptr;
    bool m_cursorDirty = false;
    // A native-sized GLES cursor can be installed directly, without either
    // a proxy or a cursor renderer. Track the owning layer independently.
    LayerData *m_hardwareCursorLayer = nullptr;
    bool m_softwareCursorLocked = false;
    QPointer<QQuickItem> m_cursorSourceItem;
    // Vulkan only: the cursor buffer rendered into the current frame's command
    // buffer. set_cursor() must wait until that command buffer has been
    // submitted and completed, or the cursor plane can scan out content that
    // the GPU has not rendered yet.
    wlr_buffer *m_pendingCursorBuffer = nullptr;
    QPoint m_pendingCursorHotSpot;
    // Set when a deferred set_cursor() failed, so later frames keep the cursor
    // on the software canvas path until the cursor content is re-rendered.
    // Retrying the same buffer every frame would otherwise busy-loop the
    // compositor's render loop.
    bool m_hardwareCursorCommitBroken = false;
    // Set by a cursor-plane move/commit and cleared once the next output
    // commit has applied it.  This keeps the cursor smooth without forcing a
    // full scene render for every pointer event.
    bool m_hardwareCursorCommitPending = false;
    // True when this frame rendered a new Vulkan cursor buffer. Cursor moves
    // reuse the previous buffer and don't set this.
    bool m_cursorContentChangedThisFrame = false;
    // Cached cursor-plane IN_FENCE_FD capability. Re-query until the CRTC is
    // allocated and the capability becomes true; then it is stable.
    bool m_cursorInFenceSupported = false;
    bool m_cursorInFenceKnown = false;

    // for compositeLayers
    QPointer<WOutputViewport> m_output2;
    QPointer<QQuickItem> m_layerPorxyContainer;
    QList<QPointer<BufferRendererProxy>> m_layerProxys;
};

class Q_DECL_HIDDEN OutputLayer
{
    friend class OutputHelper;
public:
    OutputLayer(WOutputLayer *layer)
        : layer(layer) {}

    inline QList<WOutputViewport*> &outputs() {
        return m_outputs;
    }
    inline void beforeRender(WOutputRenderWindow *window) {
        setEnabled(!window->disableLayers() || layer->force());
        state = Normal;
    }
    inline void setEnabled(bool enable) {
        if (enabled == enable)
            return;
        enabled = enable;
        layer->setAccepted(enabled);
    }
    inline bool isEnabled() const {
        return enabled && layer->parent()->isVisible();
    }
    inline bool tryAccept() const {
        return state != Rejected;
    }
    inline void setInHardware(WOutputViewport *output, bool isHardware) {
        if (layer->setInHardware(output, isHardware))
            WOutputViewportPrivate::get(output)->notifyHardwareLayersChanged();
    }
    inline bool accept(WOutputViewport *output, bool isHardware) {
        if (state == Rejected)
            return false;
        state = Accepted;
        if (!layer->isAccepted()) {
            layer->setAccepted(true);
            qCInfo(lcWlRenderer) << "Layer" << layer->parent() << "is accepted("
                                << (isHardware ? "hardware" : "software") << ") on"
                                << output;
        }

        setInHardware(output, isHardware);
        return true;
    }
    inline bool tryReject() const {
        return state != Accepted;
    }
    inline bool reject(WOutputViewport *output) {
        if (state == Accepted)
            return false;
        state = Rejected;
        if (layer->isAccepted()) {
            layer->setAccepted(false);
            qCInfo(lcWlRenderer) << "Layer" << layer->parent() << "is rejected on" << output;
        }

        setInHardware(output, false);
        return true;
    }
    inline void reset() {
        layer->setAccepted(true);
    }
    inline bool needsComposite() const {
        if (state != Normal)
            Q_ASSERT(layer->isAccepted() == (state == Accepted));
        if (!enabled)
            Q_ASSERT(layer->isAccepted());
        return layer->isAccepted();
    }
    inline bool forceLayer() const {
        return layer->force();
    }
    inline bool keepLayer() const {
        return layer->keepLayer();
    }

private:
    friend class WOutputRenderWindow;
    friend class WOutputRenderWindowPrivate;
    WOutputLayer *layer;
    bool enabled = true;

    enum State {
        Normal,
        Accepted,
        Rejected,
    };

    State state = Normal;

    QList<WOutputViewport*> m_outputs;
};

class Q_DECL_HIDDEN RenderControl : public QQuickRenderControl
{
public:
    RenderControl() = default;

    QRhi::FrameOpResult beginFrameChecked()
    {
        if (WSGBatchRenderer::failDamageStage("begin"))
            return QRhi::FrameOpError;
        QQuickRenderControl::beginFrame();

        auto *d = QQuickRenderControlPrivate::get(this);
        switch (d->frameStatus) {
        case QQuickRenderControlPrivate::RecordingFrame:
            if (d->rhi->backend() == QRhi::Vulkan) {
                WRenderHelper::beginVulkanFrame(d->rhi);
                WRenderHelper::beginVulkanFrameFence(d->rhi);
            }
            return QRhi::FrameOpSuccess;
        case QQuickRenderControlPrivate::DeviceLostInBeginFrame:
            return QRhi::FrameOpDeviceLost;
        case QQuickRenderControlPrivate::ErrorInBeginFrame:
            return d->rhi && d->rhi->isDeviceLost()
                ? QRhi::FrameOpDeviceLost
                : QRhi::FrameOpError;
        case QQuickRenderControlPrivate::NotRecordingFrame:
            break;
        }
        return QRhi::FrameOpError;
    }

    QRhi::FrameOpResult endFrameChecked()
    {
        auto *d = QQuickRenderControlPrivate::get(this);
        if (!d->rhi
            || !d->window
            || d->frameStatus != QQuickRenderControlPrivate::RecordingFrame
            || !d->rhi->isRecordingFrame()) {
            return d->rhi && d->rhi->isDeviceLost()
                ? QRhi::FrameOpDeviceLost
                : QRhi::FrameOpError;
        }

        const bool vulkan = d->rhi->backend() == QRhi::Vulkan;
        const bool fencePrepared = vulkan && WRenderHelper::prepareVulkanFrameFenceSubmit(d->rhi);
        const auto result = d->rhi->endOffscreenFrame();
        // Record the slot that was submitted. endOffscreenFrame() already
        // advanced currentFrameSlot, so the slot saved by beginVulkanFrame()
        // is the one to retire against.
        if (vulkan)
            WRenderHelper::endVulkanFrame(d->rhi);
        if (fencePrepared && result == QRhi::FrameOpSuccess)
            WRenderHelper::importVulkanFrameFence(d->rhi);
        // Match QQuickRenderControl::endFrame(), while retaining the QRhi
        // submission result which the public void API discards.
        d->frameStatus = QQuickRenderControlPrivate::NotRecordingFrame;
        Q_EMIT d->window->afterFrameEnd();
        return result;
    }

    QWindow *renderWindow(QPoint *) override {
        return m_renderWindow;
    }

    QWindow *m_renderWindow = nullptr;
};

class Q_DECL_HIDDEN WOutputRenderWindowPrivate : public QQuickWindowPrivate
{
public:
    WOutputRenderWindowPrivate(WOutputRenderWindow *)
        : QQuickWindowPrivate()
        , listenerOwner(std::make_unique<WListenerOwner>())
    {
        // QML animations are otherwise advanced by Qt's fixed-interval
        // QUnifiedTimer, which is decoupled from output frames. Advancing them
        // from doRender() ties every animation to the rendered frame instead.
        animationDriver.reset(new QAnimationDriver());
        // The driver replaces Qt's fixed-interval timer, so the frame it is
        // advanced on has to be requested here as well: an animation that
        // starts while nothing repaints the scene (e.g. started by a timer or
        // by a state change that has not changed any visible property yet)
        // would otherwise never get a frame and stay frozen forever.
        QObject::connect(animationDriver.data(), &QAnimationDriver::started,
                         animationDriver.data(), [this] {
            scheduleDoRender();
        });
        animationDriver->install();
    }
    ~WOutputRenderWindowPrivate() {
        animationDriver->uninstall();
        qDeleteAll(layers);
    }

    static inline WOutputRenderWindowPrivate *get(WOutputRenderWindow *qq) {
        return qq->d_func();
    }

    int indexOfOutputHelper(const WOutputViewport *output) const;
    inline OutputHelper *getOutputHelper(const WOutputViewport *output) const {
        int index = indexOfOutputHelper(output);
        if (index < 0)
            return nullptr;
        return outputs.at(index);
    }

    int indexOfOutputLayer(const WOutputLayer *layer) const;
    inline OutputLayer *getOutputLayer(WOutputLayer *layer) const {
        int index = indexOfOutputLayer(layer);
        if (index < 0)
            return nullptr;
        return layers.at(index);
    }
    inline OutputLayer *ensureOutputLayer(WOutputLayer *layer) {
        if (auto l = getOutputLayer(layer))
            return l;
        layers.append(new OutputLayer(layer));
        return layers.last();
    }
    inline bool containsOutput(WOutput *o) const {
        for (auto output : std::as_const(outputs)) {
            if (output->outputViewport()->output() == o)
                return true;
        }
        return false;
    }

    inline RenderControl *rc() const {
        return static_cast<RenderControl*>(q_func()->renderControl());
    }

    inline bool isInitialized() const {
        return rc()->m_renderWindow;
    }

    inline void setSceneDevicePixelRatio(qreal ratio) {
        static_cast<QWlrootsRenderWindow*>(platformWindow)->setDevicePixelRatio(ratio);
    }

    QSGRendererInterface::GraphicsApi graphicsApi() const;
    void init();
    void init(OutputHelper *helper);
    bool initRCWithRhi();
    void updateSceneDPR();
    void sortOutputs();
    bool sourcesReady(const OutputHelper *helper) const;
    void invalidateMirrors(OutputHelper *source);
    void retryFailedFrame(const QList<OutputHelper *> &candidates, wlr_output *requested);

    // A commit job can synchronously detach another viewport. Its helper is
    // deleteLater'd by detach(), but the viewport owns the renderer directly.
    using OutputFrames = QVector<std::pair<OutputHelper *, QPointer<WBufferRenderer>>>;
    OutputFrames
    doRenderOutputs(wlr_output *needsFrameOutput, const QList<OutputHelper *> &outputs,
                    bool forceRender);
    void finishRenderOutput(OutputHelper *helper, WBufferRenderer *renderer, OutputFrames &needsCommit);
    void doRenderVulkanFrame(wlr_output *needsFrameOutput, const QList<OutputHelper *> &outputs,
                             bool forceRender, bool doCommit);
    bool releaseRenderBuffer(WBufferRenderer *renderer, const char *purpose);
    bool releaseRenderBuffers(OutputFrames &needsCommit);
    void cleanupRetiredRenderResources(bool force);
    bool prepareTextureSamplingForRenderPass(wlr_buffer *currentBuffer,
                                             const QVector<WSGTextureProvider *> &activeProviders,
                                             const char *purpose,
                                             int sourceIndex,
                                             QVector<wlr_texture *> *preparedTextures);
    bool prepareTextureForCurrentRenderPass(wlr_texture *texture,
                                            wlr_buffer *sampledBuffer,
                                            const char *purpose);
    bool finishTextureSamplingForRenderPass(const QVector<wlr_texture *> &preparedTextures,
                                            const char *purpose,
                                            int sourceIndex);
    void setCurrentPresentationOutput(WOutput *output);
    void markSurfaceTexturedForPresentation(WSurface *surface);
    QVector<std::shared_ptr<wlr_presentation_feedback>> takePresentationFeedback(WOutput *output);
    void clearPresentationFeedbackForOutput(WOutput *output);
    void clearPresentationFeedback();
    inline void failCurrentFrame()
    {
        frameFailed = true;
    }
    inline void failCurrentFrameFatally(const QString &message)
    {
        frameFailed = true;
        if (fatalRenderError.isEmpty())
            fatalRenderError = message;
    }
    void doRender(wlr_output *needsFrameOutput, QList<OutputHelper*> outputs,
                  bool forceRender, bool doCommit);

    inline void pushRenderer(WBufferRenderer *renderer) {
        rendererList.push(renderer);
    }

    inline void scheduleDoRender() {
        if (!isInitialized())
            return; // Not initialized

        if (inRendering)
            return;

        for (auto o : std::as_const(outputs)) {
            wlr_output_schedule_frame(o->output());
        }
    }

    Q_DECLARE_PUBLIC(WOutputRenderWindow)

    bool componentCompleted = true;
    bool inRendering = false;
    bool renderEnabled = true;
    bool frameFailed = false;
    bool captureNeedsCompletion = false;
    QString fatalRenderError;
    // Vulkan scanout fence state. Candidate is validated on the first frame
    // that attaches a primary buffer; failures latch to Disabled.
    enum class AsyncCommitState {
        Disabled,
        Candidate,
        Enabled,
    };
    AsyncCommitState asyncCommitState = AsyncCommitState::Disabled;
    // Consecutive QRhi beginOffscreenFrame failures without a completed frame.
    // A single Error (not device-lost) failure only skips the frame; repeated
    // failures freeze resource retirement forever, so escalate to fatal.
    int consecutiveBeginFrameFailures = 0;
    static constexpr int FatalBeginFrameFailureThreshold = 3;
    bool textureSyncQueueValidated = false;
    bool textureSyncBatchDisabled = false;

    WPointer<wlr_renderer> m_renderer;
    WPointer<wlr_allocator> m_allocator;
    QPointer<WPresentation> m_presentation;
    QPointer<WOutput> m_currentPresentationOutput;
    QHash<WOutput *, QVector<QPointer<WSurface>>> m_pendingPresentationSurfaces;

    QList<OutputHelper*> outputs;
    QList<OutputLayer*> layers;
    bool disableLayers = false;

    QOpenGLContext *glContext = nullptr;
#ifdef ENABLE_VULKAN_RENDER
    QScopedPointer<QVulkanInstance> vkInstance;
#endif

    QStack<WBufferRenderer*> rendererList;
    QVector<wlr_texture *> *m_currentPreparedTextures = nullptr;
    QSet<wlr_texture *> m_currentPreparedTextureSet;

    QScopedPointer<QAnimationDriver> animationDriver;

    // Owner token for per-output frame/needs_frame listeners registered on
    // WOutput via WObject::listeners(). ~WListenerOwner/teardown() detaches
    // them; reset early from ~WOutputRenderWindow.
    std::unique_ptr<WListenerOwner> listenerOwner;
};

WOutputRenderWindowPrivate *OutputHelper::renderWindowD() const
{
    return WOutputRenderWindowPrivate::get(renderWindow());
}

void OutputHelper::updateSceneDPR()
{
    WOutputRenderWindowPrivate::get(renderWindow())->updateSceneDPR();
}

int OutputHelper::indexOfLayer(OutputLayer *layer) const
{
    for (int i = 0; i < m_layers.count(); ++i)
        if (m_layers.at(i)->layer == layer)
            return i;

    return -1;
}

OutputHelper::LayerData *OutputHelper::getLayer(OutputLayer *layer) const
{
    const auto index = indexOfLayer(layer);
    if (index < 0)
        return nullptr;
    return m_layers.at(index);
}

bool OutputHelper::attachLayer(OutputLayer *layer)
{
    Q_ASSERT(indexOfLayer(layer) < 0);
    // wlr_output will destory this layer on wlr_output destroy
    auto qwlayer = wlr_output_layer_create(output());
    if (!qwlayer)
        return false;

    m_layers.append(new LayerData(layer, qwlayer));
    // A QML layer may be registered before its viewport has an output.
    // Connect at actual attachment, including the delayed init() path.
    connect(layer->layer, &WOutputLayer::zChanged, this, &OutputHelper::sortLayers);
    connect(layer->layer, &WOutputLayer::flagsChanged, this, &OutputHelper::layerPlanChanged);
    connect(layer->layer, &WOutputLayer::colorLoadPolicyChanged, this, &OutputHelper::layerPlanChanged);
    connect(layer->layer, &WOutputLayer::cursorHotSpotChanged, this, &OutputHelper::layerPlanChanged);
    connect(layer->layer, &WOutputLayer::zChanged, this, &OutputHelper::layerPlanChanged);
    connect(layer->layer, &WOutputLayer::forceChanged, this, &OutputHelper::layerPlanChanged);
    connect(layer->layer, &WOutputLayer::keepLayerChanged, this, &OutputHelper::layerPlanChanged);
    sortLayers();
    layerPlanChanged();

    return true;
}

void OutputHelper::detachLayer(OutputLayer *layer)
{
    int index = indexOfLayer(layer);
    Q_ASSERT(index >= 0);
    auto l = m_layers.takeAt(index);

    // The cursor render resources reference either the layer's rendered buffer
    // (GLES2 proxy path) or the cursor QML item directly (Vulkan path). Clear
    // the hardware cursor and drop them when that source layer goes away so we
    // never keep a dangling source.
    bool isCursorSource = m_cursorLayerProxy && m_cursorLayerProxy->sourceItem() == l->renderer;
    isCursorSource |= m_cursorRenderer && m_cursorSourceItem
        && m_cursorSourceItem == l->layer->layer->parent();
    if (l == m_hardwareCursorLayer)
        clearHardwareCursor();
    if (isCursorSource)
        cleanCursorRender();

    delete l;
    layerPlanChanged();
}

void OutputHelper::layerPlanChanged()
{
    if (!m_output)
        return;
    // A late detach destroys the wlr_output_layer borrowed by the pending
    // state. A software plane is already baked into the primary or shadow.
    if (hasHardwareLayers() || bufferRenderer()->currentBuffer()
        || (m_output2 && bufferRenderer2()->currentBuffer()) || hasPendingHardwareCursorCommit())
        invalidateContents();
    else if (auto *changed = qobject_cast<WOutputLayer *>(sender())) {
        // Format/load/placement changes need not dirty the QSG subtree.
        for (auto *data : std::as_const(m_layers)) {
            if (data->layer->layer == changed) {
                data->contentsIsDirty = true;
                if (changed->flags() & WOutputLayer::Cursor)
                    m_cursorDirty = true;
            }
        }
    }
    update();
}

void OutputHelper::sortLayers()
{
    if (m_layers.size() < 2)
        return;

    std::sort(m_layers.begin(), m_layers.end(),
              [] (const LayerData *l1,
                  const LayerData *l2) {
        return l2->layer->layer->z() > l1->layer->layer->z();
    });
}

void OutputHelper::cleanLayerCompositor()
{
    QList<QPointer<BufferRendererProxy>> tmpList;
    tmpList.swap(m_layerProxys);

    for (auto proxy : std::as_const(tmpList)) {
        if (!proxy)
            continue;

        proxy->setRenderer(nullptr);
    }

    if (m_output2) {
        m_output2->deleteLater();
        m_output2 = nullptr;
    }

    if (m_output) {
        auto d = WOutputViewportPrivate::get(m_output);
        if (!d->inDestructor)
            d->setExtraRenderSource(nullptr);
    }

    if (m_layerPorxyContainer) {
        m_layerPorxyContainer->deleteLater();
        m_layerPorxyContainer = nullptr;
    }
}

void OutputHelper::cleanCursorRender()
{
    // A pending commit holds a buffer lock and belongs to the cursor content
    // being torn down here; never leave it for a frame that will not happen.
    cancelPendingHardwareCursor();
    m_cursorSourceItem = nullptr;
    if (m_cursorRenderer) {
        m_cursorRenderer->deleteLater();
        m_cursorRenderer = nullptr;
        m_cursorLayerProxy = nullptr;
    }
}

wlr_buffer *OutputHelper::beginRender(WBufferRenderer *renderer,
                                    const QSize &pixelSize, uint32_t format,
                                    WBufferRenderer::RenderFlags flags,
                                    WGlobal::ColorLoadPolicy mode)
{
    if (renderer == bufferRenderer()) {
        m_damageDeferred = false;
        snapshotFrameConfig(outputViewport());
    }
    if (WSGBatchRenderer::damageMode() != WSGBatchRenderer::DamageMode::Off) {
        // Plane assignment happens after this pass. An uncertain overlay
        // must never be blended on top of its own old pixels.
        const bool softwareCursor = output()->software_cursor_locks > 0;
        const bool layer = std::any_of(m_layers.cbegin(), m_layers.cend(), [softwareCursor](const LayerData *data) {
            return data->layer->isEnabled() && data->layer->needsComposite()
                && (softwareCursor || data->mapFromLayer || !(data->layer->layer->flags() & WOutputLayer::Cursor));
        });
        const auto api = WRenderHelper::getGraphicsApi(renderWindowD()->rc());
        const bool supportsDamage = api == QSGRendererInterface::OpenGL
            || api == QSGRendererInterface::Vulkan;
        if (renderer == bufferRenderer() && renderer->sourceCount() == 1
            && mode == WGlobal::ColorLoadPolicy::DontCare && !hasExtraState()
            && !outputViewport()->offscreen()
            && supportsDamage
            && !layer && !m_output2 && !m_retryLayerComposite && !retryingLayersInSoftware()) {
            flags |= WBufferRenderer::TrackDamage;
        } else {
            qCDebug(lcWlBufferRenderer) << "Damage bypass" << output()->name
                << "sources" << renderer->sourceCount() << "load" << int(mode)
                << "staged" << hasExtraState() << "layer" << layer;
        }
    }
    if (renderer == bufferRenderer())
        m_retryLayerComposite = false;
    return renderer->beginRender(pixelSize, devicePixelRatio(), format, flags, mode,
                                 renderer == bufferRenderer() ? extraState().get() : nullptr);
}

bool OutputHelper::render(WBufferRenderer *renderer, int sourceIndex, const QMatrix4x4 &renderMatrix,
                          const QRectF &sourceRect, const QRectF &targetRect,
                          std::optional<bool> preserveColorContents)
{
    auto *windowPrivate = renderWindowD();
    const bool trackPresentation = WRenderHelper::getGraphicsApi(windowPrivate->rc())
        == QSGRendererInterface::Vulkan;
    auto *presentationOutput = m_output ? m_output->output() : nullptr;
    if (trackPresentation)
        windowPrivate->setCurrentPresentationOutput(presentationOutput);
    windowPrivate->pushRenderer(renderer);
    const bool ok = renderer->render(sourceIndex, renderMatrix, sourceRect, targetRect,
                                     preserveColorContents);
    if (trackPresentation)
        windowPrivate->setCurrentPresentationOutput(nullptr);
    if (trackPresentation && !ok) {
        qCWarning(lcWlBufferRenderer) << "WBufferRenderer render pass failed"
                                      << "renderer" << renderer
                                      << "sourceIndex" << sourceIndex
                                      << "currentBuffer" << renderer->currentBuffer()
                                      << "lastBuffer" << renderer->lastBuffer();
        windowPrivate->clearPresentationFeedbackForOutput(presentationOutput);
    }
    return ok;
}

static QQuickItem *createVisualRectangle(QQuickItem *target, const QColor &color) {
    auto rectangle = new QQuickRectangle(target);
    rectangle->border()->setColor(color);
    rectangle->border()->setWidth(1);
    rectangle->setColor(Qt::transparent);
    QQuickItemPrivate::get(rectangle)->anchors()->setFill(target);

    return rectangle;
}

wlr_buffer *OutputHelper::renderLayer(LayerData *layer, bool *needsEndBuffer, bool *failed)
{
    auto source = layer->layer->layer->parent();
    if (!source->parentItem() || source->window() != renderWindow()) {
        layer->clearCachedGeometry();
        return nullptr;
    }

    // A frame event renders only its own output, so the source layer may not
    // have rendered after its source shrank to zero. Skip it and drop the
    // cached geometry, which a mirror layer mapping from it would read.
    if (source->size().isEmpty()) {
        layer->clearCachedGeometry();
        return nullptr;
    }

    if (!layer->renderer) {
        // A mirror creates its own renderer after the source plane has
        // already drawn. Adding a child to that source dirties its cursor
        // renderer and defeats state-only moves on the producing output.
        layer->renderer = new WBufferRenderer(m_output);
        if (visualizeLayers())
            layer->renderer->setClearColor(Qt::yellow);

        QList<QQuickItem*> sourceList {source};
        if (visualizeLayers()) {
            auto rectangle = createVisualRectangle(source, Qt::green);
            QQuickItemPrivate::get(rectangle)->refFromEffectItem(true);
            sourceList << rectangle;
        }

        layer->renderer->setSourceList(sourceList, false);
        layer->renderer->setOutput(outputViewport()->output());

        // for the new WBufferRenderer and createVisualRectangle
        renderWindowD()->updateDirtyNodes();

        layer->rendererConnection = connect(layer->renderer, &WBufferRenderer::sceneGraphChanged, this, [layer] {
            layer->contentsIsDirty = true;
        });
    }

    qreal dpr = devicePixelRatio();
    const bool isVulkanLayer = WRenderHelper::getGraphicsApi(renderWindowD()->rc())
                               == QSGRendererInterface::Vulkan;

    {
        QRectF mapRect, noClipMapRect;
        // matrix function: map source to WOutputViewport
        QMatrix4x4 viewportMatrix;

        const auto layerFlags = layer->layer->layer->flags();
        const bool sizeSensitive = layerFlags & WOutputLayer::SizeSensitive;
        // On Vulkan the cursor item is detached from the live pointer position
        // (fixed at (0,0) in SourceOutput.qml), so its output placement must be
        // derived from the wlroots cursor/output coordinates rather than the item
        // geometry. GLES2 keeps the geometry-driven path unchanged.
        const bool isRef = layer->mapFromLayer != nullptr;
        const bool cursorLayer = !isRef && (layerFlags & WOutputLayer::Cursor) && isVulkanLayer;
        if (isRef && (!layer->mapFrom || !layer->mapTo || !layer->mapFrom->outputViewport()
                      || layer->mapFrom->getLayer(layer->layer) != layer->mapFromLayer)) {
            layer->clearCachedGeometry();
            return nullptr;
        }
        if (cursorLayer) {
            viewportMatrix = outputViewport()->mapToViewport(source->parentItem());
        } else if (isRef) {
            // The source's boxes are logical output coordinates. Map them
            // through the actual texture proxy, including its pixel size and
            // fit/rotation. Apply the same transform to the item's geometry:
            // scaling just the destination leaves part of the layer empty.
            const auto sourceSize = QSizeF(layer->mapFrom->pendingSize()) / layer->mapFrom->devicePixelRatio();
            if (sourceSize.isEmpty() || layer->mapTo->size().isEmpty()) {
                layer->clearCachedGeometry();
                return nullptr;
            }
            viewportMatrix = outputViewport()->mapToViewport(layer->mapTo);
            viewportMatrix.scale(layer->mapTo->width() / sourceSize.width(),
                                 layer->mapTo->height() / sourceSize.height());
            noClipMapRect = layer->mapFromLayer->noClipMapRect;
            mapRect = layer->mapFromLayer->mapRect;
        } else {
            viewportMatrix = outputViewport()->mapToViewport(source->parentItem());

            // geometry relative source's parent
            noClipMapRect = QRectF(source->position(), source->size());
            mapRect = noClipMapRect;
        }

        const WSGBatchRenderer::PixelMap canvas(pendingSize(), devicePixelRatio(),
                                                outputViewport()->effectiveSourceRect(),
                                                outputViewport()->targetRect());
        const auto outputMatrix = canvas.sourceToTarget(canvas.dpr) * viewportMatrix;
        if (cursorLayer) {
            auto cursorItem = qobject_cast<WQuickCursor *>(source);
            if (!cursorItem) {
                qCWarning(lcWlCursor)
                    << "Vulkan cursor layer source is not a WQuickCursor; skipping cursor layer"
                    << "output" << outputViewport()
                    << "source" << source;
                layer->clearCachedGeometry();
                return nullptr;
            }
            if (!cursorItem->cursor()) {
                layer->clearCachedGeometry();
                return nullptr;
            }

            const QPointF outputLocalPosition = cursorItem->cursor()->position()
                                                - QPointF(outputViewport()->output()->position());
            noClipMapRect = QRectF(outputLocalPosition - cursorItem->hotSpot(), source->size());
            mapRect = noClipMapRect;
        } else
        {
            noClipMapRect = outputMatrix.mapRect(noClipMapRect);
            mapRect = outputMatrix.mapRect(mapRect);
        }

        QTransform revertScaleTransform;
        if (!sizeSensitive && !cursorLayer && !isRef) {
            const auto scaledPoint1 = viewportMatrix.map(QPointF(0, 0));
            const auto scaledPoint2 = viewportMatrix.map(QPointF(1, 1)) - scaledPoint1;
            const auto xScale = 1.0 / std::abs(scaledPoint2.x());
            const auto yScale = 1.0 / std::abs(scaledPoint2.y());

            if (xScale != 1 || yScale != 1) {
                revertScaleTransform.scale(xScale, yScale);
                noClipMapRect.setSize(revertScaleTransform.mapRect(noClipMapRect).size());
                mapRect.setSize(revertScaleTransform.mapRect(mapRect).size());
            }
        } else if (sizeSensitive && layer->mapFrom) {
            // This layer's size is strict mode, needs follow the map source's DPR.
            dpr = layer->mapFrom->devicePixelRatio();
        }

        // A layer of the scene must not spill into the letterbox. Cursor
        // positions, on the other hand, describe the entire output.
        QRect clip(QPoint(), canvas.size);
        if (!(layerFlags & WOutputLayer::Cursor))
            clip &= canvas.viewport;
        mapRect &= QRectF(QPointF(clip.topLeft()) / canvas.dpr, QSizeF(clip.size()) / canvas.dpr);

        if (mapRect.isEmpty()) {
            layer->clearCachedGeometry();
            return nullptr;
        }

        // Never let a degenerate layer geometry abort the compositor. NaN can
        // reach this point through a zero-size hot spot (an empty client cursor
        // surface) or a collapsed transform; the layer then simply has nothing
        // renderable this frame and is retried by the next one.
        if (Q_UNLIKELY(!std::isfinite(mapRect.x()) || !std::isfinite(mapRect.y())
                       || !std::isfinite(mapRect.width())
                       || !std::isfinite(mapRect.height()))) {
            layer->clearCachedGeometry();
            if (!layer->invalidGeometryLogged) {
                layer->invalidGeometryLogged = true;
                qCDebug(lcWlRenderer) << "Skipping layer with a non-finite geometry"
                                     << "layer" << layer->layer
                                     << "source" << source
                                     << "mapRect" << mapRect
                                     << "sourceSize" << source->size();
            }
            return nullptr;
        }

        QSize pixelSize;
        const auto tmpSize = mapRect.size() * dpr;

        if (layerFlags & WOutputLayer::DontClip) {
            pixelSize.rwidth() = qCeil(tmpSize.width());
            pixelSize.rheight() = qCeil(tmpSize.height());
        } else {
            // Limitation max buffer
            const auto maxSize = qMax(source->width(), source->height()) * dpr;
            pixelSize.rwidth() = qCeil(qMin(tmpSize.width(), maxSize));
            pixelSize.rheight() = qCeil(qMin(tmpSize.height(), maxSize));
        }

        // Nothing to put in a render buffer: for example a client cursor
        // surface without a committed buffer (zero size), or a layer smaller
        // than one device pixel. WBufferRenderer::beginRender() rejects an
        // empty size as well, so the layer is skipped instead of asserting.
        if (Q_UNLIKELY(pixelSize.isEmpty())) {
            layer->clearCachedGeometry();
            if (!layer->invalidGeometryLogged) {
                layer->invalidGeometryLogged = true;
                qCDebug(lcWlRenderer) << "Skipping layer with an empty pixel size"
                                     << "layer" << layer->layer
                                     << "source" << source
                                     << "mapRect" << mapRect
                                     << "sourceSize" << source->size();
            }
            return nullptr;
        }
        layer->invalidGeometryLogged = false;

        QMatrix4x4 renderMatrix = cursorLayer ? QMatrix4x4() : revertScaleTransform * outputMatrix;
        if (isRef) {
            renderMatrix *= layer->mapFromLayer->renderMatrix;
        }

        // viewportMatrix is relative of the output buffer, but the layer
        // render buffer's pixelSize is not same as the output buffer, so
        // needs reset the x,y translate relative the render buffer of the layer.
        if (!renderMatrix.isIdentity()) {
            const auto tmp = renderMatrix.mapRect(QRectF(QPointF(0, 0), source->size()));
            renderMatrix(0, 3) -= tmp.x();
            renderMatrix(1, 3) -= tmp.y();
        }

        std::swap(mapRect, layer->mapRect);
        std::swap(noClipMapRect, layer->noClipMapRect);
        std::swap(pixelSize, layer->pixelSize);
        std::swap(renderMatrix, layer->renderMatrix);

        if (layer->pixelSize != pixelSize
            || layer->mapRect.size() != mapRect.size()
            || layer->mapRect.topLeft() - layer->noClipMapRect.topLeft()
                != mapRect.topLeft() - noClipMapRect.topLeft()
            || layer->bufferDpr != dpr
            || layer->renderMatrix != renderMatrix) {
            layer->contentsIsDirty = true;
        }
        layer->bufferDpr = dpr;
    }

    layer->mapToOutput = WSGBatchRenderer::PixelMap::aligned(layer->mapRect, devicePixelRatio());
    if (layer->mapToOutput.isEmpty())
        return nullptr;
    auto buffer = layer->renderer->lastBuffer();

    if (!buffer || layer->contentsIsDirty) {
        layer->renderer->setSize(layer->pixelSize / dpr);

        const bool alpha = !layer->layer->layer->flags().testFlag(WOutputLayer::NoAlpha);
        auto mode = layer->layer->layer->colorLoadPolicy();
        if (visualizeLayers()) {
            if (mode == WGlobal::ColorLoadPolicy::Clear) {
                qCWarning(lcWlRenderer) << "Layer" << layer->layer->layer
                    << "requires Clear but visualizeLayers forces Preserve";
            }
            mode = WGlobal::ColorLoadPolicy::Preserve;
        }
        auto flags = WBufferRenderer::DontConfigureSwapchain;
        // The Wayland backend allocates on the host GPU, which can differ
        // from the Vulkan device. Its primary and cursor formats are the
        // same DMA-BUF set. Intersect those modifiers for layer images too,
        // but never test their (often cursor-sized) extent as an output mode.
        if (isVulkanLayer && wlr_output_is_wl(output()))
            flags = WBufferRenderer::DontTestSwapchain;
        // The DPR may come from LayerData::mapFrom.
        buffer = layer->renderer->beginRender(layer->pixelSize, dpr,
                                              // TODO: Allows control format by WOutputLayer
                                              alpha ? DRM_FORMAT_ARGB8888 : DRM_FORMAT_XRGB8888,
                                              flags, mode);
        if (buffer) {
            const QRectF sr = QRectF(layer->mapRect.topLeft() - layer->noClipMapRect.topLeft(), layer->mapRect.size());
            // Fill the allocation. The destination is rounded independently
            // on the receiving output, which can have a different DPR.
            const QRectF tr(QPointF(0, 0), QSizeF(layer->pixelSize) / dpr);
            bool renderOk = render(layer->renderer, 0, layer->renderMatrix, sr, tr);
            if (visualizeLayers())
                renderOk = renderOk
                    && render(layer->renderer, 1, layer->renderMatrix, sr, tr);

            if (!renderOk) {
                qCWarning(lcWlBufferRenderer)
                    << "Skipping layer buffer because render pass failed"
                    << "renderer" << layer->renderer
                    << "currentBuffer" << layer->renderer->currentBuffer()
                    << "layer" << layer->layer;
                if (isVulkanLayer && !renderWindowD()->releaseRenderBuffer(
                        layer->renderer, "layer-render-buffer-abort"))
                    renderWindowD()->failCurrentFrameFatally(QStringLiteral("Failed to release aborted layer"));
                layer->renderer->endRender(false);
                *failed = true;
                return nullptr;
            }
            *needsEndBuffer = true;
        } else {
            *failed = true;
            return nullptr;
        }
    }

    layer->contentsIsDirty = false;

    return buffer;
}

struct Q_DECL_HIDDEN QScopedPointerWlArrayDeleter {
    static inline void cleanup(wl_array *pointer) {
        if (pointer)
            wl_array_release(pointer);
        delete pointer;
    }
};
typedef QScopedPointer<wl_array, QScopedPointerWlArrayDeleter> wl_array_pointer;

WBufferRenderer *OutputHelper::afterRender()
{
    if (!bufferRenderer()->currentBuffer()) {
        // A state-only commit keeps the accepted primary and its exact plane
        // assignment. Re-testing here could disable a plane without a base
        // to paint its replacement on, or reinstall a cursor on every move.
        snapshotFrameConfig(outputViewport());
        return bufferRenderer();
    }
    if (m_layers.isEmpty()) {
        cleanLayerCompositor();
        return bufferRenderer();
    }

    // update layers
    wlr_output_layer_state_array layers;
    QList<LayerData*> needsCompositeLayers;
    layers.reserve(m_layers.size());
    needsCompositeLayers.reserve(m_layers.size());
    int firstCantRejectLayerIndex = m_layers.size();

    for (LayerData *i : std::as_const(m_layers)) {
        if (!i->layer->isEnabled() || !i->layer->needsComposite()) {
            i->layer->setInHardware(outputViewport(), false);
            continue;
        }

        bool needsEndBuffer = false;
        bool failed = false;
        wlr_buffer *buffer;
        {
            // Instrumentation only: no-op unless VKTRACE is active, and never
            // entered for non-Vulkan renderers.
            WVulkanTrace::ScopedWork layerWork(
                WVulkanTrace::enabled()
                    && WRenderHelper::getGraphicsApi(renderWindowD()->rc())
                        == QSGRendererInterface::Vulkan
                    ? renderWindow()
                    : nullptr,
                WVulkanTrace::Work::Layer);
            buffer = renderLayer(i, &needsEndBuffer, &failed);
        }
        if (failed)
            return abortComposite(bufferRenderer());
        if (!buffer) {
            // A clipped-out plane also disappears from mirrors, even when
            // the layer stays registered and visible on another output.
            i->layer->setInHardware(outputViewport(), false);
            continue;
        }

        if (needsEndBuffer
            && WRenderHelper::getGraphicsApi(renderWindowD()->rc())
                == QSGRendererInterface::Vulkan
            && !renderWindowD()->releaseRenderBuffer(i->renderer, "layer-render-buffer")) {
            i->renderer->endRender(false);
            renderWindowD()->failCurrentFrameFatally(QStringLiteral("Failed to release output layer"));
            return abortComposite(bufferRenderer());
        }

        // Layers are fully rendered. The ring's current region may rotate
        // before commit and does not account for a failed previous commit.
        layers.append({
            .layer = i->wlrLayer,
            .buffer = buffer,
            // renderLayer projected the clipped source onto the entire
            // allocation. This is in buffer texels, independent of dst DPR.
            .src_box = {0, 0, double(buffer->width), double(buffer->height)},
            .dst_box = {
                .x = i->mapToOutput.x(),
                .y = i->mapToOutput.y(),
                .width = i->mapToOutput.width(),
                .height = i->mapToOutput.height(),
            },
            .damage = nullptr,
            .accepted = false
        });

        if (needsEndBuffer) {
            i->renderer->endRender();
        }

        Q_ASSERT(!i->renderer->currentBuffer());
        needsCompositeLayers.append(i);

        if (firstCantRejectLayerIndex == m_layers.size() && !i->layer->tryReject())
            firstCantRejectLayerIndex = needsCompositeLayers.size() - 1;
    }

    if (layers.isEmpty()) {
        setLayers({});
        cleanLayerCompositor();
        clearHardwareCursor();
        cleanCursorRender();
        return bufferRenderer();
    }

    if (outputViewport()->offscreen()) {
        cleanLayerCompositor();
        return bufferRenderer();
    }

    static bool noHardwareLayers = qEnvironmentVariableIsSet("WAYLIB_NO_HARDWARE_LAYERS");
    wlr_drm_syncobj_timeline *probeTimeline = nullptr;
    quint64 probePoint = 0;
    if (renderWindowD()->asyncCommitState
        != WOutputRenderWindowPrivate::AsyncCommitState::Disabled) {
        if (auto *rhi = renderWindowD()->rc()->rhi())
            WRenderHelper::vulkanFrameFenceProbe(rhi, &probeTimeline, &probePoint);
    }
    const bool softwareRetry = retryingLayersInSoftware();
    const bool ok = !noHardwareLayers && !softwareRetry
        && WOutputHelper::testCommit(bufferRenderer()->currentBuffer(), layers,
                                     probeTimeline, probePoint);
    const bool captureLocked = output() && output()->attach_render_locks > 0;
    int needsSoftwareCompositeBeginIndex = -1;
    int needsSoftwareCompositeEndIndex = -1;
    bool forceShadowRender = false;
    bool hasHardwareCursor = false;
    bool rejected = false;

    {
        // try fallback to cursor plane for the top layer
        auto topLayer = needsCompositeLayers.last();
        // The direct cursor callback uses the local pointer and an unscaled
        // item. A mirrored cursor must instead use the projected layer image.
        if (!softwareRetry && !topLayer->mapFromLayer
            && (!outputViewport()->disableHardwareLayers() || topLayer->layer->forceLayer())
            && !(ok && layers.last().accepted)
            && (topLayer->layer->layer->flags() & WOutputLayer::Cursor)) {
            if (tryToHardwareCursor(topLayer)) {
                Q_ASSERT(topLayer->renderer->lastBuffer() == layers.last().buffer);
                Q_ASSERT(!hasHardwareCursor);
                hasHardwareCursor = true;
                bool ok = topLayer->layer->accept(outputViewport(), true);
                Q_ASSERT(ok);
                needsCompositeLayers.removeLast();
                layers.removeLast();
            }
        }
    }

    Q_ASSERT(needsCompositeLayers.size() == layers.size());
    for (int i = layers.length() - 1; i >= 0; --i) {
        const auto &state = layers.at(i);
        Q_ASSERT(state.buffer);
        OutputLayer *layer = needsCompositeLayers[i]->layer;

        const bool cursor = layer->layer->flags() & WOutputLayer::Cursor;
        // A software-cursor lock forbids the cursor plane (capture with
        // cursors and WLR_NO_HARDWARE_CURSORS both raise it), so the cursor
        // has to be composited instead of accepted as a layer.
        const bool isSoftwareCursor = cursor && output()->software_cursor_locks > 0;
        // A capture reads only the primary buffer, so no other layer may stay
        // on a hardware plane while it is locked.
        const bool pinToPrimary = softwareRetry || isSoftwareCursor || (captureLocked && !cursor);
        // If hardware layers is disabled on this output viewport
        // and this layer doesn't want force layer, should fallback
        // to software composite.
        if (needsSoftwareCompositeEndIndex == -1
            && (pinToPrimary
                || (outputViewport()->disableHardwareLayers() && !layer->forceLayer()))) {
            needsSoftwareCompositeEndIndex = i;
        }

        if (needsSoftwareCompositeEndIndex == -1) {
            if (ok && state.accepted) {
                bool ok = layer->accept(outputViewport(), true);
                Q_ASSERT(ok);
                continue;
            } else {
                needsSoftwareCompositeEndIndex = i;
            }
        }

        if (pinToPrimary || layer->forceLayer() || layer->keepLayer()
            // current layer can't reject, because the layes behind current layer
            // requset force composite.
            || i >= firstCantRejectLayerIndex) {
            Q_ASSERT(layer->needsComposite() || pinToPrimary);
            bool ok = layer->accept(outputViewport(), false);
            Q_ASSERT(ok);
            if (layer->forceLayer())
                forceShadowRender = true;
            needsSoftwareCompositeBeginIndex = i;
        } else if (!outputViewport()->ignoreSoftwareLayers()) {
            bool ok = layer->reject(outputViewport());
            Q_ASSERT(ok);
            rejected = true;
        }
    }

    if (!hasHardwareCursor)
        clearHardwareCursor();

    if (rejected) {
        // reject() made a previously hidden item part of the scene. Sync it
        // before committing a primary without the old plane.
        m_retryLayerComposite = true;
        return abortComposite(bufferRenderer());
    }
    if (needsSoftwareCompositeEndIndex >= 0)
        layers.remove(0, needsSoftwareCompositeEndIndex + 1);
    const int needsCompositeCount = needsSoftwareCompositeBeginIndex >= 0
                                        ? needsSoftwareCompositeEndIndex - needsSoftwareCompositeBeginIndex + 1
                                        : 0;
    if (needsCompositeCount > 0) {
        needsCompositeLayers = needsCompositeLayers.mid(needsSoftwareCompositeBeginIndex,
                                                        needsCompositeCount);
    } else {
        needsCompositeLayers.clear();
    }

    setLayers(layers);

    if (needsCompositeLayers.isEmpty()
        // Don't do anyting if this output viewport wants ignore software layers
        || (outputViewport()->ignoreSoftwareLayers() && !captureLocked)) {
        Q_ASSERT(!forceShadowRender);
        cleanLayerCompositor();
        return bufferRenderer();
    }

    // A cursor plane can be rejected late (including during a capture lock).
    // Never paint it over a partially reconstructed primary. Discard the
    // candidate and retry with a fresh base before adding the second source.
    if (bufferRenderer()->state.candidate) {
        m_retryLayerComposite = true;
        return abortComposite(bufferRenderer());
    }
    return compositeLayers(needsCompositeLayers, forceShadowRender);
}

WBufferRenderer *OutputHelper::abortComposite(WBufferRenderer *renderer)
{
    if (renderer->currentBuffer()) {
        if (!renderWindowD()->releaseRenderBuffer(renderer, "layer-composite-abort"))
            renderWindowD()->failCurrentFrameFatally(QStringLiteral("Failed to release layer composite"));
        renderer->endRender(false);
    }
    if (m_output)
        renderWindowD()->clearPresentationFeedbackForOutput(m_output->output());
    resetState();
    if (m_output) {
        if (m_retryLayerComposite)
            retryRender(); // A new plane assignment needs a fresh base.
        else
            renderFailed();
    }
    return nullptr;
}

#define PRIVATE_WOutputViewport "__private_WOutputViewport"
WBufferRenderer *OutputHelper::compositeLayers(const QList<LayerData*> layers, bool forceShadowRenderer)
{
    Q_ASSERT(!layers.isEmpty());
    Q_ASSERT(bufferRenderer()->currentBuffer());

    for (auto *layer : layers) {
        if (!layer->readyForSampling()) {
            layer->contentsIsDirty = true;
            return abortComposite(bufferRenderer());
        }
    }

    bool usingShadowRenderer = forceShadowRenderer || !bufferRenderer()->isColorPreserved();
    if (usingShadowRenderer && WRenderHelper::getGraphicsApi(renderWindowD()->rc())
            == QSGRendererInterface::Vulkan) {
        usingShadowRenderer = false;
        qCDebug(lcWlBufferRenderer) << "Disabled shadow layer compositor on Vulkan; compositing layers into current output buffer"
                                    << "output" << m_output
                                    << "layerCount" << layers.size();
    }

    if (!m_layerPorxyContainer) {
        m_layerPorxyContainer = new QQuickItem(renderWindow()->contentItem());
    }

    // Both the primary image and the layer destinations have already been
    // projected. Composite on the physical canvas, using the same endpoints
    // as dst_box, without applying the viewport crop or scale a second time.
    const auto dpr = devicePixelRatio();
    const auto canvasSize = QSizeF(pendingSize()) / dpr;

    if (usingShadowRenderer) {
        if (!m_output2) {
            m_output2 = new WOutputViewport(m_output);
            m_output2->setObjectName(PRIVATE_WOutputViewport);
            m_output2->setOutput(m_output->output());
            bufferRenderer2()->setSourceList({m_layerPorxyContainer.get()}, true);
        }

        m_output2->setSize(canvasSize);
        m_output2->setDevicePixelRatio(dpr);

        if (m_layerProxys.size() <= layers.size())
            m_layerProxys.reserve(layers.size() + 1);

        if (m_layerProxys.isEmpty())
            m_layerProxys.append(new BufferRendererProxy(m_layerPorxyContainer));

        auto *base = bufferRenderer()->wTextureProvider();
        if (!base)
            return abortComposite(bufferRenderer());
        base->setBuffer(bufferRenderer()->currentBuffer());
        if (!base->texture())
            return abortComposite(bufferRenderer());

        auto outputProxy = m_layerProxys.first();
        outputProxy->setRenderer(bufferRenderer());
        outputProxy->setSize(canvasSize);
        outputProxy->setPosition({0, 0});
        outputProxy->setZ(0);
    } else {
        if (m_layerProxys.size() < layers.size())
            m_layerProxys.reserve(layers.size());

        WOutputViewportPrivate::get(m_output)->setExtraRenderSource(m_layerPorxyContainer);
    }

    m_layerPorxyContainer->setSize(canvasSize);

    for (int i = 0; i < layers.count(); ++i) {
        const int j = i + (usingShadowRenderer ? 1 : 0);
        BufferRendererProxy *proxy = nullptr;
        if (j < m_layerProxys.size()) {
            proxy = m_layerProxys.at(j);
        } else {
            proxy = new BufferRendererProxy(m_layerPorxyContainer);
            if (visualizeLayers())
                createVisualRectangle(proxy, Qt::red);
            m_layerProxys.append(proxy);
        }

        LayerData *layer = layers.at(i);
        proxy->setRenderer(layer->renderer);
        proxy->setPosition(QPointF(layer->mapToOutput.topLeft()) / dpr);
        proxy->setSize(QSizeF(layer->mapToOutput.size()) / dpr);
        proxy->setZ(layer->layer->layer->z());
    }

    // Clean
    while (m_layerProxys.size() > layers.size() + int(usingShadowRenderer)) {
        auto proxy = m_layerProxys.takeLast();
        proxy->setVisible(false);
        proxy->deleteLater();
    }

    // for the new QQuickItem
    renderWindowD()->updateDirtyNodes();

    if (usingShadowRenderer) {
        const bool ok = beginRender(bufferRenderer2(), pendingSize(),
                                    this->output()->render_format,
                                    WBufferRenderer::RedirectOpenGLContextDefaultFrameBufferObject,
                                    WGlobal::ColorLoadPolicy::Clear);

        if (!ok)
            return abortComposite(bufferRenderer());
        bufferRenderer()->endRender();
        if (!render(bufferRenderer2(), 0, {}, {}, {}, false))
            return abortComposite(bufferRenderer2());
        return bufferRenderer2();
    }

    if (!render(bufferRenderer(), 1, {}, {}, {}, true))
        return abortComposite(bufferRenderer());
    return bufferRenderer();
}

bool OutputHelper::prepareFrameCommit()
{
    if (prepareCommit() && frameCurrent()) {
        // Disabling an output does not consume an image from its dependencies.
        if (!willBeEnabled())
            return true;
        // A commit job can detach a plane even on a state-only request.
        // Recheck before resetState() can consume the newly dirtied primary.
        if ((buffer() || !needsPrimary()) && renderWindowD()->sourcesReady(this))
            return true;
    }
    if (frameCurrent())
        invalidateContents();
    return false;
}

bool OutputHelper::commit(WBufferRenderer *buffer)
{
    if (outputViewport()->offscreen()) {
        clearRetry();
        return true;
    }

    if (!buffer || !buffer->currentBuffer()) {
        Q_ASSERT(!this->buffer());
        if (!prepareFrameCommit())
            return false;
        if (hasExtraState())
            invalidateContents();
        const bool ok = commitPrepared(nullptr, nullptr);
        if (ok)
            clearRetry();
        return ok;
    }

    setBuffer(buffer->currentBuffer());

    if (m_lastCommitBuffer == buffer) {
        if (buffer->state.candidate) {
            WPixmanRegion region;
            if (WTools::toPixmanRegion(buffer->state.commitDamage, region))
                setDamage(region);
        } else if (pixman_region32_not_empty(&buffer->damageRing()->current)) {
            setDamage(&buffer->damageRing()->current);
        }
    }

    bool accepted = false;
    const bool softwareCursorLocked = output()->software_cursor_locks > 0;
    QPointer<WBufferRenderer> source(buffer);
    // Take feedback for this exact image before commit. The wlroots
    // textured_on_output helper would otherwise watch the *next* successful
    // commit after a failure, even if it carries an unrelated image.
    const quint32 sequence = output()->commit_seq + 1;
    auto feedback = renderWindowD()->takePresentationFeedback(m_output->output());
    qCDebug(lcWlPresentation) << "Output feedback" << output()->name << sequence << feedback.size();
    if (!feedback.isEmpty())
        m_feedback.insert(sequence, std::move(feedback));
    const bool ok = prepareFrameCommit() && source
        && commitPrepared(source->currentBuffer(), &accepted);
    if (!accepted)
        m_feedback.remove(sequence);
    if (!m_output)
        return false;
    if (accepted && source && frameCurrent()) {
        m_lastCommitBuffer = source;
        m_softwareCursorLocked = softwareCursorLocked;
        source->confirmCommit();
        if (bufferRenderer()->m_mirrorSource && !bufferRenderer()->mirrorReady()) {
            // A failed copy doesn't invalidate the primary, but the consumer
            // cannot make progress by redrawing itself. Retry the producer.
            retryRender();
        } else {
            clearRetry();
        }
    } else if (ok) {
        m_lastCommitBuffer = nullptr;
    }
    return ok && accepted;
}

void OutputHelper::clearHardwareCursor()
{
    cancelPendingHardwareCursor();
    if (!m_hardwareCursorLayer)
        return;
    m_hardwareCursorLayer = nullptr;
    if (auto *out = WOutputHelper::output()) {
        auto *native = out->handle();
        if (native->impl->set_cursor)
            native->impl->set_cursor(native, nullptr, 0, 0);
    }
}

bool OutputHelper::tryToHardwareCursor(LayerData *layer)
{
    const bool isVulkan = WRenderHelper::getGraphicsApi(renderWindowD()->rc())
                          == QSGRendererInterface::Vulkan;
    do {
        auto set_cursor = output()->impl->set_cursor;
        auto *buffer = layer->renderer->lastBuffer();
        if (!buffer || output()->software_cursor_locks > 0)
            break;

        auto move_cursor = output()->impl->move_cursor;

        if (!set_cursor || !move_cursor)
            break;

        QSize pixelSize(buffer->width, buffer->height);
        // Vulkan rasterizes the whole item into the plane. The layer image
        // used for software fallback may already have been clipped at an edge.
        if (isVulkan) {
            const auto size = layer->noClipMapRect.size() * devicePixelRatio();
            pixelSize = QSize(qCeil(size.width()), qCeil(size.height()));
        }
        auto get_cursor_sizes = output()->impl->get_cursor_sizes;
        bool needsRepaintCursor = false;

        if (Q_UNLIKELY(lcWlRenderer().isDebugEnabled()))
            qCDebug(lcWlRenderer) << "Request cursor buffer size:" << pixelSize;

        if (get_cursor_sizes) {
            if (Q_UNLIKELY(lcWlRenderer().isDebugEnabled()))
                qCDebug(lcWlRenderer) << "Supported cursor sizes for output" << outputViewport() << ":";

            bool foundTargetSize = false;
            size_t sizes_len = 0;
            const auto sizes = get_cursor_sizes(output(), &sizes_len);
            for (size_t i = 0; i < sizes_len; ++i) {
                if (Q_UNLIKELY(lcWlRenderer().isDebugEnabled()))
                     qCDebug(lcWlRenderer) << "    " << sizes[i].width << "x" << sizes[i].height;

                if (sizes[i].width == pixelSize.width()
                    && sizes[i].height == pixelSize.height()) {
                    foundTargetSize = true;
                    if (Q_UNLIKELY(lcWlRenderer().isDebugEnabled()))
                        qCDebug(lcWlRenderer) << "    " << sizes[i].width << "x" << sizes[i].height << "(matched)";
                    else
                        break; //need continue to print other sizes when find matched size
                }
            }

            if (!foundTargetSize && sizes_len > 0) {
                // Use the wlroots's backend supported size to re-render the cursor
                for (size_t i = 0; i < sizes_len; ++i) {
                    if (sizes[i].width >= pixelSize.width()
                        && sizes[i].height >= pixelSize.height()) {
                        pixelSize.rwidth() = sizes[i].width;
                        pixelSize.rheight() = sizes[i].height;
                        if (Q_UNLIKELY(lcWlRenderer().isDebugEnabled()))
                            qCDebug(lcWlRenderer) << "Re-render cursor with size" << pixelSize
                                                 << "because the original cursor size"
                                                 << QSize(buffer->width, buffer->height)
                                                 << "is not supported by wlroots backend";
                        needsRepaintCursor = true;
                        break;
                    }
                }

                if (Q_UNLIKELY(!needsRepaintCursor)) {
                    qCWarning(lcWlRenderer) << "Can't find suitable cursor size for" << pixelSize;
                    return false;
                }
            }
        }

        // On Vulkan the cursor layer buffer uses the renderer's render
        // format/modifier, which is not guaranteed to be scanout-capable for the
        // cursor plane (typically LINEAR only). The cursor must therefore be
        // rendered into a buffer whose format comes from get_cursor_formats()
        // so set_cursor() can import it. m_cursorRenderer is configured with
        // UseCursorFormats, so once it has produced a buffer of the right size
        // that very buffer can be handed to set_cursor() again while the cursor
        // content is unchanged, instead of re-rendering an identical image
        // (a full extra pass every frame).
        if (isVulkan && get_cursor_sizes && output()->impl->get_cursor_formats) {
            // m_cursorRenderer may not exist yet (first frame for this output).
            const auto cursorBuffer = m_cursorRenderer
                ? m_cursorRenderer->lastBuffer()
                : nullptr;
            const bool reusable = !m_cursorDirty
                && !m_hardwareCursorCommitBroken
                && m_cursorSourceItem == layer->layer->layer->parent()
                && cursorBuffer
                && QSize(cursorBuffer->width, cursorBuffer->height) == pixelSize;
            needsRepaintCursor = !reusable;
        }

        if (Q_UNLIKELY(lcWlCursor().isDebugEnabled()))
            qCDebug(lcWlCursor)
                << "Attempting hardware cursor"
                << "output" << output()
                << "layerBufferSize" << QSize(buffer->width, buffer->height)
                << "scanoutSize" << pixelSize
                << "devicePixelRatio" << devicePixelRatio()
                << "needsRepaintCursor" << needsRepaintCursor
                << "directQmlRender" << isVulkan;

        if (needsRepaintCursor) {
            if (isVulkan)
                m_cursorContentChangedThisFrame = true;
            // needs render cursor again
            auto *cursorSourceItem = layer->layer->layer->parent();
            if (!m_cursorRenderer) {
                m_cursorRenderer = new WBufferRenderer(renderWindow()->contentItem());
                // The cursor buffer is only handed to set_cursor(); it is never
                // sampled by QML. Caching it would create a WSGTextureProvider,
                // a wlr texture import and a BufferRef lock for nothing.
                m_cursorRenderer->setCacheBuffer(false);
                if (visualizeLayers())
                    m_cursorRenderer->setClearColor(Qt::cyan);
                if (isVulkan) {
                    // Render the cursor QML item directly into the scanout buffer.
                    // Sampling the layer buffer is unsafe on Vulkan: it has already
                    // been released to VK_QUEUE_FAMILY_FOREIGN_EXT, so re-sampling it
                    // without a queue-family re-acquire yields undefined contents
                    // (typically a fully transparent, i.e. invisible, cursor).
                    m_cursorRenderer->setSourceList({cursorSourceItem}, false);
                    m_cursorSourceItem = cursorSourceItem;
                } else
                {
                    m_cursorLayerProxy = new BufferRendererProxy(m_cursorRenderer);
                    m_cursorRenderer->setSourceList({m_cursorLayerProxy}, false);
                }
                m_cursorRenderer->setOutput(m_output->output());
                m_cursorRenderer->setVisible(false);
                // for the new WBufferRenderer and WQuickTextureProxy
                renderWindowD()->updateDirtyNodes();

                connect(m_cursorRenderer, &WBufferRenderer::sceneGraphChanged, this, [this] {
                    m_cursorDirty = true;
                });
            }

            if (isVulkan) {
                // The cursor item can be recreated; keep the source list current so
                // we never render a stale/dangling item.
                if (m_cursorSourceItem != cursorSourceItem) {
                    m_cursorRenderer->setSourceList({cursorSourceItem}, false);
                    m_cursorSourceItem = cursorSourceItem;
                    renderWindowD()->updateDirtyNodes();
                    m_cursorDirty = true;
                }
            } else
            {
                if (!layer->readyForSampling())
                    break;
                m_cursorLayerProxy->setRenderer(layer->renderer);
                // Ensure render size same as source buffer size
                m_cursorLayerProxy->setWidth(buffer->width);
                m_cursorLayerProxy->setHeight(buffer->height);
                // The proxy was created before its source and dimensions
                // were known. Sync the new texture node before sampling it.
                renderWindowD()->updateDirtyNodes();
            }

            auto newBuffer = m_cursorRenderer->lastBuffer();

            // A clipped GLES layer may need a different allocation at an edge.
            if (m_cursorDirty || !newBuffer ||
                (pixelSize.width() != newBuffer->width) ||
                (pixelSize.height() != newBuffer->height)) {
                newBuffer = m_cursorRenderer->beginRender(pixelSize, 1.0, DRM_FORMAT_ARGB8888,
                                                          WBufferRenderer::UseCursorFormats);
                if (newBuffer) {
                    if (isVulkan) {
                        // The cursor QML item is laid out in logical (item)
                        // coordinates, but the hardware cursor plane scans the buffer
                        // out 1:1 in device pixels. Scale the item by the output device
                        // pixel ratio so the cursor is rasterized at its device pixel
                        // size and therefore follows fractional scaling. This matches
                        // the GLES2 proxy path, which renders the already device-sized
                        // layer buffer 1:1. The hotspot (cursorHotSpot * dpr) uses the
                        // same scale, so it stays consistent with the rendered image.
                        QMatrix4x4 cursorScale;
                        cursorScale.scale(devicePixelRatio(), devicePixelRatio());
                        if (!m_cursorRenderer->render(0, cursorScale)) {
                            qCWarning(lcWlBufferRenderer)
                                << "Skipping cursor buffer because render pass failed"
                                << "output" << output()
                                << "renderer" << m_cursorRenderer
                                << "cursorSourceItem" << m_cursorSourceItem.data()
                                << "targetSize" << pixelSize
                                << "currentBuffer" << m_cursorRenderer->currentBuffer();
                            if (!renderWindowD()->releaseRenderBuffer(
                                    m_cursorRenderer, "cursor-render-buffer-abort"))
                                renderWindowD()->failCurrentFrameFatally(QStringLiteral("Failed to release aborted cursor buffer"));
                            newBuffer = nullptr;
                        } else if (!renderWindowD()->releaseRenderBuffer(
                                       m_cursorRenderer, "cursor-render-buffer")) {
                            qCWarning(lcWlBufferRenderer)
                                << "Skipping cursor buffer because Vulkan release failed"
                                << "output" << output()
                                << "renderer" << m_cursorRenderer
                                << "targetSize" << pixelSize
                                << "currentBuffer" << m_cursorRenderer->currentBuffer();
                            renderWindowD()->failCurrentFrameFatally(QStringLiteral("Failed to release cursor buffer"));
                            newBuffer = nullptr;
                        }
                    } else
                    if (!m_cursorRenderer->render(0, {}))
                        newBuffer = nullptr;
                    m_cursorRenderer->endRender(newBuffer != nullptr);
                } else {
                    qCWarning(lcWlBufferRenderer)
                        << "Failed to begin cursor buffer render"
                        << "output" << output()
                        << "targetSize" << pixelSize
                        << "directQmlRender" << isVulkan;
                }

                m_cursorDirty = !newBuffer;
                // The cursor content was re-rendered into a fresh buffer, so
                // a previously failed deferred set_cursor() is worth one
                // retry with the new buffer.
                if (newBuffer && isVulkan)
                    m_hardwareCursorCommitBroken = false;
            }

            if (newBuffer) {
                Q_ASSERT(pixelSize.width() == newBuffer->width);
                Q_ASSERT(pixelSize.height() == newBuffer->height);
                buffer = newBuffer;
            } else {
                // Never hand a null buffer to set_cursor(): that disables the
                // hardware cursor while the caller simultaneously removes the
                // cursor layer from software compositing, which makes the cursor
                // vanish entirely. Fall back to the software cursor instead.
                qCWarning(lcWlCursor)
                    << "Hardware cursor buffer unavailable; falling back to software cursor"
                    << "output" << output()
                    << "requestedSize" << pixelSize;
                break;
            }
        }
        else if (isVulkan) {
            // Reusing the buffer rendered by an earlier frame: it already comes
            // from m_cursorRenderer's cursor-format swapchain, so hand that to
            // set_cursor() instead of the layer buffer (which carries the
            // compositor's render format/modifier and may not be importable by
            // the cursor plane).
            buffer = m_cursorRenderer ? m_cursorRenderer->lastBuffer() : nullptr;
            if (Q_UNLIKELY(!buffer)) {
                qCWarning(lcWlCursor)
                    << "Vulkan hardware cursor buffer unavailable; falling back to software cursor"
                    << "output" << output()
                    << "requestedSize" << pixelSize;
                break;
            }
        }

        const auto scaledHotSpot = layer->layer->layer->cursorHotSpot() * devicePixelRatio();
        QPoint hotSpot = layer->renderMatrix.map(scaledHotSpot).toPoint();
        QPoint origin = layer->mapToOutput.topLeft();
        if (isVulkan) {
            hotSpot = scaledHotSpot.toPoint();
            origin = (layer->noClipMapRect.topLeft() * devicePixelRatio()).toPoint();
            if (m_hardwareCursorCommitBroken) {
                // A previous deferred set_cursor() failed for this output;
                // keep the cursor on the software canvas path until the cursor
                // content is re-rendered.
                break;
            }
            // The buffer content is produced by the current frame's command
            // buffer, which is only submitted and awaited at endFrame().
            // Defer set_cursor() until after that point so the cursor plane
            // can never scan out content the GPU has not rendered yet.
            deferHardwareCursorCommit(buffer, hotSpot);
        } else
        if (!set_cursor(output(), buffer, hotSpot.x(), hotSpot.y())) {
            qCWarning(lcWlCursor)
                << "wlr output set_cursor failed; falling back to software cursor"
                << "output" << output()
                << "bufferSize" << QSize(buffer->width, buffer->height)
                << "hotSpot" << hotSpot;
            break;
        } else {
            resetGlState();
        }
        m_hardwareCursorLayer = layer;

        const auto pos = origin + hotSpot;
        wlr_box cleanTransform {.x = pos.x(), .y = pos.y(), .width = 0, .height = 0};
        const auto outputSize = outputViewport()->output()->size();
        // the layer->mapRect has been transform in renderLayer, but
        // wlroot's move_cursor also will transform the cursor's position.
        // so revert transform here.
        wlr_box_transform(&cleanTransform, &cleanTransform,
                          output()->transform,
                          outputSize.width(), outputSize.height());
        if (!move_cursor(output(), cleanTransform.x, cleanTransform.y)) {
            qCWarning(lcWlCursor)
                << "wlr output move_cursor failed; falling back to software cursor"
                << "output" << output()
                << "position" << QPoint(cleanTransform.x, cleanTransform.y);
            // The caller will composite the cursor into the canvas instead, so
            // a deferred set_cursor() for this frame must not run afterwards.
            cancelPendingHardwareCursor();
            break;
        }

        if (Q_UNLIKELY(lcWlCursor().isDebugEnabled()))
            qCDebug(lcWlCursor)
                << "Hardware cursor committed"
                << "output" << output()
                << "bufferSize" << QSize(buffer->width, buffer->height)
                << "hotSpot" << hotSpot
                << "position" << QPoint(cleanTransform.x, cleanTransform.y)
                << "directQmlRender" << isVulkan;

        return true;
    } while (false);

    resetGlState();

    return false;
}

bool OutputHelper::moveHardwareCursorForPosition(WQuickCursor *cursorItem)
{
    WOutputViewport *viewport = outputViewport();
    if (!cursorItem || !viewport)
        return false;

    WOutput *woutput = viewport->output();
    wlr_output *wlrout = output();
    if (!woutput || !wlrout)
        return false;

    const bool isVulkan = WRenderHelper::getGraphicsApi(renderWindowD()->rc())
                          == QSGRendererInterface::Vulkan;
    if (!isVulkan)
        return false;

    auto move_cursor = wlrout->impl->move_cursor;
    if (!move_cursor)
        return false;

    // A full frame is still required until the hardware cursor plane has been
    // set up at least once (and is not in the broken/software fallback state).
    if (!m_hardwareCursorLayer || m_hardwareCursorCommitBroken
        || m_cursorDirty || cursorItem != m_cursorSourceItem)
        return false;
    if (wlrout->software_cursor_locks > 0)
        return false;

    auto cursor = cursorItem->cursor();
    if (!cursor)
        return false;

    // Mirror the Vulkan cursor-layer placement used by renderLayer() +
    // tryToHardwareCursor(): on Vulkan the cursor item is detached from the
    // live pointer position, so the plane position is derived from the wlroots
    // cursor/output coordinates. move_cursor() itself inverts the output
    // transform and subtracts the hotspot, so apply the same forward transform
    // tryToHardwareCursor() does to compensate.
    const qreal dpr = devicePixelRatio();
    const QPointF outputLocalPosition =
        cursor->position() - QPointF(woutput->position());
    const QPointF hotSpot = cursorItem->hotSpot();
    const QRectF mapRect(outputLocalPosition - hotSpot, cursorItem->size());
    // Move the plane only with a sane position: a degenerate cursor geometry
    // must fall back to a full frame (the caller schedules one) instead of
    // pushing the plane to a garbage coordinate.
    if (Q_UNLIKELY(!WSGBatchRenderer::PixelMap::finite(mapRect)
                   || !mapRect.intersects(QRectF(QPointF(), viewport->size()))))
        return false;
    // Match tryToHardwareCursor(): the plane clips the full cursor, so the
    // image origin may be negative. Round it and the hotspot independently.
    const QPoint pos = (mapRect.topLeft() * dpr).toPoint()
                       + (hotSpot * dpr).toPoint();

    wlr_box box { .x = pos.x(), .y = pos.y(), .width = 0, .height = 0 };
    const auto outputSize = woutput->size();
    wlr_box_transform(&box, &box, wlrout->transform,
                      outputSize.width(), outputSize.height());

    if (!move_cursor(wlrout, box.x, box.y)) {
        qCWarning(lcWlCursor)
            << "Direct hardware cursor move failed; falling back to a full frame"
            << "output" << wlrout
            << "position" << QPoint(box.x, box.y);
        return false;
    }

    // Mirrors consume these boxes even on a state-only frame. If clipping
    // changed, don't reuse the old cropped image on a later software fallback.
    auto *layer = m_hardwareCursorLayer;
    const QRectF clipped = mapRect.intersected(QRectF(QPointF(), QSizeF(pendingSize()) / dpr));
    if (layer->mapRect != layer->noClipMapRect || clipped != mapRect)
        layer->contentsIsDirty = true;
    layer->noClipMapRect = mapRect;
    layer->mapRect = clipped;

    // wlr_output_impl::move_cursor() only records the new cursor position.
    // The DRM backend programs the cursor plane in the next output commit, so
    // request a state-only commit instead of skipping the frame entirely.
    m_hardwareCursorCommitPending = true;
    woutput->scheduleFrame();
    return true;
}

void OutputHelper::deferHardwareCursorCommit(wlr_buffer *buffer, const QPoint &hotSpot)
{
    Q_ASSERT(buffer);
    cancelPendingHardwareCursor();
    m_hardwareCursorCommitPending = true;
    // The command buffer rendering into this buffer is only submitted and
    // awaited at endFrame(), and the cursor renderer drops its own reference
    // as soon as endRender() runs. Keep an explicit lock until the deferred
    // set_cursor(): the swapchain does not guarantee the buffer stays
    // allocated for an arbitrary later point in time.
    wlr_buffer_lock(buffer);
    m_pendingCursorBuffer = buffer;
    m_pendingCursorHotSpot = hotSpot;
}

void OutputHelper::cancelPendingHardwareCursor()
{
    if (m_pendingCursorBuffer) {
        wlr_buffer_unlock(m_pendingCursorBuffer);
        m_pendingCursorBuffer = nullptr;
    }
    m_pendingCursorHotSpot = QPoint();
}

void OutputHelper::flushPendingHardwareCursor()
{
    if (!m_pendingCursorBuffer)
        return;

    wlr_buffer *buffer = m_pendingCursorBuffer;
    const QPoint hotSpot = m_pendingCursorHotSpot;
    // Take the pending slot without unlocking: this is the only reference the
    // deferred commit owns, and it is released once set_cursor() is done.
    m_pendingCursorBuffer = nullptr;
    m_pendingCursorHotSpot = QPoint();

    auto *wlrOutput = output();
    if (!wlrOutput) {
        wlr_buffer_unlock(buffer);
        m_hardwareCursorLayer = nullptr;
        return;
    }

    auto set_cursor = wlrOutput->impl->set_cursor;
    if (!set_cursor) {
        wlr_buffer_unlock(buffer);
        m_hardwareCursorLayer = nullptr;
        return;
    }

    const QSize bufferSize(buffer->width, buffer->height);
    const bool ok = set_cursor(wlrOutput, buffer, hotSpot.x(), hotSpot.y());
    wlr_buffer_unlock(buffer);
    if (!ok) {
        qCWarning(lcWlCursor)
            << "Deferred wlr output set_cursor failed; retrying via a new frame with the software cursor"
            << "output" << wlrOutput
            << "bufferSize" << bufferSize
            << "hotSpot" << hotSpot;
        clearHardwareCursor();
        // Arm the breaker: retrying the same buffer every frame would
        // busy-loop the render loop (tryToHardwareCursor() checks this flag
        // before deferring a commit and falls back to the software canvas
        // instead). It is disarmed when the cursor content is re-rendered.
        m_hardwareCursorCommitBroken = true;
        // The recorded primary omitted the cursor. Revoke that frame and
        // rebuild its base before software composition. A plain update()
        // here would be consumed by resetState() during this same commit.
        m_frameRevoked = true;
        m_retryLayerComposite = true;
        retryRender();
    }
}


int WOutputRenderWindowPrivate::indexOfOutputHelper(const WOutputViewport *output) const
{
    for (int i = 0; i < outputs.size(); ++i) {
        if (outputs.at(i)->outputViewport() == output) {
            return i;
        }
    }

    return -1;
}

int WOutputRenderWindowPrivate::indexOfOutputLayer(const WOutputLayer *layer) const
{
    for (int i = 0; i < layers.size(); ++i) {
        if (layers.at(i)->layer == layer) {
            return i;
        }
    }

    return -1;
}

QSGRendererInterface::GraphicsApi WOutputRenderWindowPrivate::graphicsApi() const
{
    auto api = WRenderHelper::getGraphicsApi(rc());
    Q_ASSERT(api == WRenderHelper::getGraphicsApi());
    return api;
}

void WOutputRenderWindowPrivate::init()
{
    Q_ASSERT(m_renderer);
    Q_Q(WOutputRenderWindow);

    if (QSGRendererInterface::isApiRhiBased(graphicsApi())
        && !initRCWithRhi()) {
        qCFatal(lcWlRenderer)
            << "Failed to initialize the Qt Quick RHI backend"
            << "api" << graphicsApi();
    }
    Q_ASSERT(context);
    q->create();
    rc()->m_renderWindow = q;

    for (auto output : std::as_const(outputs))
        init(output);
    updateSceneDPR();

    /* Ensure call the "requestRender" on later via Qt::QueuedConnection, if not will crash
    at "Q_ASSERT(prevDirtyItem)" in the QQuickItem, because the QQuickRenderControl::render
    will trigger the QQuickWindow::sceneChanged signal that trigger the
    QQuickRenderControl::sceneChanged, this is a endless loop calls.

    Functions call list:
    0. WOutput::requestRender
    1. QQuickRenderControl::render
    2. QQuickWindowPrivate::renderSceneGraph
    3. QQuickItemPrivate::addToDirtyList
    4. QQuickWindowPrivate::dirtyItem
    5. QQuickWindow::maybeUpdate
    6. QQuickRenderControlPrivate::maybeUpdate
    7. QQuickRenderControl::sceneChanged
    */
    // TODO: Get damage regions from the Qt, and use WOutputDamage::add instead of WOutput::update.
    QObject::connect(rc(), &QQuickRenderControl::renderRequested,
                     q, qOverload<>(&WOutputRenderWindow::update));
    QObject::connect(rc(), &QQuickRenderControl::sceneChanged,
                     q, [q, this] {
        if (inRendering)
            return;
        q->update();
    });

    // for WSeat::filterUnacceptedEvent
    auto eventJunkman = new WEventJunkman(contentItem);
    QQuickItemPrivate::get(eventJunkman)->anchors()->setFill(contentItem);
    eventJunkman->setZ(std::numeric_limits<qreal>::lowest());

    Q_EMIT q->initialized();
}

void WOutputRenderWindowPrivate::init(OutputHelper *helper)
{
    helper->retryTimer.setSingleShot(true);
    QObject::connect(&helper->retryTimer, &QTimer::timeout, helper, &OutputHelper::retryTimeout);
    if (graphicsApi() == QSGRendererInterface::Vulkan) {
        qCInfo(lcWlCursor) << "Vulkan hardware cursor path enabled for output"
                           << "output" << helper->outputViewport()->output()
                           << "forceSoftwareCursor"
                           << helper->outputViewport()->output()->forceSoftwareCursor();
    }

    QMetaObject::invokeMethod(helper, &WOutputHelper::scheduleFrame, Qt::QueuedConnection);
    helper->init();
    QObject::connect(helper->outputViewport(), &WOutputViewport::dependsChanged, helper, [this, helper] {
        helper->invalidateContents();
        sortOutputs();
        updateSceneDPR();
        helper->update();
    });

    for (auto layer : std::as_const(layers)) {
        if (layer->outputs().contains(helper->outputViewport()) && !helper->getLayer(layer)) {
            helper->attachLayer(layer);
        }
    }
}

bool WOutputRenderWindowPrivate::initRCWithRhi()
{
    W_Q(WOutputRenderWindow);

    QQuickRenderControlPrivate *rcd = QQuickRenderControlPrivate::get(rc());
    QSGRhiSupport *rhiSupport = QSGRhiSupport::instance();

    if (rhiSupport->rhiBackend() == QRhi::Vulkan) {
        if (!WRenderHelper::isVulkanRenderer(m_renderer)) {
            qCCritical(lcWlRenderer)
                << "Vulkan QRhi requested but the wlroots renderer is not Vulkan"
                << "renderer" << m_renderer.get();
            return false;
        }

#ifdef ENABLE_VULKAN_RENDER
        vkInstance.reset(new QVulkanInstance());
        auto phdev = wlr_vk_renderer_get_physical_device(m_renderer);
        auto dev = wlr_vk_renderer_get_device(m_renderer);
        auto queue_family = wlr_vk_renderer_get_queue_family(m_renderer);

        auto instance = wlr_vk_renderer_get_instance(m_renderer);
        vkInstance->setVkInstance(instance);
        vkInstance->setApiVersion({1, 1, 0});
        if (!vkInstance->create()) {
            qCCritical(lcWlRenderer)
                << "Failed to adopt the wlroots Vulkan instance into QVulkanInstance"
                << "errorCode" << vkInstance->errorCode();
            return false;
        }
        q->setVulkanInstance(vkInstance.data());

        auto gd = QQuickGraphicsDevice::fromDeviceObjects(phdev, dev, queue_family);
        q->setGraphicsDevice(gd);
#endif
    } else if (rhiSupport->rhiBackend() == QRhi::OpenGLES2) {
        if (!m_renderer || !wlr_renderer_is_gles2(m_renderer)) {
            qCCritical(lcWlRenderer) << "OpenGL QRhi requires a wlroots GLES2 renderer";
            return false;
        }
        auto egl = wlr_gles2_renderer_get_egl(m_renderer);
        auto display = wlr_egl_get_display(egl);
        auto context = wlr_egl_get_context(egl);

        this->glContext = new QW::OpenGLContext(display, context, rc());
        bool ok = this->glContext->create();
        if (!ok)
            return false;

        q->setGraphicsDevice(QQuickGraphicsDevice::fromOpenGLContext(this->glContext));
    } else {
        return false;
    }

    // Vulkan does not use an offscreen surface. Creating one for Vulkan
    // initializes platform GL/EGL state for no benefit. Qt's
    // QQuickRenderControlPrivate::initRhi() also returns early because this
    // function has already installed rcd->rhi/ownRhi below.
    QOffscreenSurface *offscreenSurface = nullptr;
    if (rhiSupport->rhiBackend() == QRhi::OpenGLES2) {
        offscreenSurface = new QW::OffscreenSurface(nullptr, q);
        offscreenSurface->create();
    }

    QSGRhiSupport::RhiCreateResult result = rhiSupport->createRhi(q, offscreenSurface);
    if (!result.rhi) {
        qCWarning(lcWlRenderer, "WOutput::initRhi: Failed to initialize QRhi");
        return false;
    }

    rcd->rhi = result.rhi;
    // Ensure the QQuickRenderControl don't reinit the RHI
    rcd->ownRhi = true;
    if (!rc()->initialize())
        return false;
    rcd->ownRhi = result.own;
    Q_ASSERT(rcd->rhi == result.rhi);
    Q_ASSERT(!swapchain);

    // Arm the per-QRhi leaked-resource safety sweep on every QRhi we adopt,
    // including windows whose render control never produces any BufferData:
    // client items holding Buffer/Texture/RenderBuffer objects that outlive
    // this QRhi would otherwise trip the VMA "Some allocations were not
    // freed" assertion at teardown (which was the Waydroid crash class).
    if (rhiSupport->rhiBackend() == QRhi::Vulkan) {
        WRenderHelper::addVulkanTeardownSweep(rcd->rhi, rcd->rhi);
        // A non-DRM output cannot carry a scanout timeline, no matter when it
        // was attached relative to RHI initialization. Do not create the fence
        // objects in that case; attach() normally gets here first, but the
        // output may already be in the list when the first frame creates RHI.
        bool allOutputsAreDrm = true;
        for (auto *helper : std::as_const(outputs)) {
            if (!helper || !wlr_output_is_drm(helper->output())) {
                allOutputsAreDrm = false;
                break;
            }
        }
        if (!allOutputsAreDrm) {
            if (asyncCommitState != AsyncCommitState::Disabled) {
                qCDebug(lcWlRenderer).noquote()
                    << "Vulkan async fence: disabled"
                    << "reason" << "not-drm-output"
                    << "device" << WRenderHelper::vulkanFrameFenceDeviceName(rcd->rhi);
            }
            asyncCommitState = AsyncCommitState::Disabled;
            WRenderHelper::disableVulkanFrameFence(rcd->rhi);
        } else if (WRenderHelper::ensureVulkanFrameFence(rcd->rhi, m_renderer.get())) {
            asyncCommitState = AsyncCommitState::Candidate;
        } else {
            asyncCommitState = AsyncCommitState::Disabled;
        }
    }
    WVulkanTrace::activate(rhiSupport->rhiBackend() == QRhi::Vulkan);

    return true;
}

void WOutputRenderWindowPrivate::updateSceneDPR()
{
    W_Q(WOutputRenderWindow);
    if (outputs.isEmpty()
        // Maybe the platform window is destroyed
        || !platformWindow) {
        return;
    }

    qreal maxDPR = 1.0;
    for (auto o : std::as_const(outputs)) {
        // A mirror samples its producer's texture at its own panel DPR.
        // It must not rescale the desktop or the X11 coordinate space.
        const auto *viewport = o->outputViewport();
        const auto *output = viewport->output();
        if (output && output->isEnabled() && viewport->depends().isEmpty())
            maxDPR = qMax(maxDPR, qreal(output->scale()));
    }
    if (qFuzzyCompare(maxDPR, platformWindow->devicePixelRatio()))
        return;

    setSceneDevicePixelRatio(maxDPR);
    Q_EMIT q->effectiveDevicePixelRatioChanged(maxDPR);
    // The change can arrive inside commit(), before resetState() clears
    // the dirty bit. Refresh shared glyph/texture resources on the next sync.
    for (auto *helper : std::as_const(outputs)) {
        if (helper->willBeEnabled())
            QMetaObject::invokeMethod(helper, &WOutputHelper::update, Qt::QueuedConnection);
    }
}

void WOutputRenderWindowPrivate::sortOutputs()
{
    QSet<WOutputViewport *> producers;
    for (auto *helper : std::as_const(outputs)) {
        const auto dependencies = helper->outputViewport()->depends();
        for (auto *source : dependencies)
            producers.insert(source);
    }
    for (auto *helper : std::as_const(outputs)) {
        auto *renderer = helper->bufferRenderer();
        const bool needed = producers.contains(helper->outputViewport());
        const bool activate = needed && !renderer->m_mirrorSource;
        renderer->setMirrorSource(needed);
        if (activate && !inDestructor)
            helper->update();
    }

    // Direct dependency is not a strict weak ordering. Keep independent
    // outputs stable while making transitive texture producers run first.
    auto pending = outputs;
    outputs.clear();
    while (!pending.isEmpty()) {
        const auto ready = std::find_if(pending.cbegin(), pending.cend(), [this](auto *helper) {
            const auto deps = helper->outputViewport()->depends();
            return std::all_of(deps.cbegin(), deps.cend(), [this](auto *source) {
                return source && indexOfOutputHelper(source) >= 0;
            });
        });
        if (ready == pending.cend()) {
            qCWarning(lcWlRenderer) << "Missing or cyclic viewport dependency; suspending dependent outputs";
            for (auto *helper : std::as_const(pending)) {
                if (!helper->dependencyBlocked && !inDestructor)
                    helper->invalidateContents();
                helper->dependencyBlocked = true;
            }
            outputs.append(pending);
            return;
        }
        auto *helper = pending.takeAt(ready - pending.cbegin());
        if (helper->dependencyBlocked && !inDestructor)
            helper->update();
        helper->dependencyBlocked = false;
        outputs.append(helper);
    }
}

bool WOutputRenderWindowPrivate::sourcesReady(const OutputHelper *helper) const
{
    if (!helper->outputViewport() || helper->dependencyBlocked)
        return false;
    const auto &deps = WOutputViewportPrivate::get(helper->outputViewport())->depends;
    for (const auto &viewport : deps) {
        auto *source = getOutputHelper(viewport);
        if (!source || !source->willBeEnabled() || !source->bufferRenderer()->mirrorReady())
            return false;
    }
    return true;
}

void WOutputRenderWindowPrivate::invalidateMirrors(OutputHelper *source)
{
    if (!source->outputViewport() || !source->bufferRenderer()->m_mirrorSource)
        return;
    // A failed producer may already have been sampled by a later pass. Drop
    // intermediate snapshots too, even if their outputs aren't due this frame.
    // outputs is in dependency order, so one forward walk is sufficient.
    QSet<WOutputViewport *> invalid{source->outputViewport()};
    source->invalidateContents();
    for (auto *helper : std::as_const(outputs)) {
        if (helper->dependencyBlocked || helper == source)
            continue;
        const auto &deps = WOutputViewportPrivate::get(helper->outputViewport())->depends;
        for (const auto &dep : deps) {
            if (invalid.contains(dep)) {
                invalid.insert(helper->outputViewport());
                helper->invalidateContents();
                helper->retryRender();
                break;
            }
        }
    }
}

void WOutputRenderWindowPrivate::retryFailedFrame(const QList<OutputHelper *> &candidates,
                                                  wlr_output *requested)
{
    // Include failures before the first acquisition. Only the outputs driven
    // by this frame (plus their mirrors) can have lost a candidate.
    for (auto *helper : candidates) {
        if (!helper->outputViewport() || helper->dependencyBlocked || (requested && helper->output() != requested))
            continue;
        if (helper->bufferRenderer()->m_mirrorSource)
            invalidateMirrors(helper);
        else
            helper->invalidateContents();
        helper->renderFailed();
    }
}

WOutputRenderWindowPrivate::OutputFrames
WOutputRenderWindowPrivate::doRenderOutputs(wlr_output *needsFrameOutput, const QList<OutputHelper*> &outputs,
                                            bool forceRender)
{
    const auto defer = [this](OutputHelper *helper) {
        invalidateMirrors(helper);
        helper->resetState();
        helper->renderFailed();
    };
    OutputFrames needsCommit;
    needsCommit.reserve(outputs.size());
    for (OutputHelper *helper : std::as_const(outputs)) {
        if (!helper->frameCurrent() || helper->dependencyBlocked || (!forceRender && helper->waitingForRetry()))
            continue;
        if (Q_LIKELY(needsFrameOutput)) {
            if (helper->output() != needsFrameOutput)
                continue;
            else
                Q_ASSERT(!helper->framePending());
        }
        // Disabling is state-only: ENABLED=false and BUFFER conflict.
        if (helper->hasExtraState() && !helper->willBeEnabled()) {
            needsCommit.append({helper, nullptr});
            continue;
        }
        if (!sourcesReady(helper)) {
            defer(helper);
            continue;
        }

        if (Q_LIKELY(!forceRender)) {
            if (helper->framePending())
                continue;

            if (!helper->willBeEnabled() || (!helper->hasExtraState()
                && !WOutputViewportPrivate::get(helper->outputViewport())->renderable()))
                continue;

            if (!(helper->needsFrame() || helper->contentIsDirty() || helper->hasPendingHardwareCursorCommit()))
                continue;

            if (!helper->needsPrimary()) {
                finishRenderOutput(helper, helper->bufferRenderer(), needsCommit);
                continue;
            }
        }

        Q_ASSERT(helper->outputViewport()->output()->scale() <= helper->outputViewport()->devicePixelRatio());

        // maybe using the other WOutputViewport's QSGTextureProvider
        if (!helper->outputViewport()->depends().isEmpty())
            updateDirtyNodes();
        if (!helper->frameCurrent())
            continue;
        const auto format = helper->output()->render_format;
        const auto renderMatrix = helper->outputViewport()->renderMatrix();
        auto *renderer = helper->bufferRenderer();

        wlr_buffer *buffer;
        {
            WVulkanTrace::ScopedWork beginWork(helper->renderWindow(),
                                               WVulkanTrace::Work::BeginRender);
            // Render at the size of the mode that is about to be committed so
            // the mode change and its matching buffer are submitted together.
            buffer = helper->beginRender(renderer, helper->pendingSize(), format,
                                         WBufferRenderer::RedirectOpenGLContextDefaultFrameBufferObject,
                                         helper->outputViewport()->colorLoadPolicy());
        }
        Q_ASSERT(buffer == renderer->currentBuffer());
        if (!buffer) {
            defer(helper);
            continue;
        }
        if (!helper->frameCurrent() || !helper->render(renderer, 0, renderMatrix,
                helper->outputViewport()->effectiveSourceRect(), helper->outputViewport()->targetRect())) {
            if (!releaseRenderBuffer(renderer, "compositor-render-buffer-abort"))
                failCurrentFrameFatally(QStringLiteral("Failed to release an aborted Vulkan output render buffer"));
            renderer->endRender(false);
            defer(helper);
            if (frameFailed)
                break;
            continue;
        }
        finishRenderOutput(helper, renderer, needsCommit);
    }

    rendererList.clear();
    return needsCommit;
}

void WOutputRenderWindowPrivate::finishRenderOutput(OutputHelper *helper, WBufferRenderer *renderer,
                                                   OutputFrames &needsCommit)
{
    // Finalize in dependency order. Plane assignment can add a software
    // pass, replace the primary with a shadow or detach a mirrored layer.
    auto *buffer = !helper->frameCurrent() || !sourcesReady(helper)
        ? helper->abortComposite(renderer) : helper->afterRender();
    if (!buffer) {
        invalidateMirrors(helper);
        return;
    }
    needsCommit.append({helper, buffer});
    if (!helper->frameCurrent())
        return;
    renderer->publishOutput(buffer);
    if (!renderer->m_mirrorSource || !renderer->mirrorReady()
        || (!buffer->currentBuffer() && !helper->hasPendingHardwareCursorCommit()))
        return;

    // The consumer may already have taken its own frame event. A texture
    // change during sync doesn't schedule it, and a cursor-only move has no
    // texture notification at all. Wake only immediate dependents; each will
    // propagate its own result when its refresh interval permits.
    for (auto *consumer : std::as_const(outputs)) {
        if (consumer->dependencyBlocked || consumer->contentIsDirty() || !consumer->willBeEnabled())
            continue;
        const auto &deps = WOutputViewportPrivate::get(consumer->outputViewport())->depends;
        if (deps.contains(helper->outputViewport()))
            consumer->update();
    }
}

bool WOutputRenderWindowPrivate::releaseRenderBuffer(WBufferRenderer *renderer, const char *purpose)
{
    if (WRenderHelper::getGraphicsApi(rc()) != QSGRendererInterface::Vulkan)
        return true;

    if (!renderer || !renderer->currentBuffer())
        return true;

    if (!renderer->m_renderHelper) {
        qCWarning(lcWlRenderHelper) << "Vulkan render buffer release failed: missing render helper"
                                    << "purpose" << purpose
                                    << "renderer" << renderer
                                    << "buffer" << renderer->currentBuffer();
        return false;
    }

    const bool ok = renderer->m_renderHelper->releaseRenderBuffer(rc(),
                                                                  renderer->currentBuffer(),
                                                                  renderer->currentRenderTarget(),
                                                                  purpose);
    const bool cacheable = !purpose || !std::strstr(purpose, "abort");
    if (ok && cacheable) {
        renderer->state.renderBufferReleasedForCache = true;
        qCDebug(lcWlRenderHelper) << "Marked Vulkan render buffer released for cache sampling"
                                  << "purpose" << purpose
                                  << "renderer" << renderer
                                  << "buffer" << renderer->currentBuffer()
                                  << "renderTarget" << renderer->currentRenderTarget();
    } else if (ok) {
        qCDebug(lcWlRenderHelper) << "Vulkan render buffer release succeeded but cache update is skipped"
                                  << "purpose" << purpose
                                  << "renderer" << renderer
                                  << "buffer" << renderer->currentBuffer()
                                  << "renderTarget" << renderer->currentRenderTarget();
    }
    return ok;
}

bool WOutputRenderWindowPrivate::releaseRenderBuffers(OutputFrames &needsCommit)
{
    if (WRenderHelper::getGraphicsApi(rc()) != QSGRendererInterface::Vulkan)
        return true;

    bool ok = true;
    for (qsizetype i = 0; i < needsCommit.size();) {
        auto helper = needsCommit[i].first;
        auto *renderer = needsCommit[i].second.data();
        if (!renderer || !renderer->currentBuffer()) {
            ++i;
            continue;
        }

        if (releaseRenderBuffer(renderer, "compositor-render-buffer")) {
            ++i;
            continue;
        }

        qCCritical(lcWlRenderHelper) << "Vulkan output frame cannot be committed because render buffer release failed"
                                     << "renderer" << renderer
                                     << "buffer" << renderer->currentBuffer();
        ok = false;
        renderer->endRender(false);
        helper->resetState();
        needsCommit.removeAt(i);
    }
    return ok;
}

void WOutputRenderWindowPrivate::cleanupRetiredRenderResources(bool force)
{
    QSet<WBufferRenderer *> seenRenderers;
    auto cleanupRenderer = [&seenRenderers, force] (WBufferRenderer *renderer) {
        if (!renderer || seenRenderers.contains(renderer))
            return;

        seenRenderers.insert(renderer);
        renderer->cleanupRetiredResources(force);
    };

    for (auto helper : std::as_const(outputs)) {
        if (!helper)
            continue;

        if (helper->m_output)
            cleanupRenderer(helper->bufferRenderer());

        if (helper->m_output2)
            cleanupRenderer(helper->bufferRenderer2());

        if (helper->m_cursorRenderer)
            cleanupRenderer(helper->m_cursorRenderer);

        for (auto layer : std::as_const(helper->m_layers)) {
            if (layer)
                cleanupRenderer(layer->renderer);
        }
    }
}

bool WOutputRenderWindowPrivate::prepareTextureSamplingForRenderPass(wlr_buffer *currentBuffer,
                                                                     const QVector<WSGTextureProvider *> &activeProviders,
                                                                     const char *purpose,
                                                                     int sourceIndex,
                                                                     QVector<wlr_texture *> *preparedTextures)
{
    Q_ASSERT(preparedTextures);
    preparedTextures->clear();
    m_currentPreparedTextures = nullptr;
    m_currentPreparedTextureSet.clear();

    if (WRenderHelper::getGraphicsApi(rc()) != QSGRendererInterface::Vulkan)
        return true;

    m_currentPreparedTextures = preparedTextures;
    W_Q(WOutputRenderWindow);
    // Accumulate the per-texture foreign-acquire barriers and record them as a
    // single vkCmdPipelineBarrier once every provider has been prepared, just
    // before the Qt draw. Mirrors wlroots' own render-pass barrier batching.
    WRenderHelper::beginTextureBarrierBatch(m_renderer, false);
    QSet<wlr_texture *> seenTextures;
    qsizetype skippedCurrentRenderTarget = 0;
    qsizetype invalidProviderCount = 0;
    for (auto provider : activeProviders) {
        if (!provider) {
            ++invalidProviderCount;
            continue;
        }

        auto providerBuffer = provider->wlrBuffer();
        if (currentBuffer && providerBuffer == currentBuffer) {
            ++skippedCurrentRenderTarget;
            WVulkanTrace::sampleDisposition(q, provider, provider->qwTexture(),
                                            WVulkanTrace::SampleDisposition::CurrentRenderTarget);
            continue;
        }

        auto sampleTexture = provider->texture();
        if (sampleTexture && currentBuffer) {
            if (auto rhiTexture = sampleTexture->rhiTexture()) {
                auto renderTargetBuffer = WRenderHelper::lookupBuffer(rhiTexture);
                if (renderTargetBuffer == currentBuffer) {
                    ++skippedCurrentRenderTarget;
                    WVulkanTrace::sampleDisposition(q, provider, provider->qwTexture(),
                                                    WVulkanTrace::SampleDisposition::CurrentRenderTarget);
                    continue;
                }
            }
        }

        auto texture = provider->qwTexture();
        if (!texture || !provider->hasTexture()) {
            ++invalidProviderCount;
            WVulkanTrace::sampleDisposition(q, provider, texture,
                                            WVulkanTrace::SampleDisposition::InvalidProvider);
            continue;
        }

        if (seenTextures.contains(texture)) {
            WVulkanTrace::sampleDisposition(q, provider, texture,
                                            WVulkanTrace::SampleDisposition::DuplicateTexture);
            continue;
        }

        seenTextures.insert(texture);
        QElapsedTimer prepareTimer;
        if (WVulkanTrace::enabled())
            prepareTimer.start();
        const bool prepareOk = WRenderHelper::prepareTextureForSampling(rc(), m_renderer,
                                                                        texture, providerBuffer,
                                                                        purpose);
        const qint64 prepareUsec = prepareTimer.isValid() ? prepareTimer.nsecsElapsed() / 1000 : 0;
        WVulkanTrace::sampleDisposition(q, provider, texture,
                                        prepareOk ? WVulkanTrace::SampleDisposition::Prepared
                                                  : WVulkanTrace::SampleDisposition::PrepareFailed,
                                        prepareUsec);
        if (!prepareOk) {
            qCWarning(lcWlQtQuickTexture) << "Skipping wlroots texture for this Vulkan render pass because sampling prepare failed"
                                          << "purpose" << purpose
                                          << "sourceIndex" << sourceIndex
                                          << "currentBuffer" << currentBuffer
                                          << "provider" << provider
                                          << "providerBuffer" << providerBuffer
                                          << "wlrTexture" << texture
                                          << "qtTextureSize" << (sampleTexture ? sampleTexture->textureSize() : QSize())
                                          << "activeProviderCount" << activeProviders.size()
                                          << "preparedTextureCount" << preparedTextures->size()
                                          << "skippedCurrentRenderTarget" << skippedCurrentRenderTarget
                                          << "invalidProviderCount" << invalidProviderCount;
            failCurrentFrame();
            // Record the acquire barriers deferred so far so they stay matched
            // with the release barriers recorded by the rollback below, then
            // return ownership of every texture acquired earlier in the prepass
            // and keep all providers bound to their previously valid texture.
            {
                WVulkanTrace::ScopedWork flushWork(q, WVulkanTrace::Work::TexFlush);
                (void)WRenderHelper::flushTextureBarrierBatch(rc(), m_renderer, purpose);
            }
            (void)finishTextureSamplingForRenderPass(*preparedTextures,
                                                      purpose,
                                                      sourceIndex);
            return false;
        }

        preparedTextures->append(texture);
        m_currentPreparedTextureSet.insert(texture);
    }

    bool acquireFlushOk;
    {
        WVulkanTrace::ScopedWork flushWork(q, WVulkanTrace::Work::TexFlush);
        acquireFlushOk = WRenderHelper::flushTextureBarrierBatch(rc(), m_renderer, purpose);
    }
    if (!acquireFlushOk) {
        qCWarning(lcWlQtQuickTexture) << "Failed to record batched Vulkan texture acquire barriers; rolling back the render pass"
                                      << "purpose" << purpose
                                      << "sourceIndex" << sourceIndex
                                      << "preparedTextureCount" << preparedTextures->size();
        failCurrentFrame();
        (void)finishTextureSamplingForRenderPass(*preparedTextures,
                                                  purpose,
                                                  sourceIndex);
        return false;
    }

    return true;
}

bool WOutputRenderWindowPrivate::prepareTextureForCurrentRenderPass(wlr_texture *texture,
                                                                    wlr_buffer *sampledBuffer,
                                                                    const char *purpose)
{
    if (WRenderHelper::getGraphicsApi(rc()) != QSGRendererInterface::Vulkan)
        return true;

    W_Q(WOutputRenderWindow);

    if (!texture || !m_currentPreparedTextures) {
        // Wrapped outside any render pass (scene-graph sync, or a render job
        // that ran between passes). Nothing can be acquired here; the next
        // static prepass collects this provider and acquires it. Recorded so a
        // footprint that reports this texture is not mistaken for a hazard.
        if (texture)
            WVulkanTrace::dynamicPrepareSkipped(q, texture);
        return true;
    }

    if (m_currentPreparedTextureSet.contains(texture))
        return true;

    QElapsedTimer prepareTimer;
    if (WVulkanTrace::enabled())
        prepareTimer.start();
    const bool prepareOk = WRenderHelper::prepareTextureForSampling(rc(),
                                                                    m_renderer,
                                                                    texture,
                                                                    sampledBuffer,
                                                                    purpose);
    WVulkanTrace::sampleDynamicDisposition(
        q,
        texture,
        prepareOk ? WVulkanTrace::SampleDisposition::Prepared
                  : WVulkanTrace::SampleDisposition::PrepareFailed,
        prepareTimer.isValid() ? prepareTimer.nsecsElapsed() / 1000 : 0);
    if (!prepareOk) {
        failCurrentFrame();
        return false;
    }

    m_currentPreparedTextureSet.insert(texture);
    m_currentPreparedTextures->append(texture);
    return true;
}

bool WOutputRenderWindowPrivate::finishTextureSamplingForRenderPass(const QVector<wlr_texture *> &preparedTextures,
                                                                    const char *purpose,
                                                                    int sourceIndex)
{
    if (WRenderHelper::getGraphicsApi(rc()) != QSGRendererInterface::Vulkan) {
        m_currentPreparedTextures = nullptr;
        m_currentPreparedTextureSet.clear();
        return true;
    }

    W_Q(WOutputRenderWindow);
    // Accumulate the per-texture foreign-release barriers and record them as a
    // single vkCmdPipelineBarrier once every provider has been released, right
    // after the Qt draw.
    WRenderHelper::beginTextureBarrierBatch(m_renderer, true);
    bool ok = true;
    for (qsizetype i = preparedTextures.size() - 1; i >= 0; --i) {
        auto texture = preparedTextures.at(i);
        if (!texture)
            continue;

        QElapsedTimer finishTimer;
        if (WVulkanTrace::enabled())
            finishTimer.start();
        const bool finishOk = WRenderHelper::finishTextureSampling(rc(), m_renderer,
                                                                   texture, purpose);
        WVulkanTrace::sampleFinished(q, texture, finishOk,
                                     finishTimer.isValid() ? finishTimer.nsecsElapsed() / 1000 : 0);
        if (!finishOk) {
            qCWarning(lcWlQtQuickTexture) << "Vulkan texture sampling finish failed for render pass"
                                          << "purpose" << purpose
                                          << "sourceIndex" << sourceIndex
                                          << "wlrTexture" << texture
                                          << "preparedTextureCount" << preparedTextures.size()
                                          << "releaseIndex" << i;
            ok = false;
        }
    }

    bool releaseFlushOk;
    {
        WVulkanTrace::ScopedWork flushWork(q, WVulkanTrace::Work::TexFlush);
        releaseFlushOk = WRenderHelper::flushTextureBarrierBatch(rc(), m_renderer, purpose);
    }
    if (!releaseFlushOk) {
        qCWarning(lcWlQtQuickTexture) << "Failed to record batched Vulkan texture release barriers"
                                      << "purpose" << purpose
                                      << "sourceIndex" << sourceIndex
                                      << "preparedTextureCount" << preparedTextures.size();
        ok = false;
    }

    m_currentPreparedTextures = nullptr;
    m_currentPreparedTextureSet.clear();
    if (!ok) {
        failCurrentFrameFatally(QStringLiteral("Failed to return one or more sampled Vulkan textures to wlroots"));
    }
    return ok;
}

void WOutputRenderWindowPrivate::setCurrentPresentationOutput(WOutput *output)
{
    m_currentPresentationOutput = output;
}

bool WOutputRenderWindow::needsSurfaceDrawCallback(WSurface *surface) const
{
    W_DC(WOutputRenderWindow);
    // VKTRACE consumes every surface draw. For presentation feedback, only
    // register the callback when the client actually requested feedback for
    // this surface; otherwise ordinary windows never touch the registry.
    return WVulkanTrace::enabled()
        || (d->m_presentation && d->m_presentation->isValid()
            && d->m_presentation->hasFeedbackForSurface(surface));
}


void WOutputRenderWindowPrivate::markSurfaceTexturedForPresentation(WSurface *surface)
{
    auto *output = m_currentPresentationOutput.data();
    if (!m_presentation || !m_presentation->isValid() || !surface || !output)
        return;

    if (surface->framePacingOutput() != output)
        return;

    auto &surfaces = m_pendingPresentationSurfaces[output];
    for (const auto &existing : std::as_const(surfaces)) {
        if (existing == surface)
            return;
    }

    surfaces.append(surface);
}

QVector<std::shared_ptr<wlr_presentation_feedback>>
WOutputRenderWindowPrivate::takePresentationFeedback(WOutput *output)
{
    const auto surfaces = m_pendingPresentationSurfaces.take(output);
    if (surfaces.isEmpty() || !m_presentation || !m_presentation->isValid())
        return {};

    QVector<std::shared_ptr<wlr_presentation_feedback>> feedback;
    for (const auto &surface : surfaces) {
        if (!surface || !surface->handle() || surface->framePacingOutput() != output)
            continue;

        if (auto *item = wlr_presentation_surface_sampled(surface->handle()))
            feedback.emplaceBack(item, wlr_presentation_feedback_destroy);
    }
    return feedback;
}

void WOutputRenderWindowPrivate::clearPresentationFeedbackForOutput(WOutput *output)
{
    if (output)
        m_pendingPresentationSurfaces.remove(output);
}

void WOutputRenderWindowPrivate::clearPresentationFeedback()
{
    m_pendingPresentationSurfaces.clear();
}

// ###: QQuickAnimatorController::advance symbol not export
static void QQuickAnimatorController_advance(QQuickAnimatorController *ac)
{
    bool running = false;
    for (const QSharedPointer<QAbstractAnimationJob> &job : std::as_const(W_PRIVATE_MEMBER(*ac, QQuickAnimCtrl_m_animationRoots_tag{}))) {
        if (job->isRunning()) {
            running = true;
            break;
        }
    }

    for (QQuickAnimatorJob *job : std::as_const(W_PRIVATE_MEMBER(*ac, QQuickAnimCtrl_m_runningAnimators_tag{})))
        job->commit();

    if (running)
        W_PRIVATE_MEMBER(*ac, QQuickAnimCtrl_m_window_tag{})->update();
}

void WOutputRenderWindowPrivate::doRender(wlr_output *needsFrameOutput,
                                          const QList<OutputHelper *> outputs,
                                          bool forceRender, bool doCommit)
{
    Q_ASSERT(rendererList.isEmpty());
    Q_ASSERT(!inRendering);
    if (!renderEnabled)
        return;
    if (needsFrameOutput) {
        // An idle frame may already be queued when a commit fails. Skip it
        // before sync/animation advancement can request another idle frame.
        const bool ready = std::any_of(outputs.cbegin(), outputs.cend(), [needsFrameOutput](auto *h) {
            return h->output() == needsFrameOutput && !h->waitingForRetry() && !h->dependencyBlocked
                && (h->hasExtraState() || WOutputViewportPrivate::get(h->outputViewport())->renderable());
        });
        if (!ready)
            return;
    }

    // Keep this frame's membership stable across sync, rendering and commit
    // callbacks. detach() revokes the helper synchronously and deletes it later.
    for (auto *helper : outputs)
        helper->beginOutputFrame();

    if (WRenderHelper::getGraphicsApi(rc()) == QSGRendererInterface::Vulkan) {
        doRenderVulkanFrame(needsFrameOutput, outputs, forceRender, doCommit);
        return;
    }
    {
        inRendering = true;
        frameFailed = false;

        W_Q(WOutputRenderWindow);
        for (OutputLayer *layer : std::as_const(layers)) {
            layer->beforeRender(q);
        }

        // Drive plain QML animations from the frame itself, so their values for
        // this frame are taken before the scene is polished and synced. The
        // driver is thread-local, so rendering has to happen on the thread that
        // installed it.
        if (animationDriver->isRunning())
            animationDriver->advance();

        rc()->polishItems();

        const bool rhiBased = QSGRendererInterface::isApiRhiBased(WRenderHelper::getGraphicsApi());
        if (rhiBased && rc()->beginFrameChecked() != QRhi::FrameOpSuccess) {
            frameFailed = true;
            if (glContext)
                glContext->doneCurrent();
            inRendering = false;
            retryFailedFrame(outputs, needsFrameOutput);
            Q_EMIT q->renderEnd({});
            return;
        }
        rc()->sync();

        QQuickAnimatorController_advance(animationController.get());
        Q_EMIT q->beforeRendering();
        runAndClearJobs(&beforeRenderingJobs);

        auto needsCommit = doRenderOutputs(needsFrameOutput, outputs, forceRender);

        Q_EMIT q->afterRendering();
        runAndClearJobs(&afterRenderingJobs);

        // QQuickRenderControl::endFrame() drops the QRhi result. A failed
        // submission can leave the device usable but every candidate invalid.
        if (rhiBased) {
            const auto result = rc()->endFrameChecked();
            if (result != QRhi::FrameOpSuccess || rc()->rhi()->isDeviceLost()
                || WSGBatchRenderer::failDamageStage("submit"))
                frameFailed = true;
        }

        // prevent gles2-render exception in wlroots.
        // wlroots may have render operations after commit, so do
        // not move the location during the reset operation.
        // eg: screencopy ext-image-capture
        resetGlState();

        QList<QPointer<WOutput>> committedOutputs;
        if (doCommit && !frameFailed) {
            committedOutputs.reserve(needsCommit.size());
            for (const auto &i : std::as_const(needsCommit)) {
                const bool ready = i.first->frameCurrent() && (!i.second || (sourcesReady(i.first)
                    && (!i.second->currentBuffer() || i.second->confirmContent())));
                bool retry = true;
                // Explicit render(viewport, true) is used for state-only output
                // transactions. It must not be suppressed merely because the
                // transaction itself scheduled the next frame.
                if (forceRender || Q_UNLIKELY(!i.first->framePending())) {
                    if (Q_LIKELY(ready && i.first->commit(i.second) && i.first->outputViewport())) {
                        retry = false;
                        // Make sure the output is still valid after commit
                        auto output = i.first->outputViewport()->output();
                        if (Q_LIKELY(needsFrameOutput)) {
                            Q_ASSERT(output->handle() == needsFrameOutput);
                            if (committedOutputs.isEmpty())
                                committedOutputs.append(output);
                        } else if (!committedOutputs.contains(output)) {
                            committedOutputs.append(output);
                        }
                    }
                }

                if (i.second && i.second->currentBuffer()) {
                    i.second->endRender(ready && i.first->frameCurrent());
                }

                i.first->resetState();
                if (retry && i.first->outputViewport()) {
                    invalidateMirrors(i.first);
                    i.first->retryRender();
                }
            }
        } else {
            for (const auto &i : std::as_const(needsCommit)) {
                if (i.second && i.second->currentBuffer())
                    i.second->endRender(!frameFailed && i.first->frameCurrent() && i.second->confirmContent());
                i.first->resetState();
            }
        }
        // A session transition inside an after-commit job may have dirtied
        // even the output just committed. Re-arm it after the state resets.
        if (frameFailed)
            retryFailedFrame(outputs, needsFrameOutput);

        resetGlState();

        // On Intel&Nvidia multi-GPU environment, wlroots using Intel card do render for all
        // outputs, and blit nvidia's output buffer in drm_connector_state_update_primary_fb,
        // the 'blit' behavior will make EGL context to Nvidia renderer. So must done current
        // OpenGL context here in order to ensure QtQuick always make EGL context to Intel
        // renderer before next frame.
        if (glContext)
            glContext->doneCurrent();

        inRendering = false;

        // Since the animation clock is advanced by the frame itself, the frame
        // loop has to be kept running for as long as animations are alive: an
        // animation that changes no rendered property would otherwise stop the
        // repaint loop and freeze itself. QUnifiedTimer stops the driver once
        // the last animation finishes, which ends the loop.
        if (animationDriver->isRunning())
            q->update();

        Q_EMIT q->renderEnd(committedOutputs);
    }
}

void WOutputRenderWindowPrivate::doRenderVulkanFrame(wlr_output *needsFrameOutput,
                                                     const QList<OutputHelper *> &outputs,
                                                     bool forceRender, bool doCommit)
{
    inRendering = true;
    frameFailed = false;
    captureNeedsCompletion = false;
    fatalRenderError.clear();
    W_Q(WOutputRenderWindow);
    WVulkanTrace::beginFrame(q);
    clearPresentationFeedback();

    const auto finishFrame = [this, q, &outputs, needsFrameOutput] (const QList<QPointer<WOutput>> &committedOutputs) {
        WRenderHelper::abortTextureSyncBatch(m_renderer);
        // An abnormal frame exit can leave a texture barrier batch queued
        // (it is normally flushed before the draw / after the release). Roll
        // it back here so its texture bookkeeping matches the images' real
        // ownership and the next frame starts from a clean batch.
        WRenderHelper::abortTextureBarrierBatch(m_renderer);
        clearPresentationFeedback();
        m_currentPreparedTextures = nullptr;
        m_currentPreparedTextureSet.clear();

        // Drop cursor commits deferred for a frame that did not complete, so
        // they can never outlive the frame whose command buffer produced them.
        for (auto helper : std::as_const(this->outputs)) {
            if (helper)
                helper->cancelPendingHardwareCursor();
        }
        if (frameFailed && fatalRenderError.isEmpty())
            retryFailedFrame(outputs, needsFrameOutput);

        WVulkanTrace::setFrameStage(q, WVulkanTrace::FrameStage::RenderEnd);
        inRendering = false;

        // Since the animation clock is advanced by the frame itself, the frame
        // loop has to be kept running for as long as animations are alive: an
        // animation that changes no rendered property would otherwise stop the
        // repaint loop and freeze itself. QUnifiedTimer stops the driver once
        // the last animation finishes, which ends the loop.
        if (animationDriver->isRunning())
            q->update();

        Q_EMIT q->renderEnd(committedOutputs);
        WVulkanTrace::endFrame(q, committedOutputs.size());

        if (!fatalRenderError.isEmpty()) {
            qCCritical(lcWlRenderer) << "Fatal Vulkan rendering failure; requesting compositor shutdown"
                                     << "reason" << fatalRenderError;
            Q_EMIT q->sceneGraphError(QQuickWindow::ContextNotAvailable,
                                      fatalRenderError);
        }
    };

    WVulkanTrace::setFrameStage(q, WVulkanTrace::FrameStage::Polish);
    for (OutputLayer *layer : std::as_const(layers)) {
        layer->beforeRender(q);
    }

    // Drive plain QML animations from the frame itself, so their values for
    // this frame are taken before the scene is polished and synced. The
    // driver is thread-local, so rendering has to happen on the thread that
    // installed it.
    if (animationDriver->isRunning())
        animationDriver->advance();

    rc()->polishItems();

    WVulkanTrace::setFrameStage(q, WVulkanTrace::FrameStage::BeginFrame);
    QRhi::FrameOpResult beginResult;
    {
        WVulkanTrace::ScopedWork qtBeginWork(q, WVulkanTrace::Work::QtBeginFrame);
        beginResult = rc()->beginFrameChecked();
    }
    if (beginResult != QRhi::FrameOpSuccess) {
        if (beginResult == QRhi::FrameOpDeviceLost) {
            failCurrentFrameFatally(QStringLiteral("Vulkan device was lost while beginning the Qt Quick frame"));
        } else if (++consecutiveBeginFrameFailures >= FatalBeginFrameFailureThreshold) {
            // Repeated begin failures also prevent retirement and after-swap jobs.
            failCurrentFrameFatally(QStringLiteral("Qt Quick Vulkan frame begin failed %1 times in a row")
                                        .arg(consecutiveBeginFrameFailures));
        } else {
            failCurrentFrame();
            qCWarning(lcWlRenderer) << "Skipping Vulkan output frame because QRhi beginOffscreenFrame failed"
                                    << "frameResult" << beginResult
                                    << "consecutiveFailures" << consecutiveBeginFrameFailures;
        }
        finishFrame({});
        return;
    }
    consecutiveBeginFrameFailures = 0;
    if (WVulkanTrace::enabled() && q->graphicsConfiguration().timestampsEnabled()) {
        // QRhi resolves the previous use of this frame slot at begin.
        const double seconds = rc()->commandBuffer()->lastCompletedGpuTime();
        if (seconds > 0)
            qCDebug(lcWlRenderHelper) << "VKTRACE completed-gpu-us" << qRound64(seconds * 1e6);
    }
    if (!textureSyncBatchDisabled) {
        WVulkanTrace::ScopedWork syncBatchWork(q, WVulkanTrace::Work::SyncBatch);
        if (WRenderHelper::beginTextureSyncBatch(rc(), m_renderer, !textureSyncQueueValidated)) {
            // Only use asynchronous staging after validating the shared queue.
            if (!textureSyncQueueValidated)
                WRenderHelper::setStageAsyncEnabled(m_renderer, true);
            textureSyncQueueValidated = true;
        } else {
            // Keep the immediate CPU wait without probing every frame.
            textureSyncBatchDisabled = true;
        }
    }
    WVulkanTrace::setFrameStage(q, WVulkanTrace::FrameStage::Sync);
    rc()->sync();

    WVulkanTrace::setFrameStage(q, WVulkanTrace::FrameStage::Recording);
    QQuickAnimatorController_advance(animationController.get());
    Q_EMIT q->beforeRendering();
    runAndClearJobs(&beforeRenderingJobs);

    auto needsCommit = doRenderOutputs(needsFrameOutput, outputs, forceRender);

    WVulkanTrace::setFrameStage(q, WVulkanTrace::FrameStage::AfterRenderingJobs);
    Q_EMIT q->afterRendering();
    runAndClearJobs(&afterRenderingJobs);

    WVulkanTrace::setFrameStage(q, WVulkanTrace::FrameStage::ReleaseRenderBuffers);
    if (!releaseRenderBuffers(needsCommit))
        failCurrentFrameFatally(QStringLiteral("Failed to release one or more Vulkan output render buffers"));

    WVulkanTrace::setFrameStage(q, WVulkanTrace::FrameStage::BeforeEndFrame);
    bool flushed;
    {
        WVulkanTrace::ScopedWork syncFlushWork(q, WVulkanTrace::Work::SyncFlush);
        flushed = WRenderHelper::flushTextureSyncBatch(m_renderer);
    }
    if (!flushed)
        failCurrentFrameFatally(QStringLiteral("Failed to synchronize Vulkan textures before submitting the Qt Quick frame"));

    // Qt must close every successfully begun frame, even on a sync error.
    // Otherwise subsequent frames and QRhi cleanup run with a recording open.
    const auto endResult = rc()->endFrameChecked();
    if (WSGBatchRenderer::failDamageStage("submit"))
        frameFailed = true;
    const bool vulkanFrameSubmitted = endResult == QRhi::FrameOpSuccess;
    bool vulkanFrameCompleted = flushed && vulkanFrameSubmitted;
    if (!vulkanFrameSubmitted) {
        if (flushed)
            failCurrentFrameFatally(endResult == QRhi::FrameOpDeviceLost
                                        ? QStringLiteral("Vulkan device was lost while submitting the Qt Quick frame")
                                        : QStringLiteral("Failed to submit the Vulkan Qt Quick frame"));
        else
            qCWarning(lcWlRenderer) << "Closing the unsynchronized Vulkan frame did not succeed either"
                                    << "frameResult" << endResult;
    }
    WVulkanTrace::setFrameStage(q, WVulkanTrace::FrameStage::AfterEndFrame);

    bool needSynchronousFinish = true;
    bool asyncAttempted = false;
    bool asyncAllOk = true;
    if (vulkanFrameSubmitted) {
        // On Qt 6.12 endOffscreenFrame() only submits. Use the exported frame
        // semaphore as the scanout fence when the whole frame is eligible;
        // otherwise fall back to the queue wait. The fallback covers state-only
        // frames
        // without a primary buffer, cursor content updates on outputs whose
        // cursor plane cannot take IN_FENCE_FD, and any output that failed the
        // one-time self-test.
        auto *rhi = rc()->rhi();
        const QByteArray deviceName = WRenderHelper::vulkanFrameFenceDeviceName(rhi);
        if (asyncCommitState != AsyncCommitState::Disabled
            && (!rhi || !WRenderHelper::vulkanFrameFenceReady(rhi))) {
            asyncCommitState = AsyncCommitState::Disabled;
            qCDebug(lcWlRenderer).noquote()
                << "Vulkan async fence: disabled"
                << "reason" << "frame-fence-unavailable"
                << "device" << deviceName;
        }

        wlr_drm_syncobj_timeline *frameFenceTimeline = nullptr;
        quint64 frameFencePoint = 0;
        const bool fenceValid = vulkanFrameCompleted
            && WRenderHelper::lastVulkanFrameFence(rhi, &frameFenceTimeline, &frameFencePoint);
        // The scanout timeline is not visible to a capture client or to CPU
        // readback. Only frames with one of these consumers need the wait.
        bool asyncEligible = fenceValid && doCommit && !frameFailed && !captureNeedsCompletion
            && WSGBatchRenderer::damageMode() != WSGBatchRenderer::DamageMode::Verify
            && asyncCommitState != AsyncCommitState::Disabled
            && !needsCommit.isEmpty();

        if (asyncEligible) {
            for (const auto &i : std::as_const(needsCommit)) {
                auto *helper = i.first;
                if (!helper->frameCurrent()) {
                    asyncEligible = false;
                    break;
                }
                const bool hasBuffer = i.second && i.second->currentBuffer();
                // wlroots rejects a wait timeline without a primary buffer.
                // Hardware layers are fine when the primary buffer is present:
                // libliftoff was already taught to require IN_FENCE_FD for the
                // layer planes in the probe test.
                if (!hasBuffer
                    && (helper->hasHardwareLayers()
                        || helper->cursorContentChangedThisFrame())) {
                    asyncEligible = false;
                    break;
                }
                if (helper->cursorContentChangedThisFrame()
                    && !helper->cursorInFenceSupported()) {
                    asyncEligible = false;
                    break;
                }
                // Mode/scale/transform changes are merged after the frame.
                // Keep them on the synchronous path so the one-time self-test
                // validates exactly the state that is committed.
                if (helper->hasExtraState() || helper->output()->attach_render_locks > 0) {
                    asyncEligible = false;
                    break;
                }
            }

            // The async path is only valid when at least one real output will
            // actually commit and wait on the frame timeline. An offscreen
            // viewport returns early from commit(), and an output whose
            // previous frame is still pending is skipped; taking the async
            // path for those alone would drop the historical GPU wait without
            // any scanout fence taking its place.
            if (asyncEligible) {
                bool willCommitOnscreen = false;
                for (const auto &i : std::as_const(needsCommit)) {
                    auto *helper = i.first;
                    if (!helper || helper->outputViewport()->offscreen())
                        continue;
                    if (!i.second || !i.second->currentBuffer())
                        continue;
                    if (forceRender || !helper->framePending()) {
                        willCommitOnscreen = true;
                        break;
                    }
                }
                asyncEligible = willCommitOnscreen;
            }
        }

        if (asyncEligible) {
            bool asyncFenceUsed = false;
            for (const auto &i : std::as_const(needsCommit)) {
                if (i.second && i.second->currentBuffer()) {
                    i.first->setWaitTimeline(frameFenceTimeline, frameFencePoint);
                    asyncFenceUsed = true;
                }
            }
            if (!asyncFenceUsed) {
                // A state-only cursor move or an empty frame has no primary
                // buffer to attach the wait timeline to. Keep it synchronous
                // and leave Candidate untouched so a later real frame can
                // still validate the fence path.
                for (const auto &i : std::as_const(needsCommit))
                    i.first->clearWaitTimeline();
                asyncEligible = false;
            }

            if (asyncEligible && asyncCommitState == AsyncCommitState::Candidate) {
                qCDebug(lcWlRenderer) << "Vulkan frame fence: validating async scanout";
                bool testOk = true;
                for (const auto &i : std::as_const(needsCommit)) {
                    if (!i.second || !i.second->currentBuffer())
                        continue;
                    // d->state gets its buffer in commit(), which runs after
                    // this self-test. Test a copy with the primary buffer and
                    // the same wait timeline instead.
                    wlr_output_layer_state_array noLayers;
                    if (!i.first->testCommit(i.second->currentBuffer(), noLayers,
                                             frameFenceTimeline, frameFencePoint)) {
                        testOk = false;
                        break;
                    }
                }
                if (!testOk) {
                    for (const auto &i : std::as_const(needsCommit))
                        i.first->clearWaitTimeline();
                    asyncEligible = false;
                    asyncCommitState = AsyncCommitState::Disabled;
                    WRenderHelper::disableVulkanFrameFence(rhi);
                    qCDebug(lcWlRenderer).noquote()
                        << "Vulkan async fence: disabled"
                        << "reason" << "wlr-output-test-failed"
                        << "device" << deviceName;
                }
            }
        }

        if (asyncEligible) {
            needSynchronousFinish = false;
            asyncAttempted = true;
        } else {
            for (const auto &i : std::as_const(needsCommit))
                i.first->clearWaitTimeline();
        }

        // Qt 6.12's endOffscreenFrame() only submits. Any frame that cannot
        // use the scanout fence must wait for the queue before the output
        // commit and render-buffer release.
        if (needSynchronousFinish) {
            if (auto *rhi = rc()->rhi(); rhi && rhi->backend() == QRhi::Vulkan) {
                WVulkanTrace::ScopedWork wait(q, WVulkanTrace::Work::GpuWait);
                const auto waitResult = rhi->finish();
                if (waitResult != QRhi::FrameOpSuccess) {
                    failCurrentFrameFatally(
                        waitResult == QRhi::FrameOpDeviceLost
                            ? QStringLiteral("Vulkan device was lost while waiting for the Qt Quick frame")
                            : QStringLiteral("Failed to wait for the Qt Quick Vulkan frame"));
                }
            }
        }
    }

    if (vulkanFrameCompleted && !frameFailed) {
        // endFrame() has completed and, on Qt 6.12, the queue wait above has
        // already finished. The cursor buffer is therefore safe to install
        // before this frame's output commit. Keeping set_cursor() synchronous
        // with the commit is important: deferring it to the next QRhi slot
        // would let the commit below clear the cursor pending flag while the
        // cursor plane still had the previous buffer, and a frame with no
        // successor could then leave the new cursor uninstalled.
        for (auto helper : std::as_const(outputs)) {
            if (helper->frameCurrent())
                helper->flushPendingHardwareCursor();
        }
    }

    QList<QPointer<WOutput>> committedOutputs;
    bool asyncCommitPerformed = false;
    WVulkanTrace::setFrameStage(q, WVulkanTrace::FrameStage::OutputCommit);
    if (doCommit || frameFailed) {
        const bool allowCommit = doCommit && !frameFailed;
        committedOutputs.reserve(needsCommit.size());
        for (const auto &i : std::as_const(needsCommit)) {
            auto *output = i.first->WOutputHelper::output();
            const bool ready = allowCommit && output && i.first->frameCurrent() && (!i.second || (sourcesReady(i.first)
                && (!i.second->currentBuffer() || i.second->confirmContent())));
            bool retry = allowCommit;
            if (ready && (forceRender || Q_UNLIKELY(!i.first->framePending()))) {
                const quint32 sequenceBefore = output->handle()->commit_seq;
                asyncCommitPerformed = true;
                const bool commitOk = i.first->commit(i.second) && i.first->outputViewport();
                retry = !commitOk;
                if (asyncAttempted)
                    asyncAllOk = asyncAllOk && commitOk;
                if (Q_LIKELY(commitOk))
                    i.first->clearPendingHardwareCursorCommit();
                if (i.first->outputViewport())
                    WVulkanTrace::outputCommitted(q, output->handle(), sequenceBefore, commitOk);
                if (Q_LIKELY(commitOk)) {
                    // Make sure the output is still valid after commit
                    if (Q_LIKELY(needsFrameOutput)) {
                        Q_ASSERT(output->handle() == needsFrameOutput);
                        if (committedOutputs.isEmpty())
                            committedOutputs.append(output);
                    } else if (!committedOutputs.contains(output)) {
                        committedOutputs.append(output);
                    }
                }
            } else {
                clearPresentationFeedbackForOutput(output);
            }

            if (i.second && i.second->currentBuffer()) {
                i.second->endRender(ready && i.first->frameCurrent());
            }

            i.first->resetState();
            if (retry && i.first->outputViewport()) {
                invalidateMirrors(i.first);
                i.first->retryRender();
            }
        }
    } else {
        // Offscreen frames still have to unlock their swapchain buffers.
        for (const auto &i : std::as_const(needsCommit)) {
            if (i.second && i.second->currentBuffer())
                i.second->endRender(i.first->frameCurrent() && i.second->confirmContent());
            i.first->resetState();
        }
        clearPresentationFeedback();
    }

    if (asyncAttempted && !asyncCommitPerformed)
        asyncAttempted = false;

    if (asyncAttempted) {
        if (asyncAllOk) {
            if (asyncCommitState != AsyncCommitState::Enabled) {
                qCDebug(lcWlRenderer).noquote()
                    << "Vulkan async fence: enabled"
                    << "device" << WRenderHelper::vulkanFrameFenceDeviceName(rc()->rhi());
            }
            asyncCommitState = AsyncCommitState::Enabled;
        } else {
            asyncCommitState = AsyncCommitState::Disabled;
            auto *rhi = rc()->rhi();
            const QByteArray deviceName = WRenderHelper::vulkanFrameFenceDeviceName(rhi);
            WRenderHelper::disableVulkanFrameFence(rhi);
            qCWarning(lcWlRenderer).noquote()
                << "Vulkan async fence: disabled"
                << "reason" << "commit-failed"
                << "device" << deviceName;
        }
    }

    if (vulkanFrameCompleted) {
        // Run retirement only after output commit/reset has transferred or
        // dropped every buffer reference, so imported QRhi wrappers are
        // destroyed before their wlroots textures and buffer locks are
        // released. Qt 6.12 detaches the QRhi wrappers and defers the
        // wlroots-side release to the slot retirement queue.
        cleanupRetiredRenderResources(false);
        // The per-frame alias lists are CPU-only recording state. Their
        // barriers are already in the submitted command buffers, so dropping
        // them now is safe even when the GPU is still executing the frame.
        WRenderHelper::resetVulkanFrameAliasLists(m_renderer);
    }
    finishFrame(committedOutputs);
    if (vulkanFrameCompleted) {
        runAndClearJobs(&afterSwapJobs);
        // The frame is submitted; synchronous frames already waited in
        // finish(). The cleanup jobs above queued the remaining QRhi image-view
        // releases. Force them out now, then
        // run every wlroots-side retirement instead of holding client buffers
        // for another one or two frame slots. This is a second queue-idle
        // wait, but the queue is already idle at this point and it removes
        // one full frame of buffer retention from the compositor's latency.
        // Async frames skip this deliberately: the slot retirement queue drains
        // at the next beginOffscreenFrame() after that slot's fence.
        if (needSynchronousFinish) {
            if (auto *rhi = rc()->rhi(); rhi && rhi->backend() == QRhi::Vulkan)
                WRenderHelper::finishVulkanRetirements(rhi);
        }
    }
}


static QQuickRenderControl *createOutputRenderControl()
{
    WSGContext::ensureInstalled();
    return new RenderControl();
}

// TODO: Support QWindow::setCursor
WOutputRenderWindow::WOutputRenderWindow(QObject *parent)
    : QQuickWindow(*new WOutputRenderWindowPrivate(this), createOutputRenderControl())
{
    setObjectName(QW::RenderWindow::id());

    if (parent)
        QObject::setParent(parent);

    connect(contentItem(), &QQuickItem::widthChanged, this, &WOutputRenderWindow::widthChanged);
    connect(contentItem(), &QQuickItem::heightChanged, this, &WOutputRenderWindow::heightChanged);
    // renderwindow inherits qquickwindow, default no focusscope-isolation & no focus on contentItem(QQuickRootItem) when startup
    // setFocus(true) to deliver focus to children on startup,
    // set focusscope to persist & restore in-scope focusItem, even after other item takes away the focus
    // see [QQuickApplicationWindow](qt6/qtdeclarative/src/quicktemplates/qquickapplicationwindow.cpp)
    contentItem()->setFlag(QQuickItem::ItemIsFocusScope);
    contentItem()->setFocus(true);

    // Treeland composes a 2D scene in painter order. Disabling Qt Quick's 2D
    // depth buffer removes the full-screen depth/stencil clear from every
    // partial pass and avoids allocating a depth attachment unless a clip
    // actually needs stencil. Stencil clips still get a depth-stencil target
    // from Renderer::needsDepthStencil().
    QQuickGraphicsConfiguration graphicsConfig = graphicsConfiguration();
    graphicsConfig.setDepthBufferFor2D(false);
    // Keep the QRhi pipeline cache between compositor runs. Qt stores it in
    // the application cache directory and validates the QRhi/backend/driver/
    // device/UUID header before feeding it to the Vulkan driver, so a stale
    // cache after a Qt or driver update is ignored. Set this before
    // initRCWithRhi() creates the QRhi. The GLES2 backend keeps its previous
    // configuration untouched.
    if (QQuickWindow::graphicsApi() == QSGRendererInterface::Vulkan)
        graphicsConfig.setAutomaticPipelineCache(true);
    setGraphicsConfiguration(graphicsConfig);

    qGuiApp->installEventFilter(this);
}

WOutputRenderWindow::~WOutputRenderWindow()
{
    Q_D(WOutputRenderWindow);
    const auto *rhi = renderControl()->rhi();
    const bool vulkan = rhi && rhi->backend() == QRhi::Vulkan;
    if (vulkan)
        WVulkanTrace::windowDestroyed(this);
    // Drop frame/needs_frame listeners while outputs are still usable;
    // ~WListenerOwner teardowns cross-object groups automatically.
    d->listenerOwner.reset();
    qGuiApp->removeEventFilter(this);

    renderControl()->disconnect(this);
    // Move every already-retired BufferData/swapchain into the slot queue
    // before the scene graph starts tearing down its QRhi objects. Qt 6.12
    // does not wait in endOffscreenFrame(), and QRhi still defers image-view
    // release to its own queue.
    if (vulkan)
        d->cleanupRetiredRenderResources(true);
    renderControl()->invalidate();
    // invalidate() queued the scene graph's QRhi releases. Wait the device and
    // let QRhi force-execute them before the render control destroys the QRhi,
    // then release every wlroots image/buffer kept by the frame retirement
    // queue.
    if (auto *rhi = renderControl()->rhi();
        rhi && rhi->backend() == QRhi::Vulkan) {
        WRenderHelper::finishVulkanRetirements(rhi);
        WRenderHelper::resetVulkanFrameFence(rhi);
    }
    delete renderControl();
    // finishVulkanRetirements() parks cleanups when QRhi is inside its own
    // runCleanup(); once the render control released the QRhi, the native
    // image views are gone and the wlroots-side releases are safe.
    if (vulkan)
        WRenderHelper::flushDeferredVulkanCleanups();
}

QQuickRenderControl *WOutputRenderWindow::renderControl() const
{
    auto wd = QQuickWindowPrivate::get(this);
    return wd->renderControl;
}

void WOutputRenderWindow::attach(WOutputViewport *output)
{
    Q_D(WOutputRenderWindow);

    if (output->objectName() == PRIVATE_WOutputViewport)
        return;

    Q_ASSERT(output->output());
    const bool containsOutput = d->containsOutput(output->output());
    auto newOutput = new OutputHelper(output, this, true);
    d->outputs << newOutput;
    d->sortOutputs();

    if (!wlr_output_is_drm(newOutput->output())) {
        if (d->asyncCommitState != WOutputRenderWindowPrivate::AsyncCommitState::Disabled) {
            const auto previousState = d->asyncCommitState;
            d->asyncCommitState = WOutputRenderWindowPrivate::AsyncCommitState::Disabled;
            auto *rhi = d->rc()->rhi();
            qCDebug(lcWlRenderer).noquote()
                << "Vulkan async fence: disabled"
                << "reason" << "not-drm-output"
                << "device" << WRenderHelper::vulkanFrameFenceDeviceName(rhi);
            if (rhi) {
                // Candidate means no frame has been fenced yet. The timeline
                // was only created by the device probe, so destroy it instead
                // of keeping a scanout timeline for a non-DRM window. Enabled
                // may have a commit in flight; only stop creating new fences
                // and let the destructor tear it down after the queue is idle.
                if (previousState == WOutputRenderWindowPrivate::AsyncCommitState::Candidate)
                    WRenderHelper::resetVulkanFrameFence(rhi);
                else
                    WRenderHelper::disableVulkanFrameFence(rhi);
            }
        }
    } else if (d->asyncCommitState == WOutputRenderWindowPrivate::AsyncCommitState::Enabled) {
        // A new DRM output must pass its own first-frame validation before the
        // whole window returns to the async path.
        d->asyncCommitState = WOutputRenderWindowPrivate::AsyncCommitState::Candidate;
    }

    if (d->m_renderer) {
        auto wlrOut = newOutput->output();
        if (wlrOut->renderer != d->m_renderer)
            wlr_output_init_render(wlrOut, d->m_allocator, d->m_renderer);
        Q_EMIT outputViewportInitialized(output);
    }

    if (!containsOutput) {
        auto *wlrOut = newOutput->output();
        auto *woutput = output->output();
        auto *owner = d->listenerOwner.get();
        // On hot-unplug WBackend deletes WOutput from the native destroy
        // callback; ~WOutput::teardown() drops this owner group before
        // wlr_output_finish asserts empty frame/needs_frame lists.
        // Only render the output whose frame event fired. Explicit render()
        // calls still scan all outputs.
        woutput->listeners(owner)->add(&wlrOut->events.frame, this, [d, wlrOut] {
            d->doRender(wlrOut, d->outputs, false, true);
        });
        woutput->listeners(owner)->add(&wlrOut->events.needs_frame, woutput,
                                       &WOutput::scheduleFrame);
    }

    if (!d->isInitialized())
        return;

    d->updateSceneDPR();
    d->init(newOutput);
    newOutput->update();

    if (!newOutput->layers().isEmpty()) {
        if (auto od = WOutputViewportPrivate::get(output)) {
            od->notifyLayersChanged();
            od->notifyHardwareLayersChanged();
        }
    }
}

void WOutputRenderWindow::detach(WOutputViewport *output)
{
    if (output->objectName() == PRIVATE_WOutputViewport)
        return;

    Q_D(WOutputRenderWindow);

    int index = d->indexOfOutputHelper(output);
    Q_ASSERT(index >= 0);

    QList<QPointer<WOutputLayer>> hardware;
    for (auto *layer : hardwareLayers(output))
        hardware.append(layer);
    auto outputHelper = d->outputs.takeAt(index);
    d->sortOutputs();
    const auto hasLayer = !outputHelper->layers().isEmpty();

    // During destruction, ~WOutputRenderWindow() already reset
    // listenerOwner — teardown() removed all listener groups from every
    // WOutput. Calling removeListeners here is redundant and triggers
    // "no listener group" warnings (or Q_ASSERT on null owner).
    if (!d->inDestructor) {
        if (auto *woutput = output->output(); woutput && !d->containsOutput(woutput))
            woutput->removeListeners(d->listenerOwner.get());
    }

    outputHelper->invalidate();
    outputHelper->deleteLater();
    for (const auto &layer : std::as_const(hardware)) {
        if (layer)
            layer->setInHardware(output, false);
    }

    if (d->inDestructor || !d->isInitialized())
        return;

    d->updateSceneDPR();

    if (hasLayer) {
        if (auto od = WOutputViewportPrivate::get(output)) {
            od->notifyLayersChanged();
            od->notifyHardwareLayersChanged();
        }
    }
}

void WOutputRenderWindow::attach(WOutputLayer *layer, WOutputViewport *output)
{
    Q_D(WOutputRenderWindow);

    auto wapper = d->ensureOutputLayer(layer);
    Q_ASSERT(!wapper->outputs().contains(output));
    wapper->outputs().append(output);

    auto outputHelper = d->getOutputHelper(output);
    if (outputHelper)
        outputHelper->attachLayer(wapper);

    if (auto od = WOutputViewportPrivate::get(output)) {
        od->notifyLayersChanged();
        od->notifyHardwareLayersChanged();
    }
}

void WOutputRenderWindow::attach(WOutputLayer *layer, WOutputViewport *output,
                                 WOutputViewport *mapFrom, QQuickItem *mapTo)
{
    Q_ASSERT(mapTo->window() == this);

    attach(layer, output);
    Q_D(WOutputRenderWindow);

    OutputLayer *wapper = d->getOutputLayer(layer);
    Q_ASSERT(wapper);

    OutputHelper *helper = d->getOutputHelper(output);
    Q_ASSERT(helper);

    auto layerData = helper->getLayer(wapper);
    Q_ASSERT(layerData);

    layerData->mapFrom = d->getOutputHelper(mapFrom);
    Q_ASSERT(layerData->mapFrom);
    layerData->mapFromLayer = layerData->mapFrom->getLayer(wapper);
    Q_ASSERT(layerData->mapFromLayer);
    layerData->mapTo = mapTo;
}

void WOutputRenderWindow::detach(WOutputLayer *layer, WOutputViewport *output)
{
    Q_D(WOutputRenderWindow);

    Q_ASSERT(d->indexOfOutputLayer(layer) >= 0);
    auto wapper = d->ensureOutputLayer(layer);
    Q_ASSERT(wapper->outputs().contains(output));
    wapper->outputs().removeOne(output);

    auto outputHelper = d->getOutputHelper(output);
    if (outputHelper && outputHelper->getLayer(wapper)) {
        layer->disconnect(outputHelper);
        outputHelper->detachLayer(wapper);
    }
    // beforeRender() visits every wrapper. The QML object can be destroyed
    // as soon as the last viewport detaches, including during mirror promotion.
    if (wapper->outputs().isEmpty()) {
        d->layers.removeOne(wapper);
        delete wapper;
    }
    layer->setInHardware(output, false);
    if (!outputHelper)
        return;

    if (auto od = WOutputViewportPrivate::get(output)) {
        od->notifyLayersChanged();
        od->notifyHardwareLayersChanged();
    }
}

QList<WOutputLayer *> WOutputRenderWindow::layers(const WOutputViewport *output) const
{
    Q_D(const WOutputRenderWindow);

    QList<WOutputLayer*> list;

    int index = d->indexOfOutputHelper(output);
    Q_ASSERT(index >= 0);
    OutputHelper *helper = d->outputs.at(index);

    for (auto l : std::as_const(helper->layers()))
        list << l->layer->layer;

    return list;
}

QList<WOutputLayer *> WOutputRenderWindow::hardwareLayers(const WOutputViewport *output) const
{
    Q_D(const WOutputRenderWindow);

    QList<WOutputLayer*> list;

    int index = d->indexOfOutputHelper(output);
    Q_ASSERT(index >= 0);
    OutputHelper *helper = d->outputs.at(index);

    for (auto l : std::as_const(helper->layers()))
        if (l->layer->layer->inOutputsByHardware().contains(output))
            list << l->layer->layer;

    return list;
}

WOutputHelper *WOutputRenderWindow::getOutputHelper(WOutputViewport *output) const
{
    Q_D(const WOutputRenderWindow);
    return d->getOutputHelper(output);
}


void WOutputRenderWindow::init(wlr_renderer *renderer, wlr_allocator *allocator)
{
    Q_D(WOutputRenderWindow);
    Q_ASSERT(!d->m_renderer);
    Q_ASSERT(!d->m_allocator);
    Q_ASSERT(renderer);
    Q_ASSERT(allocator);

    d->m_renderer = renderer;
    d->m_allocator = allocator;

    for (auto output : std::as_const(d->outputs)) {
        auto wlrOut = output->output();
        if (wlrOut->renderer != d->m_renderer)
            wlr_output_init_render(wlrOut, d->m_allocator, d->m_renderer);
        Q_EMIT outputViewportInitialized(output->outputViewport());
    }

    if (d->componentCompleted) {
        d->init();
    }
}

wlr_renderer *WOutputRenderWindow::renderer() const
{
    Q_D(const WOutputRenderWindow);
    return d->m_renderer;
}

wlr_allocator *WOutputRenderWindow::allocator() const
{
    Q_D(const WOutputRenderWindow);
    return d->m_allocator;
}

void WOutputRenderWindow::setPresentation(WPresentation *presentation)
{
    Q_D(WOutputRenderWindow);
    d->m_presentation = presentation;
    if (!presentation)
        d->clearPresentationFeedback();
}

void WOutputRenderWindow::markSurfaceTexturedForPresentation(WSurface *surface)
{
    Q_D(WOutputRenderWindow);
    d->markSurfaceTexturedForPresentation(surface);
}

bool WOutputRenderWindow::tryMoveHardwareCursor(WOutput *output, QQuickItem *cursorItem)
{
    Q_D(WOutputRenderWindow);
    if (!output || !cursorItem)
        return false;

    auto *quickCursor = qobject_cast<WQuickCursor *>(cursorItem);
    if (!quickCursor)
        return false;

    for (auto *helper : std::as_const(d->outputs)) {
        if (!helper || !helper->outputViewport() || helper->outputViewport()->output() != output)
            continue;
        if (helper->moveHardwareCursorForPosition(quickCursor))
            return true;
        // The detached Vulkan item doesn't dirty QML on motion. Asking for
        // a frame alone would just re-commit state over the old cursor.
        if (d->graphicsApi() == QSGRendererInterface::Vulkan)
            helper->update();
        return false;
    }

    return false;
}

bool WOutputRenderWindow::prepareTextureSamplingForRenderPass(wlr_buffer *currentBuffer,
                                                              const QVector<WSGTextureProvider *> &activeProviders,
                                                              const char *purpose,
                                                              int sourceIndex,
                                                              QVector<wlr_texture *> *preparedTextures)
{
    Q_D(WOutputRenderWindow);
    return d->prepareTextureSamplingForRenderPass(currentBuffer,
                                                  activeProviders,
                                                  purpose,
                                                  sourceIndex,
                                                  preparedTextures);
}

bool WOutputRenderWindow::prepareTextureForCurrentRenderPass(wlr_texture *texture,
                                                             wlr_buffer *sampledBuffer,
                                                             const char *purpose)
{
    Q_D(WOutputRenderWindow);
    return d->prepareTextureForCurrentRenderPass(texture, sampledBuffer, purpose);
}

bool WOutputRenderWindow::finishTextureSamplingForRenderPass(const QVector<wlr_texture *> &preparedTextures,
                                                             const char *purpose,
                                                             int sourceIndex)
{
    Q_D(WOutputRenderWindow);
    return d->finishTextureSamplingForRenderPass(preparedTextures, purpose, sourceIndex);
}

WBufferRenderer *WOutputRenderWindow::currentRenderer() const
{
    Q_D(const WOutputRenderWindow);
    return d->rendererList.isEmpty() ? nullptr : d->rendererList.top();
}

bool WOutputRenderWindow::inRendering() const
{
    Q_D(const WOutputRenderWindow);
    return d->inRendering;
}

bool WOutputRenderWindow::frameRenderingFailed() const
{
    Q_D(const WOutputRenderWindow);
    return d->frameFailed;
}

void WOutputRenderWindow::retrySurfaceImport(QQuickItem *item)
{
    Q_D(WOutputRenderWindow);
    // Sync is shared by all passes. Do not publish a frame with a missing
    // surface, including to a capture. Dirty the item outside updatePaintNode
    // so Qt doesn't consume the retry while draining the current dirty list.
    if (d->inRendering) {
        d->failCurrentFrame();
        connect(this, &WOutputRenderWindow::renderEnd, item, &QQuickItem::update,
                Qt::SingleShotConnection);
    } else {
        QMetaObject::invokeMethod(item, &QQuickItem::update, Qt::QueuedConnection);
    }
}

void WOutputRenderWindow::requireCaptureCompletion()
{
    Q_D(WOutputRenderWindow);
    d->captureNeedsCompletion = true;
}

void WOutputRenderWindow::setRenderEnabled(bool enabled) {
    Q_D(WOutputRenderWindow);
    if (d->renderEnabled == enabled)
        return;
    d->renderEnabled = enabled;
    invalidateOutputContents();
}

void WOutputRenderWindow::invalidateOutputContents()
{
    Q_D(WOutputRenderWindow);
    // A capture recorded before a session/lock transition is stale too.
    if (d->inRendering)
        d->failCurrentFrame();
    for (auto *helper : std::as_const(d->outputs)) {
        helper->invalidateContents();
        if (d->renderEnabled)
            helper->update();
    }
}

QList<QPointer<QQuickItem>> WOutputRenderWindow::paintOrderItemList(QQuickItem *root, std::function<bool(QQuickItem*)> filter)
{
    QStack<QQuickItem *> nodes;
    QList<QPointer<QQuickItem>> result;
    nodes.push(root);
    while (!nodes.isEmpty()){
        auto node = nodes.pop();
        if (!node)
            continue;
        if (!filter || filter(node)) {
            result.append(node);
        }
        auto childItems = QQuickItemPrivate::get(node)->paintOrderChildItems();
        for (auto child = childItems.crbegin(); child != childItems.crend(); child++) {
            nodes.push(*child);
        }
    }
    return result;
}

bool WOutputRenderWindow::disableLayers() const
{
    Q_D(const WOutputRenderWindow);
    return d->disableLayers;
}

void WOutputRenderWindow::setDisableLayers(bool newDisableLayers)
{
    Q_D(WOutputRenderWindow);
    if (d->disableLayers == newDisableLayers)
        return;
    d->disableLayers = newDisableLayers;
    d->scheduleDoRender();
    Q_EMIT disableLayersChanged();
}

void WOutputRenderWindow::render()
{
    Q_D(WOutputRenderWindow);
    d->doRender(nullptr, d->outputs, false, true);
}

void WOutputRenderWindow::render(WOutputViewport *output, bool doCommit)
{
    Q_D(WOutputRenderWindow);
    int index = d->indexOfOutputHelper(output);
    if (index < 0)
        return;

    d->doRender(nullptr, {d->outputs.at(index)}, true, doCommit);
}

void WOutputRenderWindow::update()
{
    Q_D(WOutputRenderWindow);
    for (auto o : std::as_const(d->outputs))
        o->update();
}

void WOutputRenderWindow::update(WOutputViewport *output)
{
    Q_D(WOutputRenderWindow);
    int index = d->indexOfOutputHelper(output);
    Q_ASSERT(index >= 0);
    d->outputs.at(index)->update();
}

qreal WOutputRenderWindow::width() const
{
    return contentItem()->width();
}

qreal WOutputRenderWindow::height() const
{
    return contentItem()->height();
}

void WOutputRenderWindow::setWidth(qreal arg)
{
    QQuickWindow::setWidth(arg);
    contentItem()->setWidth(arg);
}

void WOutputRenderWindow::setHeight(qreal arg)
{
    QQuickWindow::setHeight(arg);
    contentItem()->setHeight(arg);
}

void WOutputRenderWindow::markItemClipRectDirty(QQuickItem *item)
{
    class MarkItemClipRectDirtyJob : public QRunnable
    {
    public:
        MarkItemClipRectDirtyJob(QQuickItem *item)
            : item(item) { }
        void run() override {
            if (!item)
                return;
            auto d = QQuickItemPrivate::get(item);
            if (auto clip = d->clipNode()) {
                clip->setClipRect(item->clipRect());
                clip->update();
            }
        }
        QPointer<QQuickItem> item;
    };

    // Delay clean the qt rhi textures.
    scheduleRenderJob(new MarkItemClipRectDirtyJob(item),
                      QQuickWindow::AfterSynchronizingStage);
}

void WOutputRenderWindow::classBegin()
{
    Q_D(WOutputRenderWindow);
    d->componentCompleted = false;
}

void WOutputRenderWindow::componentComplete()
{
    Q_D(WOutputRenderWindow);
    d->componentCompleted = true;

    if (d->m_renderer)
        d->init();
}

bool WOutputRenderWindow::event(QEvent *event)
{
    if (QW::RenderWindow::beforeDisposeEventFilter(this, event)) {
        event->accept();
        QW::RenderWindow::afterDisposeEventFilter(this, event);
        return true;
    }

    bool isAccepted = QQuickWindow::event(event);
    if (QW::RenderWindow::afterDisposeEventFilter(this, event))
        return true;

    return isAccepted;
}

bool WOutputRenderWindow::eventFilter(QObject *watched, QEvent *event)
{
    if (event->isInputEvent() && watched->isQuickItemType()) {
        auto ie = static_cast<QInputEvent*>(event);
        auto seat = WSeat::fromInputEvent(ie);
        if (!seat) return true;
        if (seat->filterEventBeforeDisposeStage(qobject_cast<QQuickItem*>(watched), ie))
            return true;
    }

    return QQuickWindow::eventFilter(watched, event);
}

WAYLIB_SERVER_END_NAMESPACE

#include "moc_woutputrenderwindow.cpp"
