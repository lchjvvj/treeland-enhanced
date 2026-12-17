// Copyright (C) 2023-2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include "wsurfaceitem.h"
#include "wsgdamageframe_p.h"
#include "wtools.h"

#include "wcursor.h"
#include "woutput.h"
#include "woutputrenderwindow.h"
#include "woutputviewport.h"
#include "wrenderhelper.h"
#include "wseat.h"
#include "wsgtextureprovider.h"
#include "wsurface.h"
#include "wsurfaceitem_p.h"
#include "wayliblogging.h"
#include "utils/private/wvulkantrace_p.h"

#include <private/qquickitem_p.h>

#include <wlr_all.h>

#include <memory>

#include <QPointer>
#include <QQueue>
#include <QScopedValueRollback>
#include <QQuickWindow>
#include <QSGImageNode>
#include <QSGRenderNode>
#include <QVariantMap>
#include <rhi/qrhi.h>

#include <utility>

WAYLIB_SERVER_BEGIN_NAMESPACE

static bool usesVulkanRhi(WOutputRenderWindow *window)
{
    if (window && window->rhi())
        return window->rhi()->backend() == QRhi::Vulkan;
    return QQuickWindow::graphicsApi() == QSGRendererInterface::Vulkan;
}

class Q_DECL_HIDDEN SubsurfaceContainer : public QQuickItem
{
    Q_OBJECT
public:
    explicit SubsurfaceContainer(WSurfaceItem *mainSurface)
        : QQuickItem(mainSurface)
    {
    }

    bool isEmpty() const {
        return m_subsurfaces.empty();
    }

    void deleteAfterEmpty() {
        m_deleteAfterEmpty = true;
    }
Q_SIGNALS:
    void subsurfaceAdded(WAYLIB_SERVER_NAMESPACE::WSurfaceItem *item);
    void subsurfaceRemoved(WAYLIB_SERVER_NAMESPACE::WSurfaceItem *item);

protected:
    void itemChange(ItemChange change, const ItemChangeData &data) override
    {
        switch (change) {
        case QQuickItem::ItemChildAddedChange: {
            auto surfaceItem = static_cast<WSurfaceItem *>(data.item);
            Q_ASSERT(surfaceItem); // TODO: check isSubsurface, may segmentation fault now.
            m_subsurfaces.append(surfaceItem);
            m_deleteAfterEmpty = false;
            Q_EMIT subsurfaceAdded(surfaceItem);
            break;
        }
        case QQuickItem::ItemChildRemovedChange: {
            auto surfaceItem = static_cast<WSurfaceItem *>(data.item);
            Q_ASSERT(surfaceItem && m_subsurfaces.contains(surfaceItem));
            m_subsurfaces.removeOne(surfaceItem);
            Q_EMIT subsurfaceRemoved(surfaceItem);
            if (m_deleteAfterEmpty)
                deleteLater();
            break;
        }
        default:
            break;
        }
    }

private:
    QList<WSurfaceItem *> m_subsurfaces;
    bool m_deleteAfterEmpty {false};
};

class Q_DECL_HIDDEN EventItem : public QQuickItem
{
    Q_OBJECT
public:
    explicit EventItem(WSurfaceItem *parent)
        : QQuickItem(parent) {
        setAcceptHoverEvents(true);
        setAcceptTouchEvents(true);
        setAcceptedMouseButtons(Qt::AllButtons);
        setKeepMouseGrab(true);
        setKeepTouchGrab(true);
        setFlag(QQuickItem::ItemClipsChildrenToShape, true);
        setCursor(WCursor::toQCursor(WGlobal::CursorShape::ClientResource));
    }

    inline bool isValid() const {
        if (!parent())
            return false;

        auto surface = static_cast<WSurfaceItem*>(parent())->surface();
        return surface && surface->handle();
    }

    inline WSurfaceItemPrivate *d() const {
        return WSurfaceItemPrivate::get(static_cast<WSurfaceItem*>(parent()));
    }

    bool contains(const QPointF &point) const override {
        if (Q_UNLIKELY(!isValid()))
            return false;

        return d()->surface->inputRegionContains(point)
            && (!containmentMask() || QQuickItem::contains(point));
    }

private:
    bool event(QEvent *event) override {
        switch(event->type()) {
        using enum QEvent::Type;
        // Don't insert events before MouseButtonPress
        case MouseButtonPress: Q_FALLTHROUGH();
        case MouseButtonRelease: Q_FALLTHROUGH();
        case MouseMove:
            if (static_cast<QMouseEvent*>(event)->source() != Qt::MouseEventNotSynthesized)
                return true; // The non-native events don't send to WSeat
            Q_FALLTHROUGH();
        case HoverMove: Q_FALLTHROUGH();
        case HoverEnter: Q_FALLTHROUGH();
        case HoverLeave: Q_FALLTHROUGH();
        case KeyPress: Q_FALLTHROUGH();
        case KeyRelease: Q_FALLTHROUGH();
        case Wheel: Q_FALLTHROUGH();
        case TouchBegin: Q_FALLTHROUGH();
        case TouchUpdate: Q_FALLTHROUGH();
        case TouchEnd: Q_FALLTHROUGH();
        case TouchCancel: {
            auto e = static_cast<QInputEvent*>(event);
            Q_ASSERT(e);
            // We may receive HoverLeave when WSurfaceItem was destroying
            if (parent() && static_cast<WSurfaceItem*>(parent())->sendEvent(e))
                return true;
            break;
        }
        case NativeGesture: {
            auto e = static_cast<QNativeGestureEvent*>(event);
            Q_ASSERT(e);
            if (parent() && static_cast<WSurfaceItem*>(parent())->sendEvent(e))
                return true;
            break;
        }
        // No need to process focusOut, see [PR 282](https://github.com/vioken/waylib/pull/282)
        default:
            break;
        }

        return QQuickItem::event(event);
    }
};

// Only a live view may let wlroots upload new SHM pixels into the texture
// it holds. A NonLive preview needs a real, non-ignored buffer lock.
struct Q_DECL_HIDDEN SurfaceBufferRef
{
    SurfaceBufferRef() = default;
    ~SurfaceBufferRef() { reset(); }

    SurfaceBufferRef(const SurfaceBufferRef &) = delete;
    SurfaceBufferRef &operator=(const SurfaceBufferRef &) = delete;

    void reset(wlr_buffer *newBuf = nullptr, bool live = true) {
        if (m_buffer == newBuf && m_live == live)
            return;
        if (newBuf) {
            wlr_buffer_lock(newBuf);
            if (auto cb = wlr_client_buffer_get(newBuf); cb && live)
                cb->n_ignore_locks++;
        }
        if (m_buffer) {
            if (auto cb = wlr_client_buffer_get(m_buffer); cb && m_live) {
                Q_ASSERT(cb->n_ignore_locks > 0);
                cb->n_ignore_locks--;
            }
            wlr_buffer_unlock(m_buffer);
        }
        m_buffer = newBuf;
        m_live = live;
    }

    wlr_buffer *get() const { return m_buffer; }

private:
    wlr_buffer *m_buffer = nullptr;
    bool m_live = true;
};

class Q_DECL_HIDDEN WSurfaceItemContentPrivate: public QQuickItemPrivate
{
public:
    WSurfaceItemContentPrivate([[maybe_unused]] WSurfaceItemContent *qq){}

    void cleanTextureProvider();

    void invalidate() {
        W_Q(WSurfaceItemContent);
        if (surface) {
            surface->disconnect(q);
            if (textureProvider) {
                surface->disconnect(textureProvider);
            }
            surface = nullptr;
        }

        if (frameDoneConnection)
            QObject::disconnect(frameDoneConnection);

        Q_ASSERT(!updateTextureConnection);

        if (dontCacheLastBuffer) {
            buffer.reset();
            cleanTextureProvider();
            q->update();
        } else {
            // Detached views no longer receive commits, even if still live.
            buffer.reset(buffer.get(), false);
        }
    }

    void init() {
        W_Q(WSurfaceItemContent);

        // Pending texels are meaningful only within one surface's history.
        bufferDamage = {};
        fullUpdate = true;
        importRetries = 0;
        QObject::connect(surface, &WSurface::beforeDestroy, q, [this] {
            invalidate();
        });
        Q_ASSERT(!updateTextureConnection);
        updateTextureConnection = QObject::connect(surface, &WSurface::commit,
                                                   q, [this](quint32 state) { onCommit(state); });

        // A newly created preview needs the current image even if born frozen.
        if (auto *initialBuffer = surface->buffer())
            assignBuffer(initialBuffer);

        updateFrameDoneConnection();
        updateSurfaceState();
        rendered = true;
        lastRendered = true;
    }

    void onCommit(quint32 state)
    {
        // Keep source coordinates, offset and opacity with the frozen image.
        // WSurface already owns the latest committed buffer for resume.
        if (!live)
            return;
        W_Q(WSurfaceItemContent);
        updateSurfaceState();
        if (state & WLR_SURFACE_STATE_BUFFER) {
            if (!fullUpdate && WSGBatchRenderer::damageMode() != WSGBatchRenderer::DamageMode::Off)
                accumulateDamage();
            assignBuffer(surface->buffer());
        } else if (auto *renderWindow = q->outputRenderWindow();
                   renderWindow && usesVulkanRhi(renderWindow)
                   && renderWindow->needsSurfaceDrawCallback(surface)) {
            // A feedback-only commit still needs to register its draw callback.
            q->update();
        }
        if (q->isVisible() || lastRendered)
            surface->scheduleFrameIfNeeded();
    }

    void updateFrameDoneConnection() {
        W_Q(WSurfaceItemContent);

        if (frameDoneConnection)
            QObject::disconnect(frameDoneConnection);
        if (!q->window()) // maybe null due to item not fully initialized
            return;

        auto rw = q->outputRenderWindow();
        if (Q_LIKELY(rw)) {
            // wayland protocol job should not run in rendering thread, so set context qobject to contentItem
            frameDoneConnection = QObject::connect(rw, &WOutputRenderWindow::renderEnd,
                                                   q, [this, q] (const QList<QPointer<WOutput>> committedOutputs) {
                                                       lastRendered = rendered;
                                                       if (Q_LIKELY((rendered || q->isVisible()) && live)
                                                           && surface &&
                                                           committedOutputs.contains(surface->framePacingOutput())) {
                                                           surface->notifyFrameDone();
                                                           rendered = false;
                                                       }
                                                   }); // if signal is emitted from seperated rendering thread, default QueuedConnection is used
        } else {
            qCFatal(lcWlSurface) << "Needs a WOutputRenderWindow to render the WSurfaceItemContent, "
                                      "but the current window is:" << q->window();
        }
    }

    void updateSurfaceState() {
        if (!surface)
            return;

        wlr_fbox tmp;
        wlr_surface_get_buffer_source_box(surface->handle(), &tmp);
        auto newBufferSourceBox = QRectF(tmp.x, tmp.y, tmp.width, tmp.height);
        std::swap(newBufferSourceBox, bufferSourceBox);

        W_Q(WSurfaceItemContent);

        const wlr_alpha_modifier_surface_v1_state *alphaModifierState =
            wlr_alpha_modifier_v1_get_surface_state(surface->handle());
        if (alphaModifierState)
            setAlphaModifier(alphaModifierState->multiplier);

        const auto bOffset = surface->bufferOffset();
        const bool offsetChanged = bOffset != bufferOffset;
        if (offsetChanged) {
            bufferOffset = bOffset;
            Q_EMIT q->bufferOffsetChanged();
        }

        const bool sourceChanged = bufferSourceBox != newBufferSourceBox;
        if (sourceChanged)
            Q_EMIT q->bufferSourceRectChanged();

        // A viewport-only commit can select different texels without a
        // buffer attach, resize or buffer damage. Sync the image node too.
        if (sourceChanged || (offsetChanged && !ignoreBufferOffset)) {
            fullUpdate = true;
            if (live)
                q->update();
        }

        const auto s = surface->size();
        q->setImplicitSize(s.width(), s.height());
    }

    void accumulateDamage()
    {
        const auto *handle = surface->handle();
        const auto &s = handle->current;
        if (!surface->buffer() || s.transform != WL_OUTPUT_TRANSFORM_NORMAL
            || QSize(s.buffer_width, s.buffer_height) != textureSize
            || !pixman_region32_not_empty(&handle->buffer_damage)
            || pixman_region32_n_rects(&handle->buffer_damage) > WSGBatchRenderer::DamageHistory::MaxRects) {
            fullUpdate = true;
            return;
        }
        bufferDamage += WTools::fromPixmanRegion(&handle->buffer_damage);
        if (bufferDamage.rectCount() > WSGBatchRenderer::DamageHistory::MaxRects)
            fullUpdate = true;
    }

    void updateImage(QSGImageNode *node, QSGTexture *texture, const QRectF &target,
                     QSGTexture::Filtering filtering)
    {
        using namespace WSGBatchRenderer;
        ImageUpdate update{node, {}};
        if (damageMode() != DamageMode::Off && live && !fullUpdate && !bufferDamage.isEmpty()
            && node->rect() == target && node->sourceRect() == bufferSourceBox
            && bufferSourceBox.isValid() && node->filtering() == filtering
            && node->textureCoordinatesTransform() == QSGImageNode::NoTransform
            && node->mipmapFiltering() == QSGTexture::None && !texture->isAtlasTexture()
            && textureSize == texture->textureSize() && textureAlpha == texture->hasAlphaChannel()) {
            // buffer_damage is already in raw texels. Expand before clipping
            // the source box so a neighbour just outside it can still contribute.
            const qreal pad = filtering == QSGTexture::Linear ? 1 : 0;
            QTransform uv;
            uv.translate(target.x(), target.y());
            uv.scale(target.width() / bufferSourceBox.width(), target.height() / bufferSourceBox.height());
            uv.translate(-bufferSourceBox.x(), -bufferSourceBox.y());
            for (const auto &rect : std::as_const(bufferDamage)) {
                const auto clipped = QRectF(rect).adjusted(-pad, -pad, pad, pad) & bufferSourceBox;
                if (!clipped.isEmpty())
                    update.local.append(uv.mapRect(clipped));
            }
        }
        {
            QScopedValueRollback<const ImageUpdate *> scope(
                ImageUpdate::current, update.local.isEmpty() ? nullptr : &update);
            node->setTexture(texture);
        }
        node->setSourceRect(bufferSourceBox);
        node->setRect(target);
        node->setFiltering(filtering);
        bufferDamage = {};
        fullUpdate = !live;
        textureSize = texture->textureSize();
        textureAlpha = texture->hasAlphaChannel();
    }

    void assignBuffer(wlr_buffer *newBuffer) {
        W_Q(WSurfaceItemContent);
        auto *renderWindow = q->outputRenderWindow();
        const bool vulkan = usesVulkanRhi(renderWindow);

        // The client re-attached a buffer: its producer may have written new
        // content, so the next Vulkan sampling acquire must wait for a fresh
        // producer fence instead of reusing the previous one. No-op on
        // non-Vulkan renderers.
        if (vulkan && renderWindow)
            WRenderHelper::markBufferContentDirty(renderWindow->renderer(), newBuffer);

        buffer.reset(newBuffer, live);
        q->update();
    }

    inline void setDevicePixelRatio(qreal dpr) {
        if (dpr == devicePixelRatio)
            return;
        devicePixelRatio = dpr;
        Q_EMIT q_func()->devicePixelRatioChanged();
        Q_EMIT q_func()->bufferSourceRectChanged();
    }

    inline void setAlphaModifier(qreal alpha) {
        if (qFuzzyCompare(alphaModifier, alpha))
            return;

        alphaModifier = alpha;

        W_Q(WSurfaceItemContent);

        Q_EMIT q->alphaModifierChanged();
    }

    W_DECLARE_PUBLIC(WSurfaceItemContent)
    QPointer<WSurface> surface;
    QRectF bufferSourceBox;
    QRegion bufferDamage;
    QSize textureSize;
    bool fullUpdate = true;
    bool textureAlpha = false;
    int importRetries = 0;
    QPoint bufferOffset;
    qreal devicePixelRatio = 1.0;
    qreal alphaModifier = 1.0;

    QMetaObject::Connection frameDoneConnection;
    mutable WSGTextureProvider *textureProvider = nullptr;
    SurfaceBufferRef buffer;
    mutable QMetaObject::Connection updateTextureConnection;
    bool dontCacheLastBuffer = false;
    bool live = true;
    bool ignoreBufferOffset = false;
    bool lastRendered = false;
    bool feedbackCallbackActive = false;
    QAtomicInteger<bool> rendered = false;
};

WSurfaceItemContent::WSurfaceItemContent(QQuickItem *parent)
    : QQuickItem(*new WSurfaceItemContentPrivate(this), parent)
{
    setFlag(QQuickItem::ItemHasContents, true);
}

WSurfaceItemContent::~WSurfaceItemContent()
{
    W_D(WSurfaceItemContent);
    if (d->updateTextureConnection) {
        Q_ASSERT(d->surface);
        d->surface->disconnect(d->updateTextureConnection);
    }

    if (d->frameDoneConnection)
        QObject::disconnect(d->frameDoneConnection);

    //`d->window` will become nullptr in ~QQuickItem
    // Don't move this to private class
    d->cleanTextureProvider();
}

WSurface *WSurfaceItemContent::surface() const
{
    W_DC(WSurfaceItemContent);
    return d->surface;
}

void WSurfaceItemContent::setSurface(WSurface *surface)
{
    W_D(WSurfaceItemContent);

    // when surface is null and original surface has destroyed also need reset
    if (surface && d->surface == surface)
        return;

    auto oldSurface = d->surface;
    d->surface = surface;
    if (isComponentComplete()) {
        if (oldSurface) {
            oldSurface->disconnect(this);
            if (d->textureProvider)
                oldSurface->disconnect(d->textureProvider);
        }

        if (d->surface)
            d->init();
    }

    if (!d->surface) {
        d->invalidate();
    } else {
        const auto s = surface->size();
        setImplicitSize(s.width(), s.height());
    }

    Q_EMIT surfaceChanged();
}

bool WSurfaceItemContent::isTextureProvider() const
{
    return true;
}

QSGTextureProvider *WSurfaceItemContent::textureProvider() const
{
    if (QQuickItem::isTextureProvider())
        return QQuickItem::textureProvider();

    return wTextureProvider();
}

WSGTextureProvider *WSurfaceItemContent::wTextureProvider() const
{
    W_DC(WSurfaceItemContent);

    auto w = qobject_cast<WOutputRenderWindow*>(d->window);
    if (!w || !d->sceneGraphRenderContext() || QThread::currentThread() != d->sceneGraphRenderContext()->thread()) {
        qCWarning(lcWlSurface, "WQuickCursor::textureProvider: can only be queried on the rendering thread of an WOutputRenderWindow");
        return nullptr;
    }

    if (!d->textureProvider) {
        d->textureProvider = new WSGTextureProvider(w);
        d->textureProvider->setSmooth(smooth());
        connect(this, &WSurfaceItemContent::smoothChanged,
                d->textureProvider, &WSGTextureProvider::setSmooth);

        // The item's locked buffer can differ from the latest surface commit.
        d->textureProvider->setBuffer(d->buffer.get());
    }
    return d->textureProvider;
}

WOutputRenderWindow *WSurfaceItemContent::outputRenderWindow() const
{
    return qobject_cast<WOutputRenderWindow*>(window());
}

bool WSurfaceItemContent::cacheLastBuffer() const
{
    W_DC(WSurfaceItemContent);
    return !d->dontCacheLastBuffer;
}

void WSurfaceItemContent::setCacheLastBuffer(bool newCacheLastBuffer)
{
    W_D(WSurfaceItemContent);
    if (d->dontCacheLastBuffer == !newCacheLastBuffer)
        return;
    d->dontCacheLastBuffer = !newCacheLastBuffer;

    if (d->dontCacheLastBuffer && !d->surface) {
        d->buffer.reset();
        d->cleanTextureProvider();
        update();
    }

    Q_EMIT cacheLastBufferChanged();
}

bool WSurfaceItemContent::live() const
{
    W_DC(WSurfaceItemContent);
    return d->live;
}

void WSurfaceItemContent::setLive(bool live)
{
    W_D(WSurfaceItemContent);
    if (d->live == live)
        return;
    d->live = live;
    d->fullUpdate = true;
    if (live && d->surface && isComponentComplete()) {
        d->assignBuffer(d->surface->buffer());
        d->updateSurfaceState();
    } else {
        d->buffer.reset(d->buffer.get(), false);
    }
    Q_EMIT liveChanged();
}

QPoint WSurfaceItemContent::bufferOffset() const
{
    W_DC(WSurfaceItemContent);
    return d->bufferOffset;
}

bool WSurfaceItemContent::ignoreBufferOffset() const
{
    W_DC(WSurfaceItemContent);
    return d->ignoreBufferOffset;
}

void WSurfaceItemContent::setIgnoreBufferOffset(bool newIgnoreBufferOffset)
{
    W_D(WSurfaceItemContent);
    if (d->ignoreBufferOffset == newIgnoreBufferOffset)
        return;
    d->ignoreBufferOffset = newIgnoreBufferOffset;
    if (!d->bufferOffset.isNull())
        update();
    Q_EMIT ignoreBufferOffsetChanged();
}

QRectF WSurfaceItemContent::bufferSourceRect() const
{
    W_DC(WSurfaceItemContent);
    return QRectF(d->bufferSourceBox.topLeft() / d->devicePixelRatio,
                  d->bufferSourceBox.size() / d->devicePixelRatio);
}

qreal WSurfaceItemContent::devicePixelRatio() const
{
    W_DC(WSurfaceItemContent);
    return d->devicePixelRatio;
}

void WSurfaceItemContent::componentComplete()
{
    QQuickItem::componentComplete();

    W_D(WSurfaceItemContent);
    if (d->surface)
        d->init();
}

qreal WSurfaceItemContent::alphaModifier() const
{
    W_DC(WSurfaceItemContent);
    return d->alphaModifier;
}

class Q_DECL_HIDDEN WSGRenderFootprintNode: public WSGBatchRenderer::SurfaceMarker
{
public:
    WSGRenderFootprintNode(WSurfaceItemContent *owner)
        : m_owner(owner)
    {
        setFlag(QSGNode::OwnedByParent); // parent is fixed, auto release
    }

    ~WSGRenderFootprintNode() {}

    void render(const RenderState*) override
    {
        if (Q_LIKELY(m_owner))
            m_owner->d_func()->rendered = true;
    }

    RenderingFlags flags() const override
    {
        return NoExternalRendering | BoundedRectRendering | DepthAwareRendering | OpaqueRendering;
    }

public:
    QPointer<WSurfaceItemContent> m_owner;
};

QSGNode *WSurfaceItemContent::updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *)
{
    W_D(WSurfaceItemContent);

    const bool hadProvider = d->textureProvider;
    auto *tp = wTextureProvider();
    if (!tp) {
        delete oldNode;
        return nullptr;
    }
    const bool vulkanRhi = usesVulkanRhi(tp->window());
    const bool hadNode = oldNode;
    auto *owner = d->buffer.get();
    auto *client = owner ? wlr_client_buffer_get(owner) : nullptr;
    auto *expected = client ? client->texture : nullptr;
    if (hadProvider && (d->live || !tp->texture() || tp->wlrBuffer() != owner)) {
        if (!vulkanRhi && expected)
            tp->setTexture(expected, owner);
        else
            tp->setBuffer(owner);
    }

    // A failed GL import clears the wrapper. Vulkan may keep its old
    // owner and texture instead. Neither can consume this commit's
    // texels or report presentation of the new surface.
    const bool imported = tp->window()->rhi() ? tp->hasTexture() : tp->texture() != nullptr;
    if (Q_UNLIKELY(owner && (!imported || tp->wlrBuffer() != owner
                             || (client && tp->qwTexture() != expected)))) {
        d->fullUpdate = true;
        d->feedbackCallbackActive = false;
        tp->clearSurfaceContent();
        if (d->importRetries < 3) {
            ++d->importRetries;
            tp->window()->retrySurfaceImport(this);
        } else {
            // A permanently unsupported buffer must not stall unrelated
            // clients. Leave this node absent until its next update.
            tp->setBuffer(nullptr);
        }
        delete oldNode;
        return nullptr;
    }
    d->importRetries = 0;

    if (!tp->texture() || width() <= 0 || height() <= 0) {
        if (vulkanRhi)
            tp->clearSurfaceContent();
        delete oldNode;
        return nullptr;
    }

    auto node = static_cast<QSGImageNode*>(oldNode);
    if (Q_UNLIKELY(!node)) {
        node = window()->createImageNode();
        node->setOwnsTexture(false);
        if (!vulkanRhi)
            node->appendChildNode(new WSGRenderFootprintNode(this));
    }

    auto texture = tp->texture();
    const QRectF targetGeometry(d->ignoreBufferOffset ? QPointF() : d->bufferOffset, size());
    const auto filtering = smooth() ? QSGTexture::Linear : QSGTexture::Nearest;
    if (vulkanRhi || (WSGBatchRenderer::damageMode() != WSGBatchRenderer::DamageMode::Off
                      && QQuickWindow::graphicsApi() == QSGRendererInterface::OpenGL)) {
        d->updateImage(node, texture, targetGeometry, filtering);
    } else {
        node->setTexture(texture);
        node->setSourceRect(d->bufferSourceBox);
        node->setRect(targetGeometry);
        node->setFiltering(filtering);
    }
    if (!vulkanRhi)
        return node;

    // presentation feedback / VKTRACE: register a node-keyed draw callback
    // instead of adding a per-surface QSGRenderNode. The vendored batch
    // renderer invokes it after the image node's batch is drawn, so it costs no
    // extra draw and does not split neighbouring image batches.
    auto *renderWindow = outputRenderWindow();
    const bool wantDrawCallback = d->live && renderWindow && d->surface
        && renderWindow->needsSurfaceDrawCallback(d->surface);
    if (wantDrawCallback)
        tp->setSurfaceContent(this, node);
    else
        tp->clearSurfaceContent();

    if (hadNode && d->feedbackCallbackActive != wantDrawCallback)
        node->markDirty(QSGNode::DirtyMaterial);
    d->feedbackCallbackActive = wantDrawCallback;

    return node;
}

void WSurfaceItemContent::markContentDrawn()
{
    W_D(WSurfaceItemContent);
    if (!d->live || !d->surface)
        return;

    auto *renderWindow = outputRenderWindow();
    if (!renderWindow || !usesVulkanRhi(renderWindow))
        return;

    d->rendered = true;

    if (!renderWindow->needsSurfaceDrawCallback(d->surface))
        return;

    auto *tp = d->textureProvider;
    if (!tp)
        return;

    WVulkanTrace::surfaceFootprint(renderWindow, tp, tp->qwTexture(), d->surface);
    renderWindow->markSurfaceTexturedForPresentation(d->surface);
}

void WSurfaceItemContent::releaseResources()
{
    W_D(WSurfaceItemContent);

    d->cleanTextureProvider();
    d->invalidate();

    // Force to update the contents, avoid to render the invalid textures
    // Only mark dirty if we have a valid window to avoid crashes during window destruction
    if (window()) {
        QQuickItemPrivate::get(this)->dirty(QQuickItemPrivate::Content);
    }
}

void WSurfaceItemContent::itemChange(ItemChange change, const ItemChangeData &data)
{
    QQuickItem::itemChange(change, data);
    W_D(WSurfaceItemContent);
    if (change == QQuickItem::ItemSceneChange) {
        d->updateFrameDoneConnection();
        d->setDevicePixelRatio(data.window ? data.window->effectiveDevicePixelRatio() : 1.0);
    } else if (change == QQuickItem::ItemDevicePixelRatioHasChanged) {
        d->setDevicePixelRatio(data.realValue);
    }
}

void WSurfaceItemContent::invalidateSceneGraph()
{
    W_D(WSurfaceItemContent);
    if (d->textureProvider)
        delete d->textureProvider;
    d->textureProvider = nullptr;
}

WSurfaceItem::WSurfaceItem(QQuickItem *parent)
    : WSurfaceItem(*new WSurfaceItemPrivate(), parent)
{
}

WSurfaceItem::WSurfaceItem(WSurfaceItemPrivate &dd, QQuickItem *parent)
    : QQuickItem(dd, parent)
{
    setFlag(ItemIsFocusScope);
}

WSurfaceItem::~WSurfaceItem()
{

}

QRectF WSurfaceItem::boundingRect() const
{
    W_DC(WSurfaceItem);
    return d->boundingRect;
}

bool WSurfaceItem::backgroundBlurEnabled() const
{
    Q_D(const WSurfaceItem);
    // Report the clipped region: a committed region that lies entirely
    // outside the surface must not enable blur anywhere.
    return !pixman_region32_empty(&d->backgroundBlurClippedRegion);
}

// A client-controlled wl_region can contain an arbitrary number of
// rectangles.  Exposing all of them to QML would let a malicious client
// create an unbounded Repeater and an unbounded number of scene-graph items.
// Keep the common region exact; for pathological regions fall back to the
// bounding rectangle, which is less precise but bounded.
constexpr int MaxBackgroundBlurRects = 64;

QVariantList WSurfaceItem::backgroundBlurRegionRects() const
{
    Q_D(const WSurfaceItem);

    QVariantList list;
    int rectCount = 0;
    const auto *rects = pixman_region32_rectangles(&d->backgroundBlurClippedRegion,
                                                   &rectCount);
    if (rectCount > MaxBackgroundBlurRects) {
        const auto *extents = pixman_region32_extents(&d->backgroundBlurClippedRegion);
        QVariantMap rect;
        rect.insert(QStringLiteral("x"), extents->x1);
        rect.insert(QStringLiteral("y"), extents->y1);
        rect.insert(QStringLiteral("width"), extents->x2 - extents->x1);
        rect.insert(QStringLiteral("height"), extents->y2 - extents->y1);
        list.append(rect);
        return list;
    }
    list.reserve(rectCount);
    for (int i = 0; i < rectCount; ++i) {
        QVariantMap rect;
        rect.insert(QStringLiteral("x"), rects[i].x1);
        rect.insert(QStringLiteral("y"), rects[i].y1);
        rect.insert(QStringLiteral("width"), rects[i].x2 - rects[i].x1);
        rect.insert(QStringLiteral("height"), rects[i].y2 - rects[i].y1);
        list.append(rect);
    }
    return list;
}

bool WSurfaceItem::backgroundBlurCoversSurface() const
{
    Q_D(const WSurfaceItem);
    return d->backgroundBlurCoversSurface;
}

void WSurfaceItemPrivate::updateBackgroundBlurRegion()
{
    Q_Q(WSurfaceItem);

    // No surface (yet/anymore): clear any residual region so
    // backgroundBlurEnabled() doesn't keep reporting stale state.
    const auto *state = (surface && surface->handle())
            ? wlr_ext_background_effect_v1_get_surface_state(surface->handle())
            : nullptr;

    bool rawChanged = false;
    if (state) {
        if (!pixman_region32_equal(&state->blur_region, &backgroundBlurRegion)) {
            pixman_region32_copy(&backgroundBlurRegion, &state->blur_region);
            rawChanged = true;
        }
    } else if (!pixman_region32_empty(&backgroundBlurRegion)) {
        pixman_region32_clear(&backgroundBlurRegion);
        rawChanged = true;
    }

    // The protocol requires the compositor to clip the region to the surface
    // size. Keep the raw region around so a later surface resize can re-clip
    // instead of losing the parts that are temporarily outside the surface.
    pixman_region32_t clipped;
    pixman_region32_init(&clipped);
    bool covers = false;
    if (surface && surface->handle()) {
        const QSize surfaceSize = surface->size();
        if (surfaceSize.width() > 0 && surfaceSize.height() > 0
                && !pixman_region32_empty(&backgroundBlurRegion)) {
            pixman_region32_intersect_rect(&clipped,
                                           &backgroundBlurRegion,
                                           0,
                                           0,
                                           surfaceSize.width(),
                                           surfaceSize.height());
            if (!pixman_region32_empty(&clipped)) {
                const pixman_box32_t surfaceRect = {
                    0,
                    0,
                    surfaceSize.width(),
                    surfaceSize.height(),
                };
                covers = pixman_region32_contains_rectangle(&clipped, &surfaceRect)
                    == PIXMAN_REGION_IN;
            }
        }
    }

    const bool clippedChanged = !pixman_region32_equal(&clipped,
                                                       &backgroundBlurClippedRegion);
    const bool coversChanged = covers != backgroundBlurCoversSurface;
    if (clippedChanged)
        pixman_region32_copy(&backgroundBlurClippedRegion, &clipped);
    backgroundBlurCoversSurface = covers;
    pixman_region32_fini(&clipped);

    if (!rawChanged && !clippedChanged && !coversChanged)
        return;

    Q_EMIT q->backgroundBlurRegionChanged();
}

WSurfaceItem *WSurfaceItem::fromFocusObject(QObject *focusObject)
{
    if (auto item = qobject_cast<EventItem*>(focusObject))
        return item->d()->q_func();
    return nullptr;
}

WSurface *WSurfaceItem::surface() const
{
    Q_D(const WSurfaceItem);
    return d->surface.get();
}

void WSurfaceItem::setSurface(WSurface *surface)
{
    Q_D(WSurfaceItem);

    // when surface is null and original surface has destroyed also need reset
    if (surface && d->surface == surface)
        return;

    auto oldSurface = d->surface;
    d->beforeRequestResizeSurfaceStateSeq = 0;
    d->surface = surface;
    if (d->ready) {
        d->ready = false;
        Q_EMIT readyChanged();
    }
    if (d->componentComplete) {
        if (oldSurface) {
            oldSurface->disconnect(this);
        }

        if (d->surface)
            initSurface();
    }

    // TODO: reset subsurfaces?

    if (!d->surface)
        releaseResources();

    if (auto content = d->getItemContent())
        content->setSurface(surface);

    // Sync the blur region with the new surface; clears any residual region
    // when the surface is reset or replaced.
    d->updateBackgroundBlurRegion();

    Q_EMIT surfaceChanged();
}

QQuickItem *WSurfaceItem::contentItem() const
{
    Q_D(const WSurfaceItem);
    return d->contentContainer;
}

QQuickItem *WSurfaceItem::eventItem() const
{
    Q_D(const WSurfaceItem);
    return d->eventItem;
}

WSurfaceItem::ResizeMode WSurfaceItem::resizeMode() const
{
    Q_D(const WSurfaceItem);

    return d->resizeMode;
}

void WSurfaceItem::setResizeMode(ResizeMode newResizeMode)
{
    Q_D(WSurfaceItem);

    if (d->resizeMode == newResizeMode)
        return;
    d->resizeMode = newResizeMode;
    Q_EMIT resizeModeChanged();
}

void WSurfaceItem::resize(ResizeMode mode)
{
    Q_D(WSurfaceItem);

    if (mode == ManualResize) {
        qmlWarning(this) << "Can't resize WSurfaceItem for ManualResize mode.";
        return;
    }

    if (!d->surfaceState)
        return;

    if (!d->effectiveVisible)
        return;

    d->doResize(mode);
}

bool WSurfaceItem::effectiveVisible() const
{
    Q_D(const WSurfaceItem);
    return d->effectiveVisible;
}

WSurfaceItem::Flags WSurfaceItem::flags() const
{
    Q_D(const WSurfaceItem);
    return d->surfaceFlags;
}

void WSurfaceItem::setFlags(const Flags &newFlags)
{
    Q_D(WSurfaceItem);

    if (d->surfaceFlags == newFlags)
        return;
    d->surfaceFlags = newFlags;
    d->updateEventItem(false);

    if (auto content = d->getItemContent()) {
        content->setCacheLastBuffer(!newFlags.testFlag(DontCacheLastBuffer));
        content->setLive(!newFlags.testFlag(NonLive));
    }

    if (d->surface) {
        for (auto *subsurface : d->surface->subsurfaces()) {
            if (auto *item = subsurface->getAttachedData<WSurfaceItem>(this)) {
                item->setFlags(newFlags);
            }
        }
    }

    Q_EMIT flagsChanged();
}

qreal WSurfaceItem::rightPadding() const
{
    Q_D(const WSurfaceItem);
    return d->paddings.right();
}

void WSurfaceItem::setRightPadding(qreal newRightPadding)
{
    Q_D(WSurfaceItem);
    if (qFuzzyCompare(d->paddings.right(), newRightPadding))
        return;
    d->paddings.setRight(newRightPadding);
    d->onPaddingsChanged();
    setImplicitWidth(d->calculateImplicitWidth());
    Q_EMIT rightPaddingChanged();
}

qreal WSurfaceItem::surfaceSizeRatio() const
{
    Q_D(const WSurfaceItem);
    return d->surfaceSizeRatio;
}

void WSurfaceItem::setSurfaceSizeRatio(qreal ssr)
{
    Q_D(WSurfaceItem);

    if (qFuzzyCompare(ssr, d->surfaceSizeRatio))
        return;
    d->surfaceSizeRatio = ssr;
    Q_EMIT surfaceSizeRatioChanged();

    surfaceSizeRatioChange();
}

qreal WSurfaceItem::bufferScale() const
{
    Q_D(const WSurfaceItem);

    return d->surfaceState ? d->surfaceState->bufferScale : 1.0;
}

QQmlComponent *WSurfaceItem::delegate() const
{
    Q_D(const WSurfaceItem);

    return d->delegate;
}

void WSurfaceItem::setDelegate(QQmlComponent *newDelegate)
{
    Q_D(WSurfaceItem);

    if (d->delegate == newDelegate)
        return;
    d->delegate = newDelegate;
    d->delegateIsDirty = true;
    if (d->componentComplete)
        d->initForDelegate();

    if (flags() & DelegateForSubsurface) {
        if (d->surface) {
            for (auto *subsurface : d->surface->subsurfaces()) {
                if (auto *item = subsurface->getAttachedData<WSurfaceItem>(this)) {
                    item->setDelegate(newDelegate);
                }
            }
        }
    }

    Q_EMIT delegateChanged();
}

qreal WSurfaceItem::leftPadding() const
{
    Q_D(const WSurfaceItem);
    return d->paddings.left();
}

void WSurfaceItem::setLeftPadding(qreal newLeftPadding)
{
    Q_D(WSurfaceItem);
    if (qFuzzyCompare(d->paddings.left(), newLeftPadding))
        return;
    d->paddings.setLeft(newLeftPadding);
    d->onPaddingsChanged();
    setImplicitWidth(d->calculateImplicitWidth());
    Q_EMIT leftPaddingChanged();
}

qreal WSurfaceItem::bottomPadding() const
{
    Q_D(const WSurfaceItem);
    return d->paddings.bottom();
}

void WSurfaceItem::setBottomPadding(qreal newBottomPadding)
{
    Q_D(WSurfaceItem);
    if (qFuzzyCompare(d->paddings.bottom(), newBottomPadding))
        return;
    d->paddings.setBottom(newBottomPadding);
    d->onPaddingsChanged();
    setImplicitHeight(d->calculateImplicitHeight());
    Q_EMIT bottomPaddingChanged();
}

qreal WSurfaceItem::topPadding() const
{
    Q_D(const WSurfaceItem);
    return d->paddings.top();
}

void WSurfaceItem::setTopPadding(qreal newTopPadding)
{
    Q_D(WSurfaceItem);
    if (qFuzzyCompare(d->paddings.top(), newTopPadding))
        return;
    d->paddings.setTop(newTopPadding);
    d->onPaddingsChanged();
    setImplicitHeight(d->calculateImplicitHeight());
    Q_EMIT topPaddingChanged();
}

void WSurfaceItem::componentComplete()
{
    Q_D(WSurfaceItem);

    if (d->surface) {
        initSurface();
    }

    QQuickItem::componentComplete();
}

void WSurfaceItem::geometryChange(const QRectF &newGeometry, const QRectF &oldGeometry)
{
    Q_D(WSurfaceItem);

    QQuickItem::geometryChange(newGeometry, oldGeometry);

    if (newGeometry.size() == oldGeometry.size())
        return;

    if (d->resizeMode == SizeToSurface) {
        if (d->effectiveVisible) {
            const QSizeF newSize = newGeometry.size();
            const QSizeF oldSize = oldGeometry.size();

            d->resizeSurfaceToItemSize(((newSize - d->paddingsSize()) * d->surfaceSizeRatio).toSize(),
                                       ((newSize - oldSize) * d->surfaceSizeRatio).toSize());
        }
    } else if (!d->surface && d->resizeMode != ManualResize) {
        if (d->contentContainer)
            d->contentContainer->setSize(d->contentContainer->size() +
                                         (newGeometry.size() - oldGeometry.size()) * d->surfaceSizeRatio);
    }

    d->updateBoundingRect();
}

void WSurfaceItem::itemChange(ItemChange change, const ItemChangeData &data)
{
    QQuickItem::itemChange(change, data);
    Q_D(WSurfaceItem);

    if (!d->componentComplete)
        return;

    if (change == ItemVisibleHasChanged) {
        if (d->surface) {
            if (d->effectiveVisible) {
                if (d->resizeMode != ManualResize)
                    d->doResize(d->resizeMode);
                d->contentContainer->setSize(d->surfaceState->contentSize);
                d->updateBoundingRect();
            }
        }

        Q_EMIT effectiveVisibleChanged();
    }
}

void WSurfaceItem::focusInEvent(QFocusEvent *event)
{
    QQuickItem::focusInEvent(event);

    // Q_D(WSurfaceItem);
    // if (d->eventItem)
    //     d->eventItem->forceActiveFocus(event->reason());
}

void WSurfaceItem::releaseResources()
{
    Q_D(WSurfaceItem);

    d->beforeRequestResizeSurfaceStateSeq = 0;

    if (d->surface) {
        d->surface->disconnect(this);
    }

    if (!d->surfaceFlags.testFlag(DontCacheLastBuffer)) {
        if (d->surface) {
            // Keep subsurface items alive as part of this item's cached last buffer.
            // They must leave d->subsurfaces, otherwise later bounding-rect updates may
            // treat cached/detached items as live subsurfaces. Once removed, the
            // queued auto-destroy handler below will skip deleteLater().
            const auto subsurfaces = d->surface->subsurfaces();
            for (auto *subsurface : subsurfaces) {
                if (auto *item = subsurface->getAttachedData<WSurfaceItem>(this)) {
                    subsurface->removeAttachedData<WSurfaceItem>(this);
                    subsurface->disconnect(this);
                    item->releaseResources();
                }
            }
        }
    } else {
        if (d->surface) {
            for (auto *subsurface : d->surface->subsurfaces()) {
                if (auto *item = subsurface->getAttachedData<WSurfaceItem>(this)) {
                    subsurface->removeAttachedData<WSurfaceItem>(this);
                    Q_EMIT subsurfaceRemoved(item);
                    item->deleteLater();
                }
            }
        }
    }
    d->cleanupSubsurfaceContainers();

    if (auto content = d->getItemContent())
        content->d_func()->invalidate();

    d->updateEventItem(true);
}

void WSurfaceItem::initSurface()
{
    Q_D(WSurfaceItem);

    d->initForDelegate();
    d->initForSurface();
}

bool WSurfaceItem::sendEvent(QInputEvent *event)
{
    Q_D(WSurfaceItem);
    if (!d->surface)
        return false;

    return WSeat::sendEvent(d->surface.get(), this, d->eventItem, event);
}

bool WSurfaceItem::doResizeSurface(const QSize &newSize)
{
    Q_D(WSurfaceItem);
    Q_ASSERT(d->shellSurface);
    d->shellSurface->resize(newSize);
    return true;
}

void WSurfaceItem::onSurfaceCommit()
{
    Q_D(WSurfaceItem);

    updateSurfaceState();

    d->updateBackgroundBlurRegion();

    // Maybe the beforeRequestResizeSurfaceStateSeq is set by resizeSurfaceToItemSize,
    // the resizeSurfaceToItemSize wants to resize the wl_surface to current size of WSurfaceitem,
    // If change the WSurfaceItem's size at here, you will see the WSurfaceItem flash.
    if (d->beforeRequestResizeSurfaceStateSeq < d->surface->handle()->current.seq) {
        if (d->beforeRequestResizeSurfaceStateSeq != 0) {
            Q_ASSERT(d->beforeRequestResizeSurfaceStateSeq == d->surface->handle()->current.seq - 1);
            d->beforeRequestResizeSurfaceStateSeq = 0;
        }

        if (d->effectiveVisible) {
            if (d->resizeMode == WSurfaceItem::SizeFromSurface)
                d->doResize(d->resizeMode);

            d->contentContainer->setSize(d->surfaceState->contentSize);
        }
        d->updateContentPosition();
    }

    d->updateSubsurfaceItem();
}

bool WSurfaceItem::resizeSurface(const QSizeF &newSize, bool tryExec)
{
    Q_D(const WSurfaceItem);
    if (!d->shellSurface || !d->contentContainer)
        return false;
    if (tryExec)
        return true;

    QRectF tmp(0, 0, newSize.width(), newSize.height());
    tmp -= d->paddings;
    // See surfaceSizeRatio, the content item maybe has been scaled.
    const QSize mappedSize = mapRectToItem(d->contentContainer, tmp).size().toSize();
    QSize clipedSize;
    if (!d->shellSurface->checkNewSize(mappedSize, &clipedSize))
        return doResizeSurface(clipedSize);
    else
        return doResizeSurface(mappedSize);
}

QRectF WSurfaceItem::getContentGeometry() const
{
    Q_D(const WSurfaceItem);
    return QRectF(QPointF(0, 0), d->surface->size());
}

QPointF WSurfaceItem::mapFromSurface(const QPointF &point) const
{
    // NOTE: this does NOT divide by surfaceSizeRatio. Unlike
    // updateContentPosition(), which maps buffer-space content into the
    // (scaled) contentContainer, this maps a surface/buffer-local point into
    // item-local coordinates assuming ratio == 1. XDG popup parents are Wayland
    // surfaces (ratio always 1), so popup placement is safe; XWayland callers
    // (ratio may differ) must scale before calling this.
    const QPointF offset = getContentGeometry().topLeft();
    return QPointF(point.x() + leftPadding() - offset.x(),
                   point.y() + topPadding() - offset.y());
}

QSizeF WSurfaceItem::getContentSize() const
{
    Q_D(const WSurfaceItem);
    return d->surface->size();
}

bool WSurfaceItem::inputRegionContains(const QPointF &position) const
{
    Q_D(const WSurfaceItem);
    Q_ASSERT(d->surface);
    return d->surface->inputRegionContains(position);
}

void WSurfaceItem::surfaceSizeRatioChange()
{
    Q_D(WSurfaceItem);

    if (d->resizeMode != ManualResize)
        resize(d->resizeMode);

    if (d->contentContainer) {
        d->contentContainer->setTransformOrigin(QQuickItem::TopLeft);
        d->contentContainer->setScale(1.0 / d->surfaceSizeRatio);
    }

    if (d->surfaceState) {
        d->updateContentPosition();
    }

    if (d->eventItem) {
        d->updateEventItemGeometry();
    }

    if (d->surface) {
        d->updateSubsurfaceItem();
    }
}

void WSurfaceItem::updateSurfaceState()
{
    Q_D(WSurfaceItem);

    bool bufferScaleChanged = false;
    if (Q_LIKELY(d->surface)) {
        bufferScaleChanged = !qFuzzyCompare(d->surfaceState->bufferScale, d->surface->bufferScale());
        d->surfaceState->bufferScale = d->surface->bufferScale();
    }

    d->surfaceState->contentGeometry = getContentGeometry();
    d->surfaceState->contentSize = getContentSize();

    setImplicitSize(d->calculateImplicitWidth(),
                    d->calculateImplicitHeight());

    if (!d->ready && implicitWidth() > 0 && implicitHeight() > 0) {
        d->ready = true;
        Q_EMIT readyChanged();
    }

    if (bufferScaleChanged)
        Q_EMIT this->bufferScaleChanged();
}

WSurfaceItemPrivate::WSurfaceItemPrivate()
{
    smooth = true;
    pixman_region32_init(&backgroundBlurRegion);
    pixman_region32_init(&backgroundBlurClippedRegion);
}

WSurfaceItemPrivate::~WSurfaceItemPrivate()
{
    pixman_region32_fini(&backgroundBlurClippedRegion);
    pixman_region32_fini(&backgroundBlurRegion);
}

void WSurfaceItemPrivate::initForSurface()
{
    Q_Q(WSurfaceItem);

    if (surface) {
        for (auto *subsurface : surface->subsurfaces()) {
            if (auto *item = subsurface->getAttachedData<WSurfaceItem>(q)) {
                subsurface->removeAttachedData<WSurfaceItem>(q);
                subsurface->disconnect(q);
                Q_EMIT q->subsurfaceRemoved(item);
                item->deleteLater();
            }
        }
    }
    cleanupSubsurfaceContainers();

    if (!surfaceState)
        surfaceState.reset(new SurfaceState());

    QObject::connect(surface, &WSurface::beforeDestroy, q,
                     &WSurfaceItem::releaseResources, Qt::DirectConnection);
    QObject::connect(surface, &WSurface::subsurfaceAdded, q, [this](WSubsurface *subsurface) {
        ensureSubsurfaceItem(subsurface);
        reorderSubsurfaceItems();
        updateBoundingRect();
    });
    QObject::connect(surface, &WSurface::subsurfaceRemoved, q, [this](WSubsurface *subsurface) {
        removeSubsurfaceItem(subsurface);
    });
    QObject::connect(surface, &WSurface::subsurfaceOrderChanged, q, [this] {
        reorderSubsurfaceItems();
    });
    QObject::connect(surface, &WSurface::commit, q, &WSurfaceItem::onSurfaceCommit);

    for (auto *subsurface : surface->subsurfaces())
        ensureSubsurfaceItem(subsurface);
    updateEventItem(false);
    q->onSurfaceCommit();
}

void WSurfaceItemPrivate::initForDelegate()
{
    Q_Q(WSurfaceItem);

    std::unique_ptr<QQuickItem> newContentContainer;

    if (!delegate) {
        if (getItemContent()) {
            Q_ASSERT(!delegateIsDirty);
            return;
        }

        delegateIsDirty = false;
        auto contentItem = new WSurfaceItemContent(q);
        if (surface)
            contentItem->setSurface(surface);
        contentItem->setCacheLastBuffer(!surfaceFlags.testFlag(WSurfaceItem::DontCacheLastBuffer));
        contentItem->setSmooth(q->smooth());
        contentItem->setLive(!q->flags().testFlag(WSurfaceItem::NonLive));
        QObject::connect(q, &WSurfaceItem::smoothChanged, contentItem, &WSurfaceItemContent::setSmooth);
        newContentContainer.reset(contentItem);
    } else if (delegateIsDirty) {
        auto obj = delegate->createWithInitialProperties({{"surface", QVariant::fromValue(q)}}, qmlContext(q));
        if (!obj) {
            qCWarning(lcWlSurface) << "Failed on create surface item from delegate, error mssage:"
                       << delegate->errorString();
            return;
        }

        delegateIsDirty = false;
        auto contentItem = qobject_cast<QQuickItem*>(obj);
        if (!contentItem)
            qFatal() << "SurfaceItem's delegate must is Item";

        newContentContainer.reset(new QQuickItem(q));
        QQmlEngine::setObjectOwnership(contentItem, QQmlEngine::CppOwnership);
        contentItem->setParent(newContentContainer.get());
        contentItem->setParentItem(newContentContainer.get());
    }

    if (!newContentContainer)
        return;

    newContentContainer->setZ(qreal(WSurfaceItem::ZOrder::ContentItem));

    if (contentContainer) {
        newContentContainer->setPosition(contentContainer->position());
        newContentContainer->setSize(contentContainer->size());
        newContentContainer->setTransformOrigin(contentContainer->transformOrigin());
        newContentContainer->setScale(contentContainer->scale());

        contentContainer->disconnect(q);
        contentContainer->deleteLater();
    } else {
        newContentContainer->setTransformOrigin(QQuickItem::TransformOrigin::TopLeft);
        newContentContainer->setScale(1.0 / surfaceSizeRatio);
    }
    contentContainer = newContentContainer.release();

    updateEventItem(false);
    updateBoundingRect();
    if (eventItem)
        updateEventItemGeometry();

    Q_EMIT q->contentItemChanged();
}

void WSurfaceItemPrivate::updateSubsurfaceItem()
{
    Q_ASSERT(surface);
    Q_ASSERT(contentContainer);
    for (auto *subsurface : surface->subsurfaces())
        ensureSubsurfaceItem(subsurface);
    reorderSubsurfaceItems();
    updateSubsurfacePositions();
    updateBoundingRect();
}

void WSurfaceItemPrivate::onPaddingsChanged()
{
    if (!surface || !surfaceState)
        return;

    if (resizeMode != WSurfaceItem::ManualResize && effectiveVisible)
        doResize(resizeMode);
    updateContentPosition();

    // subsurfae need contentContainer's position
    updateSubsurfaceItem();
}

void WSurfaceItemPrivate::updateContentPosition()
{
    Q_ASSERT(surfaceState);
    contentContainer->setPosition(-surfaceState->contentGeometry.topLeft() / surfaceSizeRatio
                                  + QPointF(paddings.left(), paddings.top()));
    updateBoundingRect();
}

WSurfaceItem *WSurfaceItemPrivate::ensureSubsurfaceItem(WSubsurface *subsurface)
{
    Q_Q(WSurfaceItem);
    Q_ASSERT(subsurface);

    if (auto *item = subsurface->getAttachedData<WSurfaceItem>(q))
        return item;

    // Keep the item owned by the parent surface item; its visual parent is
    // assigned to the below/above container during subsurface reordering.
    auto *item = new WSurfaceItem(q);
    item->setDelegate(delegate);
    item->setFlags(surfaceFlags);
    item->setSurface(subsurface->surface());
    item->setSurfaceSizeRatio(surfaceSizeRatio);
    item->setSmooth(q->smooth());
    item->setVisible(subsurface->isMapped());
    subsurface->setAttachedData<WSurfaceItem>(q, item);

    QObject::connect(item, &QObject::destroyed, subsurface, [subsurface, item, q] {
        if (subsurface->getAttachedData<WSurfaceItem>(q) == item)
            subsurface->removeAttachedData<WSurfaceItem>(q);
    });
    QObject::connect(q, &WSurfaceItem::smoothChanged, item, &WSurfaceItem::setSmooth);
    QObject::connect(item, &WSurfaceItem::boundingRectChanged, q, [this] {
        updateBoundingRect();
    });
    QObject::connect(subsurface, &WSubsurface::positionChanged, q, [this, subsurface] {
        updateSubsurfacePositions();
        updateBoundingRect();
    });
    QObject::connect(subsurface, &WSubsurface::mappedChanged, q, [this, subsurface, q](bool mapped) {
        if (auto *item = subsurface->getAttachedData<WSurfaceItem>(q))
            item->setVisible(mapped);
    });

    Q_EMIT q->subsurfaceAdded(item);
    return item;
}

void WSurfaceItemPrivate::removeSubsurfaceItem(WSubsurface *subsurface)
{
    WSurfaceItem *item = subsurface->getAttachedData<WSurfaceItem>(q_func());
    if (!item)
        return;

    subsurface->removeAttachedData<WSurfaceItem>(q_func());

    Q_EMIT q_func()->subsurfaceRemoved(item);
    item->deleteLater();
    reorderSubsurfaceItems();
    updateBoundingRect();
}

void WSurfaceItemPrivate::updateSubsurfaceContainer(WSubsurface::Place place,
                                                     const QList<WSubsurface *> &subsurfaces,
                                                     QPointer<SubsurfaceContainer> &container)
{
    Q_Q(WSurfaceItem);
    if (!subsurfaces.isEmpty()) {
        if (container)
            return;

        container = new SubsurfaceContainer(q);
        const auto zOrder = place == WSubsurface::Place::Below
            ? WSurfaceItem::ZOrder::BelowSubsurface
            : WSurfaceItem::ZOrder::AboveSubsurface;
        container->setZ(static_cast<qreal>(zOrder));
        container->setVisible(subsurfacesVisible);
        QQuickItemPrivate::get(container)->anchors()->setFill(q);
        return;
    }

    if (!container)
        return;
    // reorderSubsurfaceItems() may have just moved the last child out of this
    // container. Delete immediately when already empty, otherwise wait for the
    // child-removed event before deleting it.
    if (container->isEmpty()) {
        delete container;
    } else {
        container->deleteAfterEmpty();
    }
    container = nullptr;
}

void WSurfaceItemPrivate::cleanupSubsurfaceContainers()
{
    auto cleanup = [](QPointer<SubsurfaceContainer> &container) {
        if (!container)
            return;
        if (container->isEmpty()) {
            delete container;
        } else {
            container->deleteAfterEmpty();
        }
        container = nullptr;
    };

    cleanup(belowSubsurfaceContainer);
    cleanup(aboveSubsurfaceContainer);
}

void WSurfaceItemPrivate::reorderSubsurfaceItems()
{
    if (!surface)
        return;

    // Ensure destination containers exist before reparenting items. A place
    // transition (Below <-> Above) can require moving items into a newly
    // created container during this pass.
    updateSubsurfaceContainers();
    auto reorder = [owner = q_func()](const QList<WSubsurface *> &subsurfaces,
                                      SubsurfaceContainer *container) {
        QQuickItem *previous = nullptr;
        for (auto *subsurface : subsurfaces) {
            auto *item = subsurface->getAttachedData<WSurfaceItem>(owner);
            if (!item)
                continue;
            // QObject ownership stays with the parent surface item while the
            // visual parent follows the subsurface's below/above container.
            if (item->parentItem() != container)
                item->setParentItem(container);
            if (previous)
                item->stackAfter(previous);
            previous = item;
        }
    };

    reorder(surface->subsurfacesBelow(), belowSubsurfaceContainer);
    reorder(surface->subsurfacesAbove(), aboveSubsurfaceContainer);
    // Re-run container maintenance after reparenting so containers that became
    // empty during the move can be deleted or scheduled for deferred cleanup.
    updateSubsurfaceContainers();
}

void WSurfaceItemPrivate::updateSubsurfacePositions()
{
    if (!contentContainer || !surface)
        return;
    for (auto *subsurface : surface->subsurfaces()) {
        if (auto *item = subsurface->getAttachedData<WSurfaceItem>(q_func())) {
            item->setSurfaceSizeRatio(surfaceSizeRatio);
            item->setPosition(contentContainer->position() + subsurface->position() / surfaceSizeRatio);
        }
    }
}

void WSurfaceItemPrivate::updateSubsurfaceContainers()
{
    updateSubsurfaceContainer(WSubsurface::Place::Below,
                              surface->subsurfacesBelow(),
                              belowSubsurfaceContainer);
    updateSubsurfaceContainer(WSubsurface::Place::Above,
                              surface->subsurfacesAbove(),
                              aboveSubsurfaceContainer);
}

void WSurfaceItemPrivate::resizeSurfaceToItemSize(const QSize &itemSize, const QSize &sizeDiff)
{
    Q_Q(WSurfaceItem);

    Q_ASSERT_X(itemSize == ((q->size() - paddingsSize()) * surfaceSizeRatio).toSize(), "WSurfaceItem",
               "The function only using for reisze wl_surface's size to the WSurfaceItem's current size");

    if (!surface) {
        contentContainer->setSize(contentContainer->size() + sizeDiff);
        updateBoundingRect();
        return;
    }

    if (q->resizeSurface(itemSize)) {
        contentContainer->setSize(contentContainer->size() + sizeDiff);
        beforeRequestResizeSurfaceStateSeq = surface->handle()->pending.seq;
        updateBoundingRect();
    }
}

void WSurfaceItemPrivate::updateEventItem(bool forceDestroy)
{
    const bool needsEventItem = contentContainer && !forceDestroy
                                && !surfaceFlags.testFlag(WSurfaceItem::RejectEvent);
    if (bool(eventItem) == needsEventItem)
        return;

    if (auto eventItemTmp = eventItem) {
        // maybe trigger QQuickDeliveryAgentPrivate::clearFocusInScope in later,
        // first clear eventItem=nullptr to avoid forceActiveFocus on eventItem again.
        this->eventItem = nullptr;
        eventItemTmp->setVisible(false);
        eventItemTmp->setParent(nullptr);
        eventItemTmp->deleteLater();
    } else {
        eventItem = new EventItem(q_func());
        eventItem->setZ(qreal(WSurfaceItem::ZOrder::EventItem));
        eventItem->setFocus(true);
        updateEventItemGeometry();
    }

    Q_EMIT q_func()->eventItemChanged();
}

void WSurfaceItemPrivate::updateEventItemGeometry()
{
    Q_ASSERT(eventItem);
    Q_ASSERT(contentContainer);
    QQuickItemPrivate::get(eventItem)->anchors()->setFill(contentContainer);
    eventItem->setTransformOrigin(contentContainer->transformOrigin());
    eventItem->setScale(contentContainer->scale());
}

void WSurfaceItemPrivate::doResize(WSurfaceItem::ResizeMode mode)
{
    Q_ASSERT(mode != WSurfaceItem::ManualResize);
    Q_ASSERT(effectiveVisible);
    Q_ASSERT(surfaceState);
    Q_Q(WSurfaceItem);

    if (mode == WSurfaceItem::SizeFromSurface) {
        const QSizeF content = (surfaceState->contentGeometry.size() / surfaceSizeRatio) + paddingsSize();
        q->setSize(content);
    } else if (mode == WSurfaceItem::SizeToSurface) {
        const QSizeF newSize = (q->size() - paddingsSize()) * surfaceSizeRatio;
        const QSizeF oldSize = surfaceState->contentGeometry.size();

        resizeSurfaceToItemSize(newSize.toSize(), (newSize - oldSize).toSize());
    } else {
        qCWarning(lcWlSurface) << "Invalid resize mode" << mode;
    }
}

qreal WSurfaceItemPrivate::calculateImplicitWidth() const
{
    const auto ps = paddingsSize();
    if (!surfaceState)
        return ps.width();

    return surfaceState->contentGeometry.width() / surfaceSizeRatio + ps.width();
}

qreal WSurfaceItemPrivate::calculateImplicitHeight() const
{
    const auto ps = paddingsSize();
    if (!surfaceState)
        return ps.height();

    return surfaceState->contentGeometry.height() / surfaceSizeRatio + ps.height();
}

QRectF WSurfaceItemPrivate::calculateBoundingRect() const
{
    W_QC(WSurfaceItem);
    QRectF rect = QRectF(0, 0, q->width(), q->height());

    if (contentContainer)
        rect |= q->mapFromItem(contentContainer, contentContainer->boundingRect());

    if (surface) {
        for (auto *subsurface : surface->subsurfaces()) {
            if (auto *item = subsurface->getAttachedData<WSurfaceItem>(q_func())) {
                rect |= item->boundingRect().translated(item->position());
            }
        }
    }

    return rect;
}

void WSurfaceItemPrivate::updateBoundingRect()
{
    auto newBoundingRect = calculateBoundingRect();
    if (newBoundingRect == boundingRect)
        return;
    boundingRect = newBoundingRect;

    W_Q(WSurfaceItem);
    Q_EMIT q->boundingRectChanged();
}

WToplevelSurface *WSurfaceItem::shellSurface() const
{
    return d_func()->shellSurface;
}

bool WSurfaceItem::setShellSurface(WToplevelSurface *surface)
{
    Q_D(WSurfaceItem);
    if (d->shellSurface == surface)
        return false;

    if (d->shellSurface) {
        bool ok = d->shellSurface->disconnect(this);
        Q_ASSERT(ok);
    }
    d->shellSurface = surface;
    setSurface(surface ? surface->surface() : nullptr);
    Q_EMIT this->shellSurfaceChanged();
    return true;
}

void WSurfaceItemContentPrivate::cleanTextureProvider()
{
    fullUpdate = true;
    bufferDamage = {};
    if (textureProvider) {
        feedbackCallbackActive = false;
        textureProvider->clearSurfaceContent();

        // needs check window, because maybe this item's window always is nullptr,
        // so not call WSurfaceItemContent::releaseResources before destroy.
        if (window) {
            class Q_DECL_HIDDEN WSurfaceItemContentCleanupJob : public QRunnable
            {
            public:
                WSurfaceItemContentCleanupJob(QObject *object) : m_object(object) { }
                void run() override {
                    delete m_object.data();
                }
                QPointer<QObject> m_object;
            };

            auto *provider = textureProvider;
            // If scene graph teardown wins the race with the scheduled job,
            // delete the provider while QRhi is still alive. The job's
            // QPointer then becomes null and is harmless when discarded.
            QObject::connect(window, &QQuickWindow::sceneGraphInvalidated,
                             provider, [provider] { delete provider; },
                             Qt::DirectConnection);

            // Delay clean the textures until rendering has finished.
            window->scheduleRenderJob(new WSurfaceItemContentCleanupJob(provider),
                                      QQuickWindow::AfterRenderingStage);
        } else {
            delete textureProvider;
        }

        textureProvider = nullptr;
    }
}

bool WSurfaceItem::subsurfacesVisible() const
{
    Q_D(const WSurfaceItem);
    return d->subsurfacesVisible;
}

void WSurfaceItem::setSubsurfacesVisible(bool newSubsurfacesVisible)
{
    Q_D(WSurfaceItem);
    if (d->subsurfacesVisible == newSubsurfacesVisible)
        return;
    d->subsurfacesVisible = newSubsurfacesVisible;
    if (d->belowSubsurfaceContainer)
        d->belowSubsurfaceContainer->setVisible(d->subsurfacesVisible);
    if (d->aboveSubsurfaceContainer)
        d->aboveSubsurfaceContainer->setVisible(d->subsurfacesVisible);
    Q_EMIT subsurfacesVisibleChanged();
}

bool WSurfaceItem::isReady() const
{
    Q_D(const WSurfaceItem);
    return d->ready;
}

WSurfaceItemContent *WSurfaceItem::findItemContent() const
{
    QQueue<QQuickItem *> q;
    q.enqueue(const_cast<WSurfaceItem*>(this));
    while (!q.empty()) {
        auto node = q.dequeue();
        if (auto content = qobject_cast<WSurfaceItemContent *>(node))
            return content;
        const auto children = node->childItems();
        for (auto child : children) {
            q.enqueue(child);
        }
    }
    return nullptr;
}

WAYLIB_SERVER_END_NAMESPACE

#include "wsurfaceitem.moc"
