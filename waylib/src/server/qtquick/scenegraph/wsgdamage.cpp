// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include "wsgdamageframe_p.h"
#include "wsgbatchrenderer_p.h"
#include "wayliblogging.h"
#include "wrenderbuffernode_p.h"

#include <QFile>
#ifdef QT_DEBUG
#include <QDir>
#include <QSaveFile>
#include <QTextStream>
#endif
#include <QSGFlatColorMaterial>
#include <QSGImageNode>
#include <QSGRectangleNode>
#include <QSGSimpleRectNode>
#include <QSGSimpleTextureNode>
#include <QSGTextureMaterial>
#include <QSGVertexColorMaterial>
#include <private/qsgadaptationlayer_p.h>
#include <private/qsgdefaultinternalimagenode_p.h>
#include <private/qsgdefaultinternalrectanglenode_p.h>
#if __has_include(<private/qsgcurvefillnode_p.h>)
#include <private/qsgcurvefillnode_p.h>
#define WSG_HAVE_CURVEFILLNODE 1
#endif
#if __has_include(<private/qsgcurvestrokenode_p.h>)
// qsgcurvestrokenode_p.h includes qsgcurvestrokenode_p_p.h, whose inline
// QStringView concatenation is ill-formed in Qt 6.12.1. Only the node
// declaration is needed for dynamic_cast, so skip the material helper.
#define QSGCURVESTROKENODE_P_P_H
QT_BEGIN_NAMESPACE
class QSGCurveStrokeMaterial;
QT_END_NAMESPACE
#include <private/qsgcurvestrokenode_p.h>
#undef QSGCURVESTROKENODE_P_P_H
#define WSG_HAVE_CURVESTROKENODE 1
#endif

#include <atomic>
#include <cstring>
#include <QVarLengthArray>
#ifndef QT_NO_OPENGL
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#endif
#ifdef ENABLE_VULKAN_RENDER
#include <QVulkanFunctions>
#include <QVulkanInstance>
#endif

QT_BEGIN_NAMESPACE
namespace WSGBatchRenderer {

QMatrix4x4 qsg_matrixForRoot(Node *node);

#ifdef QT_DEBUG
bool failDamageStage(const char *stage)
{
    static const auto spec = qgetenv("WAYLIB_DAMAGE_FAIL").split(':');
    if (damageMode() == DamageMode::Off || spec.first() != stage)
        return false;
    static std::atomic<int> remaining = qMax(1, spec.value(1).toInt());
    if (--remaining != 0)
        return false;
    qCWarning(lcWlBufferRenderer) << "Injecting damage failure" << stage;
    return true;
}

static const QString &overlayDirectory()
{
    static const auto path = qEnvironmentVariable("WAYLIB_DAMAGE_OVERLAY_DIR");
    return path;
}

bool DamageFrame::overlayEnabled()
{
    return !overlayDirectory().isEmpty();
}

// A transparent, buffer-local overlay for a separate viewer. Never draw the
// diagnostics into a swapchain image or feed them back into the scene graph.
void DamageFrame::writeOverlay() const
{
    const QString name = QFileInfo(target.output).fileName() + QStringLiteral(".svg");
    QSaveFile file(QDir(overlayDirectory()).filePath(name));
    if (!file.open(QIODevice::WriteOnly))
        return;
    QTextStream out(&file);
    out << "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"" << map.size.width()
        << "\" height=\"" << map.size.height() << "\">\n";
    out << "<title>Target " << target.history.version() << " buffer " << bufferVersion << "</title>\n";
    const auto layer = [&out](const char *id, const char *color, const QRegion &region) {
        out << "<g id=\"" << id << "\" fill=\"" << color << "\" fill-opacity=\"0.28\">\n";
        for (const QRect &r : region)
            out << "<rect x=\"" << r.x() << "\" y=\"" << r.y() << "\" width=\""
                << r.width() << "\" height=\"" << r.height() << "\"/>\n";
        out << "</g>\n";
    };
    layer("writes", "#35adff", writes);
    layer("repair", "#ff9933", repair - scene);
    layer("scene", "#36ed73", scene);
    layer("backdrop", "#f145c4", reads);
    out << "</svg>\n";
    out.flush();
    if (out.status() == QTextStream::Ok)
        file.commit();
}
#endif

QRect DamageFrame::project(const QRectF &bounds) const
{
    if (bounds.isEmpty())
        return {};
    if (!matrix.isAffine() || matrix(0, 2) || matrix(1, 2))
        return QRect(QPoint(), map.size);
    const QRectF projected = map.sourceToTarget().mapRect(matrix.mapRect(bounds));
    // Qt's smooth rect/image shaders offset edge vertices in device space.
    // Account for AA and single-precision transforms after mapping, not in DIPs.
    return map.pixels(projected.adjusted(-2, -2, 2, 2)).intersected(map.viewport);
}

DamageTracker::DamageTracker(Renderer *renderer)
    : r(renderer)
{
    static std::atomic<quint64> nextId = 0;
    id = ++nextId;
    if (auto *root = r->m_nodes.value(r->rootNode()))
        dirty.insert(root);
}

void DamageTracker::Delta::add(const Coverage &c)
{
    if (c.unknown || rects.size() >= DamageHistory::MaxRects)
        full = true;
    else if (!full && !c.bounds.isEmpty())
        rects.append(c.bounds);
}

void DamageTracker::changed(Node *node, QSGNode::DirtyState state)
{
    if ((state & QSGNode::DirtyGeometry) && node->type() == QSGNode::GeometryNodeType) {
        localBounds.remove(node->element());
        curveBounds.remove(node->element());
    }
    const auto *update = ImageUpdate::current;
    if (update && update->node == node->sgNode && state == QSGNode::DirtyMaterial
        && node->type() == QSGNode::GeometryNodeType && !dirty.contains(node)) {
        const auto *e = node->element();
        if (records.contains(e) && !records.value(e).unknown && e->node->matrix()) {
            const auto m = e->root ? qsg_matrixForRoot(e->root) * *e->node->matrix()
                                   : *e->node->matrix();
            if (m.isAffine()) {
                for (const auto &rect : update->local)
                    pending.add({ m.mapRect(rect) });
                return;
            }
        }
    }
    dirty.insert(node);
}

void DamageTracker::removed(Node *node)
{
    dirty.remove(node);
    if (node->type() != QSGNode::GeometryNodeType)
        return;
    const auto *e = node->element();
    localBounds.remove(e);
    curveBounds.remove(e);
    const auto old = records.take(e);
    unknown -= old.unknown;
    dynamic.remove(e);
    opaqueRects.remove(e);
    pending.add(old);
}

static bool isFilledStrip(const QSGGeometry *g)
{
    if (g->drawingMode() != QSGGeometry::DrawTriangleStrip
        || g->vertexCount() != 4 || g->indexCount() || g->attributeCount() != 1
        || g->attributes() != QSGGeometry::defaultAttributes_Point2D().attributes
        || g->sizeOfVertex() != sizeof(QSGGeometry::Point2D))
        return false;
    // Even a QSGSimpleRectNode exposes writable geometry. Verify the two
    // triangles from QSGGeometry::updateRectGeometry, not just their bounds.
    const auto *v = g->vertexDataAsPoint2D();
    const bool verticalPairs = v[0].x == v[1].x && v[2].x == v[3].x
        && v[0].y == v[2].y && v[1].y == v[3].y;
    const bool horizontalPairs = v[0].y == v[1].y && v[2].y == v[3].y
        && v[0].x == v[2].x && v[1].x == v[3].x;
    return verticalPairs || horizontalPairs;
}

static bool isFilledColoredStrip(const QSGGeometry *g)
{
    if (g->drawingMode() != QSGGeometry::DrawTriangleStrip
        || g->vertexCount() != 4 || g->indexCount()
        || g->attributes() != QSGGeometry::defaultAttributes_ColoredPoint2D().attributes
        || g->sizeOfVertex() != sizeof(QSGGeometry::ColoredPoint2D))
        return false;
    const auto *v = g->vertexDataAsColoredPoint2D();
    for (int i = 0; i < 4; ++i) {
        if (v[i].a != 255)
            return false;
    }
    const bool verticalPairs = v[0].x == v[1].x && v[2].x == v[3].x
        && v[0].y == v[2].y && v[1].y == v[3].y;
    const bool horizontalPairs = v[0].y == v[1].y && v[2].y == v[3].y
        && v[0].x == v[2].x && v[1].x == v[3].x;
    return verticalPairs || horizontalPairs;
}

static bool isFilledTexturedStrip(const QSGGeometry *g)
{
    if (g->drawingMode() != QSGGeometry::DrawTriangleStrip
        || g->vertexCount() != 4 || g->indexCount()
        || g->attributes() != QSGGeometry::defaultAttributes_TexturedPoint2D().attributes
        || g->sizeOfVertex() != sizeof(QSGGeometry::TexturedPoint2D))
        return false;
    // A textured quad must actually cover its four corners; reject degenerate
    // or custom-drawn geometry even when its material is the standard one.
    const auto *v = g->vertexDataAsTexturedPoint2D();
    const bool verticalPairs = v[0].x == v[1].x && v[2].x == v[3].x
        && v[0].y == v[2].y && v[1].y == v[3].y;
    const bool horizontalPairs = v[0].y == v[1].y && v[2].y == v[3].y
        && v[0].x == v[2].x && v[1].x == v[3].x;
    return verticalPairs || horizontalPairs;
}

static bool locateCurveNormal(const QSGGeometry *g,
                              std::initializer_list<std::pair<int, int>> layout,
                              int *normalOffset)
{
    if (g->attributeCount() != int(layout.size()))
        return false;
    int offset = 0;
    int expectedSize = 0;
    for (const auto &[position, tupleSize] : layout)
        expectedSize += tupleSize * int(sizeof(float));
    if (g->sizeOfVertex() < expectedSize)
        return false;
    int i = 0;
    for (const auto &[position, tupleSize] : layout) {
        const auto &actual = g->attributes()[i];
        if (actual.position != position
            || actual.tupleSize != tupleSize
            || actual.type != QSGGeometry::FloatType) {
            return false;
        }
        if (i == int(layout.size()) - 1) {
            if (tupleSize < 2 || offset + int(2 * sizeof(float)) > g->sizeOfVertex())
                return false;
            *normalOffset = offset;
        }
        offset += tupleSize * int(sizeof(float));
        ++i;
    }
    return offset <= g->sizeOfVertex();
}

static bool expandedVertexBounds(const QSGGeometry *g, int normalOffset,
                                 float spin, QRectF *bounds)
{
    const auto *v = static_cast<const char *>(g->vertexData());
    float x0 = FLT_MAX, x1 = -FLT_MAX, y0 = FLT_MAX, y1 = -FLT_MAX;
    for (int i = 0; i < g->vertexCount(); ++i, v += g->sizeOfVertex()) {
        float p[2];
        std::memcpy(p, v, sizeof(p));
        if (!std::isfinite(p[0]) || !std::isfinite(p[1]))
            return false;
        if (normalOffset >= 0) {
            float n[2];
            std::memcpy(n, v + normalOffset, sizeof(n));
            if (!std::isfinite(n[0]) || !std::isfinite(n[1]))
                return false;
            p[0] += n[0] * spin;
            p[1] += n[1] * spin;
            if (!std::isfinite(p[0]) || !std::isfinite(p[1]))
                return false;
        }
        x0 = qMin(x0, p[0]);
        x1 = qMax(x1, p[0]);
        y0 = qMin(y0, p[1]);
        y1 = qMax(y1, p[1]);
    }
    *bounds = QRectF(QPointF(x0, y0), QPointF(x1, y1));
    return true;
}

static float curveVertexExpansion(float strokeWidth, bool expanding,
                                  float matrixScale, float dpr)
{
    float move = 0.0f;
    if (expanding) {
        const float absWidth = std::abs(strokeWidth);
        move = absWidth;
        if (strokeWidth < 0.0f) { // cosmetic pen
            const float scaled = dpr / matrixScale;
            const float adjusted = absWidth * scaled;
            const float difference = std::max(scaled, adjusted)
                * (matrixScale / dpr - 1.0f) * 0.5f;
            move -= difference;
        }
    }
    // The vertex shader always offsets by normal * SQRT2 / matrixScale.
    return move + 1.41421356237f / matrixScale;
}

// A merged batch pretransforms positions by the node matrix but passes the
// normal attribute through unchanged, while an unmerged batch applies the node
// matrix to the shader-expanded position. When the node matrix is more than a
// translation, take the union of both expansions.
static bool mergedStrokeBounds(const QSGGeometry *g, int normalOffset,
                               const QMatrix4x4 &matrix, const QMatrix4x4 &rootMatrix,
                               const QMatrix4x4 &localMatrix,
                               float unmergedSpin, float mergedSpin, QRectF *bounds)
{
    const auto *v = static_cast<const char *>(g->vertexData());
    float x0 = FLT_MAX, x1 = -FLT_MAX, y0 = FLT_MAX, y1 = -FLT_MAX;
    const auto add = [&](const QPointF &p) {
        x0 = qMin<float>(x0, p.x());
        x1 = qMax<float>(x1, p.x());
        y0 = qMin<float>(y0, p.y());
        y1 = qMax<float>(y1, p.y());
    };
    for (int i = 0; i < g->vertexCount(); ++i, v += g->sizeOfVertex()) {
        float p[2];
        std::memcpy(p, v, sizeof(p));
        float n[2];
        std::memcpy(n, v + normalOffset, sizeof(n));
        if (!std::isfinite(p[0]) || !std::isfinite(p[1])
            || !std::isfinite(n[0]) || !std::isfinite(n[1])) {
            return false;
        }
        const QPointF unmerged = matrix.map(QPointF(
            double(p[0]) + double(n[0]) * unmergedSpin,
            double(p[1]) + double(n[1]) * unmergedSpin));
        const QPointF local = localMatrix.map(QPointF(p[0], p[1]));
        const QPointF merged = rootMatrix.map(QPointF(
            local.x() + double(n[0]) * mergedSpin,
            local.y() + double(n[1]) * mergedSpin));
        if (!std::isfinite(unmerged.x()) || !std::isfinite(unmerged.y())
            || !std::isfinite(merged.x()) || !std::isfinite(merged.y())) {
            return false;
        }
        add(unmerged);
        add(merged);
    }
    *bounds = QRectF(QPointF(x0, y0), QPointF(x1, y1));
    return true;
}

DamageTracker::Coverage DamageTracker::coverage(const Element *e)
{
    const auto *node = e->node;
    const auto *g = node->geometry();
    if (!g || !g->vertexCount())
        return {};

    // Only known Qt vertex shaders are bounded by these vertices. In
    // particular, neither !Blending nor the presence of XY implies coverage.
    const auto *shader = node->activeMaterial();
    if (!shader || (g->drawingMode() != QSGGeometry::DrawTriangles
                    && g->drawingMode() != QSGGeometry::DrawTriangleStrip
                    && g->drawingMode() != QSGGeometry::DrawTriangleFan))
        return { .unknown = true };
    const auto *image = dynamic_cast<const QSGImageNode *>(node);
    const auto *material = dynamic_cast<const QSGOpaqueTextureMaterial *>(shader);
    const bool hasFullMatrix = shader->flags().testFlag(QSGMaterial::RequiresFullMatrix);
    const bool plainTexture = typeid(*shader) == typeid(QSGOpaqueTextureMaterial)
        || typeid(*shader) == typeid(QSGTextureMaterial);
    // Standard Qt texture/color materials use their own non-displacing vertex
    // shaders (QSGTextureMaterial derives from QSGOpaqueTextureMaterial).
    const bool standardTexture = material && !hasFullMatrix;
    const bool standardColor = !hasFullMatrix
        && (dynamic_cast<const QSGFlatColorMaterial *>(shader)
            || dynamic_cast<const QSGVertexColorMaterial *>(shader)
            || dynamic_cast<const QSGSmoothColorMaterial *>(shader));
    // Standard texture/color material shaders transform their vertices with
    // qt_Matrix and do not displace them, so any geometry node using them is
    // bounded by its vertex positions. This also covers DTK's material
    // subclasses (for example round rectangle corners and shadows) without
    // maintaining a type-name whitelist for every QML toolkit.
    const bool knownImage = standardTexture;
    const bool knownRect = standardColor;
    bool knownCurve = false;
    bool curveFill = false;
#ifdef WSG_HAVE_CURVEFILLNODE
    curveFill = dynamic_cast<const QSGCurveFillNode *>(node) != nullptr;
    knownCurve = curveFill;
#endif
#ifdef WSG_HAVE_CURVESTROKENODE
    const auto *strokeNode = dynamic_cast<const QSGCurveStrokeNode *>(node);
    if (strokeNode)
        knownCurve = true;
#endif
    // A ShaderEffect without a custom vertex shader cannot displace its quad.
    // Custom vertex shaders stay conservative because their bounds are opaque.
    const bool knownEffect = dynamic_cast<const QSGShaderEffectNode *>(node) && !hasFullMatrix;
    if (!knownImage && !knownRect && !knownCurve && !knownEffect
        && !dynamic_cast<const QSGGlyphNode *>(node)) {
        qCDebug(lcWlBufferRenderer) << "Unbounded scene geometry" << typeid(*node).name();
        return { .unknown = true };
    }

    if (!node->matrix() || !g->attributeCount() || g->attributes()[0].position != 0
        || g->attributes()[0].tupleSize < 2 || g->attributes()[0].type != QSGGeometry::FloatType
        || g->sizeOfVertex() < int(2 * sizeof(float)))
        return { .unknown = true };
    const QMatrix4x4 rootMatrix = e->root ? qsg_matrixForRoot(e->root) : QMatrix4x4();
    const QMatrix4x4 m = rootMatrix * *node->matrix();
    if (!m.isAffine())
        return { .unknown = true };

    QRectF localRect;
    QRectF sourceBounds;
    bool haveSourceBounds = false;
    bool curveNode = false;
    int curveNormalOffset = -1;
    float curveSpin = 0.0f;
    bool mergedCurveStroke = false;
    float mergedCurveSpin = 0.0f;
    QMatrix4x4 strokeMatrix;
    qreal strokeLocalScale = 1.0;
#ifdef WSG_HAVE_CURVEFILLNODE
    if (curveFill) {
        curveNode = true;
        if (!locateCurveNormal(g, { { 0, 2 }, { 1, 3 }, { 2, 4 }, { 3, 2 } }, &curveNormalOffset))
            return { .unknown = true };
        const qreal dpr = r->devicePixelRatio();
        if (!(dpr > 0.0))
            return { .unknown = true };
        const float matrixScale = float(std::sqrt(std::abs(m.determinant())) * dpr);
        if (!(matrixScale > 0.0f) || !std::isfinite(matrixScale))
            return { .unknown = true };
        curveSpin = 1.41421356237f / matrixScale;
        if (!std::isfinite(curveSpin))
            return { .unknown = true };
    }
#endif
#ifdef WSG_HAVE_CURVESTROKENODE
    if (strokeNode) {
        curveNode = true;
        if (!locateCurveNormal(g, { { 0, 2 }, { 1, 2 }, { 2, 2 }, { 3, 2 }, { 4, 3 } }, &curveNormalOffset))
            return { .unknown = true };
        const qreal dpr = r->devicePixelRatio();
        strokeLocalScale = strokeNode->localScale();
        const double determinant = m.determinant();
        if (!(dpr > 0.0) || !(strokeLocalScale > 0.0) || !std::isfinite(determinant))
            return { .unknown = true };
        const float matrixScale = float(std::sqrt(std::abs(determinant)) * dpr * strokeLocalScale);
        if (!(matrixScale > 0.0f) || !std::isfinite(matrixScale))
            return { .unknown = true };
        // QSGCurveStrokeMaterialShader scales the combined matrix by localScale
        // (used by curve-glyph outlines) before applying it to the vertex.
        strokeMatrix = m;
        strokeMatrix.scale(float(strokeLocalScale));
        const float strokeWidth = strokeNode->strokeWidth();
        const bool expanding = strokeWidth < 0.0f || QSGCurveStrokeNode::expandingStrokeEnabled();
        const float dprF = float(dpr);
        curveSpin = curveVertexExpansion(strokeWidth, expanding, matrixScale, dprF);
        if (!std::isfinite(curveSpin))
            return { .unknown = true };
        const auto localFlags = node->matrix()->flags();
        const bool translationOnly = (localFlags & ~QMatrix4x4::Translation) == 0;
        if (!translationOnly
            || (localFlags != QMatrix4x4::Identity && strokeLocalScale != 1.0)) {
            // A merged batch pretransforms positions by the node matrix while
            // the shader still applies localScale after the batch transform.
            const double rootDeterminant = rootMatrix.determinant();
            if (!std::isfinite(rootDeterminant))
                return { .unknown = true };
            const float rootScale = float(std::sqrt(std::abs(rootDeterminant)) * dpr * strokeLocalScale);
            if (!(rootScale > 0.0f) || !std::isfinite(rootScale))
                return { .unknown = true };
            mergedCurveSpin = curveVertexExpansion(strokeWidth, expanding, rootScale, dprF);
            if (!std::isfinite(mergedCurveSpin))
                return { .unknown = true };
            mergedCurveStroke = true;
        }
    }
#endif

    if (curveNode) {
        if (mergedCurveStroke) {
            QMatrix4x4 scaledRoot = rootMatrix;
            scaledRoot.scale(float(strokeLocalScale));
            if (!mergedStrokeBounds(g, curveNormalOffset, strokeMatrix, scaledRoot,
                                    *node->matrix(), curveSpin, mergedCurveSpin,
                                    &sourceBounds)) {
                return { .unknown = true };
            }
            haveSourceBounds = true;
        } else {
            const auto cached = curveBounds.constFind(e);
            if (cached != curveBounds.cend() && cached->spin == curveSpin) {
                localRect = cached->local;
            } else {
                if (!expandedVertexBounds(g, curveNormalOffset, curveSpin, &localRect))
                    return { .unknown = true };
                curveBounds.insert(e, { localRect, curveSpin });
            }
        }
    } else {
        const auto cachedBounds = localBounds.constFind(e);
        if (cachedBounds != localBounds.cend()) {
            localRect = *cachedBounds;
        } else {
            if (!expandedVertexBounds(g, -1, 0.0f, &localRect))
                return { .unknown = true };
            localBounds.insert(e, localRect);
        }
    }
    // A collapsed image quad using Qt's plain texture shaders cannot
    // rasterize a triangle. Do not apply this to smooth images (shader
    // displacement), non-finite vertices, or unknown materials.
    if ((localRect.width() == 0 || localRect.height() == 0) && plainTexture
        && dynamic_cast<const QSGInternalImageNode *>(node))
        return {};
    const QMatrix4x4 &boundsMatrix = curveNode && !curveFill ? strokeMatrix : m;
    const QRectF rect = haveSourceBounds ? sourceBounds : boundsMatrix.mapRect(localRect);
    if (!PixelMap::finite(rect) || rect.isEmpty())
        return { .unknown = true };
    auto *texture = image ? image->texture() : (material ? material->texture() : nullptr);
    // A conservative bounding box is not an occluder. Only trust a filled
    // Qt quad with a known non-blending shader, no clip, and no rotation.
    bool opaque = false;
    if (node->inheritedOpacity() == 1 && !node->clipList()
        && !m(0, 1) && !m(1, 0) && !m(0, 2) && !m(1, 2)
        && !m(2, 0) && !m(2, 1) && !m(2, 3)) {
        if (const auto *flat = dynamic_cast<const QSGFlatColorMaterial *>(shader)) {
            opaque = flat->color().alpha() == 255
                && !flat->flags().testFlag(QSGMaterial::Blending)
                && typeid(*node) == typeid(QSGSimpleRectNode) && isFilledStrip(g);
        } else if (dynamic_cast<const QSGInternalRectangleNode *>(node)
                   && dynamic_cast<const QSGVertexColorMaterial *>(shader)
                   && !shader->flags().testFlag(QSGMaterial::Blending)) {
            opaque = isFilledColoredStrip(g);
        } else if (plainTexture && texture && !texture->hasAlphaChannel()
                   && !dynamic_cast<const QSGDynamicTexture *>(texture)
                   && !shader->flags().testFlag(QSGMaterial::Blending)) {
            // The standard opaque/alpha texture shaders sample every texel of
            // a filled, unclipped, axis-aligned quad. With a non-dynamic
            // texture that has no alpha channel and opacity 1, the result is
            // fully opaque regardless of filtering or wrapping.
            opaque = isFilledTexturedStrip(g);
        }
    }
    // Standard Qt image nodes (QQuickShaderEffectSource, QuickItem layers)
    // call updateTexture() in preprocess() and mark DirtyMaterial on change.
    // Keep the conservative dynamic fallback for custom simple/painter nodes
    // whose texture can change in place without notifying the scene graph.
    const bool selfNotifyingDynamic = dynamic_cast<const QSGInternalImageNode *>(node) != nullptr;
    const bool dynamicTexture = dynamic_cast<QSGDynamicTexture *>(texture) != nullptr
        && !selfNotifyingDynamic;
    return { rect, false, dynamicTexture, opaque };
}

void DamageTracker::visit(Node *node)
{
    if (node->type() == QSGNode::GeometryNodeType) {
        const auto *e = node->element();
        const Coverage old = records.value(e);
        const Coverage next = coverage(e);
        pending.add(old);
        pending.add(next);
        unknown += int(next.unknown) - int(old.unknown);
        if (next.dynamic)
            dynamic.insert(e);
        else
            dynamic.remove(e);
        if (next.opaqueRect)
            opaqueRects.insert(e);
        else
            opaqueRects.remove(e);
        records.insert(e, next);
    }
    for (auto *child = node->firstChild(); child; child = child->sibling())
        visit(child);
}

void DamageTracker::settle(DamageFrame &frame, bool backdropSupported)
{
    // The updater may have cleared dirtyState or skipped the children of
    // a batch root. Visit each marked branch once with the final matrices.
    for (auto *node : std::as_const(dirty)) {
        auto *ancestor = node->parent();
        while (ancestor && !dirty.contains(ancestor))
            ancestor = ancestor->parent();
        if (!ancestor)
            visit(node);
    }
    dirty.clear();
    for (const auto *e : std::as_const(dynamic))
        pending.add(records.value(e));

    bool external = r->m_visualizer->mode() != Visualizer::VisualizeNothing
        || r->m_renderMode == QSGRendererInterface::RenderMode3D;
    QRegion effects;
    int boundedEffects = 0;
    for (auto *e : std::as_const(r->m_renderNodeElements)) {
        if (dynamic_cast<SurfaceMarker *>(e->renderNode))
            continue;
        const auto *blitter = dynamic_cast<WAYLIB_SERVER_NAMESPACE::WRenderBufferNode *>(e->renderNode);
        if (!blitter || !blitter->boundedContent() || !backdropSupported
            || ++boundedEffects > 32) {
            external = true;
            break;
        }

        // Every bounded inline pass runs once, in painter order. Its Qt layers
        // may change without notifying the outer renderer. Rebuild every
        // effect's entire output and input, including overlaps, before any
        // pass runs. Never sample the previous frame's composited foreground.
        const auto m = frame.matrix * r->renderNodeMatrix(e);
        if (!m.isAffine() || m(0, 1) || m(1, 0) || m(0, 0) <= 0 || m(1, 1) <= 0) {
            external = true; // rotated copies may read the whole canvas
            break;
        }
        const auto sample = frame.map.sourceToTarget().mapRect(m.mapRect(blitter->rect()));
        if (!PixelMap::finite(sample)) {
            external = true;
            break;
        }
        frame.hasEffects = true;
        effects += frame.map.pixels(sample.adjusted(-2, -2, 2, 2));
        frame.reads += BackdropMap::from(sample, frame.map.size).copy;
    }
    pending.full |= external || hasExternal || unknown || !version;
    hasExternal = external;
    if (pending.full || !pending.rects.isEmpty()) {
        if (deltas.size() == DamageHistory::MaxEntries)
            deltas.removeFirst();
        deltas.append(std::exchange(pending, {}));
        ++version;
    }

    auto &target = frame.target;
    const QRect full(QPoint(), frame.map.size);
    const bool reset = target.source != id || target.map != frame.map
        || target.matrix != frame.matrix || target.resourceDpr != r->devicePixelRatio()
        || target.color != r->clearColor();
    if (reset) {
        target.history.reset(frame.map.size);
        target.cost = {};
        target.source = id;
        target.matrix = frame.matrix;
        target.map = frame.map;
        target.resourceDpr = r->devicePixelRatio();
        target.color = r->clearColor();
        target.previousReference.clear();
        target.committedReference.clear();
    }
    if (reset || version - target.cursor > quint64(deltas.size())) {
        frame.scene = full;
    } else {
        for (quint64 v = target.cursor; v < version; ++v) {
            const Delta &d = deltas.at(deltas.size() - (version - v));
            if (d.full) {
                frame.scene = full;
                break;
            }
            for (const auto &rect : d.rects) {
                frame.scene += frame.project(rect);
                if (frame.scene.rectCount() > DamageHistory::MaxRects)
                    frame.scene = frame.scene.boundingRect();
            }
        }
    }
    if (!reset)
        frame.scene += target.previousEffects;
    frame.scene += effects;
    frame.scene += std::exchange(target.backendDamage, {}) & full;
    target.previousEffects = effects;
    target.cursor = version;
    target.history.publish(frame.scene);
    frame.pending = target.history.pending();
    frame.repair = target.history.since(frame.bufferVersion);
    frame.writes = frame.repair + frame.reads;
}

void DamageTracker::collectCovers(DamageFrame &frame) const
{
    const auto &m = frame.matrix;
    if (!m.isAffine() || m(0, 1) || m(1, 0) || m(0, 2) || m(1, 2)
        || m(2, 0) || m(2, 1) || m(2, 3) || opaqueRects.size() > 32)
        return;
    for (auto *e : opaqueRects) {
        if (!e->batch || e->order <= 0)
            continue;
        const QRectF projected = frame.map.sourceToTarget().mapRect(m.mapRect(records.value(e).bounds));
        // Leave the rasterization boundary to normal drawing, including
        // pixels affected by single-precision projection.
        const auto inner = frame.map.pixels(projected.adjusted(1, 1, -1, -1), true)
            .intersected(frame.map.viewport);
        if (!inner.isEmpty() && frame.writes.intersects(inner))
            frame.covers.append({inner, e->order});
    }
}

QRect DamageTracker::bounds(const Element *e, const DamageFrame &frame) const
{
    const auto cached = frame.boundCache.constFind(e);
    if (cached != frame.boundCache.cend())
        return *cached;
    const auto it = records.constFind(e);
    const QRect result = (it == records.cend() || it->unknown)
        ? QRect(QPoint(), frame.map.size)
        : frame.project(it->bounds);
    frame.boundCache.insert(e, result);
    return result;
}

void DamageTracker::resetResources()
{
    pipeline.reset();
    bindings.reset();
    uniform.reset();
    vertices.reset();
}

static QShader loadShader(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QShader::fromSerialized(file.readAll()) : QShader();
}

bool DamageTracker::prepareClear(const QSGRenderTarget &target)
{
    auto *rhi = r->m_rhi;
    const auto key = target.rpDesc->serializedFormat();
    const bool build = !pipeline || format != key;
    static constexpr float triangle[] = {-1, -1, 3, -1, -1, 3};
    if (build) {
        resetResources();
        const auto vs = loadShader(QStringLiteral(":/waylib/replace.vert.qsb"));
        const auto fs = loadShader(QStringLiteral(":/waylib/replace.frag.qsb"));
        if (!vs.isValid() || !fs.isValid())
            return false;
        vertices.reset(rhi->newBuffer(QRhiBuffer::Immutable, QRhiBuffer::VertexBuffer, sizeof(triangle)));
        uniform.reset(rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, 16));
        if (!vertices->create() || !uniform->create())
            return false;
        bindings.reset(rhi->newShaderResourceBindings());
        bindings->setBindings({QRhiShaderResourceBinding::uniformBuffer(
            0, QRhiShaderResourceBinding::FragmentStage, uniform.get())});
        if (!bindings->create())
            return false;
        QRhiVertexInputLayout layout;
        layout.setBindings({QRhiVertexInputBinding(2 * sizeof(float))});
        layout.setAttributes({QRhiVertexInputAttribute(0, 0, QRhiVertexInputAttribute::Float2, 0)});
        pipeline.reset(rhi->newGraphicsPipeline());
        pipeline->setFlags(QRhiGraphicsPipeline::UsesScissor);
        pipeline->setShaderStages({{QRhiShaderStage::Vertex, vs}, {QRhiShaderStage::Fragment, fs}});
        pipeline->setVertexInputLayout(layout);
        pipeline->setShaderResourceBindings(bindings.get());
        pipeline->setRenderPassDescriptor(target.rpDesc);
        if (!pipeline->create()) {
            pipeline.reset();
            return false;
        }
        format = key;
    }
    const QColor c = r->clearColor();
    const float rgba[] = {c.redF(), c.greenF(), c.blueF(), c.alphaF()};
    auto *updates = rhi->nextResourceUpdateBatch();
    if (build)
        updates->uploadStaticBuffer(vertices.get(), triangle);
    updates->updateDynamicBuffer(uniform.get(), 0, sizeof(rgba), rgba);
    target.cb->resourceUpdate(updates);
    return true;
}

static QRegion clearWrites(const DamageFrame &frame)
{
    QRegion writes = frame.writes;
    if (!frame.covers.isEmpty()) {
        QRegion covered;
        for (const auto &cover : frame.covers)
            covered += cover.rect;
        writes -= covered;
    }
    return writes;
}

void DamageTracker::replace(const DamageFrame &frame)
{
    const QRegion writes = clearWrites(frame);
    if (writes.isEmpty())
        return;
    auto *cb = frame.active.cb;
    cb->setGraphicsPipeline(pipeline.get());
    cb->setViewport({0, 0, float(frame.map.size.width()), float(frame.map.size.height())});
    cb->setShaderResources(bindings.get());
    const QRhiCommandBuffer::VertexInput input(vertices.get(), 0);
    cb->setVertexInput(0, 1, &input);
    for (const QRect &rect : writes) {
        const auto s = frame.map.scissor(rect);
        cb->setScissor({s.x(), s.y(), s.width(), s.height()});
        cb->draw(3);
    }
}

bool DamageTracker::canNativeClear(const DamageFrame &frame) const
{
    auto *rhi = r->m_rhi;
    if (rhi->backend() == QRhi::OpenGLES2) {
#ifndef QT_NO_OPENGL
        auto *glContext = QOpenGLContext::currentContext();
        return glContext && glContext->functions();
#else
        return false;
#endif
    }
    if (rhi->backend() == QRhi::Vulkan) {
        const auto *handles = static_cast<const QRhiVulkanNativeHandles *>(rhi->nativeHandles());
        if (!handles || handles->dev == VK_NULL_HANDLE || !handles->inst
            || !frame.active.cb) {
            return false;
        }
        auto *deviceFunctions = handles->inst->deviceFunctions(handles->dev);
        if (!deviceFunctions)
            return false;
        // Renderer::beginRenderPass() always records with ExternalContent, so
        // nativeHandles() exposes the active secondary command buffer once
        // the pass is recording. Check it up front so a failed capability
        // check selects the shader clear instead of switching mid-pass.
        const auto *commandBufferHandles =
            static_cast<const QRhiVulkanCommandBufferNativeHandles *>(
                frame.active.cb->nativeHandles());
        return commandBufferHandles
            && commandBufferHandles->commandBuffer != VK_NULL_HANDLE;
    }
    return false;
}

bool DamageTracker::replaceNative(const DamageFrame &frame)
{
    const QRegion writes = clearWrites(frame);
    if (writes.isEmpty())
        return true;
    auto *cb = frame.active.cb;
    const QColor color = r->clearColor();
    switch (r->m_rhi->backend()) {
    case QRhi::OpenGLES2: {
#ifndef QT_NO_OPENGL
        auto *glContext = QOpenGLContext::currentContext();
        if (!glContext)
            return false;
        auto *f = glContext->functions();
        cb->beginExternal();
        f->glEnable(GL_SCISSOR_TEST);
        f->glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        f->glClearColor(color.redF(), color.greenF(), color.blueF(), color.alphaF());
        for (const QRect &rect : writes) {
            const auto s = frame.map.scissor(rect);
            f->glScissor(s.x(), s.y(), s.width(), s.height());
            f->glClear(GL_COLOR_BUFFER_BIT);
        }
        f->glDisable(GL_SCISSOR_TEST);
        cb->endExternal();
        return true;
#else
        return false;
#endif
    }
    case QRhi::Vulkan: {
        const auto *handles = static_cast<const QRhiVulkanNativeHandles *>(
            r->m_rhi->nativeHandles());
        if (!handles || !handles->inst || handles->dev == VK_NULL_HANDLE)
            return false;
        auto *deviceFunctions = handles->inst->deviceFunctions(handles->dev);
        // Renderer::beginRenderPass() always records with ExternalContent, so
        // QRhiVulkan is emitting commands directly into the active secondary
        // command buffer inside the pass. nativeHandles() returns that buffer;
        // vkCmdClearAttachments can be inserted in place without splitting the
        // secondary command buffer or disturbing QRhi's bound state.
        const auto *commandBufferHandles =
            static_cast<const QRhiVulkanCommandBufferNativeHandles *>(cb->nativeHandles());
        if (!deviceFunctions || !commandBufferHandles
            || commandBufferHandles->commandBuffer == VK_NULL_HANDLE) {
            return false;
        }
        QVarLengthArray<VkClearRect, 16> rects;
        const QRect frameRect(QPoint(), frame.map.size);
        for (const QRect &rect : writes) {
            const QRect r = frame.map.attachmentRect(rect) & frameRect;
            if (r.isEmpty())
                continue;
            rects.append({ { r.x(), r.y(), quint32(r.width()), quint32(r.height()) }, 0, 1 });
        }
        if (!rects.isEmpty()) {
            VkClearAttachment attachment = {};
            attachment.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            attachment.colorAttachment = 0;
            attachment.clearValue.color.float32[0] = float(color.redF());
            attachment.clearValue.color.float32[1] = float(color.greenF());
            attachment.clearValue.color.float32[2] = float(color.blueF());
            attachment.clearValue.color.float32[3] = float(color.alphaF());
            deviceFunctions->vkCmdClearAttachments(commandBufferHandles->commandBuffer,
                                                   1, &attachment,
                                                   quint32(rects.size()), rects.constData());
        }
        return true;
    }
    default:
        return false;
    }
}

std::shared_ptr<QRhiReadbackResult> DamageTracker::readback(QRhiTexture *texture)
{
    // Do not call finish() here. The compositor has not yet flushed the
    // producer waits. The window waits for verification after submission.
    // A discarded output or failed submit must not free Qt's result pointer.
    auto result = std::make_shared<QRhiReadbackResult>();
    auto *rhi = r->m_rhi;
    rhi->addCleanupCallback(result.get(), [result](QRhi *) {});
    result->completed = [rhi, key = result.get()] { rhi->removeCleanupCallback(key); };
    auto *updates = r->m_rhi->nextResourceUpdateBatch();
    updates->readBackTexture(QRhiReadbackDescription(texture), result.get());
    r->renderTarget().cb->resourceUpdate(updates);
    return result;
}

static QRhiTexture *colorTexture(const QSGRenderTarget &target)
{
    auto *rt = static_cast<QRhiTextureRenderTarget *>(target.rt);
    return rt->description().colorAttachmentAt(0)->texture();
}

bool DamageTracker::verify(DamageFrame &frame, const QSGRenderTarget &clear)
{
    const auto size = frame.map.size;
    auto *texture = colorTexture(clear);
    frame.actual = readback(texture);
    std::unique_ptr<QRhiTexture> reference(r->m_rhi->newTexture(
        texture->format(), size, 1, QRhiTexture::RenderTarget | QRhiTexture::UsedAsTransferSource));
    if (!reference->create())
        return false;
    auto *base = static_cast<QRhiTextureRenderTarget *>(clear.rt);
    const QRhiTextureRenderTargetDescription desc(QRhiColorAttachment(reference.get()),
                                                  base->description().depthStencilBuffer());
    std::unique_ptr<QRhiTextureRenderTarget> rt(r->m_rhi->newTextureRenderTarget(desc));
    rt->setRenderPassDescriptor(clear.rpDesc);
    if (!rt->create())
        return false;

    // Replay the already prepared, immutable batches. No preprocess, material
    // updates, external nodes, pass callbacks or presentation notifications.
    frame.reference = true;
    r->setRenderTarget({rt.get(), clear.rpDesc, clear.cb});
    r->m_pstate.viewportSet = r->m_pstate.scissorSet = false;
    auto &ctx = r->m_mainRenderPassContext;
    ctx.valid = true;
    clear.cb->beginPass(rt.get(), r->clearColor(), r->m_pstate.dsClear);
    r->recordRenderPass(&ctx);
    clear.cb->endPass();
    r->setRenderTarget(frame.active);
    frame.reference = false;
    frame.expected = readback(reference.get());
    rt.release()->deleteLater();
    reference.release()->deleteLater();
    return true;
}

bool DamageFrame::checkReference() const
{
    if (!expected)
        return true;
    const auto size = map.size;
    const auto &want = expected->data;
    const auto &got = actual->data;
    if (want.size() != qsizetype(size.width()) * size.height() * 4
        || got.size() != want.size() || (oldContents && oldContents->data.size() != want.size())) {
        qCCritical(lcWlBufferRenderer) << "Damage verification readback failed" << size;
        return false;
    }

    const int channels = hasAlpha ? 4 : 3;
    for (int y = 0; y < size.height(); ++y) {
        const qsizetype stride = qsizetype(size.width()) * 4;
        const auto unchanged = [&](const QByteArray &previous) {
            return previous.isEmpty() || !std::memcmp(previous.constData() + y * stride,
                                                        want.constData() + y * stride, stride);
        };
        // The common case even for a moving client is an entirely unchanged
        // scanline. Only skip it when all four comparisons are identical.
        if (unchanged(got) && unchanged(target.previousReference)
            && unchanged(target.committedReference) && (!oldContents || unchanged(oldContents->data)))
            continue;
        for (int x = 0; x < size.width(); ++x) {
            const auto offset = (qsizetype(y) * size.width() + x) * 4;
            const QPoint pixel(x, y);
            const auto differs = [&](const QByteArray &previous, const QByteArray &next) {
                return !previous.isEmpty()
                    && std::memcmp(previous.constData() + offset, next.constData() + offset, channels);
            };
            const char *error = nullptr;
            if (differs(got, want))
                error = "color";
            else if (differs(target.previousReference, want) && !scene.contains(pixel))
                error = "scene";
            else if (differs(target.committedReference, want) && !pending.contains(pixel))
                error = "commit";
            else if (oldContents && differs(oldContents->data, want) && !repair.contains(pixel))
                error = "repair";
            else if (oldContents && differs(oldContents->data, got) && !writes.contains(pixel))
                error = "outside";
            if (error) {
                qCCritical(lcWlBufferRenderer) << "damage mismatch" << error << pixel
                    << got.mid(offset, 4).toHex() << want.mid(offset, 4).toHex()
                    << target.history.version() << bufferVersion << scene
                    << pending << repair << writes << matrix;
                return false;
            }
        }
    }
    target.previousReference = want;
    qCDebug(lcWlBufferRenderer) << "Damage verified" << size << target.history.version();
    return true;
}

struct DamageTracker::Canvas
{
    QSGRenderTarget load;
    PassCost cost;
    bool readback;
    bool boundedBackdrop;
    void (*enableLoad)(QRhiTextureRenderTarget *) = nullptr;
};

void DamageTracker::render(DamageFrame &frame)
{
    auto *target = static_cast<QRhiTextureRenderTarget *>(frame.active.rt);
    switch (r->m_rhi->backend()) {
    case QRhi::OpenGLES2: {
        // The imported FBO is mirrored. Preserve is a flag on that FBO,
        // scoped to this pass (including any intervening offscreen draws).
        const auto flags = target->flags();
        renderCanvas(frame, {frame.active, GlesPassCost, true, frame.map.mirrored,
                             [](QRhiTextureRenderTarget *rt) {
                                 rt->setFlags(rt->flags() | QRhiTextureRenderTarget::PreserveColorContents);
                             }});
        if (target->flags() != flags)
            target->setFlags(flags);
        return;
    }
    case QRhi::Vulkan: {
        // LOAD requires a separately created compatible render pass. Never
        // modify its flags. A clip introduced by preprocess needs a new
        // attachment, so discard the candidate and acquire again.
        if (!target->description().depthStencilBuffer() && r->needsDepthStencil())
            return;
        const auto *texture = colorTexture(frame.active);
        renderCanvas(frame, {frame.preserve, VulkanPassCost,
                             texture && texture->flags().testFlag(QRhiTexture::UsedAsTransferSource),
                             !frame.map.mirrored});
        return;
    }
    default:
        Q_UNREACHABLE();
    }
}

void DamageTracker::renderCanvas(DamageFrame &frame, const Canvas &canvas)
{
    QElapsedTimer timer;
    timer.start();
    settle(frame, canvas.boundedBackdrop);
    const auto clear = frame.active;
    const auto *texture = colorTexture(clear);
    const bool verifyFrame = damageMode() == DamageMode::Verify && !hasExternal && !frame.hasEffects
        && texture && (texture->format() == QRhiTexture::RGBA8 || texture->format() == QRhiTexture::BGRA8)
        && canvas.readback;
    if (!verifyFrame)
        frame.target.previousReference.clear();
    const bool canPreserve = !hasExternal && !unknown && damageMode() != DamageMode::Commit
        && (damageMode() != DamageMode::Verify || verifyFrame)
        && clear.rt->sampleCount() == 1 && canvas.load.rt;
    // Bound the extra work for sparse scenes. A full-screen background
    // already rules out the fast-clear-only case.
    QRect geometry;
    if (canPreserve && !frame.writes.isEmpty() && records.size() <= 16) {
        for (const auto &record : std::as_const(records)) {
            geometry |= frame.project(record.bounds);
            if (geometry.size() == frame.map.size)
                break;
        }
    }
    const auto settleUsec = timer.nsecsElapsed() / 1000;
    frame.plan = planDamage(frame.writes, frame.map.size, canPreserve,
                            r->m_alphaBatches.size() + r->m_opaqueBatches.size(),
                            frame.target.cost, canvas.cost, pixelCount(frame.reads), settleUsec, geometry);
    frame.reason = hasExternal ? "render-node" : unknown ? "unbounded"
        : !canPreserve ? "disabled" : !frame.bufferVersion ? "new-buffer"
        : frame.plan == DrawPlan::NoDraw ? "unchanged" : settleUsec >= 1000 ? "budget" : "cost";
    const auto usec = timer.nsecsElapsed() / 1000;
    if (verifyFrame && frame.bufferVersion)
        frame.oldContents = readback(colorTexture(clear));
    if (frame.partial()) {
        const bool native = canNativeClear(frame);
        if (!failDamageStage("clear") && (native || prepareClear(canvas.load))) {
            if (canvas.enableLoad)
                canvas.enableLoad(static_cast<QRhiTextureRenderTarget *>(canvas.load.rt));
            frame.active = canvas.load;
            frame.nativeClear = native;
            r->setRenderTarget(canvas.load);
            frame.reason = "partial";
        } else {
            frame.reason = "clear-pipeline";
            frame.plan = DrawPlan::FullClear;
            frame.writes = QRect(QPoint(), frame.map.size);
        }
    }

    frame.valid = true;
    auto &ctx = r->m_mainRenderPassContext;
    if (frame.plan != DrawPlan::NoDraw || verifyFrame) {
        r->prepareRenderPass(&ctx);
        if (!frame.valid) {
            ctx.valid = false;
            return;
        }
        if (frame.partial() && !frame.hasEffects)
            collectCovers(frame);
        if (frame.plan != DrawPlan::NoDraw) {
            r->beginRenderPass(&ctx);
            bool replaced = true;
            if (frame.partial()) {
                if (frame.nativeClear)
                    replaced = replaceNative(frame);
                else
                    replace(frame);
                if (!replaced) {
                    qCWarning(lcWlBufferRenderer) << "Native damage clear was rejected mid-pass";
                    ctx.valid = false;
                    frame.valid = false;
                }
            }
            if (!replaced) {
                // The render pass is open; close it and let the output retry
                // with a complete frame instead of leaving stale pixels.
            } else if (frame.partial() && failDamageStage("draw")) {
                // Simulate losing a pass after replacing the old pixels.
                ctx.valid = false;
                frame.valid = false;
            } else {
                r->recordRenderPass(&ctx);
            }
            r->endRenderPass(&ctx);
        }
        if (frame.valid && verifyFrame && !verify(frame, clear)) {
            ctx.valid = false;
            frame.valid = false;
        }
    } else if (r->m_elementsToDelete.size()) {
        for (int i = 0; i < r->m_opaqueBatches.size(); ++i)
            r->m_opaqueBatches.at(i)->cleanupRemovedElements();
        for (int i = 0; i < r->m_alphaBatches.size(); ++i)
            r->m_alphaBatches.at(i)->cleanupRemovedElements();
        r->deleteRemovedElements();
    }
    if (frame.valid)
        frame.target.cost.observe(frame.draws, frame.stencilDraws, frame.writes.rectCount(), frame.plan);
    qCDebug(lcWlBufferRenderer) << "Damage frame" << id << version
        << "target" << frame.target.history.version() << "buffer" << frame.bufferVersion
        << frame.map.size << frame.map.dpr << "scene" << pixelCount(frame.scene)
        << "commit" << pixelCount(frame.pending) << "repair" << pixelCount(frame.repair)
        << "writes" << pixelCount(frame.writes) << frame.writes.rectCount()
        << (frame.partial() ? "PartialReplace" : frame.plan == DrawPlan::NoDraw ? "NoDraw" : "FullClear")
        << frame.reason << "skipped" << frame.skipped << "occluded" << frame.occluded
        << "draws" << frame.draws << "backdrop" << pixelCount(frame.reads)
        << "plan-us" << usec << "valid" << frame.valid
        << "output" << frame.target.output << "committed" << frame.target.history.committed()
        << "rects" << frame.scene.rectCount() << frame.pending.rectCount() << frame.repair.rectCount()
        << "batches" << frame.batches << "stencil" << frame.stencilDraws;
}

} // namespace WSGBatchRenderer
QT_END_NAMESPACE
