// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#pragma once

#include <wglobal.h>

#include <QMatrix4x4>
#include <QRegion>
#include <QTransform>

#include <cmath>
#include <limits>

QT_BEGIN_NAMESPACE
namespace WSGBatchRenderer {

// All regions except those passed to QRhi are in top-left buffer coordinates.
// The imported GLES framebuffer is upside down relative to a Qt texture.
struct PixelMap
{
    QSize size;
    qreal dpr;
    QRectF source;
    QRect viewport;
    bool mirrored;

    static bool finite(const QRectF &r)
    {
        return std::isfinite(r.x()) && std::isfinite(r.y())
            && std::isfinite(r.x() + r.width()) && std::isfinite(r.y() + r.height());
    }

    static QRect aligned(const QRectF &r, qreal scale)
    {
        const auto a = r.topLeft() * scale;
        const auto b = r.bottomRight() * scale;
        constexpr int limit = std::numeric_limits<int>::max() / 2;
        if (!(qAbs(a.x()) < limit && qAbs(a.y()) < limit
              && qAbs(b.x()) < limit && qAbs(b.y()) < limit))
            return {};
        const auto origin = a.toPoint();
        const auto extent = b.toPoint() - origin;
        return { origin, QSize(extent.x(), extent.y()) };
    }

    PixelMap(QSize pixels, qreal scale, QRectF src, QRectF dst, bool mirror = false)
        : size(pixels)
        , dpr(scale)
        , source(src.isValid() ? src : QRectF(QPointF(), QSizeF(pixels) / scale))
        , viewport(dst.isValid() ? aligned(dst, scale) : QRect(QPoint(), pixels))
        , mirrored(mirror)
    {
    }

    bool operator==(const PixelMap &) const = default;

    QRect attachmentRect(QRect rect) const
    {
        if (mirrored)
            rect.moveTop(size.height() - rect.y() - rect.height());
        return rect;
    }

    QRect scissor(QRect rect) const
    {
        rect = attachmentRect(rect);
        rect.moveTop(size.height() - rect.y() - rect.height());
        return rect;
    }

    QTransform sourceToTarget(qreal units = 1) const
    {
        QTransform t;
        t.translate(viewport.x() / units, viewport.y() / units);
        t.scale(viewport.width() / units / source.width(),
                viewport.height() / units / source.height());
        t.translate(-source.x(), -source.y());
        return t;
    }

    // Clip before conversion: even a finite transform can exceed INT_MAX.
    QRect pixels(const QRectF &rect, bool inner = false) const
    {
        const QRect frame(QPoint(), size);
        if (!finite(rect))
            return inner ? QRect() : frame;
        // QRectF::intersected normalizes negative extents. A subpixel
        // occluder shrunk past zero must not turn back into a filled pixel.
        if (inner && rect.isEmpty())
            return {};
        const QRectF r = rect.intersected(QRectF(frame));
        if (r.isEmpty())
            return {};
        if (!inner)
            return r.toAlignedRect();
        const int x = qCeil(r.x()), y = qCeil(r.y());
        return { x, y, qMax(0, qFloor(r.x() + r.width()) - x),
                 qMax(0, qFloor(r.y() + r.height()) - y) };
    }
};

// A blitter samples a continuous rectangle. Never stretch its integer copy
// extent over the item: at fractional origins that shifts every filter tap.
struct BackdropMap
{
    QRectF sample;
    QRect copy;
    bool resample;

    static BackdropMap from(const QRectF &sample, QSize size)
    {
        const PixelMap target(size, 1, {}, {});
        if (sample.isEmpty() || !PixelMap::finite(sample))
            return {};
        const auto crop = target.pixels(sample);
        if (crop.isEmpty())
            return {};
        if (QRectF(crop) == sample)
            return {sample, crop, false};
        // Include both taps of the linear resampling filter. Clipped portions
        // outside the attachment are transparent in the cleared offscreen pass.
        return {sample, target.pixels(sample.adjusted(-1, -1, 1, 1)), true};
    }

    QRectF localSample() const { return sample.translated(-copy.topLeft()); }
};

struct PassStatus
{
    bool valid = true;
};

} // namespace WSGBatchRenderer
QT_END_NAMESPACE
