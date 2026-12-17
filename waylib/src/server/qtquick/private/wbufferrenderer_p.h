// Copyright (C) 2023-2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#pragma once

#include <wscopedvalue.h>
#include <wlr_fwd.h>
#include <wglobal.h>
#include <wpointer.h>
#include <woutputrenderwindow.h>
#include <wrenderhelper.h>

#include <wlr_all.h>

#include <QQuickItem>
#include <QQuickRenderTarget>
#include <private/qsgrenderer_p.h>

#include <optional>

Q_MOC_INCLUDE(<private/qsgplaintexture_p.h>)

QT_BEGIN_NAMESPACE
class QRhiRenderTarget;
class QSGPlainTexture;
class QSGRenderContext;
namespace WSGBatchRenderer {
class Renderer;
struct DamageTarget;
struct DamageFrame;
}
QT_END_NAMESPACE

struct pixman_region32;
WAYLIB_SERVER_BEGIN_NAMESPACE

class WSGTextureProvider;
class VulkanMirrorProvider;

// Results of one scene-graph walk over a render source. Both the Vulkan
// backdrop decision in beginRender() and the texture-sampling preparation in
// render() need the same traversal, so it runs once per source per pass.
struct WActiveSourceItems {
    QVector<WSGTextureProvider *> textureProviders;
    bool hasRenderBufferBlitter = false;
};

class WAYLIB_SERVER_EXPORT WBufferRenderer : public QQuickItem
{
    friend class WOutputRenderWindow;
    friend class WOutputRenderWindowPrivate;
    friend class OutputHelper;
    Q_OBJECT

public:
    enum RenderFlag {
        DontConfigureSwapchain = 1,
        DontTestSwapchain = 2,
        RedirectOpenGLContextDefaultFrameBufferObject = 4,
        UseCursorFormats = 8,
        TrackDamage = 16,
    };
    Q_DECLARE_FLAGS(RenderFlags, RenderFlag)

    explicit WBufferRenderer(QQuickItem *parent = nullptr);
    ~WBufferRenderer();

    WOutput *output() const;
    void setOutput(WOutput *output);

    int sourceCount() const;
    QList<QQuickItem*> sourceList() const;
    void setSourceList(QList<QQuickItem *> sources, bool hideSource);

    bool cacheBuffer() const;
    void setCacheBuffer(bool newCacheBuffer);

    void lockCacheBuffer(QObject *owner);
    void unlockCacheBuffer(QObject *owner);

    QColor clearColor() const;
    void setClearColor(const QColor &clearColor);

    QSGRenderer *currentRenderer() const;
    WSGBatchRenderer::Renderer *currentBatchRenderer() const;
    qreal currentDevicePixelRatio() const;
    const QMatrix4x4 &currentWorldTransform() const;
    const QTransform &currentSourceToPixels() const { return state.sourceToPixels; }
    wlr_buffer *currentBuffer() const;
    wlr_buffer *lastBuffer() const;
    QRhiTexture *currentRenderTarget() const;
    QRhiRenderTarget *currentVulkanBackdropResumeTarget() const;
    bool isColorPreserved() const;
    const wlr_damage_ring *damageRing() const;
    wlr_damage_ring *damageRing();

    bool isTextureProvider() const override;
    QSGTextureProvider *textureProvider() const override;
    QSGTextureProvider *outputTextureProvider() const;
    WSGTextureProvider *wTextureProvider() const;

    // True when the sources have changed since they were last rendered together.
    bool isSceneDirty() const;

    bool beginRender(wlr_buffer *renderTarget,
                     qreal devicePixelRatio,
                     RenderFlags flags = { },
                     WGlobal::ColorLoadPolicy mode = WGlobal::ColorLoadPolicy::DontCare);
    bool render(int sourceIndex, const QMatrix4x4 &renderMatrix,
                const QRectF &sourceRect = {}, const QRectF &targetRect = {},
                std::optional<bool> preserveColorContents = std::nullopt);
    void endRender(bool completed = true);
    bool releaseCaptureBuffer();
    static QTransform inputMapToOutput(const QRectF &sourceRect, const QRectF &targetRect,
                                       const QSize &pixelSize, const qreal devicePixelRatio);

Q_SIGNALS:
    void sceneGraphChanged();
    void devicePixelRatioChanged();
    void cacheBufferChanged();
    void beforeRendering();
    void afterRendering();

protected:
    wlr_buffer *beginRender(const QSize &pixelSize, qreal devicePixelRatio,
                            uint32_t format, RenderFlags flags = {},
                            WGlobal::ColorLoadPolicy mode = WGlobal::ColorLoadPolicy::DontCare,
                            const wlr_output_state *pending = nullptr);
    void componentComplete() override;

private:
    inline WOutputRenderWindow *renderWindow() const {
        return qobject_cast<WOutputRenderWindow*>(window());
    }

    inline bool shouldCacheBuffer() const {
        return m_cacheBuffer || !m_cacheBufferLocker.isEmpty();
    }

    // Takes ownership of one reference to buffer.
    bool beginRenderImpl(wlr_buffer *buffer, const QSize &pixelSize, qreal devicePixelRatio,
                         RenderFlags flags, WGlobal::ColorLoadPolicy mode);

    void updateTextureProvider();
    QSGNode *updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *data) override;

    Q_SLOT void invalidateSceneGraph();
    Q_SLOT void markSceneDirty();
    void releaseResources() override;
    void cleanTextureProvider();
    WSGTextureProvider *ensureProvider(std::unique_ptr<WSGTextureProvider> &provider) const;
    bool isOutputRenderer() const;
    bool isPrimaryOutputRendererForVulkan() const;
    void setMirrorSource(bool enabled);
    void publishOutput(WBufferRenderer *final);
    bool mirrorReady() const;
    void invalidateOutput();
    void addOutputDamage(const QRegion &damage);
    void retireSwapchain(wlr_swapchain *swapchain, bool defer);
    void cleanupRetiredResources(bool force = false);
    bool confirmContent();
    void confirmCommit();
    void invalidateDamage();

    inline bool isRootItem(const QQuickItem *source) const {
        return nullptr == source;
    }

    void resetSources();
    void destroySource(int index);
    int indexOfSource(QQuickItem *item);
    QSGRenderer *ensureRenderer(int sourceIndex, QSGRenderContext *rc);

    WUniquePointer<wlr_swapchain> m_swapchain;
    WRenderHelper *m_renderHelper = nullptr;
    WPointer<wlr_buffer> m_lastBuffer;
    QList<wlr_swapchain *> m_retiredSwapchains;
    std::unique_ptr<WSGBatchRenderer::DamageTarget> m_damageTarget;

    struct RenderState {
        RenderFlags flags;
        WGlobal::ColorLoadPolicy colorLoadPolicy = WGlobal::ColorLoadPolicy::DontCare;
        QSGRenderContext *context;
        QSGRenderer *renderer;
        WSGBatchRenderer::Renderer *batchRenderer;
        QMatrix4x4 worldTransform;
        QTransform sourceToPixels;
        QSize pixelSize;
        qreal devicePixelRatio;
        WBufferUnlockPtr buffer;
        WRenderHelper::RenderTarget renderTarget;
        QSGRenderTarget sgRenderTarget;
        QSGRenderTarget preserveSgRenderTarget;
        QSGRenderTarget activeSgRenderTarget;
        QQuickRenderTarget preserveRenderTarget;
        QQuickRenderTarget vulkanBackdropResumeRenderTarget;
        QSGRenderTarget vulkanBackdropResumeSgRenderTarget;
        // Overlay providers are resolved later, after plane assignment.
        WActiveSourceItems primarySource;
        bool vulkanBackdropActive = false;
        bool renderBufferReleasedForCache = false;
        QRegion dirty;
        QRegion commitDamage;
        QRegion mirrorDamage;
        std::unique_ptr<WSGBatchRenderer::DamageFrame> verification;
        quint64 priorVersion = 0;
        quint64 candidate = 0;
        bool hasAlpha = true;
    } state;

    QPointer<WOutput> m_output;

    struct Data {
        QQuickItem *source = nullptr; // Don't using QPointer, See isRootItem
        QSGRenderer *renderer = nullptr;
    };

    QList<Data> m_sourceList;
    WDamageRing m_damageRing;
    mutable std::unique_ptr<WSGTextureProvider> m_textureProvider;
    // The GLES shadow pass reads m_textureProvider. Its result must never
    // replace its own input, even on a state-only frame reusing the base.
    mutable std::unique_ptr<WSGTextureProvider> m_outputProvider;
    QPointer<WBufferRenderer> m_outputShadow;
    mutable std::unique_ptr<VulkanMirrorProvider> m_mirrorProvider;
    bool m_mirrorSource = false;
    QColor m_clearColor = Qt::transparent;
    bool m_sceneDirty = true;
    QList<QObject*> m_cacheBufferLocker;

    uint m_cacheBuffer:1;
    uint m_hideSource:1;
};

WAYLIB_SERVER_END_NAMESPACE
Q_DECLARE_OPERATORS_FOR_FLAGS(WAYLIB_SERVER_NAMESPACE::WBufferRenderer::RenderFlags)
