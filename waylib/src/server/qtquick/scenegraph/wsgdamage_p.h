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

enum class DamageMode { Off, Commit, On, Verify };

inline DamageMode damageMode()
{
    static const auto mode = [] {
        const auto value = qgetenv("WAYLIB_DAMAGE");
        if (value == "commit")
            return DamageMode::Commit;
        if (value.isNull() || value == "on")
            return DamageMode::On;
        if (value == "verify")
            return DamageMode::Verify;
        return DamageMode::Off;
    }();
    return mode;
}

// One-shot fault sites for nested debug tests, disabled in off mode.
// Native resource release and frame finalization must still run normally.
#ifdef QT_DEBUG
bool failDamageStage(const char *stage);
#else
inline bool failDamageStage(const char *) { return false; }
#endif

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

// Version zero means unknown, never "the image before the first update".
// A query does not consume anything; even overlapping updates survive a failed
// or delayed commit. Repairing an old buffer does not publish a new delta.
class DamageHistory
{
public:
    static constexpr int MaxEntries = 32;
    static constexpr int MaxRects = 128;

    void reset(QSize size)
    {
        m_frame = QRect(QPoint(), size);
        m_deltas.clear();
        m_committed = 0;
        ++m_version;
    }

    void publish(QRegion delta)
    {
        delta &= m_frame;
        if (delta.isEmpty())
            return;
        if (delta.rectCount() > MaxRects)
            delta = delta.boundingRect();
        if (m_deltas.size() == MaxEntries)
            m_deltas.removeFirst();
        m_deltas.append(std::move(delta));
        ++m_version;
    }

    QRegion since(quint64 version) const
    {
        if (!version || version > m_version || m_version - version > quint64(m_deltas.size()))
            return m_frame;
        QRegion result;
        for (qsizetype i = m_deltas.size() - (m_version - version); i < m_deltas.size(); ++i) {
            result += m_deltas.at(i);
            if (result.rectCount() > MaxRects)
                result = result.boundingRect();
        }
        return result;
    }

    quint64 version() const { return m_version; }
    quint64 committed() const { return m_committed; }
    QRegion pending() const { return since(m_committed); }
    void accept(quint64 version)
    {
        if (version > m_committed && version <= m_version)
            m_committed = version;
    }

private:
    QRect m_frame;
    QList<QRegion> m_deltas;
    quint64 m_version = 0;
    quint64 m_committed = 0;
};

enum class DrawPlan { FullClear, PartialReplace, NoDraw };

// Shared by the canvas and its inline passes, including when tracking is off.
// The inline renderer must propagate failure without inheriting any scissors.
struct PassStatus
{
    bool valid = true;
    bool reference = false;
    int stencilDraws = 0;
    DrawPlan plan = DrawPlan::FullClear;

    bool partial() const { return plan == DrawPlan::PartialReplace; }
};

inline qint64 pixelCount(const QRegion &region)
{
    qint64 count = 0;
    for (const QRect &r : region)
        count += qint64(r.width()) * r.height();
    return count;
}

// Estimates are expressed in shaded pixels, not GPU timings. A full pass
// gets a fast clear; a partial pass must load the attachment and draw a
// replacement quad for each scissor. Learn the repeat cost from this target,
// not from the last screen to use the shared batch renderer.
struct DamageCost
{
    int drawsPerRect = 0;
    int stencilDraws = 0;
    bool partial = false;

    void observe(int draws, int stencil, int rects, DrawPlan plan)
    {
        if (plan == DrawPlan::NoDraw)
            return;
        partial = plan == DrawPlan::PartialReplace;
        const int sample = (draws + rects - 1) / rects;
        drawsPerRect = drawsPerRect ? (3 * drawsPerRect + sample + 2) / 4 : sample;
        stencilDraws = stencil;
    }
};

struct PassCost
{
    int drawPixels;
    int loadDivisor;
};
inline constexpr PassCost GlesPassCost{256, 8};
inline constexpr PassCost VulkanPassCost{128, 16};

inline DrawPlan planDamage(QRegion &writes, QSize size, bool preserve, int batches,
                           const DamageCost &cost = {}, PassCost pass = GlesPassCost,
                           qint64 reads = 0, qint64 planningUsec = 0,
                           const QRect &geometry = {})
{
    const QRect frame(QPoint(), size);
    if (preserve && writes.isEmpty())
        return DrawPlan::NoDraw;
    const qint64 area = qint64(size.width()) * size.height();
    if (preserve && planningUsec < 1000 && writes.rectCount() <= DamageHistory::MaxRects
        && pixelCount(writes) < area) {
        const int repeats = cost.drawsPerRect ? cost.drawsPerRect : batches;
        const qint64 drawCost = pass.drawPixels * qint64(1 + repeats);
        // Stencil generation and backdrop copies happen once in either plan.
        // Require a margin over this common work before switching to partial.
        const qint64 common = reads * 2 + cost.stencilDraws * qint64(256);
        const qint64 load = area / pass.loadDivisor;
        const qint64 margin = (area + common) / (cost.partial ? 32 : 16);
        qint64 best = area - load - margin;
        QRegion choice;
        const auto consider = [&](const QRegion &region) {
            if (region.rectCount() > 8)
                return;
            qint64 score = pixelCount(region) + drawCost * region.rectCount();
            // With no wallpaper a whole-window update can cover *all*
            // geometry, despite occupying a small fraction of the output.
            // No fragment shading is saved in that case: compare LOAD and
            // replacement against a fast clear, not a full-screen draw.
            // Dragging the only window commonly leaves a stepped union
            // of old and new positions. A bounding box spanning two dirty
            // corners, by contrast, does not imply full coverage.
            if (!geometry.isEmpty() && region.boundingRect().contains(geometry)
                && (region.rectCount() == 1 || (QRegion(geometry) - region).isEmpty()))
                score += area * 3 / 4;
            if (score < best) {
                choice = region;
                best = score;
            }
        };
        consider(writes);
        const auto box = writes.boundingRect();
        if (writes.rectCount() > 2) {
            // Two sparse clusters (e.g. old and new window position). Split
            // on both axes; canonicalize before use to avoid double blending.
            for (bool vertical : {false, true}) {
                QRect a, b;
                for (const QRect &rect : std::as_const(writes)) {
                    const bool first = vertical ? rect.center().y() <= box.center().y()
                                                : rect.center().x() <= box.center().x();
                    (first ? a : b) |= rect;
                }
                consider(QRegion(a) + b);
            }
        }
        consider(box);
        if (!choice.isEmpty()) {
            writes = choice;
            return DrawPlan::PartialReplace;
        }
    }
    writes = frame;
    return DrawPlan::FullClear;
}

} // namespace WSGBatchRenderer
QT_END_NAMESPACE
