// Copyright (C) 2023 JiDe Zhang <zhangjide@deepin.org>.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#pragma once

#include <wglobal.h>
#include <WOutput>
#include <QQuickItem>
#include <QAtomicInt>

WAYLIB_SERVER_BEGIN_NAMESPACE

class WRenderBufferBlitterPrivate;
class Q_DECL_EXPORT WRenderBufferBlitter : public QQuickItem, public WObject
{
    Q_OBJECT
    W_DECLARE_PRIVATE(WRenderBufferBlitter)
    Q_PRIVATE_PROPERTY(WRenderBufferBlitter::d_func(), QQmlListProperty<QObject> data READ data DESIGNABLE false)
    Q_PROPERTY(QQuickItem* content READ content CONSTANT)
    Q_PROPERTY(bool offscreen READ offscreen WRITE setOffscreen NOTIFY offscreenChanged FINAL)
    // Only for effects whose entire output is confined to the blitter quad.
    Q_PROPERTY(bool boundedContent MEMBER m_boundedContent NOTIFY boundedContentChanged FINAL)
    QML_NAMED_ELEMENT(RenderBufferBlitter)

public:
    explicit WRenderBufferBlitter(QQuickItem *parent = nullptr);
    ~WRenderBufferBlitter();

    // Number of live items. Lets the per-frame scene walk in
    // WBufferRenderer short-circuit when no blitter exists anywhere.
    static int liveCount() { return s_liveCount.loadRelaxed(); }

    QQuickItem *content() const;

    bool offscreen() const;
    void setOffscreen(bool newOffscreen);

Q_SIGNALS:
    void offscreenChanged();
    void boundedContentChanged();

private Q_SLOTS:
    void invalidateSceneGraph();

private:
    static QAtomicInt s_liveCount;
    bool m_boundedContent = false;

    QSGNode *updatePaintNode(QSGNode *, UpdatePaintNodeData *) override;
    void itemChange(ItemChange, const ItemChangeData &) override;
    void geometryChange(const QRectF &newGeometry, const QRectF &oldGeometry) override;
    void releaseResources() override;
};

WAYLIB_SERVER_END_NAMESPACE
