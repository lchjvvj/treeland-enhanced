// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#pragma once

#include "wsgdamage_p.h"

#include <QSGRenderNode>
#include <QSGTextureProvider>
#include <private/qsgrenderer_p.h>
#include <rhi/qrhi.h>

#include <QHash>
#include <optional>

QT_BEGIN_NAMESPACE
namespace WSGBatchRenderer {
struct Element;
struct Node;
struct Batch;
class Renderer;

// The legacy GLES surface marker only reports that a surface was rendered.
// It has no colour or resource side effects and must not run on a replay.
class SurfaceMarker : public QSGRenderNode {};

// Valid only for the synchronous DirtyMaterial notification from setTexture.
// Geometry changes, other material notifications and ancestor changes retain
// their ordinary old + new coverage, even in the same sync.
struct ImageUpdate
{
    const QSGNode *node;
    QVector<QRectF> local;
    static inline thread_local const ImageUpdate *current = nullptr;
};

// Published only during the provider's synchronous textureChanged signal.
// This describes the difference between consecutive snapshots, in texels,
// independent of which swapchain image the producer happened to repair.
struct MirrorUpdate
{
    const QSGTextureProvider *provider;
    const QRegion *scene;
    static inline thread_local const MirrorUpdate *current = nullptr;
};

// Owned by the consumer, not the shared scene renderer.
struct DamageTarget
{
    DamageHistory history;
    DamageCost cost;
    QString output;
    quint64 source = 0;
    quint64 cursor = 0;
    std::optional<PixelMap> map;
    QMatrix4x4 matrix;
    qreal resourceDpr = 0;
    QColor color;
    QRegion backendDamage;
    QRegion previousEffects;
    QByteArray previousReference;
    QByteArray committedReference;
};

// Borrowed only during renderNextFrame(). No renderer pointer survives a frame.
struct DamageFrame : PassStatus
{
    DamageTarget &target;
    PixelMap map;
    QMatrix4x4 matrix;
    QSGRenderTarget &active;
    QSGRenderTarget preserve;
    quint64 bufferVersion;
    bool hasAlpha;

    QRegion scene, pending, repair, writes, reads;
    mutable QHash<const Element *, QRect> boundCache;
    const char *reason = "full";
    int skipped = 0;
    int occluded = 0;
    int draws = 0;
    int batches = 0;
    bool hasEffects = false;
    bool nativeClear = false;
    QRect currentScissor;
    QRect currentRegion;
    struct Cover {
        QRect rect;
        int order;
    };
    QVector<Cover> covers;
    std::shared_ptr<QRhiReadbackResult> oldContents, actual, expected;

    DamageFrame(DamageTarget &target, PixelMap map, QMatrix4x4 matrix, QSGRenderTarget &active,
                QSGRenderTarget preserve, quint64 version, bool alpha)
        : PassStatus{.valid = false}, target(target), map(map), matrix(matrix), active(active), preserve(preserve)
        , bufferVersion(version), hasAlpha(alpha)
    {
    }

    QRect project(const QRectF &bounds) const;
    bool checkReference() const;
#ifdef QT_DEBUG
    static bool overlayEnabled();
    void writeOverlay() const;
#else
    static constexpr bool overlayEnabled() { return false; }
#endif
};

// Storage for one WSG renderer. The existing shadow tree supplies ancestry
// and lifetime; all non-trivial objects stay out of its memset allocator.
class DamageTracker
{
public:
    explicit DamageTracker(Renderer *renderer);
    void changed(Node *node, QSGNode::DirtyState state);
    void removed(Node *node);
    void render(DamageFrame &frame);
    QRect bounds(const Element *element, const DamageFrame &frame) const;
    void collectCovers(DamageFrame &frame) const;
    void resetResources();

private:
    struct Coverage {
        QRectF bounds = {};
        bool unknown = false;
        bool dynamic = false;
        bool opaqueRect = false;
    };
    struct Delta {
        QVector<QRectF> rects;
        bool full = false;
        void add(const Coverage &coverage);
    };

    Coverage coverage(const Element *e);
    void visit(Node *node);
    void settle(DamageFrame &frame, bool backdropSupported);
    struct Canvas;
    void renderCanvas(DamageFrame &frame, const Canvas &canvas);
    bool prepareClear(const QSGRenderTarget &target);
    bool canNativeClear(const DamageFrame &frame) const;
    void replace(const DamageFrame &frame);
    bool replaceNative(const DamageFrame &frame);
    bool verify(DamageFrame &frame, const QSGRenderTarget &clearTarget);
    std::shared_ptr<QRhiReadbackResult> readback(QRhiTexture *texture);

    Renderer *r;
    quint64 id;
    quint64 version = 0;
    QHash<const Element *, Coverage> records;
    struct CurveBounds {
        QRectF local;
        float spin;
    };
    QHash<const Element *, QRectF> localBounds;
    QHash<const Element *, CurveBounds> curveBounds;
    QSet<Node *> dirty;
    QSet<const Element *> dynamic;
    QSet<const Element *> opaqueRects;
    Delta pending;
    QList<Delta> deltas;
    bool hasExternal = false;
    int unknown = 0;

    std::unique_ptr<QRhiBuffer> vertices, uniform;
    std::unique_ptr<QRhiShaderResourceBindings> bindings;
    std::unique_ptr<QRhiGraphicsPipeline> pipeline;
    QVector<quint32> format;
};

} // namespace WSGBatchRenderer
QT_END_NAMESPACE
