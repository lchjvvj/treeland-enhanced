// Copyright (C) 2023-2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include <wscopedvalue.h>
#include <wpointer.h>
#include "wbufferrenderer_p.h"
#include "wsgdamageframe_p.h"
#include <QScopedValueRollback>
#include "wayliblogging.h"
#include "wrenderhelper.h"
#include "wrenderbufferblitter.h"
#include "wqmlhelper_p.h"
#include "woutputviewport_p.h"
#include "wtools.h"
#include "wsgtextureprovider.h"
#include "private/wprivateaccessor_p.h"
#include "wsgbatchrenderer_p.h"
#include "utils/private/wvulkantrace_p.h"

#include <wlr_all.h>

#include <QSGImageNode>
#include <QSGSimpleRectNode>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QVarLengthArray>

#include <private/qsgsoftwarerenderer_p.h>
#include <private/qsgsoftwarerenderablenodeupdater_p.h>
#include <private/qsgsoftwarerenderablenode_p.h>
#include <private/qsgplaintexture_p.h>
#include <private/qquickitem_p.h>
#include <private/qsgdefaultrendercontext_p.h>
#include <private/qsgrenderer_p.h>
#include <private/qrhi_p.h>
#ifndef QT_NO_OPENGL
#include <private/qrhigles2_p.h>
#include <private/qopenglcontext_p.h>
#endif

#include <pixman.h>
#include <drm_fourcc.h>
#include <xf86drm.h>

#if QT_VERSION < QT_VERSION_CHECK(6, 12, 0)
#error "Waylib requires Qt 6.12 or newer"
#endif

using QSGAbsSoftRenderer_NodesMap = QHash<QSGNode*, QSGSoftwareRenderableNode*>;
W_DECLARE_PRIVATE_MEMBER(QSGAbsSoftRenderer_m_nodes_tag, QSGAbstractSoftwareRenderer, m_nodes, QSGAbsSoftRenderer_NodesMap);
W_DECLARE_PRIVATE_MEMBER(QSGAbsSoftRenderer_m_background_tag, QSGAbstractSoftwareRenderer, m_background, QSGSimpleRectNode*);
W_DECLARE_PRIVATE_MEMBER(QSGAbsSoftRenderer_m_dirtyRegion_tag, QSGAbstractSoftwareRenderer, m_dirtyRegion, QRegion);
W_DECLARE_PRIVATE_MEMBER(QSGSoftRenderableNode_m_hasClipRegion_tag, QSGSoftwareRenderableNode, m_hasClipRegion, bool);
W_DECLARE_PRIVATE_MEMBER(QSGSoftRenderableNode_m_opacity_tag, QSGSoftwareRenderableNode, m_opacity, float);

WAYLIB_SERVER_BEGIN_NAMESPACE

inline static WImageRenderTarget *getImageFrom(const QQuickRenderTarget &rt)
{
    auto d = QQuickRenderTargetPrivate::get(&rt);
    Q_ASSERT(d->type == QQuickRenderTargetPrivate::Type::PaintDevice);
    return static_cast<WImageRenderTarget*>(d->u.paintDevice);
}

static const wlr_drm_format *pickFormat(wlr_renderer *renderer, uint32_t format)
{
    const auto *format_set = WRenderHelper::renderFormats(renderer);
    if (!format_set)
        return nullptr;

    return wlr_drm_format_set_get(format_set, format);
}

static void applyTransform(QSGSoftwareRenderer *renderer, const QTransform &t)
{
    if (t.isIdentity())
        return;

    auto nodeIter = W_PRIVATE_MEMBER(*renderer, QSGAbsSoftRenderer_m_nodes_tag{}).begin();
    while (nodeIter != W_PRIVATE_MEMBER(*renderer, QSGAbsSoftRenderer_m_nodes_tag{}).end()) {
        auto node = *nodeIter;
        node->setTransform(node->transform() * t);

        if (W_PRIVATE_MEMBER(*node, QSGSoftRenderableNode_m_hasClipRegion_tag{}))
            node->setClipRegion(t.map(node->clipRegion()), true);

        ++nodeIter;
    }
}

// A scanout DMA-BUF may still belong to the display or have been acquired for
// the next frame. Never import it a second time as a sampled Vulkan image.
// A mirror keeps its own QRhi image on the same queue. Copy before the foreign
// release and let QRhi order subsequent sampling, including on a slower output.
class Q_DECL_HIDDEN VulkanMirrorProvider final : public QSGTextureProvider
{
public:
    VulkanMirrorProvider()
    {
        image.setOwnsTexture(false);
        image.setHasAlphaChannel(false);
    }

    ~VulkanMirrorProvider() override { reset(); }
    QSGTexture *texture() const override { return copy ? &image : nullptr; }

    void reset()
    {
        if (!copy)
            return;
        image.setTexture(nullptr);
        std::exchange(copy, nullptr)->deleteLater();
        Q_EMIT textureChanged();
    }

    bool publish(QRhiCommandBuffer *cb, QRhiTexture *src)
    {
        if (!src || !src->flags().testFlag(QRhiTexture::UsedAsTransferSource)
            || src->sampleCount() != 1)
            return false;
        auto *rhi = src->rhi();
        const auto flags = src->flags() & QRhiTexture::sRGB;
        if (!copy || copy->rhi() != rhi || copy->pixelSize() != src->pixelSize()
            || copy->format() != src->format() || copy->flags() != flags) {
            std::unique_ptr<QRhiTexture> next(rhi->newTexture(src->format(), src->pixelSize(), 1, flags));
            if (!next->create())
                return false;
            image.setTexture(next.get());
            image.setTextureSize(next->pixelSize());
            if (copy)
                copy->deleteLater();
            copy = next.release();
        }
        auto *updates = rhi->nextResourceUpdateBatch();
        updates->copyTexture(copy, src);
        cb->resourceUpdate(updates);
        Q_EMIT textureChanged();
        return true;
    }

private:
    mutable QSGPlainTexture image;
    QRhiTexture *copy = nullptr;
};

WBufferRenderer::WBufferRenderer(QQuickItem *parent)
    : QQuickItem(parent)
    , m_cacheBuffer(true)
    , m_hideSource(false)
{
    // ensure graphical resources are released before scene graph is invalidated
    // since WBufferRenderer's ItemHasContent bit is unset
    // the invalidateSceneGraph slot will not be called through QQuickWindowPrivate::cleanupNodesOnShutdown
    QMetaObject::Connection windowConn;
    if (window())
        windowConn = connect(window(), &QQuickWindow::sceneGraphInvalidated, this, &WBufferRenderer::invalidateSceneGraph);
    connect(this, &QQuickItem::windowChanged, this, [this, windowConn](auto *window) mutable {
        disconnect(windowConn);
        if (window)
            windowConn = connect(window, &QQuickWindow::sceneGraphInvalidated, this, &WBufferRenderer::invalidateSceneGraph);
    });
}

WBufferRenderer::~WBufferRenderer()
{
    cleanTextureProvider();
    resetSources();
    cleanupRetiredResources(true);

    delete m_renderHelper;
}

void WBufferRenderer::retireSwapchain(wlr_swapchain *swapchain, bool defer)
{
    if (!swapchain)
        return;
    invalidateDamage();

    if (!defer) {
        wlr_swapchain_destroy(swapchain);
        return;
    }

    // The old swapchain owns every wlroots buffer that was cached for it. A
    // size change already resets WRenderHelper's cache through setSize(), but
    // a format-only change does not. Retire the cached BufferData here so the
    // QRhi image views are destroyed (and their deferred release queued) while
    // the old swapchain's VkImages are still alive.
    if (m_renderHelper)
        m_renderHelper->invalidateRenderBuffers();

    m_retiredSwapchains.append(swapchain);
}

void WBufferRenderer::cleanupRetiredResources(bool force)
{
    if (m_renderHelper)
        m_renderHelper->cleanupRetiredRenderResources(force);

    // QRhi defers native image-view release to the next
    // executeDeferredReleases(), and Qt 6.12 submits without waiting. Destroy
    // the swapchain only after the slot that
    // last used it has completed and QRhi released the image views that
    // aliased its buffers. cleanupRetiredRenderResources() above queued the
    // BufferData first, so its wlroots buffer locks are dropped before these
    // swapchain destructors run.
    QRhi *rhi = window() ? window()->rhi() : nullptr;
    if (rhi && rhi->backend() == QRhi::Vulkan) {
        for (auto *swapchain : std::as_const(m_retiredSwapchains)) {
            if (!swapchain)
                continue;
            WRenderHelper::retireVulkanResource(
                rhi, [swapchain] { wlr_swapchain_destroy(swapchain); });
        }
    } else {
        for (auto *swapchain : std::as_const(m_retiredSwapchains)) {
            if (swapchain)
                wlr_swapchain_destroy(swapchain);
        }
    }
    m_retiredSwapchains.clear();
}

WOutput *WBufferRenderer::output() const
{
    return m_output;
}

void WBufferRenderer::setOutput(WOutput *output)
{
    if (m_output == output)
        return;
    invalidateOutput();
    m_output = output;
    markSceneDirty();
}

int WBufferRenderer::sourceCount() const
{
    return m_sourceList.size();
}

QList<QQuickItem*> WBufferRenderer::sourceList() const
{
    QList<QQuickItem*> list;
    list.reserve(m_sourceList.size());

    for (const Data &i : std::as_const(m_sourceList))
        list.append(i.source);

    return list;
}

void WBufferRenderer::setSourceList(QList<QQuickItem*> sources, bool hideSource)
{
    // Software layer assignment can add or drop the second source after the
    // primary has already drawn. Keep its renderer, shadow tree and buffers.
    qsizetype common = 0;
    if (m_hideSource == hideSource) {
        while (common < sources.size() && common < m_sourceList.size()
               && sources.at(common) == m_sourceList.at(common).source)
            ++common;
    }
    if (common == sources.size() && common == m_sourceList.size())
        return;

    invalidateDamage();
    while (m_sourceList.size() > common) {
        destroySource(m_sourceList.size() - 1);
        m_sourceList.removeLast();
    }
    m_hideSource = hideSource;

    for (auto i = common; i < sources.size(); ++i) {
        auto *s = sources.at(i);
        m_sourceList.append({s, nullptr});

        if (isRootItem(s))
            continue;

        connect(s, &QQuickItem::destroyed, this, [this] {
            const int index = indexOfSource(static_cast<QQuickItem*>(sender()));
            Q_ASSERT(index >= 0);
            // destroySource accesses m_sourceList[index], so must be called before removeAt
            destroySource(index);
            m_sourceList.removeAt(index);
            markSceneDirty();
        });

        auto d = QQuickItemPrivate::get(s);
        d->refFromEffectItem(m_hideSource);
    }

    markSceneDirty();
}

bool WBufferRenderer::isSceneDirty() const
{
    return m_sceneDirty;
}

void WBufferRenderer::markSceneDirty()
{
    m_sceneDirty = true;
    Q_EMIT sceneGraphChanged();
}

bool WBufferRenderer::cacheBuffer() const
{
    return m_cacheBuffer;
}

void WBufferRenderer::setCacheBuffer(bool newCacheBuffer)
{
    if (m_cacheBuffer == newCacheBuffer)
        return;
    m_cacheBuffer = newCacheBuffer;
    updateTextureProvider();

    Q_EMIT cacheBufferChanged();
}

void WBufferRenderer::lockCacheBuffer(QObject *owner)
{
    if (m_cacheBufferLocker.contains(owner))
        return;
    m_cacheBufferLocker.append(owner);
    connect(owner, &QObject::destroyed, this, [this] {
        unlockCacheBuffer(sender());
    });
    updateTextureProvider();
}

void WBufferRenderer::unlockCacheBuffer(QObject *owner)
{
    auto ok = m_cacheBufferLocker.removeOne(owner);
    Q_ASSERT(ok);
    ok = disconnect(owner, &QObject::destroyed, this, nullptr);
    Q_ASSERT(ok);
    updateTextureProvider();
}

QColor WBufferRenderer::clearColor() const
{
    return m_clearColor;
}

void WBufferRenderer::setClearColor(const QColor &clearColor)
{
    m_clearColor = clearColor;
}

QSGRenderer *WBufferRenderer::currentRenderer() const
{
    return state.renderer;
}

WSGBatchRenderer::Renderer *WBufferRenderer::currentBatchRenderer() const
{
    Q_ASSERT(state.renderer == state.batchRenderer);
    return state.batchRenderer;
}

qreal WBufferRenderer::currentDevicePixelRatio() const
{
    return state.devicePixelRatio;
}

const QMatrix4x4 &WBufferRenderer::currentWorldTransform() const
{
    return state.worldTransform;
}

wlr_buffer *WBufferRenderer::currentBuffer() const
{
    return state.buffer.get();
}

wlr_buffer *WBufferRenderer::lastBuffer() const
{
    return m_outputShadow ? m_outputShadow->lastBuffer() : m_lastBuffer.get();
}

QRhiTexture *WBufferRenderer::currentRenderTarget() const
{
    auto renderTarget = state.activeSgRenderTarget.rt
                        ? state.activeSgRenderTarget.rt
                        : state.sgRenderTarget.rt;
    if (!renderTarget)
        return nullptr;
    auto textureRT = static_cast<QRhiTextureRenderTarget*>(renderTarget);
    auto colorAttachment = textureRT->description().colorAttachmentAt(0);
    if (!colorAttachment)
        return nullptr;
    return colorAttachment->texture();
}

QRhiRenderTarget *WBufferRenderer::currentVulkanBackdropResumeTarget() const
{
    return state.vulkanBackdropResumeSgRenderTarget.rt;
}

bool WBufferRenderer::isColorPreserved() const
{
    return state.renderTarget.colorPreserved();
}

const wlr_damage_ring *WBufferRenderer::damageRing() const
{
    return m_damageRing.get();
}

wlr_damage_ring *WBufferRenderer::damageRing()
{
    return m_damageRing.get();
}

bool WBufferRenderer::isTextureProvider() const
{
    return true;
}

QSGTextureProvider *WBufferRenderer::textureProvider() const
{
    if (isPrimaryOutputRendererForVulkan()) {
        if (!m_mirrorProvider)
            m_mirrorProvider = std::make_unique<VulkanMirrorProvider>();
        return m_mirrorProvider.get();
    }
    return wTextureProvider();
}

QSGTextureProvider *WBufferRenderer::outputTextureProvider() const
{
    if (isPrimaryOutputRendererForVulkan())
        return textureProvider();
    return ensureProvider(m_outputProvider);
}

void WBufferRenderer::setMirrorSource(bool enabled)
{
    m_mirrorSource = enabled;
    if (!enabled && !shouldCacheBuffer() && m_outputProvider)
        m_outputProvider->setBuffer(nullptr);
    if (!enabled && m_mirrorProvider)
        m_mirrorProvider->reset();
}

bool WBufferRenderer::mirrorReady() const
{
    if (isPrimaryOutputRendererForVulkan())
        return m_mirrorProvider && m_mirrorProvider->texture();
    return m_outputProvider && m_outputProvider->texture()
        && (!window()->rhi() || m_outputProvider->hasTexture());
}

void WBufferRenderer::invalidateOutput()
{
    invalidateDamage();
    m_outputShadow = nullptr;
    m_lastBuffer = nullptr;
    if (m_textureProvider)
        m_textureProvider->setBuffer(nullptr);
    if (m_outputProvider)
        m_outputProvider->setBuffer(nullptr);
    if (m_mirrorProvider)
        m_mirrorProvider->reset();
}

void WBufferRenderer::addOutputDamage(const QRegion &damage)
{
    if (!m_damageTarget)
        return; // First use is already full.
    auto &pending = m_damageTarget->backendDamage;
    pending += damage;
    if (pending.rectCount() > WSGBatchRenderer::DamageHistory::MaxRects)
        pending = pending.boundingRect();
}

WSGTextureProvider *WBufferRenderer::wTextureProvider() const
{
    if (isPrimaryOutputRendererForVulkan())
        return nullptr;
    return ensureProvider(m_textureProvider);
}

WSGTextureProvider *WBufferRenderer::ensureProvider(std::unique_ptr<WSGTextureProvider> &provider) const
{
    auto w = qobject_cast<WOutputRenderWindow*>(window());
    auto d = QQuickItemPrivate::get(this);
    if (!w || !d->sceneGraphRenderContext() || QThread::currentThread() != d->sceneGraphRenderContext()->thread()) {
        qCWarning(lcWlBufferRenderer, "WBufferRenderer::textureProvider: can only be queried on the rendering thread of an WOutputRenderWindow");
        return nullptr;
    }

    if (!provider) {
        provider = std::make_unique<WSGTextureProvider>(w);
        if (shouldCacheBuffer() && !currentBuffer())
            provider->setBuffer(&provider == &m_outputProvider ? lastBuffer() : m_lastBuffer.get());
    }

    return provider.get();
}

bool WBufferRenderer::isPrimaryOutputRendererForVulkan() const
{
    auto wd = window() ? QQuickWindowPrivate::get(window()) : nullptr;
    if (!wd || !wd->rhi || wd->rhi->backend() != QRhi::Vulkan)
        return false;

    return isOutputRenderer();
}

bool WBufferRenderer::isOutputRenderer() const
{
    auto viewport = qobject_cast<WOutputViewport *>(parentItem());
    if (!viewport)
        return false;

    auto vd = WOutputViewportPrivate::get(viewport);
    return vd && vd->attached && vd->bufferRenderer == this;
}

QTransform WBufferRenderer::inputMapToOutput(const QRectF &sourceRect, const QRectF &targetRect,
                                             const QSize &pixelSize, const qreal devicePixelRatio)
{
    Q_ASSERT(pixelSize.isValid());

    if (pixelSize.isEmpty() || !(devicePixelRatio > 0))
        return {};
    return WSGBatchRenderer::PixelMap(pixelSize, devicePixelRatio, sourceRect, targetRect)
        .sourceToTarget(devicePixelRatio);
}

bool WBufferRenderer::beginRender(wlr_buffer *renderTarget, qreal devicePixelRatio,
                                  RenderFlags flags, WGlobal::ColorLoadPolicy mode)
{
    Q_ASSERT(!state.buffer);
    Q_ASSERT(renderTarget);
    Q_ASSERT(m_output);

    Q_EMIT beforeRendering();
    if (!m_output)
        return false;

    return beginRenderImpl(wlr_buffer_lock(renderTarget),
                           QSize(renderTarget->width, renderTarget->height),
                           devicePixelRatio, flags, mode);
}

static QSGRenderTarget toRhiSgRenderTarget(QQuickWindowPrivate *wd, const QQuickRenderTarget &rt);

static void collectActiveSourceItems(QQuickItem *root, WActiveSourceItems *result)
{
    if (!root)
        return;

    // Only test for blitters when at least one exists; the texture-provider
    // side always has to be collected.
    const bool checkBlitters = WRenderBufferBlitter::liveCount() > 0;

    // An effectively invisible item hides its whole subtree, so a single
    // effective-visibility check per item is exhaustive. childItems is used
    // instead of paintOrderChildItems() because only existence matters here
    // and paintOrderChildItems() returns a QList by value.
    QVarLengthArray<QQuickItem *, 64> items;
    items.append(root);
    while (!items.isEmpty()) {
        auto *item = items.last();
        items.removeLast();
        if (!item)
            continue;

        const bool active = item->isVisible();
        if (active
            && item->flags().testFlag(QQuickItem::ItemHasContents)
            && item->isTextureProvider()) {
            auto *provider = qobject_cast<WSGTextureProvider *>(item->textureProvider());
            if (provider && !result->textureProviders.contains(provider))
                result->textureProviders.append(provider);
        }
        if (active
            && !result->hasRenderBufferBlitter
            && checkBlitters
            && item->opacity() > 0.0
            && item->width() > 0.0
            && item->height() > 0.0
            && qobject_cast<WRenderBufferBlitter *>(item)) {
            result->hasRenderBufferBlitter = true;
        }

        // isVisible() is the effective visibility, so nothing below an
        // invisible item can be active: skip its whole subtree instead of
        // walking (and re-checking) it every frame.
        if (!active)
            continue;

        const auto &children = QQuickItemPrivate::get(item)->childItems;
        for (auto child = children.crbegin(); child != children.crend(); ++child)
            items.append(*child);
    }
}

wlr_buffer *WBufferRenderer::beginRender(const QSize &pixelSize, qreal devicePixelRatio,
                                        uint32_t format, RenderFlags flags,
                                        WGlobal::ColorLoadPolicy mode, const wlr_output_state *pending)
{
    Q_ASSERT(!state.buffer);
    Q_ASSERT(m_output);

    if (pixelSize.isEmpty())
        return nullptr;

    Q_EMIT beforeRendering();
    if (!m_output)
        return nullptr;

    auto wd = QQuickWindowPrivate::get(window());
    const bool deferRelease = wd->rhi && wd->rhi->backend() == QRhi::Vulkan;

    // configure swapchain
    if (flags.testFlag(RenderFlag::DontConfigureSwapchain)) {
        auto renderFormat = pickFormat(m_output->renderer(), format);
        if (!renderFormat) {
            qCWarning(lcWlBufferRenderer, "wlr_renderer doesn't support format 0x%s", drmGetFormatName(format));
            return nullptr;
        }

        if (!m_swapchain || QSize(m_swapchain->width, m_swapchain->height) != pixelSize
            || m_swapchain->format.format != renderFormat->format) {
            auto *oldSwapchain = m_swapchain.release();
            retireSwapchain(oldSwapchain, deferRelease);
            m_swapchain.reset(wlr_swapchain_create(m_output->allocator(), pixelSize.width(), pixelSize.height(), renderFormat));
            if (!m_swapchain)
                return nullptr;
        }
    } else if (flags.testFlag(RenderFlag::UseCursorFormats)) {
        // The configure helpers take a wlr_swapchain**; hand ownership out
        // temporarily and take it back (possibly a new swapchain) afterwards.
        wlr_swapchain *sc = m_swapchain.release();
        wlr_swapchain *replacedSwapchain = nullptr;
        bool ok = m_output->configureCursorSwapchain(pixelSize, format, &sc,
                                                     deferRelease ? &replacedSwapchain : nullptr);
        retireSwapchain(replacedSwapchain, deferRelease);
        if (!ok) {
            m_swapchain.reset(sc);
            return nullptr;
        }
        m_swapchain.reset(sc);
    } else {
        wlr_swapchain *sc = m_swapchain.release();
        wlr_swapchain *replacedSwapchain = nullptr;
        bool ok = m_output->configurePrimarySwapchain(pixelSize, format, &sc,
                                                      !flags.testFlag(DontTestSwapchain),
                                                      deferRelease ? &replacedSwapchain : nullptr,
                                                      pending);
        retireSwapchain(replacedSwapchain, deferRelease);
        if (!ok) {
            m_swapchain.reset(sc);
            return nullptr;
        }
        m_swapchain.reset(sc);
    }

    // TODO: Support scanout buffer of wlr_surface(from WSurfaceItem)
    if (flags.testFlag(TrackDamage) && WSGBatchRenderer::failDamageStage("acquire"))
        return nullptr;
    auto buffer = wlr_swapchain_acquire(m_swapchain.get());
    if (!buffer)
        return nullptr;

    if (!beginRenderImpl(buffer, pixelSize, devicePixelRatio, flags, mode))
        return nullptr;

    state.hasAlpha = format != DRM_FORMAT_XRGB8888 && format != DRM_FORMAT_XBGR8888;
    return buffer;
}

bool WBufferRenderer::beginRenderImpl(wlr_buffer *buffer, const QSize &pixelSize, qreal devicePixelRatio,
                                      RenderFlags flags, WGlobal::ColorLoadPolicy mode)
{
    if (m_sourceList.isEmpty() || QSize(buffer->width, buffer->height) != pixelSize || pixelSize.isEmpty()
        || !qIsFinite(devicePixelRatio) || devicePixelRatio <= 0) {
        wlr_buffer_unlock(buffer);
        return false;
    }
    auto wd = QQuickWindowPrivate::get(window());

    if (!m_renderHelper)
        m_renderHelper = new WRenderHelper(m_output->renderer());
    m_renderHelper->setSize(pixelSize);

    Q_ASSERT(wd->renderControl);
    const bool isVulkanRhi = wd->rhi && wd->rhi->backend() == QRhi::Vulkan;
    bool requestVulkanBackdrop = false;
    if (isVulkanRhi) {
        // Only the primary's providers are stable from here to render().
        // Plane assignment may replace any of the overlay proxies later.
        WVulkanTrace::ScopedWork walkWork(WVulkanTrace::enabled() ? renderWindow() : nullptr,
                                          WVulkanTrace::Work::SceneWalk);
        auto *primary = m_sourceList.constFirst().source;
        state.primarySource = {};
        collectActiveSourceItems(isRootItem(primary) ? wd->contentItem : primary, &state.primarySource);
        requestVulkanBackdrop = state.primarySource.hasRenderBufferBlitter;
        if (WRenderBufferBlitter::liveCount()) {
            for (qsizetype i = 1; !requestVulkanBackdrop && i < m_sourceList.size(); ++i) {
                auto *source = m_sourceList.at(i).source;
                WActiveSourceItems overlay;
                collectActiveSourceItems(isRootItem(source) ? wd->contentItem : source, &overlay);
                requestVulkanBackdrop = overlay.hasRenderBufferBlitter;
            }
        }
    }

    // No depth sorting does not imply no stencil: the final projection can
    // turn a rectangular clip into a stencil mask. Query the source's own
    // shadow tree, not the window renderer for a mirror or layer. Multiple
    // sources share the attachment and may disagree, so keep it for those.
    // Apply the same decision on GLES2 and Vulkan so an unclipped output
    // neither allocates nor clears a full-size depth-stencil attachment.
    bool withDepthStencil = true;
    const auto *batchRenderer = m_sourceList.size() == 1
        ? dynamic_cast<WSGBatchRenderer::Renderer *>(ensureRenderer(0, wd->context))
        : nullptr;
    if (batchRenderer)
        withDepthStencil = batchRenderer->needsDepthStencil();
    if (isVulkanRhi) {
        if (WVulkanTrace::enabled()) {
            qCDebug(lcWlBufferRenderer).noquote()
                << QStringLiteral("VKTRACE event=depth-decision renderer=%1 primary=%2 sources=%3 requestBackdrop=%4 usesDepth=%5 withDepth=%6")
                       .arg(quintptr(this), 0, 16)
                       .arg(isPrimaryOutputRendererForVulkan())
                       .arg(m_sourceList.size())
                       .arg(requestVulkanBackdrop)
                       .arg(batchRenderer ? int(batchRenderer->usesDepthBuffer()) : -1)
                       .arg(withDepthStencil);
        }
    }

    auto rt = m_renderHelper->acquireRenderTarget(
        wd->renderControl, buffer, mode, requestVulkanBackdrop, withDepthStencil);
    if (rt.isNull()) {
        wlr_buffer_unlock(buffer);
        return false;
    }
    auto vulkanBackdropResumeRenderTarget = requestVulkanBackdrop
        ? m_renderHelper->vulkanBackdropResumeRenderTarget(buffer)
        : QQuickRenderTarget {};
    const bool vulkanBackdropActive = requestVulkanBackdrop
        && !vulkanBackdropResumeRenderTarget.isNull();

    state.priorVersion = rt.takeContentVersion();
    state.candidate = 0;
    state.commitDamage = {};
    if (!wd->rhi || !flags.testFlag(TrackDamage)) {
        WPixmanRegion damage;
        wlr_damage_ring_rotate_buffer(m_damageRing.get(), buffer, damage);
        state.dirty = WTools::fromPixmanRegion(damage);
        invalidateDamage();
    }

    auto rtValue = rt.rt();
    auto rtd = QQuickRenderTargetPrivate::get(&rtValue);
    QSGRenderTarget sgRT;

    if (rtd->type == QQuickRenderTargetPrivate::Type::PaintDevice) {
        sgRT.paintDevice = rtd->u.paintDevice;

        if (devicePixelRatio != 1.0) {
            state.dirty = QTransform::fromScale(1.0 / devicePixelRatio,
                                                1.0 / devicePixelRatio).map(state.dirty);
        }
    } else {
        state.dirty = QRegion();

        sgRT = toRhiSgRenderTarget(wd, rt.rt());

#ifndef QT_NO_OPENGL
        if (wd->rhi->backend() == QRhi::OpenGLES2) {
            auto glRT = QRHI_RES(QGles2TextureRenderTarget, rtd->u.rhiRt);
            auto glContext = QOpenGLContext::currentContext();
            Q_ASSERT(glContext);
            QOpenGLContextPrivate::get(glContext)->defaultFboRedirect = glRT->framebuffer;
        }
#endif
    }

    state.flags = flags;
    state.colorLoadPolicy = mode;
    state.context = wd->context;
    state.pixelSize = pixelSize;
    state.devicePixelRatio = devicePixelRatio;
    state.buffer.reset(buffer);
    state.renderTarget = rt;
    state.sgRenderTarget = sgRT;
    state.activeSgRenderTarget = sgRT;
    if (isVulkanRhi) {
        state.vulkanBackdropActive = vulkanBackdropActive;
        state.preserveRenderTarget = m_renderHelper->preserveRenderTarget(
            buffer, vulkanBackdropActive);
        if (!state.preserveRenderTarget.isNull()) {
            auto preserveRtd = QQuickRenderTargetPrivate::get(&state.preserveRenderTarget);
            if (preserveRtd->type == QQuickRenderTargetPrivate::Type::RhiRenderTarget)
                state.preserveSgRenderTarget = toRhiSgRenderTarget(wd, state.preserveRenderTarget);
        }
        state.vulkanBackdropResumeRenderTarget = vulkanBackdropResumeRenderTarget;
        if (!state.vulkanBackdropResumeRenderTarget.isNull()) {
            auto resumeRtd = QQuickRenderTargetPrivate::get(
                &state.vulkanBackdropResumeRenderTarget);
            if (resumeRtd->type == QQuickRenderTargetPrivate::Type::RhiRenderTarget) {
                state.vulkanBackdropResumeSgRenderTarget = toRhiSgRenderTarget(
                    wd, state.vulkanBackdropResumeRenderTarget);
            }
        }
        state.renderBufferReleasedForCache = false;
    }

    if (isVulkanRhi && WVulkanTrace::enabled()) {
        qCDebug(lcWlBufferRenderer).noquote()
            << QStringLiteral("VKTRACE event=blitter-target-select renderer=%1 buffer=%2 requested=%3 active=%4 main=%5 preserveColor=%6 resume=%7")
                   .arg(quintptr(this), 0, 16)
                   .arg(quintptr(buffer), 0, 16)
                   .arg(requestVulkanBackdrop)
                   .arg(vulkanBackdropActive)
                   .arg(quintptr(state.sgRenderTarget.rt), 0, 16)
                   .arg(quintptr(state.preserveSgRenderTarget.rt), 0, 16)
                   .arg(quintptr(state.vulkanBackdropResumeSgRenderTarget.rt), 0, 16);
    }

    return true;
}

static QSGRenderTarget toRhiSgRenderTarget(QQuickWindowPrivate *wd, const QQuickRenderTarget &rt)
{
    auto rtd = QQuickRenderTargetPrivate::get(&rt);
    Q_ASSERT(rtd->type == QQuickRenderTargetPrivate::Type::RhiRenderTarget);

    QSGRenderTarget sgRT;
    sgRT.rt = rtd->u.rhiRt;
    sgRT.cb = wd->redirect.commandBuffer;
    Q_ASSERT(sgRT.cb);
    sgRT.rpDesc = rtd->u.rhiRt->renderPassDescriptor();
    return sgRT;
}

bool WBufferRenderer::render(int sourceIndex, const QMatrix4x4 &renderMatrix,
                             const QRectF &sourceRect, const QRectF &targetRect,
                             std::optional<bool> preserveColorContentsOverride)
{
    Q_ASSERT(state.buffer);

    if (sourceIndex < 0 || sourceIndex >= m_sourceList.size())
        return false;
    const auto &source = m_sourceList.at(sourceIndex);
    QSGRenderer *renderer = ensureRenderer(sourceIndex, state.context);
    auto wd = QQuickWindowPrivate::get(window());

    const qreal devicePixelRatio = state.devicePixelRatio;
    state.renderer = renderer;
    state.batchRenderer = dynamic_cast<WSGBatchRenderer::Renderer*>(renderer);
    state.worldTransform = renderMatrix;
    bool preserveColorContents = preserveColorContentsOverride.value_or(
        state.renderTarget.colorPreserved());
    auto activeRenderTarget = state.renderTarget.rt();
    auto activeSgRenderTarget = state.sgRenderTarget;
    const bool isVulkanRhi = wd->rhi && wd->rhi->backend() == QRhi::Vulkan;
    if (isVulkanRhi && preserveColorContents && state.preserveSgRenderTarget.rt) {
        activeRenderTarget = state.preserveRenderTarget;
        activeSgRenderTarget = state.preserveSgRenderTarget;
        qCDebug(lcWlBufferRenderer) << "Using Vulkan preserve render target for render pass"
                                    << "renderer" << this
                                    << "sourceIndex" << sourceIndex
                                    << "buffer" << state.buffer.get()
                                    << "renderTarget" << activeSgRenderTarget.rt;
    }
    state.activeSgRenderTarget = activeSgRenderTarget;
    // The renderer should always receive the window's DPR (Device Pixel Ratio)
    // because, regardless of the DPR used for rendering, all resources within
    // a window are loaded based on the window's own DPR.

    // During rendering, certain specialized nodes (e.g., QSGCurveStrokeMaterialShader)
    // use QSGRenderer::devicePixelRatio for specific calculations related to
    // ShapePath::fillItem. When displaying this fillItem using Shape, it might
    // be desirable for the QSGTexture provided by fillItem to scale completely
    // to match the size of the Shape, regardless of its original size.

    // If a PathRectangle is used, its width is set to
    // textureSize.width / QQuickWindow::effectiveDevicePixelRatio. Here, the
    // devicePixelRatio value is utilized because the width and height passed
    // to PathRectangle need to be converted from pixel values to pixel-independent sizes.

    // Returning to the issue mentioned earlier, QSGCurveStrokeMaterialShader
    // uses QSGRenderer::devicePixelRatio for additional calculations that influence
    // how Shape fills the QSGTexture provided by fillItem. Therefore, we need to ensure
    // that QSGRenderer::devicePixelRatio and QQuickWindow::effectiveDevicePixelRatio
    // are always consistent. Otherwise, some Items might render incorrectly.
    renderer->setDevicePixelRatio(window()->effectiveDevicePixelRatio());
    renderer->setDeviceRect(QRect(QPoint(0, 0), state.pixelSize));
    renderer->setRenderTarget(activeSgRenderTarget);
    const WSGBatchRenderer::PixelMap pixels(state.pixelSize, devicePixelRatio, sourceRect,
                                            targetRect, activeRenderTarget.mirrorVertically());
    const auto viewportRect = pixels.viewport;
    if (!WSGBatchRenderer::PixelMap::finite(sourceRect)
        || !WSGBatchRenderer::PixelMap::finite(targetRect) || viewportRect.isEmpty()
        || (activeSgRenderTarget.rt && activeSgRenderTarget.rt->pixelSize() != state.pixelSize))
        return false;
    if (!isVulkanRhi || state.vulkanBackdropActive)
        state.sourceToPixels = pixels.sourceToTarget();

    auto softwareRenderer = dynamic_cast<QSGSoftwareRenderer*>(renderer);
    { // before render
        if (softwareRenderer) {
            // Avoid do clear before paint, for the software renderer this
            // work is expensive.
            const bool clearColor = !preserveColorContents;
            softwareRenderer->setClearColorEnabled(clearColor);
            if (!state.dirty.isEmpty()) {
                W_PRIVATE_MEMBER(*softwareRenderer, QSGAbsSoftRenderer_m_dirtyRegion_tag{}) += state.dirty;
                state.dirty = QRegion();
            }

            // because software renderer don't supports viewportRect,
            // so use transform to simulation.
            const auto mapTransform = pixels.sourceToTarget(devicePixelRatio);
            if (!mapTransform.isIdentity())
                state.worldTransform = mapTransform * state.worldTransform;
            state.worldTransform.optimize();
            auto image = getImageFrom(state.renderTarget.rt());
            image->setDevicePixelRatio(devicePixelRatio);

            // TODO: Should set to QSGSoftwareRenderer, but it's not support specify matrix.
            // If transform is changed, it will full repaint.
            if (isRootItem(source.source)) {
                auto rootTransform = QQuickItemPrivate::get(wd->contentItem)->itemNode();
                if (rootTransform->matrix() != state.worldTransform)
                    rootTransform->setMatrix(state.worldTransform);
            } else {
                auto t = state.worldTransform.toTransform();
                if (t.type() > QTransform::TxTranslate) {
                    (image->operator QImage &()).fill(renderer->clearColor());
                    softwareRenderer->markDirty();
                }

                applyTransform(softwareRenderer, t);
            }
        } else {
            state.worldTransform.optimize();

            bool flipY = wd->rhi ? !wd->rhi->isYUpInNDC() : false;
            if (activeRenderTarget.mirrorVertically())
                flipY = !flipY;

            renderer->setViewportRect(pixels.attachmentRect(viewportRect));
            const QRectF rect = pixels.source;

            const float left = rect.x();
            const float right = rect.x() + rect.width();
            float bottom = rect.y() + rect.height();
            float top = rect.y();

            if (flipY)
                std::swap(top, bottom);

            QMatrix4x4 matrix;
            matrix.ortho(left, right, bottom, top, 1, -1);

            QMatrix4x4 projectionMatrix, projectionMatrixWithNativeNDC;
            projectionMatrix = matrix * state.worldTransform;

            if (wd->rhi && !wd->rhi->isYUpInNDC()) {
                std::swap(top, bottom);

                matrix.setToIdentity();
                matrix.ortho(left, right, bottom, top, 1, -1);
            }
            projectionMatrixWithNativeNDC = matrix * state.worldTransform;

            renderer->setProjectionMatrix(projectionMatrix);
            renderer->setProjectionMatrixWithNativeNDC(projectionMatrixWithNativeNDC);

            auto textureRT = static_cast<QRhiTextureRenderTarget*>(activeSgRenderTarget.rt);
            if (!isVulkanRhi) {
                if (preserveColorContents) {
                    textureRT->setFlags(textureRT->flags() | QRhiTextureRenderTarget::PreserveColorContents);
                } else {
                    textureRT->setFlags(textureRT->flags() & ~QRhiTextureRenderTarget::PreserveColorContents);
                }
            }
        }
    }

    if (state.flags.testFlag(TrackDamage) && WSGBatchRenderer::failDamageStage("prepare"))
        return false;
    QVector<wlr_texture *> preparedTextures;
    WOutputRenderWindow *outputWindow = nullptr;
    constexpr const char *samplingPurpose = "qt-render-pass-texture";
    if (isVulkanRhi) {
        outputWindow = renderWindow();
        // Walk overlay sources after layer assignment and updateDirtyNodes().
        // Reusing the previous proxy list could sample an image without
        // recording its FOREIGN acquire barrier.
        WActiveSourceItems overlay;
        if (sourceIndex) {
            WVulkanTrace::ScopedWork walkWork(outputWindow,
                                              WVulkanTrace::Work::SceneWalk);
            collectActiveSourceItems(
                isRootItem(source.source) ? wd->contentItem : source.source,
                &overlay);
        }
        const auto &activeTextureProviders = sourceIndex
            ? overlay.textureProviders : state.primarySource.textureProviders;
        WVulkanTrace::beginPass(outputWindow, this, state.buffer.get(), samplingPurpose,
                                sourceIndex, activeTextureProviders.size());
        bool prepareOk = true;
        if (outputWindow) {
            WVulkanTrace::ScopedWork texPrepWork(outputWindow,
                                                 WVulkanTrace::Work::TexPrep);
            prepareOk = outputWindow->prepareTextureSamplingForRenderPass(
                state.buffer.get(),
                activeTextureProviders,
                samplingPurpose,
                sourceIndex,
                &preparedTextures);
        }
        if (!prepareOk) {
            qCWarning(lcWlBufferRenderer)
                << "Skipping render pass because Vulkan texture sampling prepare failed"
                << "renderer" << this
                << "sourceIndex" << sourceIndex
                << "currentBuffer" << state.buffer.get()
                << "wlrBuffer" << state.buffer.get();
            WVulkanTrace::endPass(outputWindow, false);
            return false;
        }
    }

    std::optional<WSGBatchRenderer::DamageFrame> damageFrame;
    if (state.flags.testFlag(TrackDamage) && state.batchRenderer && sourceIndex == 0
        && !preserveColorContents && m_sourceList.size() == 1
        && state.colorLoadPolicy == WGlobal::ColorLoadPolicy::DontCare) {
        if (!m_damageTarget)
            m_damageTarget = std::make_unique<WSGBatchRenderer::DamageTarget>();
        if (m_output)
            m_damageTarget->output = m_output->name();
        damageFrame.emplace(*m_damageTarget, pixels, state.worldTransform,
                            state.activeSgRenderTarget, state.preserveSgRenderTarget,
                            state.priorVersion, state.hasAlpha);
    } else {
        if (state.flags.testFlag(TrackDamage))
            qCDebug(lcWlBufferRenderer) << "Damage unsupported renderer" << renderer << sourceIndex;
        invalidateDamage();
    }

    bool passValid = true;
    {
        WVulkanTrace::ScopedWork qtDrawWork(isVulkanRhi && WVulkanTrace::enabled()
                                                ? renderWindow()
                                                : nullptr,
                                            WVulkanTrace::Work::QtDraw);
        auto *batch = state.batchRenderer;
        auto *previous = batch ? batch->setDamageFrame(damageFrame ? &*damageFrame : nullptr) : nullptr;
        state.context->renderNextFrame(renderer);
        if (batch) {
            passValid = batch->passStatus().valid;
            batch->setDamageFrame(previous);
        }
    }

    { // after render
        if (!softwareRenderer) {
            if (damageFrame && damageFrame->valid) {
                state.candidate = m_damageTarget->history.version();
                state.commitDamage = damageFrame->pending;
            } else {
                wlr_damage_ring_add_whole(m_damageRing.get());
            }
            // Execute the QRhi command buffer before another QRhi render target
            // is bound, but do not glFinish(): the same GL context already
            // orders later passes/blits after this one, and the implicit
            // dma-buf fence protects wlroots scanout. QRhiGles2::finish()
            // would block the compositor until the GPU is completely idle on
            // every single output/source pass.
            if (!isVulkanRhi) {
                auto *dr = qobject_cast<QSGDefaultRenderContext *>(state.context);
                auto *cb = dr ? dr->currentFrameCommandBuffer() : nullptr;
                auto *glContext = QOpenGLContext::currentContext();
                if (cb && glContext) {
                    cb->beginExternal();
                    cb->endExternal();
                    glContext->functions()->glFlush();
                } else if (wd->rhi->finish() != QRhi::FrameOpSuccess) {
                    return false;
                }
            }
        } else {
            state.dirty = softwareRenderer->flushRegion();

            auto currentImage = getImageFrom(state.renderTarget.rt());
            Q_ASSERT(currentImage && currentImage == softwareRenderer->renderTarget().paintDevice);
            currentImage->setDevicePixelRatio(1.0);
            const auto scaleTF = QTransform::fromScale(devicePixelRatio, devicePixelRatio);
            const auto scaledFlushRegion = scaleTF.map(softwareRenderer->flushRegion());
            WPixmanRegion scaledFlushDamage;
            bool ok = WTools::toPixmanRegion(scaledFlushRegion, scaledFlushDamage);
            Q_ASSERT(ok);

            {
                if (targetRect.isValid()) {
                    QRect imageRect = (currentImage->operator const QImage &()).rect();
                    QRegion invalidRegion(imageRect);
                    invalidRegion -= viewportRect;
                    if (!scaledFlushRegion.isEmpty())
                        invalidRegion &= scaledFlushRegion;

                    if (!invalidRegion.isEmpty()) {
                        QPainter pa(currentImage);
                        for (const auto r : std::as_const(invalidRegion))
                            pa.fillRect(r, softwareRenderer->clearColor());
                    }
                }
            }

            if (!isRootItem(source.source))
                applyTransform(softwareRenderer, state.worldTransform.inverted().toTransform());
            wlr_damage_ring_add(m_damageRing.get(), scaledFlushDamage);
        }
    }

    if (auto dr = qobject_cast<QSGDefaultRenderContext*>(state.context)) {
        QRhiResourceUpdateBatch *resourceUpdates = wd->rhi->nextResourceUpdateBatch();
        dr->currentFrameCommandBuffer()->resourceUpdate(resourceUpdates);
    }

    bool finishOk = true;
    if (isVulkanRhi && outputWindow) {
        WVulkanTrace::ScopedWork texPrepWork(outputWindow,
                                             WVulkanTrace::Work::TexPrep);
        finishOk = outputWindow->finishTextureSamplingForRenderPass(preparedTextures,
                                                                    samplingPurpose,
                                                                    sourceIndex);
    }
    if (!finishOk) {
        qCWarning(lcWlBufferRenderer) << "Skipping render pass because Vulkan texture sampling finish failed"
                                      << "renderer" << this
                                      << "sourceIndex" << sourceIndex
                                      << "currentBuffer" << state.buffer.get()
                                      << "wlrBuffer" << state.buffer.get()
                                      << "preparedTextureCount" << preparedTextures.size();
        WVulkanTrace::endPass(outputWindow, false);
        return false;
    }

    if (isVulkanRhi)
        WVulkanTrace::endPass(outputWindow, true);

    if (damageFrame && WSGBatchRenderer::failDamageStage("release"))
        return false;

    if (!passValid) {
        invalidateDamage();
        return false;
    }
    // Output images are published once after plane assignment. Only an
    // actual shadow pass needs to import the uncomposited base separately.
    if (!isVulkanRhi && shouldCacheBuffer() && !isOutputRenderer())
        wTextureProvider()->setBuffer(state.buffer.get());
    if (damageFrame && m_mirrorSource)
        state.mirrorDamage = damageFrame->scene;
    if (damageFrame && (damageFrame->expected || damageFrame->overlayEnabled()))
        state.verification = std::make_unique<WSGBatchRenderer::DamageFrame>(std::move(*damageFrame));

    return true;
}

void WBufferRenderer::publishOutput(WBufferRenderer *final)
{
    // Called once, after the last software layer and before recording a
    // dependent output. Only a tracked, single-pass base has a local delta.
    if (!final->currentBuffer())
        return;
    using WSGBatchRenderer::MirrorUpdate;
    const auto *scene = final == this && state.candidate ? &state.mirrorDamage : nullptr;
    if (isPrimaryOutputRendererForVulkan()) {
        if (!m_mirrorSource)
            return;
        Q_ASSERT(final == this);
        if (!m_mirrorProvider)
            m_mirrorProvider = std::make_unique<VulkanMirrorProvider>();
        const MirrorUpdate update{m_mirrorProvider.get(), scene};
        QScopedValueRollback<const MirrorUpdate *> scope(MirrorUpdate::current, &update);
        if (WSGBatchRenderer::failDamageStage("snapshot")
            || !m_mirrorProvider->publish(state.activeSgRenderTarget.cb, currentRenderTarget())) {
            m_mirrorProvider->reset();
            qCWarning(lcWlBufferRenderer) << "Unable to snapshot Vulkan mirror source" << m_output;
        }
        return;
    }
    m_outputShadow = final == this ? nullptr : final;
    if (!m_mirrorSource && !shouldCacheBuffer())
        return;
    if (auto *provider = ensureProvider(m_outputProvider)) {
        const MirrorUpdate update{provider, scene};
        QScopedValueRollback<const MirrorUpdate *> scope(MirrorUpdate::current, m_mirrorSource ? &update : nullptr);
        provider->setBuffer(final->currentBuffer());
    }
}

bool WBufferRenderer::releaseCaptureBuffer()
{
    auto *wd = QQuickWindowPrivate::get(window());
    if (!wd->rhi || wd->rhi->backend() != QRhi::Vulkan)
        return true;
    renderWindow()->requireCaptureCompletion();
    return m_renderHelper->releaseRenderBuffer(wd->renderControl, currentBuffer(),
                                                currentRenderTarget(), "capture-buffer");
}

void WBufferRenderer::invalidateDamage()
{
    if (m_damageTarget)
        m_damageTarget->source = 0;
    state.candidate = 0;
}

bool WBufferRenderer::confirmContent()
{
    if (state.verification && state.verification->expected
        && (WSGBatchRenderer::failDamageStage("verify") || !state.verification->checkReference())) {
        invalidateDamage();
        return false;
    }
#ifdef QT_DEBUG
    if (state.verification && state.verification->overlayEnabled())
        state.verification->writeOverlay();
#endif
    if (state.candidate)
        state.renderTarget.setContentVersion(state.candidate);
    return true;
}

void WBufferRenderer::confirmCommit()
{
    if (state.candidate) {
        m_damageTarget->history.accept(state.candidate);
        m_damageTarget->committedReference = m_damageTarget->previousReference;
    }
}

void WBufferRenderer::endRender(bool completed)
{
    Q_ASSERT(state.buffer.get());
    if (!completed) {
        // A partially recorded or unsubmitted image is not a new source for
        // mirrors or a valid predecessor for the next verification snapshot.
        invalidateOutput();
    }
    state.verification.reset();
    m_sceneDirty = !completed;
    [[maybe_unused]] auto wd = QQuickWindowPrivate::get(window());
    {
        WBufferUnlockPtr buffer;
        buffer.swap(state.buffer);
        state.renderer = nullptr;
        state.batchRenderer = nullptr;
        state.activeSgRenderTarget = {};
        if (completed)
            m_lastBuffer = buffer.get();
        state.preserveRenderTarget = {};
        state.preserveSgRenderTarget = {};
        state.vulkanBackdropResumeRenderTarget = {};
        state.vulkanBackdropResumeSgRenderTarget = {};
        state.vulkanBackdropActive = false;

        if (wd->rhi && wd->rhi->backend() == QRhi::Vulkan && shouldCacheBuffer()) {
            if (isPrimaryOutputRendererForVulkan()) {
                if (m_textureProvider)
                    m_textureProvider->setBuffer(nullptr);
            } else if (completed && state.renderBufferReleasedForCache) {
                if (auto provider = wTextureProvider())
                    provider->setBuffer(buffer.get());
            }
        }
        state.renderBufferReleasedForCache = false;
    }

#ifndef QT_NO_OPENGL
    if (state.flags.testFlag(RedirectOpenGLContextDefaultFrameBufferObject)
        && wd->rhi && wd->rhi->backend() == QRhi::OpenGLES2) {
        auto glContext = QOpenGLContext::currentContext();
        Q_ASSERT(glContext);
        QOpenGLContextPrivate::get(glContext)->defaultFboRedirect = GL_NONE;
    }
#endif

    Q_EMIT afterRendering();
}

void WBufferRenderer::componentComplete()
{
    QQuickItem::componentComplete();
}

void WBufferRenderer::updateTextureProvider()
{
    if (m_outputProvider && !m_mirrorSource) {
        if (!shouldCacheBuffer())
            m_outputProvider->setBuffer(nullptr);
        else if (!m_outputProvider->wlrBuffer())
            m_outputProvider->setBuffer(lastBuffer());
    }
    if (!m_textureProvider)
        return;

    if (isOutputRenderer() && m_cacheBufferLocker.isEmpty()) {
        m_textureProvider->setBuffer(nullptr);
        return;
    }

    if (shouldCacheBuffer()) {
        const bool hasCachedBuffer = m_textureProvider->wlrBuffer();
        // Ensure only update the buffer when the "shouldCacheBuffer" state is changed.
        // If the state is not changed, the buffer is update in the WBufferRenderer::render.
        if (!hasCachedBuffer && m_lastBuffer)
            m_textureProvider->setBuffer(m_lastBuffer);
    } else {
        m_textureProvider->setBuffer(nullptr);
    }
}

QSGNode *WBufferRenderer::updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *)
{
    auto texture = m_textureProvider ? m_textureProvider->texture() : nullptr;
    if (!texture) {
        delete oldNode;
        return nullptr;
    }

    auto node = static_cast<QSGImageNode*>(oldNode);
    if (Q_UNLIKELY(!node)) {
        node = window()->createImageNode();
        node->setOwnsTexture(false);
        node->setTexture(texture);
    } else {
        node->setTexture(texture);
        node->markDirty(QSGNode::DirtyMaterial);
    }

    const QRectF textureGeometry = QRectF(QPointF(0, 0), node->texture()->textureSize());
    node->setSourceRect(textureGeometry);
    const QRectF targetGeometry(QPointF(0, 0), size());
    node->setRect(targetGeometry);
    node->setFiltering(QSGTexture::Linear);
    node->setMipmapFiltering(QSGTexture::None);

    return node;
}

void WBufferRenderer::invalidateSceneGraph()
{
    invalidateDamage();
    m_mirrorProvider.reset();
    // A detached cursor renderer may still be waiting for deleteLater().
    // Retire its active attachments while the QRhi and slot queue are live,
    // before the unordered QRhi teardown callbacks run the safety sweep.
    if (m_renderHelper && window() && window()->rhi() && window()->rhi()->backend() == QRhi::Vulkan)
        m_renderHelper->invalidateRenderBuffers();
    if (m_textureProvider)
        m_textureProvider.reset();
    m_outputProvider.reset();
    cleanupRetiredResources(true);
    resetSources();
}

void WBufferRenderer::releaseResources()
{
    cleanTextureProvider();
    cleanupRetiredResources(true);
    resetSources();
}

void WBufferRenderer::cleanTextureProvider()
{
    m_mirrorProvider.reset();
    for (auto *provider : {&m_textureProvider, &m_outputProvider}) {
        if (!*provider)
            continue;
        class TextureProviderCleanupJob : public QRunnable
        {
        public:
            TextureProviderCleanupJob(QObject *object) : m_object(object) { }
            void run() override {
                delete m_object;
            }
            QObject *m_object;
        };

        (*provider)->invalidate();
        // Delay clean the textures on the next render after.
        // Only schedule render job if window is still valid
        if (window()) {
            window()->scheduleRenderJob(new TextureProviderCleanupJob(provider->release()),
                                        QQuickWindow::AfterRenderingStage);
        } else {
            // Window is being destroyed, clean up immediately
            provider->reset();
        }
    }
}

void WBufferRenderer::resetSources()
{
    invalidateDamage();
    for (int i = 0; i < m_sourceList.size(); ++i) {
        destroySource(i);
    }
    m_sourceList.clear();
}

void WBufferRenderer::destroySource(int index)
{
    auto &s = m_sourceList[index];
    if (isRootItem(s.source))
        return;

    if (auto *renderer = std::exchange(s.renderer, nullptr)) {
        auto *w = window();
        if (w && w->rhi() && w->rhi()->isRecordingFrame()) {
            // QRhi still needs the buffer wrappers to build pass barriers at
            // endOffscreenFrame(). Detach the scene now; native resources
            // then follow QRhi's normal frame-slot retirement.
            renderer->disconnect(this);
            renderer->setRootNode(nullptr);
            connect(w, &QQuickWindow::afterFrameEnd, renderer,
                    [renderer] { delete renderer; }, Qt::SingleShotConnection);
        } else {
            delete renderer;
        }
    }
    s.source->disconnect(this);

    auto d = QQuickItemPrivate::get(s.source);
    if (d->inDestructor)
        return;

    d->derefFromEffectItem(m_hideSource);
}

int WBufferRenderer::indexOfSource(QQuickItem *s)
{
    for (int i = 0; i < m_sourceList.size(); ++i) {
        if (m_sourceList.at(i).source == s) {
            return i;
        }
    }

    return -1;
}

QSGRenderer *WBufferRenderer::ensureRenderer(int sourceIndex, QSGRenderContext *rc)
{
    Data &d = m_sourceList[sourceIndex];
    if (isRootItem(d.source))
        return QQuickWindowPrivate::get(window())->renderer;

    if (Q_LIKELY(d.renderer))
        return d.renderer;

    auto rootNode = WQmlHelper::getRootNode(d.source);
    Q_ASSERT(rootNode);

    auto dr = qobject_cast<QSGDefaultRenderContext*>(rc);
    const bool useDepth = dr ? dr->useDepthBufferFor2D() : false;
    const auto renderMode = useDepth ? QSGRendererInterface::RenderMode2D
                                     : QSGRendererInterface::RenderMode2DNoDepthBuffer;
    d.renderer = rc->createRenderer(renderMode);
    d.renderer->setRootNode(rootNode);
    QObject::connect(d.renderer, &QSGRenderer::sceneGraphChanged,
                     this, &WBufferRenderer::markSceneDirty);

    d.renderer->setClearColor(m_clearColor);

    return d.renderer;
}

WAYLIB_SERVER_END_NAMESPACE

#include "moc_wbufferrenderer_p.cpp"
