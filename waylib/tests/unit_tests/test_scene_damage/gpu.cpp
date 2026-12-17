// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include <wbackend.h>
#include <wbufferdumper.h>
#include <wlr_all.h>
#include <woutput.h>
#include <woutputhelper.h>
#include <woutputlayer.h>
#include <woutputrenderwindow.h>
#include <woutputviewport.h>
#include <wpointer.h>
#include <wquickcursor.h>
#include <wquicktextureproxy.h>
#include <wrenderbufferblitter.h>
#include <wrenderhelper.h>
#include <wscoplistener.h>
#include <wserver.h>

#include <QGuiApplication>
#include <QLoggingCategory>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QSGRenderNode>
#include <QSGGeometry>
#include <QSGGeometryNode>
#include <QSGSimpleRectNode>
#include <QSGSimpleTextureNode>
#include <QSGTextureMaterial>
#include <QSGVertexColorMaterial>
#include <QScopeGuard>
#include <QScopedValueRollback>
#include <QSignalSpy>
#include <QTest>
#include <QTimer>

WAYLIB_SERVER_USE_NAMESPACE

namespace {
int verified = 0;
int partial = 0;
int idle = 0;
int occluded = 0;
int partialEffects = 0;
int backendRepairs = 0;
int snapshotFailures = 0;
int stencilFailures = 0;
int clearFallbacks = 0;
int injected = 0;
int mismatches = 0;
int unboundedGeometry = 0;
QtMessageHandler previous;

void inspect(QtMsgType type, const QMessageLogContext &context, const QString &message)
{
    if (message.startsWith("Damage verified"))
        ++verified;
    else if (message.startsWith("Damage frame")) {
        if (message.contains("scene 221 commit 221 ") && message.contains("PartialReplace"))
            ++backendRepairs;
        partial += message.contains("PartialReplace");
        idle += message.contains("NoDraw");
        clearFallbacks += message.contains("FullClear clear-pipeline");
        if (message.contains("PartialReplace") && !message.contains("occluded 0 "))
            ++occluded;
        if (message.contains("PartialReplace") && !message.contains("backdrop 0 "))
            ++partialEffects;
    } else {
        snapshotFailures += message.contains("Unable to snapshot Vulkan mirror source");
        stencilFailures += message.contains("Injecting damage failure stencil");
        injected += message.startsWith("Injecting damage failure ");
        mismatches += message.contains("damage mismatch");
        unboundedGeometry += message.contains("Unbounded scene geometry");
        previous(type, context, message);
    }
}

class Tile final : public QQuickItem
{
public:
    Tile(QQuickItem *parent, QColor color)
        : QQuickItem(parent), fill(color)
    {
        setSize({36, 29});
        setFlag(ItemHasContents);
    }

    QColor fill;
    bool triangle = false;
    QSGNode *updatePaintNode(QSGNode *node, UpdatePaintNodeData *) override
    {
        auto *rect = node ? static_cast<QSGSimpleRectNode *>(node) : new QSGSimpleRectNode;
        rect->setRect(boundingRect());
        if (triangle)
            rect->geometry()->vertexDataAsPoint2D()[0].x = width();
        rect->setColor(fill);
        return rect;
    }
};

class DerivedColorMaterial final : public QSGVertexColorMaterial
{
public:
    QSGMaterialType *type() const override
    {
        static QSGMaterialType type;
        return &type;
    }
};

class DerivedTile final : public QQuickItem
{
public:
    DerivedTile(QQuickItem *parent, QColor fill)
        : QQuickItem(parent), m_fill(fill)
    {
        setSize({36, 29});
        setFlag(ItemHasContents);
    }

    QColor fill() const { return m_fill; }
    void setFill(QColor color)
    {
        if (m_fill == color)
            return;
        m_fill = color;
        update();
    }

    QSGNode *updatePaintNode(QSGNode *node, UpdatePaintNodeData *) override
    {
        auto *geometryNode = static_cast<QSGGeometryNode *>(node);
        if (!geometryNode) {
            geometryNode = new QSGGeometryNode;
            auto *geometry = new QSGGeometry(
                QSGGeometry::defaultAttributes_ColoredPoint2D(), 4);
            geometry->setDrawingMode(QSGGeometry::DrawTriangleStrip);
            geometryNode->setGeometry(geometry);
            geometryNode->setFlag(QSGNode::OwnsGeometry);
            geometryNode->setMaterial(new DerivedColorMaterial);
            geometryNode->setFlag(QSGNode::OwnsMaterial);
        }
        auto *v = geometryNode->geometry()->vertexDataAsColoredPoint2D();
        const float w = float(width());
        const float h = float(height());
        const uchar r = uchar(m_fill.red());
        const uchar g = uchar(m_fill.green());
        const uchar b = uchar(m_fill.blue());
        const uchar a = uchar(m_fill.alpha());
        v[0].set(0, 0, r, g, b, a);
        v[1].set(0, h, r, g, b, a);
        v[2].set(w, 0, r, g, b, a);
        v[3].set(w, h, r, g, b, a);
        geometryNode->markDirty(QSGNode::DirtyGeometry);
        return geometryNode;
    }

private:
    QColor m_fill;
};

class TextureOccluder final : public QQuickItem
{
public:
    TextureOccluder(QQuickItem *parent, QColor color)
        : QQuickItem(parent), m_color(color)
    {
        setFlag(ItemHasContents);
    }

    void setColor(QColor color, bool alpha = false)
    {
        if (m_color == color && m_alpha == alpha)
            return;
        m_color = color;
        m_alpha = alpha;
        update();
    }

    QSGNode *updatePaintNode(QSGNode *node, UpdatePaintNodeData *) override
    {
        auto *textureNode = static_cast<QSGSimpleTextureNode *>(node);
        if (!textureNode) {
            textureNode = new QSGSimpleTextureNode;
            textureNode->setFiltering(QSGTexture::Nearest);
        }
        if (!m_textureSet || m_textureColor != m_color || m_textureAlpha != m_alpha) {
            QImage image(16, 16, m_alpha ? QImage::Format_ARGB32 : QImage::Format_RGB32);
            image.fill(m_color);
            textureNode->setTexture(window()->createTextureFromImage(
                image, m_alpha ? QQuickWindow::CreateTextureOptions{}
                               : QQuickWindow::CreateTextureOptions(QQuickWindow::TextureIsOpaque)));
            textureNode->setOwnsTexture(true);
            m_textureSet = true;
            m_textureColor = m_color;
            m_textureAlpha = m_alpha;
        }
        textureNode->setRect(boundingRect());
        return textureNode;
    }

private:
    QColor m_color;
    QColor m_textureColor;
    bool m_alpha = false;
    bool m_textureAlpha = false;
    bool m_textureSet = false;
};

class ExternalItem final : public QQuickItem
{
    struct Node final : public QSGRenderNode {
        explicit Node(int *calls) : calls(calls) {}
        void render(const RenderState *) override { ++*calls; }
        RenderingFlags flags() const override { return NoExternalRendering; }
        int *calls;
    };

public:
    explicit ExternalItem(QQuickItem *parent) : QQuickItem(parent)
    {
        setSize({10, 10});
        setFlag(ItemHasContents);
    }
    QSGNode *updatePaintNode(QSGNode *old, UpdatePaintNodeData *) override
    {
        return old ? old : new Node(&calls);
    }
    int calls = 0;
};

// Headless accepts overlays but doesn't retain the cursor image. Supply its
// cursor callbacks and allow a tested overlay to fail at commit. Forward
// successful operations to the real backend with its original identity.
struct HeadlessPlanes : wlr_output_impl
{
    explicit HeadlessPlanes(wlr_output *target)
        : wlr_output_impl(*target->impl), output(target), backend(target->impl)
    {
        get_cursor_sizes = [](wlr_output *, size_t *count) {
            static const wlr_output_cursor_size size{64, 64};
            *count = 1;
            return &size;
        };
        get_cursor_formats = [](wlr_output *out, uint32_t) {
            return wlr_renderer_get_texture_formats(out->renderer, WLR_BUFFER_CAP_DMABUF);
        };
        move_cursor = [](wlr_output *out, int x, int y) {
            from(out).position = {x, y};
            return true;
        };
        set_cursor = install;
        test = testPlanes;
        commit = commitPlanes;
        output->impl = this;
    }
    ~HeadlessPlanes() { output->impl = backend; }

    static HeadlessPlanes &from(wlr_output *out)
    {
        return *static_cast<HeadlessPlanes *>(const_cast<wlr_output_impl *>(out->impl));
    }
    template<auto Method>
    static bool forward(wlr_output *out, const wlr_output_state *state)
    {
        const auto *impl = from(out).backend;
        QScopedValueRollback restore(out->impl, impl);
        return (impl->*Method)(out, state);
    }
    static bool testPlanes(wlr_output *out, const wlr_output_state *state)
    {
        if (from(out).backend->test && !forward<&wlr_output_impl::test>(out, state))
            return false;
        // A generic overlay would win before the cursor callbacks are tried.
        if (from(out).cursorOnly) {
            for (size_t i = 0; i < state->layers_len; ++i)
                state->layers[i].accepted = false;
        }
        return true;
    }
    static bool commitPlanes(wlr_output *out, const wlr_output_state *state)
    {
        auto &planes = from(out);
        if (planes.rejectMode && (state->committed & WLR_OUTPUT_STATE_MODE)) {
            ++planes.rejections;
            return false;
        }
        for (size_t i = 0; i < state->layers_len; ++i) {
            if (planes.reject && state->layers[i].buffer) {
                ++planes.rejections;
                return false;
            }
        }
        if (!forward<&wlr_output_impl::commit>(out, state))
            return false;
        if (planes.dropOverlay) {
            for (size_t i = 0; i < state->layers_len; ++i) {
                if (state->layers[i].buffer) {
                    state->layers[i].accepted = false;
                    ++planes.rejections;
                }
            }
        }
        return true;
    }
    static bool install(wlr_output *out, wlr_buffer *buffer, int x, int y)
    {
        auto &plane = from(out);
        if (buffer)
            ++plane.installs;
        if (buffer && plane.reject) {
            ++plane.rejections;
            return false;
        }
        plane.image.reset(buffer ? wlr_buffer_lock(buffer) : nullptr);
        plane.hotSpot = {x, y};
        return true;
    }

    wlr_output *output;
    const wlr_output_impl *backend;
    WBufferUnlockPtr image;
    QPoint position, hotSpot;
    bool cursorOnly = false;
    bool reject = false;
    bool rejectMode = false;
    bool dropOverlay = false;
    int installs = 0;
    int rejections = 0;
};
}

class DamageGpuTest : public QObject
{
    Q_OBJECT
public:
    bool unavailable = false;

private:
    void modeRecovery(WOutputRenderWindow &window, WOutputViewport &view, WOutput *output)
    {
        auto *helper = window.getOutputHelper(&view);
        QVERIFY(helper);
        auto *native = output->handle();
        Tile base(window.contentItem(), Qt::magenta);
        base.setSize({451, 303});
        native->frame_pending = false;
        window.render(&view, true);
        QVERIFY(view.lastBuffer());

        // Reject after a successful render, then abort before commit. Neither
        // failure may leave a mode that can be applied by a later redraw.
        for (bool backend : {true, false}) {
            WOutputHelper::ExtraState mode;
            wlr_output_state_set_custom_mode(mode.get(), 641, 359, 60000);
            QVERIFY(helper->setExtraState(mode));
            auto replies = std::make_shared<int>(0);
            helper->scheduleCommitJob([helper, mode, replies](bool ok, WOutputHelper::ExtraState state) {
                ++*replies;
                QVERIFY(!ok);
                QVERIFY(state == mode);
                QVERIFY(!helper->hasExtraState());
                QCOMPARE(helper->pendingSize(), QSize(451, 303));
            }, WOutputHelper::AfterCommitStage);
            const auto seq = native->commit_seq;
            {
                HeadlessPlanes planes(native);
                planes.rejectMode = backend;
                if (!backend)
                    connect(&window, &QQuickWindow::afterRendering, &window,
                            &WOutputRenderWindow::invalidateOutputContents, Qt::SingleShotConnection);
                native->frame_pending = false;
                window.render(&view, true);
                QCOMPARE(planes.rejections, int(backend));
            }
            QCOMPARE(native->commit_seq, seq);
            QCOMPARE(*replies, 1);
            QTRY_VERIFY_WITH_TIMEOUT(native->commit_seq != seq, 2000);
            QCOMPARE(*replies, 1);
            QCOMPARE(output->size(), QSize(451, 303));
            QCOMPARE(view.lastBuffer()->width, 451);
        }

        // Drive another frame on every failure as an active animation would.
        // Even after the fast retries, Qt timers must still get a turn.
        QObject scope;
        int frames = 0;
        bool timerRan = false;
        connect(&window, &QQuickWindow::afterRendering, &scope, [&] {
            if (++frames == 4)
                QTimer::singleShot(50, &scope, [&] { timerRan = true; });
            if (frames <= 5)
                window.invalidateOutputContents();
        });
        connect(&window, &WOutputRenderWindow::renderEnd, &scope, [&] {
            if (frames == 5)
                QVERIFY(timerRan);
            if (frames <= 5)
                window.update();
        });
        const auto seq = native->commit_seq;
        window.update();
        QTRY_VERIFY_WITH_TIMEOUT(native->commit_seq != seq, 3000);
        QVERIFY(frames >= 6);
        QImage image;
        QCOMPARE(WBufferDumper::dumpBufferToImage(view.lastBuffer(), output->renderer(), image),
                 WBufferDumper::DumpResult::Success);
        QCOMPARE(image.pixelColor(200, 100).rgb(), base.fill.rgb());

        // A disconnected head gets no more frame events. Retire its job at
        // teardown, without exposing the removed output to the callback.
        WOutputHelper::ExtraState pending;
        wlr_output_state_set_custom_mode(pending.get(), 800, 600, 60000);
        QVERIFY(helper->setExtraState(pending));
        int replies = 0;
        helper->scheduleCommitJob([&](bool ok, WOutputHelper::ExtraState state) {
            ++replies;
            QVERIFY(!ok && state == pending);
            QVERIFY(!helper->output() && !helper->hasExtraState());
        }, WOutputHelper::AfterCommitStage);
        wlr_output_destroy(native);
        QVERIFY(!view.output());
        QCOMPARE(replies, 1);
    }

    void interruptedReplacement(WOutputRenderWindow &window, WOutputViewport &view, WOutput *output)
    {
        Tile background(window.contentItem(), Qt::green);
        background.setSize({451, 303});
        Tile tile(window.contentItem(), Qt::red);
        const bool abort = qgetenv("WAYLIB_DAMAGE_FAIL").startsWith("draw");
        for (int step = 0; step < 12; ++step) {
            tile.fill = step % 2 ? Qt::red : Qt::blue;
            tile.update();
            const auto seq = output->handle()->commit_seq;
            const int before = injected;
            output->handle()->frame_pending = false;
            window.render(&view, true);
            if (abort && before != injected) {
                // The old pixels were already erased. Never commit the torn
                // image, and recover without another client-side update.
                QCOMPARE(output->handle()->commit_seq, seq);
                QTRY_VERIFY_WITH_TIMEOUT(output->handle()->commit_seq != seq, 2000);
            } else {
                QCOMPARE(output->handle()->commit_seq, seq + 1);
            }
            QImage image;
            QCOMPARE(WBufferDumper::dumpBufferToImage(view.lastBuffer(), output->renderer(), image),
                     WBufferDumper::DumpResult::Success);
            QCOMPARE(image.pixelColor(10, 10).rgb(), tile.fill.rgb());
            QCOMPARE(image.pixelColor(40, 40).rgb(), background.fill.rgb());
        }
        QCOMPARE(injected, 1);
        QCOMPARE(clearFallbacks, abort ? 0 : 1);
        QCOMPARE(mismatches, 0);
        QVERIFY(verified >= 12);
        QVERIFY(partial > 1);
    }

    void edgePixels(WOutputRenderWindow &window, WOutputViewport &view, WOutput *output)
    {
        const auto source = view.sourceRect();
        const auto target = view.targetRect();
        const auto dpr = view.devicePixelRatio();
        const auto restoreView = qScopeGuard([&] {
            view.setDevicePixelRatio(dpr);
            view.setSourceRect(source);
            view.setTargetRect(target);
        });
        view.setDevicePixelRatio(1);
        view.setSourceRect({12, 20, 420, 262});
        view.setTargetRect({11, 14, 420, 262});
        checkOcclusion(window, view, output);

        QQuickItem pattern(window.contentItem());
        pattern.setPosition({423, 273});
        for (int y = 0; y < 8; ++y) {
            for (int x = 0; x < 8; ++x) {
                auto *dot = new Tile(&pattern, (x + y) % 2 ? Qt::white : Qt::blue);
                dot->setPosition({qreal(x), qreal(y)});
                dot->setSize({1, 1});
            }
        }
        Tile right(&pattern, Qt::cyan), bottom(&pattern, Qt::magenta);
        right.setPosition({8, 0});
        right.setSize({1, 9});
        bottom.setPosition({0, 8});
        bottom.setSize({8, 1});
        Tile moving(&pattern, Qt::red);
        moving.setSize({3, 3});
        const auto start = partial;
        for (int i = 0; i <= 16; ++i) {
            // Cross both edges, then expose the original pattern again.
            moving.setPosition(QPointF(1, 1) * (10 - qAbs(8 - i)));
            if (i == 16)
                moving.setVisible(false);
            output->handle()->frame_pending = false;
            window.render(&view, true);
            QCOMPARE(mismatches, 0);
        }
        QVERIFY(partial > start);
        QImage image;
        QCOMPARE(WBufferDumper::dumpBufferToImage(view.lastBuffer(), output->renderer(), image),
                 WBufferDumper::DumpResult::Success);
        for (int y = 0; y < 8; ++y) {
            for (int x = 0; x < 8; ++x) {
                const QColor expected((x + y) % 2 ? Qt::white : Qt::blue);
                QCOMPARE(image.pixelColor(422 + x, 267 + y).rgb(), expected.rgb());
            }
            QCOMPARE(image.pixelColor(430, 267 + y).rgb(), QColor(Qt::cyan).rgb());
            QCOMPARE(image.pixelColor(422 + y, 275).rgb(), QColor(Qt::magenta).rgb());
            QCOMPARE(image.pixelColor(431, 267 + y).rgb(), QColor(Qt::black).rgb());
            QCOMPARE(image.pixelColor(422 + y, 276).rgb(), QColor(Qt::black).rgb());
        }

        // One intersection can itself exceed the 8-bit stencil range. The
        // first and last diamonds overlap only on the right half of the first.
        QQuickItem outer(window.contentItem());
        outer.setPosition({285, 190});
        outer.setSize({32, 32});
        outer.setRotation(45);
        outer.setClip(true);
        auto *parent = &outer;
        for (int i = 0; i < 255; ++i) {
            parent = new QQuickItem(parent);
            parent->setSize({64, 64});
            parent->setClip(true);
        }
        QQuickItem inner(parent);
        inner.setPosition({16, 0});
        inner.setSize({32, 32});
        inner.setClip(true);
        Tile paint(&inner, Qt::magenta);
        paint.setPosition({-32, -32});
        paint.setSize({96, 96});
        for (auto color : {Qt::magenta, Qt::yellow}) {
            paint.fill = color;
            paint.update();
            output->handle()->frame_pending = false;
            window.render(&view, true);
            QCOMPARE(WBufferDumper::dumpBufferToImage(view.lastBuffer(), output->renderer(), image),
                     WBufferDumper::DumpResult::Success);
            QCOMPARE(image.pixelColor(11, 14).rgb(), QColor(Qt::red).rgb());
            QCOMPARE(image.pixelColor(306, 206).rgb(), paint.fill.rgb());
            QCOMPARE(image.pixelColor(294, 194).rgb(), QColor(Qt::black).rgb());
            QCOMPARE(image.pixelColor(317, 217).rgb(), QColor(Qt::black).rgb());
        }
    }

    void checkOcclusion(WOutputRenderWindow &window, WOutputViewport &view, WOutput *output)
    {
        // The node type and a non-blending material do not prove that the
        // vertex strip still fills its box. A subpixel strip cannot hide a
        // full pixel either, even when the repair is only one column wide.
        Tile base(window.contentItem(), QColor(242, 101, 27));
        base.setPosition({240, 46});
        base.setSize({70, 40});
        Tile wedge(window.contentItem(), Qt::green);
        wedge.setPosition(base.position());
        wedge.setSize({40, 40});
        wedge.triangle = true;
        Tile hairline(window.contentItem(), Qt::blue);
        hairline.setPosition({291.125, 46});
        hairline.setSize({0.125, 40});
        for (const QPoint point : {QPoint(246, 47), QPoint(290, 56)}) {
            const auto start = partial;
            for (int i = 0; i < 6; ++i) {
                pixman_region32_t damage;
                pixman_region32_init_rect(&damage, point.x(), point.y(), 1, 1);
                wlr_output_event_damage event{output->handle(), &damage};
                wl_signal_emit_mutable(&output->handle()->events.damage, &event);
                pixman_region32_fini(&damage);
                output->handle()->frame_pending = false;
                window.render(&view, true);
                QCOMPARE(mismatches, 0);
            }
            QVERIFY(partial > start);
            QImage image;
            QCOMPARE(WBufferDumper::dumpBufferToImage(view.lastBuffer(), output->renderer(), image),
                     WBufferDumper::DumpResult::Success);
            QCOMPARE(image.pixelColor(point).rgb(), base.fill.rgb());
            QCOMPARE(image.pixelColor(274, 75).rgb(), QColor(Qt::green).rgb());
        }
    }

    void lateScaleChange(WOutputRenderWindow &window, WOutputViewport &view, WOutput *output)
    {
        auto *helper = window.getOutputHelper(&view);
        QVERIFY(helper);
        WOutputHelper::ExtraState state;
        wlr_output_state_set_scale(state.get(), 1.25f);
        QVERIFY(helper->setExtraState(state));
        helper->scheduleCommitJob([](bool, WOutputHelper::ExtraState staged) {
            wlr_output_state_set_scale(staged.get(), 1.5f);
        }, WOutputHelper::BeforeCommitStage);
        auto completed = std::make_shared<int>(0);
        helper->scheduleCommitJob([completed](bool ok, WOutputHelper::ExtraState staged) {
            QVERIFY(ok);
            QVERIFY(staged);
            QCOMPARE(staged->scale, 1.5f);
            ++*completed;
        }, WOutputHelper::AfterCommitStage);

        const auto seq = output->handle()->commit_seq;
        output->handle()->frame_pending = false;
        window.render(&view, true);
        QCOMPARE(output->handle()->commit_seq, seq);
        QCOMPARE(*completed, 0);
        QVERIFY(helper->hasExtraState());
        window.render(&view, true);
        QCOMPARE(output->handle()->commit_seq, seq + 1);
        QCOMPARE(*completed, 1);
        QCOMPARE(output->scale(), 1.5f);
        view.setOutputScale(1);
        output->handle()->frame_pending = false;
        window.render(&view, true);
        QCOMPARE(output->scale(), 1.0f);

        // The native output can remain identical while the viewport mapping
        // changes. Reject the stale projection, including its damage region.
        const auto target = view.targetRect();
        const auto oldSeq = output->handle()->commit_seq;
        helper->scheduleCommitJob([&view, target](bool, WOutputHelper::ExtraState) {
            view.setTargetRect(target.translated(4, 2));
        }, WOutputHelper::BeforeCommitStage);
        output->handle()->frame_pending = false;
        window.render(&view, true);
        QCOMPARE(output->handle()->commit_seq, oldSeq);
        window.render(&view, true);
        QCOMPARE(output->handle()->commit_seq, oldSeq + 1);
        QImage image;
        QCOMPARE(WBufferDumper::dumpBufferToImage(view.lastBuffer(), output->renderer(), image),
                 WBufferDumper::DumpResult::Success);
        QCOMPARE(image.pixelColor(11, 14).rgb(), QColor(Qt::black).rgb());
        QCOMPARE(image.pixelColor(23, 20).rgb(), QColor(Qt::red).rgb());
        view.setTargetRect(target);
    }

    void enabledDpr(WOutputRenderWindow &window, WOutputViewport &view)
    {
        auto *output = view.output()->handle();
        view.setDevicePixelRatio(2);
        wlr_output_state scale;
        wlr_output_state_init(&scale);
        wlr_output_state_set_scale(&scale, 2);
        const bool scaled = wlr_output_commit_state(output, &scale);
        wlr_output_state_finish(&scale);
        QVERIFY(scaled);
        QCOMPARE(window.effectiveDevicePixelRatio(), 2.0);
        for (bool enabled : {false, true}) {
            wlr_output_state state;
            wlr_output_state_init(&state);
            wlr_output_state_set_enabled(&state, enabled);
            const bool ok = wlr_output_commit_state(output, &state);
            wlr_output_state_finish(&state);
            QVERIFY(ok);
            QCOMPARE(window.effectiveDevicePixelRatio(), enabled ? 2.0 : 1.0);
        }
    }

    void layerTransition(WOutputRenderWindow &window, WOutputViewport &view, Tile &base, bool capture)
    {
        auto *out = view.output();
        auto *native = out->handle();
        if (capture)
            wlr_output_lock_attach_render(native, true);
        const auto unlock = qScopeGuard([&] {
            if (capture)
                wlr_output_lock_attach_render(native, false);
        });
        WBufferUnlockPtr committed;
        WScopedListener listener;
        listener.init(&native->events.commit, [&](wlr_output_event_commit *event) {
            if (event->state->buffer)
                committed.reset(wlr_buffer_lock(event->state->buffer));
        });
        Tile overlay(view.input(), Qt::magenta);
        overlay.setPosition({52, 32});
        WOutputLayer layer(&overlay);
        layer.setOutputs({&view});
        layer.setZ(2);
        layer.setForce(true);
        layer.setEnabled(true);
        const auto disable = qScopeGuard([&] { layer.setEnabled(false); });
        QVERIFY(view.layers().contains(&layer));
        // Compare the public viewport image with the actual commit, even
        // when a GLES shadow pass supplied the final buffer.
        if (capture) {
            for (int x : {52, 105, -18}) {
                overlay.setPosition({qreal(x), 32});
                const auto last = native->commit_seq;
                window.render(&view, true);
                QCOMPARE(native->commit_seq, last + 1);
                QVERIFY(committed);
                QCOMPARE(view.lastBuffer(), committed.get());
                QImage image;
                QCOMPARE(WBufferDumper::dumpBufferToImage(committed.get(), out->renderer(), image),
                         WBufferDumper::DumpResult::Success);
                committed.reset();
                for (int px : {0, 17, 18, 51, 52, 60, 87, 88, 105, 140, 141}) {
                    const auto color = px >= x && px < x + 36 ? overlay.fill : base.fill;
                    QCOMPARE(image.pixelColor(px, 40).rgb(), color.rgb());
                }
            }

            // The layer destination is already in output coordinates. Both
            // passes must preserve the letterbox and apply the projection once.
            view.setDevicePixelRatio(1.25);
            view.setSize(QSizeF(out->size()) / 1.25);
            view.setTargetRect({16, 32, 240, 160});
            const auto restore = qScopeGuard([&] {
                view.setSourceRect({});
                view.setTargetRect({});
                view.setDevicePixelRatio(1);
                view.setSize(out->size());
                overlay.setPosition({-18, 32});
            });
            for (int width : {240, 120, 360}) {
                view.setSourceRect({40, 16, qreal(width), 160});
                for (int x : {52, 20, width + 20, width + 52}) {
                    overlay.setPosition({qreal(x), 32});
                    window.render(&view, true);
                    QVERIFY(committed);
                    QImage image;
                    QCOMPARE(WBufferDumper::dumpBufferToImage(committed.get(), out->renderer(), image),
                             WBufferDumper::DumpResult::Success);
                    committed.reset();
                    const int left = qRound(20 + (x - 40) * 300.0 / width);
                    const int right = qRound(20 + (x - 4) * 300.0 / width);
                    for (int px = 0; px < image.width(); ++px) {
                        const auto color = px < 20 || px >= 320 ? QColor(Qt::black)
                            : px >= left && px < right ? overlay.fill : base.fill;
                        QCOMPARE(image.pixelColor(px, 63).rgb(), color.rgb());
                    }
                }
            }
        }
        auto *helper = window.getOutputHelper(&view);
        if (capture) {
            // Change the set of sampled textures after the primary already
            // has a second source, then reuse its proxies in a different order.
            Tile other(view.input(), QColor(0, 255, 255, 128));
            other.setPosition({54, 32});
            auto second = std::make_unique<WOutputLayer>(&other);
            second->setOutputs({&view});
            second->setForce(true);
            second->setEnabled(true);
            overlay.setPosition({52, 32});
            for (int z : {3, 1, 3}) {
                second->setZ(z);
                window.render(&view, true);
                QVERIFY(committed);
                QImage image;
                QCOMPARE(WBufferDumper::dumpBufferToImage(committed.get(), out->renderer(), image),
                         WBufferDumper::DumpResult::Success);
                committed.reset();
                const QColor expected = z > 2 ? QColor(127, 128, 255) : overlay.fill;
                QCOMPARE(image.pixelColor(60, 40).rgb(), expected.rgb());
            }
            // Destroy the enabled layer itself, leaving its item alive. No
            // native state may retain a reference to the removed plane.
            helper->scheduleCommitJob([&](bool, WOutputHelper::ExtraState) {
                second.reset();
                other.setVisible(false);
            }, WOutputHelper::BeforeCommitStage);
            const auto beforeDelete = native->commit_seq;
            window.render(&view, true);
            QCOMPARE(view.layers(), QList<WOutputLayer *>({&layer}));
            QCOMPARE(native->commit_seq, beforeDelete);
            QVERIFY(!committed);
            QTRY_VERIFY_WITH_TIMEOUT(native->commit_seq != beforeDelete, 2000);
            QVERIFY(committed);
            QImage image;
            QCOMPARE(WBufferDumper::dumpBufferToImage(committed.get(), out->renderer(), image),
                     WBufferDumper::DumpResult::Success);
            committed.reset();
            QCOMPARE(image.pixelColor(60, 40).rgb(), overlay.fill.rgb());
            overlay.setPosition({-18, 32});
        }
        helper->scheduleCommitJob([&](bool, WOutputHelper::ExtraState) {
            layer.setEnabled(false);
            overlay.setVisible(false);
            base.fill = capture ? Qt::green : Qt::blue;
            base.update();
        }, WOutputHelper::BeforeCommitStage);
        const auto last = native->commit_seq;
        window.render(&view, true);
        QVERIFY(view.layers().isEmpty());
        QCOMPARE(native->commit_seq, last);
        QVERIFY(!view.lastBuffer());
        QVERIFY(!committed);
        QTRY_VERIFY_WITH_TIMEOUT(native->commit_seq != last, 2000);
        QVERIFY(committed);
        QImage image;
        QCOMPARE(WBufferDumper::dumpBufferToImage(committed.get(), out->renderer(), image),
                 WBufferDumper::DumpResult::Success);
        QCOMPARE(image.pixelColor(5, 40).rgb(), base.fill.rgb());
        QCOMPARE(image.pixelColor(60, 40).rgb(), base.fill.rgb());
        QCOMPARE(committed.get(), view.lastBuffer());
    }

    void latePlaneRejection(WOutputRenderWindow &window, WOutputViewport &view, Tile &base)
    {
        auto *out = view.output();
        auto *native = out->handle();
        HeadlessPlanes planes(native);
        WBufferUnlockPtr primary, overlay;
        WScopedListener listener;
        listener.init(&native->events.commit, [&](wlr_output_event_commit *event) {
            if (event->state->buffer)
                primary.reset(wlr_buffer_lock(event->state->buffer));
            for (size_t i = 0; i < event->state->layers_len; ++i) {
                const auto &state = event->state->layers[i];
                overlay.reset(state.buffer ? wlr_buffer_lock(state.buffer) : nullptr);
            }
        });
        Tile item(view.input(), Qt::magenta);
        item.setPosition({52, 32});
        WOutputLayer layer(&item);
        layer.setOutputs({&view});
        layer.setForce(true);
        layer.setEnabled(true);
        window.render(&view, true);
        QVERIFY(primary && overlay);
        QVERIFY(view.hardwareLayers().contains(&layer));
        QImage image;
        QCOMPARE(WBufferDumper::dumpBufferToImage(primary.get(), out->renderer(), image),
                 WBufferDumper::DumpResult::Success);
        QCOMPARE(image.pixelColor(60, 40).rgb(), base.fill.rgb());
        QCOMPARE(WBufferDumper::dumpBufferToImage(overlay.get(), out->renderer(), image),
                 WBufferDumper::DumpResult::Success);
        QCOMPARE(image.pixelColor(8, 8).rgb(), item.fill.rgb());
        primary.reset();
        // The backend keeps passing test(), but rejects commit() whenever
        // the active plane is present. Retry must explicitly disable it.
        planes.reject = true;
        item.setX(105);
        const auto seq = native->commit_seq;
        window.render(&view, true);
        QCOMPARE(native->commit_seq, seq);
        QCOMPARE(planes.rejections, 1);
        QVERIFY(!primary);
        QTRY_VERIFY_WITH_TIMEOUT(primary, 2000);
        QCOMPARE(planes.rejections, 1);
        QVERIFY(!overlay);
        QVERIFY(view.hardwareLayers().isEmpty());
        QCOMPARE(WBufferDumper::dumpBufferToImage(primary.get(), out->renderer(), image),
                 WBufferDumper::DumpResult::Success);
        QCOMPARE(image.pixelColor(60, 40).rgb(), base.fill.rgb());
        QCOMPARE(image.pixelColor(120, 40).rgb(), item.fill.rgb());
        planes.reject = false;
        window.render(&view, true);
        QVERIFY(overlay);
        QVERIFY(view.hardwareLayers().contains(&layer));

        // A backend can apply the primary and report a different plane
        // assignment. Its sequence advances, but this is not a complete frame.
        planes.dropOverlay = true;
        item.setX(52);
        const auto beforeDrop = native->commit_seq;
        bool complete = true;
        connect(&window, &WOutputRenderWindow::renderEnd, &layer, [&](const auto &outputs) {
            complete = outputs.contains(out);
        }, Qt::SingleShotConnection);
        window.render(&view, true);
        QCOMPARE(native->commit_seq, beforeDrop + 1);
        QCOMPARE(planes.rejections, 2);
        QVERIFY(!complete);
        primary.reset();
        QTRY_VERIFY_WITH_TIMEOUT(primary, 2000);
        QCOMPARE(planes.rejections, 2);
        QVERIFY(!overlay);
        QVERIFY(view.hardwareLayers().isEmpty());
        QCOMPARE(WBufferDumper::dumpBufferToImage(primary.get(), out->renderer(), image),
                 WBufferDumper::DumpResult::Success);
        QCOMPARE(image.pixelColor(60, 40).rgb(), item.fill.rgb());
        QCOMPARE(image.pixelColor(120, 40).rgb(), base.fill.rgb());
        planes.dropOverlay = false;
        window.render(&view, true);
        QVERIFY(overlay);
        QVERIFY(view.hardwareLayers().contains(&layer));
        item.setX(-50);
        window.render(&view, true);
        QVERIFY(!overlay);
        QVERIFY(view.hardwareLayers().isEmpty());

        // Retire the last plane on an otherwise idle output. The previous
        // frame is still pending: no forced render or base update may be
        // needed to remove the old image on the next backend frame.
        item.setX(52);
        window.render(&view, true);
        QVERIFY(native->frame_pending);
        QVERIFY(overlay);
        const auto last = native->commit_seq;
        primary.reset();
        overlay.reset();
        layer.setEnabled(false);
        item.setVisible(false);
        QVERIFY(view.layers().isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(native->commit_seq != last, 2000);
        QVERIFY(!overlay);
        QVERIFY(view.hardwareLayers().isEmpty());
        QVERIFY(primary);
        QCOMPARE(WBufferDumper::dumpBufferToImage(primary.get(), out->renderer(), image),
                 WBufferDumper::DumpResult::Success);
        QCOMPARE(image.pixelColor(60, 40).rgb(), base.fill.rgb());
    }

    void mirroredSoftwareLayer(WOutputRenderWindow &window, WOutputViewport *views, Tile &base)
    {
        // A capture lock forces the layer into A's final image. B and C
        // sample that image, not a pre-composition snapshot or a separate plane.
        auto *native = views[0].output()->handle();
        wlr_output_lock_attach_render(native, true);
        const auto unlock = qScopeGuard([&] { wlr_output_lock_attach_render(native, false); });
        Tile item(views[0].input(), Qt::magenta);
        WOutputLayer layer(&item);
        layer.setOutputs({&views[0]});
        layer.setForce(true);
        layer.setEnabled(true);
        for (int x : {52, 105, -50}) {
            item.setPosition({qreal(x), 32});
            quint32 seq[3];
            for (int i = 0; i < 3; ++i) {
                auto *out = views[i].output()->handle();
                seq[i] = out->commit_seq;
                out->frame_pending = false;
            }
            window.update();
            window.render();
            QVERIFY(views[0].hardwareLayers().isEmpty());
            for (int i = 0; i < 3; ++i)
                QCOMPARE(views[i].output()->handle()->commit_seq, seq[i] + 1);
            for (int i : {0, 1, 2}) {
                QImage image;
                QCOMPARE(WBufferDumper::dumpBufferToImage(views[i].lastBuffer(), views[i].output()->renderer(), image),
                         WBufferDumper::DumpResult::Success);
                for (int px : {30, 60, 120})
                    QCOMPARE(image.pixelColor(px, 40).rgb(), (px >= x && px < x + 36 ? item : base).fill.rgb());
            }
        }

        // Let both sinks consume the previous frame before A is due. Its
        // new snapshot must wake B, then C, without another scene change.
        item.fill = QColor(255, 0, 255, 128);
        item.setX(52);
        item.update();
        for (int i : {1, 2})
            window.render(&views[i], true);
        const auto last = views[2].output()->handle()->commit_seq;
        window.render(&views[0], true);
        QVERIFY(window.getOutputHelper(&views[1])->contentIsDirty());
        for (int i : {1, 2}) {
            views[i].output()->handle()->frame_pending = false;
            window.render();
            QImage image;
            QCOMPARE(WBufferDumper::dumpBufferToImage(views[i].lastBuffer(), views[i].output()->renderer(), image),
                     WBufferDumper::DumpResult::Success);
            QCOMPARE(image.pixelColor(60, 40).rgb(), QColor(128, 127, 255).rgb());
        }
        QCOMPARE(views[2].output()->handle()->commit_seq, last + 1);
    }

    void followSourcePlane(WOutputRenderWindow &window, WOutputViewport *views,
                           WQuickTextureProxy &proxy, WOutputLayer &layer)
    {
        connect(&views[0], &WOutputViewport::hardwareLayersChanged, &layer, [&, views] {
            if (views[0].hardwareLayers().contains(&layer))
                window.attach(&layer, &views[1], &views[0], &proxy);
            else if (views[1].layers().contains(&layer))
                window.detach(&layer, &views[1]);
        });
    }

    void mirroredPlane(WOutputRenderWindow &window, WOutputViewport *views,
                       WQuickTextureProxy &proxy, Tile &base)
    {
        // A presents on a plane. As in MirrorOutput, B fits A's physical
        // image into its logical viewport and mirrors the plane separately.
        // Force B's layer to software so C sees exactly the composed result.
        auto *target = views[1].output()->handle();
        wlr_output_lock_attach_render(target, true);
        const auto restore = qScopeGuard([&] {
            wlr_output_lock_attach_render(target, false);
            proxy.setScale(1);
            for (int i : {0, 1}) {
                views[i].setDevicePixelRatio(1);
                views[i].setSize(views[i].output()->size());
            }
        });
        views[0].setDevicePixelRatio(1.25);
        views[1].setDevicePixelRatio(1.75);
        for (int i : {0, 1})
            views[i].setSize(QSizeF(views[i].output()->size()) / views[i].devicePixelRatio());
        proxy.setTransformOrigin(QQuickItem::TopLeft);
        proxy.setScale(1 / 1.75);
        Tile item(views[0].input(), Qt::magenta);
        WOutputLayer layer(&item);
        layer.setOutputs({&views[0]});
        layer.setFlags(WOutputLayer::SizeSensitive);
        layer.setForce(true);
        layer.setEnabled(true);
        followSourcePlane(window, views, proxy, layer);
        const auto disable = qScopeGuard([&] { layer.setEnabled(false); });
        for (int x : {52, 108, -52, 52}) {
            item.setPosition({qreal(x), 32});
            for (int i = 0; i < 3; ++i)
                views[i].output()->handle()->frame_pending = false;
            const auto seq = views[2].output()->handle()->commit_seq;
            window.update();
            window.render();
            QCOMPARE(views[0].hardwareLayers().contains(&layer), x >= 0);
            QCOMPARE(views[1].layers().contains(&layer), x >= 0);
            QVERIFY(views[1].hardwareLayers().isEmpty());
            QCOMPARE(views[2].output()->handle()->commit_seq, seq + 1);
            QImage image;
            QCOMPARE(WBufferDumper::dumpBufferToImage(views[2].lastBuffer(), views[2].output()->renderer(), image),
                     WBufferDumper::DumpResult::Success);
            for (int px : {40, 70, 106, 117, 142, 176, 195}) {
                const auto expected = px >= x * 1.25 && px < (x + 36) * 1.25 ? item.fill : base.fill;
                QCOMPARE(image.pixelColor(px, 50).rgb(), expected.rgb());
            }
        }
    }

    void mirroredCursor(WOutputRenderWindow &window, WOutputViewport *views,
                        WQuickTextureProxy &proxy, Tile &base)
    {
        // Only A owns the live pointer. B must use the cursor image projected
        // through the proxy even if B has a cursor callback of its own.
        auto *native = views[0].output()->handle();
        HeadlessPlanes a(native), b(views[1].output()->handle());
        a.cursorOnly = b.cursorOnly = true;
        bool renderedPrimary = false;
        WScopedListener commit;
        commit.init(&native->events.commit, [&](wlr_output_event_commit *event) {
            renderedPrimary = event->state->buffer != nullptr;
        });
        WCursor pointer;
        pointer.handle()->y = 44;
        QPixmap bitmap(24, 20);
        bitmap.fill(Qt::magenta);
        pointer.setCursor(QCursor(bitmap, 4, 4));
        WQuickCursor item(views[0].input());
        const bool vk = item.directLayerRendering();
        item.setCursor(&pointer);
        WOutputLayer layer(&item);
        layer.setOutputs({&views[0]});
        layer.setFlags(WOutputLayer::Cursor);
        layer.setKeepLayer(true);
        layer.setCursorHotSpot(item.hotSpot());
        layer.setEnabled(true);
        followSourcePlane(window, views, proxy, layer);
        const auto disable = qScopeGuard([&] { layer.setEnabled(false); });
        for (int x : {84, 132, 188}) {
            pointer.handle()->x = x;
            if (!vk)
                item.setPosition({qreal(x - 4), 40});
            quint32 seq[3];
            for (int i = 0; i < 3; ++i) {
                auto *out = views[i].output()->handle();
                seq[i] = out->commit_seq;
                out->frame_pending = false;
            }
            if (x == 84)
                window.update();
            else if (vk)
                QVERIFY(window.tryMoveHardwareCursor(views[0].output(), &item));
            // No global update after a direct move. A state-only commit
            // must still notify the mirrors, including a software cursor on B.
            window.render();
            QVERIFY(a.image);
            QVERIFY(!b.image);
            if (vk)
                QCOMPARE(a.installs, 1);
            QCOMPARE(a.position, QPoint(x, 44));
            QCOMPARE(renderedPrimary, x == 84 || !vk);
            for (int i = 0; i < 3; ++i)
                QCOMPARE(views[i].output()->handle()->commit_seq, seq[i] + 1);
            for (int i : {1, 2}) {
                QImage image;
                QCOMPARE(WBufferDumper::dumpBufferToImage(views[i].lastBuffer(), views[i].output()->renderer(), image),
                         WBufferDumper::DumpResult::Success);
                for (int px : {84, 132, 188})
                    QCOMPARE(image.pixelColor(px, 45).rgb(), (px == x ? QColor(Qt::magenta) : base.fill).rgb());
            }
        }

        // A plane can fail after both sinks have already sampled their
        // source. None may commit the incomplete frame, and the retry must
        // migrate the image into A's primary without a second cursor on B.
        a.reject = true;
        bitmap.fill(Qt::red);
        pointer.setCursor(QCursor(bitmap, 4, 4));
        quint32 seq[3];
        for (int i = 0; i < 3; ++i) {
            auto *out = views[i].output()->handle();
            seq[i] = out->commit_seq;
            out->frame_pending = false;
        }
        window.update();
        window.render();
        for (int i = 0; i < 3; ++i)
            QCOMPARE(views[i].output()->handle()->commit_seq, seq[i]);
        QTRY_VERIFY_WITH_TIMEOUT(views[2].output()->handle()->commit_seq != seq[2], 2000);
        QVERIFY(!a.image && !b.image);
        if (vk)
            QCOMPARE(a.rejections, 1);
        QVERIFY(!views[1].layers().contains(&layer));
        for (int i : {0, 1, 2}) {
            QImage image;
            QCOMPARE(WBufferDumper::dumpBufferToImage(views[i].lastBuffer(), views[i].output()->renderer(), image),
                     WBufferDumper::DumpResult::Success);
            QCOMPARE(image.pixelColor(188, 45).rgb(), QColor(Qt::red).rgb());
            QCOMPARE(image.pixelColor(132, 45).rgb(), base.fill.rgb());
        }
    }

    void cursorTransition(WOutputRenderWindow &window, WOutputViewport &view, Tile &base)
    {
        auto *out = view.output();
        auto *native = out->handle();
        HeadlessPlanes plane(native);
        plane.cursorOnly = true;
        WBufferUnlockPtr primary;
        WScopedListener listener;
        listener.init(&native->events.commit, [&](wlr_output_event_commit *event) {
            if (event->state->buffer)
                primary.reset(wlr_buffer_lock(event->state->buffer));
        });
        view.setDevicePixelRatio(1.25);
        view.setSize(QSizeF(out->size()) / 1.25);
        WCursor pointer;
        pointer.handle()->x = 84;
        pointer.handle()->y = 44;
        QPixmap bitmap(24, 20);
        bitmap.fill(Qt::magenta);
        pointer.setCursor(QCursor(bitmap, 4, 4));
        WQuickCursor item(view.input());
        const bool vk = item.directLayerRendering();
        item.setCursor(&pointer);
        if (!vk)
            item.setPosition({80, 40});
        WOutputLayer layer(&item);
        layer.setOutputs({&view});
        layer.setFlags(WOutputLayer::Cursor);
        layer.setKeepLayer(true);
        layer.setCursorHotSpot(item.hotSpot());
        layer.setEnabled(true);
        window.render(&view, true);
        QVERIFY(primary);
        QVERIFY(plane.image);
        QCOMPARE(plane.position, QPoint(105, 55));
        QCOMPARE(plane.hotSpot, QPoint(5, 5));
        QImage image;
        QCOMPARE(WBufferDumper::dumpBufferToImage(plane.image.get(), out->renderer(), image),
                 WBufferDumper::DumpResult::Success);
        QCOMPARE(image.size(), QSize(64, 64));
        QCOMPARE(image.pixelColor(15, 10).rgb(), QColor(Qt::magenta).rgb());
        QCOMPARE(image.pixelColor(32, 28).alpha(), 0);
        QCOMPARE(WBufferDumper::dumpBufferToImage(primary.get(), out->renderer(), image),
                 WBufferDumper::DumpResult::Success);
        QCOMPARE(image.pixelColor(115, 60).rgb(), base.fill.rgb());
        primary.reset();
        if (vk) {
            // The plane carries a full image even at the edge. Do not
            // constrain its top left to zero and shift the hotspot inwards.
            const auto seq = native->commit_seq;
            pointer.handle()->x = pointer.handle()->y = 0;
            QVERIFY(window.tryMoveHardwareCursor(out, &item));
            QCOMPARE(plane.position, QPoint(0, 0));
            native->frame_pending = false;
            window.render();
            QCOMPARE(native->commit_seq, seq + 1);
            QVERIFY(!primary);
            QCOMPARE(plane.position, QPoint(0, 0));
            pointer.handle()->x = 84;
            pointer.handle()->y = 44;
        }
        // A cursor lock can change without a QML update or an attach lock.
        // A state-only request must not disable the plane over a cursorless
        // primary, or reinstall it over an image containing the cursor.
        for (bool locked : {true, false}) {
            wlr_output_lock_software_cursors(native, locked);
            const auto seq = native->commit_seq;
            native->frame_pending = false;
            out->scheduleFrame();
            QVERIFY(!window.getOutputHelper(&view)->contentIsDirty());
            window.render();
            QCOMPARE(native->commit_seq, seq + 1);
            QVERIFY(primary);
            QCOMPARE(bool(plane.image), !locked);
            QCOMPARE(WBufferDumper::dumpBufferToImage(primary.get(), out->renderer(), image),
                     WBufferDumper::DumpResult::Success);
            QCOMPARE(image.pixelColor(115, 60).rgb(), (locked ? QColor(Qt::magenta) : base.fill).rgb());
            primary.reset();
        }
        // Race a state-only request and then a freshly rendered primary
        // against a change of cursor policy in the commit job itself.
        auto *helper = window.getOutputHelper(&view);
        for (bool locked : {true, false}) {
            helper->scheduleCommitJob([native, locked](bool, WOutputHelper::ExtraState) {
                wlr_output_lock_software_cursors(native, locked);
            }, WOutputHelper::BeforeCommitStage);
            const auto last = native->commit_seq;
            native->frame_pending = false;
            out->scheduleFrame();
            if (locked) {
                QVERIFY(!helper->contentIsDirty());
                window.render();
            } else {
                window.render(&view, true);
            }
            QCOMPARE(native->commit_seq, last);
            QVERIFY(!primary);
            QTRY_VERIFY_WITH_TIMEOUT(primary, 2000);
            QCOMPARE(bool(plane.image), !locked);
            QCOMPARE(WBufferDumper::dumpBufferToImage(primary.get(), out->renderer(), image),
                     WBufferDumper::DumpResult::Success);
            QCOMPARE(image.pixelColor(115, 60).rgb(), (locked ? QColor(Qt::magenta) : base.fill).rgb());
            primary.reset();
        }
        // Fail installation after changing the image. Do not commit a
        // cursorless frame, even when Vulkan discovers the failure after submit.
        plane.reject = true;
        bitmap.fill(Qt::cyan);
        pointer.setCursor(QCursor(bitmap, 4, 4));
        const auto seq = native->commit_seq;
        window.render(&view, true);
        QCOMPARE(native->commit_seq, seq);
        QVERIFY(!plane.image);
        QVERIFY(!primary);
        QTRY_VERIFY_WITH_TIMEOUT(primary, 2000);
        QVERIFY(!plane.image);
        QVERIFY(!view.hardwareLayers().contains(&layer));
        QCOMPARE(WBufferDumper::dumpBufferToImage(primary.get(), out->renderer(), image),
                 WBufferDumper::DumpResult::Success);
        QCOMPARE(image.pixelColor(115, 60).rgb(), QColor(Qt::cyan).rgb());
        QCOMPARE(image.pixelColor(132, 60).rgb(), base.fill.rgb());
        primary.reset();
        if (vk) {
            // A detached Vulkan cursor no longer dirties QML on motion.
            // After a plane failure a frame request alone has to repaint it.
            pointer.handle()->x = 164;
            QVERIFY(!window.tryMoveHardwareCursor(out, &item));
            native->frame_pending = false;
            out->scheduleFrame();
            window.render();
            QVERIFY(primary);
            QVERIFY(!plane.image);
            QCOMPARE(WBufferDumper::dumpBufferToImage(primary.get(), out->renderer(), image),
                     WBufferDumper::DumpResult::Success);
            QCOMPARE(image.pixelColor(115, 60).rgb(), base.fill.rgb());
            QCOMPARE(image.pixelColor(215, 60).rgb(), QColor(Qt::cyan).rgb());
            primary.reset();
            pointer.handle()->x = 84;
        }
        plane.reject = false;
        bitmap.fill(Qt::red);
        pointer.setCursor(QCursor(bitmap, 8, 4));
        layer.setCursorHotSpot(item.hotSpot());
        if (!vk)
            item.setX(76);
        window.render(&view, true);
        QVERIFY(plane.image);
        QCOMPARE(plane.hotSpot, QPoint(10, 5));
        QCOMPARE(plane.position, QPoint(105, 55));
        QCOMPARE(WBufferDumper::dumpBufferToImage(plane.image.get(), out->renderer(), image),
                 WBufferDumper::DumpResult::Success);
        QCOMPARE(image.pixelColor(15, 10).rgb(), QColor(Qt::red).rgb());
        QVERIFY(primary);
        QCOMPARE(WBufferDumper::dumpBufferToImage(primary.get(), out->renderer(), image),
                 WBufferDumper::DumpResult::Success);
        QCOMPARE(image.pixelColor(115, 60).rgb(), base.fill.rgb());
        // The scanout allocation remains 64x64. Its visible content must
        // follow the DPR even if the item and cursor image never changed.
        for (qreal scale : {1.5, 1.75, 2.0, 1.25}) {
            view.setDevicePixelRatio(scale);
            view.setSize(QSizeF(out->size()) / scale);
            window.render(&view, true);
            QVERIFY(plane.image);
            QCOMPARE(plane.position, (QPointF(84, 44) * scale).toPoint());
            QCOMPARE(plane.hotSpot, (QPointF(8, 4) * scale).toPoint());
            QCOMPARE(WBufferDumper::dumpBufferToImage(plane.image.get(), out->renderer(), image),
                     WBufferDumper::DumpResult::Success);
            QCOMPARE(image.size(), QSize(64, 64));
            const int right = qRound(24 * scale);
            const int bottom = qRound(20 * scale);
            QCOMPARE(image.pixelColor(right - 1, bottom - 1).rgb(), QColor(Qt::red).rgb());
            QCOMPARE(image.pixelColor(right, bottom - 1).alpha(), 0);
            QCOMPARE(image.pixelColor(right - 1, bottom).alpha(), 0);
        }
        // Detach during a state-only frame. No buffer is being painted, but
        // the old plane assignment still belongs to this transaction.
        primary.reset();
        helper->scheduleCommitJob([&layer](bool, WOutputHelper::ExtraState) {
            layer.setEnabled(false);
        }, WOutputHelper::BeforeCommitStage);
        const auto beforeDetach = native->commit_seq;
        native->frame_pending = false;
        out->scheduleFrame();
        QVERIFY(!helper->contentIsDirty());
        window.render();
        QCOMPARE(native->commit_seq, beforeDetach);
        QVERIFY(!primary);
        QVERIFY(!plane.image);
        QTRY_VERIFY_WITH_TIMEOUT(primary, 2000);
        QCOMPARE(view.lastBuffer(), primary.get());
        // A layer can be registered before the viewport has an output, and
        // it may outlive that viewport. Never keep the dead registration.
        auto lateView = std::make_unique<WOutputViewport>(window.contentItem());
        layer.setOutputs({lateView.get()});
        layer.setEnabled(true);
        lateView.reset();
        QVERIFY(layer.outputs().isEmpty());
        QVERIFY(layer.inOutputsByHardware().isEmpty());
        // No padded proxy is needed for an exact-size GLES cursor. It must
        // still be removed from the backend when the layer goes away.
        bitmap = QPixmap(32, 32);
        bitmap.fill(Qt::yellow);
        pointer.setCursor(QCursor(bitmap, 8, 4));
        view.setDevicePixelRatio(2);
        view.setSize(QSizeF(out->size()) / 2);
        layer.setOutputs({&view});
        window.render(&view, true);
        QVERIFY(plane.image);
        QCOMPARE(WBufferDumper::dumpBufferToImage(plane.image.get(), out->renderer(), image),
                 WBufferDumper::DumpResult::Success);
        QCOMPARE(image.size(), QSize(64, 64));
        QCOMPARE(image.pixelColor(63, 63).rgb(), QColor(Qt::yellow).rgb());
        layer.setEnabled(false);
        QVERIFY(!plane.image);
        layer.setEnabled(true);
        window.render(&view, true);
        QVERIFY(plane.image);
        QVERIFY(layer.inOutputsByHardware().contains(&view));
        view.setOutput(nullptr);
        QVERIFY(!plane.image);
        QVERIFY(layer.inOutputsByHardware().isEmpty());
        view.setOutput(out);
        window.render(&view, true);
        QVERIFY(plane.image);
        QVERIFY(layer.inOutputsByHardware().contains(&view));
        item.setVisible(false);
        window.render(&view, true);
        QVERIFY(!plane.image);
        QVERIFY(view.hardwareLayers().isEmpty());
        item.setVisible(true);
        window.render(&view, true);
        QVERIFY(plane.image);
        QVERIFY(view.hardwareLayers().contains(&layer));
    }

    void failedChain(WOutputRenderWindow &window, const QList<WOutput *> &outputs)
    {
        // A -> B -> C and an unrelated D share one GPU submission. Reject
        // either A's upload/commit/verification, B's acquire, or the shared frame.
        const auto failure = qgetenv("WAYLIB_DAMAGE_FAIL");
        const bool sharedFailure = failure.startsWith("begin") || failure.startsWith("submit");
        const QSize size(451, 303);
        QQuickItem scenes[4];
        WOutputViewport views[4];
        WQuickTextureProxy proxies[2];
        Tile producer(&scenes[0], Qt::red), independent(&scenes[3], Qt::green);
        producer.setSize(size);
        independent.setSize(size);
        wlr_output_state state;
        wlr_output_state_init(&state);
        const auto freeState = qScopeGuard([&] { wlr_output_state_finish(&state); });
        wlr_output_state_set_enabled(&state, true);
        wlr_output_state_set_custom_mode(&state, size.width(), size.height(), 60000);
        for (int i = 0; i < 4; ++i) {
            auto *out = outputs.at(i);
            QVERIFY(wlr_output_commit_state(out->handle(), &state));
            scenes[i].setParentItem(window.contentItem());
            scenes[i].setSize(size);
            views[i].setParentItem(window.contentItem());
            views[i].setInput(&scenes[i]);
            views[i].setSize(size);
            if (i == 1 || i == 2) {
                proxies[i - 1].setParentItem(&scenes[i]);
                proxies[i - 1].setSourceItem(&views[i - 1]);
                proxies[i - 1].setSize(size);
                views[i].setDepends({&views[i - 1]});
            }
            views[i].setOutput(out);
        }
        const auto renderAll = [&] {
            for (auto *out : outputs)
                out->handle()->frame_pending = false;
            window.update();
            window.render();
        };
        renderAll();
        QCOMPARE(verified, 4);
        QCOMPARE(injected, 0);
        const bool shadow = failure.startsWith("gles-import:");
        std::unique_ptr<Tile> overlay;
        std::unique_ptr<WOutputLayer> layer;
        if (shadow) {
            wlr_output_lock_attach_render(outputs.first()->handle(), true);
            overlay = std::make_unique<Tile>(&scenes[0], Qt::magenta);
            overlay->setPosition({90, 32});
            layer = std::make_unique<WOutputLayer>(overlay.get());
            layer->setOutputs({&views[0]});
            layer->setForce(true);
            layer->setEnabled(true);
        }
        const auto unlock = qScopeGuard([&] {
            if (shadow)
                wlr_output_lock_attach_render(outputs.first()->handle(), false);
        });
        quint32 seq[4];
        for (int i = 0; i < 4; ++i)
            seq[i] = outputs.at(i)->handle()->commit_seq;
        producer.fill = Qt::cyan;
        if (failure.startsWith("upload"))
            producer.setWidth(size.width() - 1);
        producer.update();
        independent.fill = Qt::yellow;
        independent.update();
        renderAll();
        QCOMPARE(injected, 1);
        // A failed mirror import leaves the completed shadow fit for
        // scanout. A missing shadow input invalidates the whole composition.
        const bool producerReady = failure.startsWith("acquire") || failure == "gles-import:7";
        QCOMPARE(outputs.at(0)->handle()->commit_seq, seq[0] + producerReady);
        QCOMPARE(outputs.at(1)->handle()->commit_seq, seq[1]);
        QCOMPARE(outputs.at(2)->handle()->commit_seq, seq[2]);
        QCOMPARE(outputs.at(3)->handle()->commit_seq, seq[3] + !sharedFailure);
        // No application update: the failed frame must schedule its own retry.
        QTRY_VERIFY_WITH_TIMEOUT(outputs.at(2)->handle()->commit_seq != seq[2], 2000);
        for (int i = 0; i < 4; ++i) {
            QVERIFY(outputs.at(i)->handle()->commit_seq != seq[i]);
            QImage image;
            QCOMPARE(WBufferDumper::dumpBufferToImage(views[i].lastBuffer(), outputs.at(i)->renderer(), image),
                     WBufferDumper::DumpResult::Success);
            QCOMPARE(image.pixelColor(60, 40).rgb(), (i == 3 ? independent : producer).fill.rgb());
            if (shadow && i < 3)
                QCOMPARE(image.pixelColor(100, 40).rgb(), overlay->fill.rgb());
        }
        if (sharedFailure) {
            // Revoke the scene immediately before or after A commits. An
            // accepted sequence is final, but no cache can expose that image.
            const bool after = failure.startsWith("begin");
            auto *helper = window.getOutputHelper(&views[0]);
            helper->scheduleCommitJob([&window, after](bool ok, WOutputHelper::ExtraState) {
                QVERIFY(ok);
                if (after)
                    window.invalidateOutputContents();
                else
                    window.setRenderEnabled(false);
            }, after ? WOutputHelper::AfterCommitStage : WOutputHelper::BeforeCommitStage);
            for (int i = 0; i < 4; ++i)
                seq[i] = outputs.at(i)->handle()->commit_seq;
            if (after) {
                producer.fill = Qt::magenta;
                producer.update();
            }
            renderAll();
            for (int i = 0; i < 4; ++i) {
                QCOMPARE(outputs.at(i)->handle()->commit_seq, seq[i] + (after && i == 0));
                QVERIFY(!views[i].lastBuffer());
            }
            if (!after) {
                producer.fill = Qt::magenta;
                producer.update();
                window.setRenderEnabled(true);
            }
            QTRY_VERIFY_WITH_TIMEOUT(outputs.at(2)->handle()->commit_seq != seq[2], 2000);
            QImage image;
            QCOMPARE(WBufferDumper::dumpBufferToImage(views[2].lastBuffer(), outputs.at(2)->renderer(), image),
                     WBufferDumper::DumpResult::Success);
            QCOMPARE(image.pixelColor(60, 40).rgb(), producer.fill.rgb());

            // The same rule applies before submission, without a damage
            // candidate, even when render() wasn't asked to commit.
            views[3].setColorLoadPolicy(WGlobal::ColorLoadPolicy::Clear);
            const auto last = outputs.at(3)->handle()->commit_seq;
            connect(&window, &QQuickWindow::afterRendering, &window,
                    &WOutputRenderWindow::invalidateOutputContents, Qt::SingleShotConnection);
            window.render(&views[3], false);
            QCOMPARE(outputs.at(3)->handle()->commit_seq, last);
            QVERIFY(!views[3].lastBuffer());
            QVERIFY(window.frameRenderingFailed());
            QTRY_VERIFY_WITH_TIMEOUT(outputs.at(3)->handle()->commit_seq != last, 2000);
            QCOMPARE(WBufferDumper::dumpBufferToImage(views[3].lastBuffer(), outputs.at(3)->renderer(), image),
                     WBufferDumper::DumpResult::Success);
            QCOMPARE(image.pixelColor(60, 40).rgb(), independent.fill.rgb());
        }
        if (failure.startsWith("release")) {
            mirroredSoftwareLayer(window, views, producer);
            if (!qEnvironmentVariableIsSet("WAYLIB_NO_HARDWARE_LAYERS"))
                mirroredPlane(window, views, proxies[0], producer);
            mirroredCursor(window, views, proxies[0], producer);
            layerTransition(window, views[3], independent, false);
            layerTransition(window, views[3], independent, true);
            if (!qEnvironmentVariableIsSet("WAYLIB_NO_HARDWARE_LAYERS"))
                latePlaneRejection(window, views[3], independent);
            cursorTransition(window, views[3], independent);
        }
        if (failure.startsWith("verify")) {
            // Replace a complete source after recording its draws but before
            // QRhi has consumed the corresponding buffer barriers.
            auto &view = views[3];
            auto *out = view.output();
            independent.setWidth(size.width() - 3);
            connect(&window, &QQuickWindow::afterRendering, &view, [&] {
                view.setInput(&scenes[0]);
            }, Qt::SingleShotConnection);
            const auto last = out->handle()->commit_seq;
            window.render(&view, true);
            QCOMPARE(out->handle()->commit_seq, last);
            QVERIFY(!view.lastBuffer());
            QTRY_VERIFY_WITH_TIMEOUT(out->handle()->commit_seq != last, 2000);
            QImage image;
            QCOMPARE(WBufferDumper::dumpBufferToImage(view.lastBuffer(), out->renderer(), image),
                     WBufferDumper::DumpResult::Success);
            QCOMPARE(image.pixelColor(60, 40).rgb(), producer.fill.rgb());

            // Destroying an input has the same meaning as resetting it to
            // the window root. The new frame must not use the freed source.
            auto temporary = std::make_unique<Tile>(window.contentItem(), Qt::red);
            temporary->setSize(size);
            view.setInput(temporary.get());
            connect(&window, &QQuickWindow::afterRendering, &view, [&] {
                temporary.reset();
            }, Qt::SingleShotConnection);
            const auto beforeReset = out->handle()->commit_seq;
            window.render(&view, true);
            QVERIFY(!view.input());
            QCOMPARE(out->handle()->commit_seq, beforeReset);
            QVERIFY(!view.lastBuffer());
            QTRY_VERIFY_WITH_TIMEOUT(out->handle()->commit_seq != beforeReset, 2000);
            QCOMPARE(WBufferDumper::dumpBufferToImage(view.lastBuffer(), out->renderer(), image),
                     WBufferDumper::DumpResult::Success);
            QCOMPARE(image.pixelColor(60, 40).rgb(), independent.fill.rgb());
        }
        if (failure.startsWith("commit") || failure.startsWith("acquire") || failure.startsWith("prepare")) {
            // The four renderers have recorded their passes. Unplug either
            // the committing producer or its next consumer *inside* the job.
            // Do not consume the invalid chain; D must still commit.
            const int removed = failure.startsWith("acquire") ? 1 : 0;
            const bool fromConsumer = failure.startsWith("prepare");
            auto *native = outputs.at(removed)->handle();
            auto *helper = window.getOutputHelper(&views[fromConsumer ? 1 : 0]);
            helper->scheduleCommitJob([native](bool, WOutputHelper::ExtraState) {
                wlr_output_destroy(native);
            }, WOutputHelper::BeforeCommitStage);
            for (int i = 0; i < 4; ++i)
                seq[i] = outputs.at(i)->handle()->commit_seq;
            producer.fill = Qt::magenta;
            producer.update();
            independent.fill = Qt::red;
            independent.update();
            renderAll();
            QVERIFY(!views[removed].output());
            QVERIFY(!views[removed].lastBuffer());
            if (fromConsumer) {
                QCOMPARE(views[1].output()->handle()->commit_seq, seq[1]);
                QVERIFY(!views[1].lastBuffer());
            }
            QCOMPARE(views[2].output()->handle()->commit_seq, seq[2]);
            QCOMPARE(views[3].output()->handle()->commit_seq, seq[3] + 1);
        }
        QCOMPARE(mismatches, 0);
    }

    void compareTextAndLayers(WOutputRenderWindow &window, WOutputViewport &viewport, WOutput *output)
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
#ifndef Q_MOC_RUN
        component.setData(R"(
            import QtQuick
            Item {
                property int step: 0
                Text {
                    x: 22 + step / 4; y: 75
                    text: "Text " + step
                    color: "white"; font.pixelSize: 14
                }
                Rectangle {
                    x: 68; y: 76; width: 1; height: 16
                    color: "red"; visible: step % 2 == 0
                }
                Rectangle {
                    id: tile
                    x: 34; y: 28; width: 52; height: 32; radius: 5
                    border.width: 2; border.color: step % 3 ? "yellow" : "cyan"
                    color: "transparent"
                }
                ShaderEffectSource {
                    x: 90; y: 48; width: 58; height: 33
                    sourceItem: tile; live: true; visible: step >= 8
                }
            }
        )", QUrl());
#endif
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> object(component.create());
        auto *scene = qobject_cast<QQuickItem *>(object.get());
        QVERIFY(scene);
        scene->setParentItem(window.contentItem());
        const int start = verified;
        const int initialPartial = partial;
        for (int step = 0; step < 24; ++step) {
            scene->setProperty("step", step);
            output->handle()->frame_pending = false;
            window.render(&viewport, true);
            QCOMPARE(mismatches, 0);
        }
        QCOMPARE(verified - start, 24);
        QVERIFY(partial > initialPartial);
    }

    void compareOpaqueRectangleOccluder(WOutputRenderWindow &window, WOutputViewport &viewport,
                                       WOutput *output)
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
#ifndef Q_MOC_RUN
        component.setData(R"(
            import QtQuick
            Item {
                id: root
                property int step: 0
                Rectangle { anchors.fill: parent; color: "#182030" }
                Rectangle {
                    id: hiddenLower
                    x: 58; y: 74; width: 24; height: 20
                    color: root.step % 2 ? "#d04030" : "#30c060"
                }
                Rectangle {
                    x: 42; y: 56; width: 150; height: 96
                    color: "#336699"
                    z: 2
                }
            }
        )", QUrl());
#endif
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> object(component.create());
        auto *scene = qobject_cast<QQuickItem *>(object.get());
        QVERIFY(scene);
        scene->setParentItem(window.contentItem());
        const int startVerified = verified;
        const int startOccluded = occluded;
        for (int step = 0; step < 8; ++step) {
            scene->setProperty("step", step);
            output->handle()->frame_pending = false;
            window.render(&viewport, true);
            QCOMPARE(mismatches, 0);
        }
        QCOMPARE(verified - startVerified, 8);
        QVERIFY(occluded > startOccluded);
    }

    void compareOpaqueTextureOccluder(WOutputRenderWindow &window, WOutputViewport &viewport,
                                      WOutput *output)
    {
        QQuickItem scene(window.contentItem());
        scene.setSize({451, 303});
        Tile hidden(&scene, QColor(200, 60, 40));
        hidden.setPosition({100, 80});
        hidden.setSize({60, 40});
        hidden.setZ(1);
        TextureOccluder cover(&scene, QColor(40, 120, 180));
        cover.setPosition({55, 52});
        cover.setSize({150, 96});
        cover.setZ(2);
        const int startVerified = verified;
        const int startOccluded = occluded;
        const int startPartial = partial;
        for (int step = 0; step < 12; ++step) {
            hidden.fill = step % 2 ? QColor(200, 60, 40) : QColor(40, 200, 90);
            hidden.update();
            output->handle()->frame_pending = false;
            window.render(&viewport, true);
            QCOMPARE(mismatches, 0);
        }
        QCOMPARE(verified - startVerified, 12);
        QVERIFY(partial > startPartial);
        QVERIFY(occluded - startOccluded >= 8);
        // An alpha texture with blending must not be treated as an occluder.
        const int occludedBeforeAlpha = occluded;
        cover.setColor(QColor(40, 120, 180, 128), true);
        hidden.fill = QColor(220, 180, 30);
        hidden.update();
        output->handle()->frame_pending = false;
        window.render(&viewport, true);
        QCOMPARE(mismatches, 0);
        QCOMPARE(occluded, occludedBeforeAlpha);
    }

    void compareDepthStencilToggle(WOutputRenderWindow &window, WOutputViewport &viewport,
                                   WOutput *output)
    {
        QQuickItem scene(window.contentItem());
        scene.setSize({200, 160});
        Tile base(&scene, Qt::red);
        base.setPosition({10, 10});
        base.setSize({180, 140});
        output->handle()->frame_pending = false;
        window.render(&viewport, true);
        QCOMPARE(mismatches, 0);

        QQuickItem clip(&scene);
        clip.setPosition({40, 30});
        clip.setSize({80, 60});
        clip.setClip(true);
        Tile inside(&clip, Qt::green);
        inside.setPosition({-20, -20});
        inside.setSize({120, 100});
        output->handle()->frame_pending = false;
        window.render(&viewport, true);
        QCOMPARE(mismatches, 0);

        clip.setClip(false);
        output->handle()->frame_pending = false;
        window.render(&viewport, true);
        QCOMPARE(mismatches, 0);

        inside.setVisible(false);
        clip.setZ(3);
        output->handle()->frame_pending = false;
        window.render(&viewport, true);
        QCOMPARE(mismatches, 0);
    }

    void compareCurveAndDerivedMaterial(WOutputRenderWindow &window, WOutputViewport &viewport,
                                        WOutput *output)
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
#ifndef Q_MOC_RUN
        component.setData(R"(
            import QtQuick
            import QtQuick.Shapes
            Item {
                id: root
                property int step: 0
                Rectangle { anchors.fill: parent; color: "#202838" }
                Item {
                    id: curveSource
                    x: 25; y: 30; width: 90; height: 64
                    layer.enabled: true
                    Rectangle {
                        anchors.fill: parent
                        color: "#e8a33d"
                        Rectangle {
                            x: root.step % 20; y: 24; width: 6; height: 6
                            color: "white"
                        }
                    }
                }
                Shape {
                    x: 25; y: 30; width: 90; height: 64
                    preferredRendererType: Shape.CurveRenderer
                    ShapePath {
                        strokeWidth: 0
                        fillItem: curveSource
                        PathRectangle { x: 2; y: 2; width: 86; height: 60; radius: 12 }
                    }
                }
                Shape {
                    x: 125; y: 130; width: 80; height: 60
                    preferredRendererType: Shape.CurveRenderer
                    ShapePath {
                        fillColor: "transparent"
                        strokeColor: root.step % 2 ? "#ffd166" : "#6cd4ff"
                        strokeWidth: 4
                        PathRectangle { x: 4; y: 4; width: 72; height: 52; radius: 10 }
                    }
                }
                Rectangle {
                    x: 150 + (root.step % 7); y: 20; width: 12; height: 10
                    color: "lime"
                }
            }
        )", QUrl());
#endif
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> object(component.create());
        auto *scene = qobject_cast<QQuickItem *>(object.get());
        QVERIFY(scene);
        scene->setParentItem(window.contentItem());
        DerivedTile derived(window.contentItem(), QColor(180, 70, 45));
        derived.setPosition({230, 90});
        const int startVerified = verified;
        const int startPartial = partial;
        const int startUnbounded = unboundedGeometry;
        for (int step = 0; step < 12; ++step) {
            scene->setProperty("step", step);
            derived.setFill(step % 2 ? QColor(180, 70, 45) : QColor(40, 150, 80));
            derived.setPosition(QPointF(230, 90 + (step % 4) * 2));
            output->handle()->frame_pending = false;
            window.render(&viewport, true);
            QCOMPARE(mismatches, 0);
        }
        QCOMPARE(verified - startVerified, 12);
        QVERIFY(partial > startPartial);
        QCOMPARE(unboundedGeometry, startUnbounded);
    }

    void compareAnisotropicCurveStroke(WOutputRenderWindow &window, WOutputViewport &viewport,
                                       WOutput *output)
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
#ifndef Q_MOC_RUN
        component.setData(R"(
            import QtQuick
            import QtQuick.Shapes
            Item {
                id: root
                property int step: 0
                Rectangle { anchors.fill: parent; color: "#172030" }
                Item {
                    x: 90; y: 66
                    transform: Scale { xScale: 2.35; yScale: 0.55 }
                    Shape {
                        width: 96; height: 72
                        preferredRendererType: Shape.CurveRenderer
                        ShapePath {
                            fillColor: "transparent"
                            strokeColor: root.step % 2 ? "#ffd166" : "#6cd4ff"
                            strokeWidth: 9 + (root.step % 3) * 3
                            joinStyle: ShapePath.MiterJoin
                            miterLimit: 6
                            PathPolyline {
                                path: [ Qt.point(8, 60), Qt.point(48, 8), Qt.point(88, 64) ]
                            }
                        }
                    }
                }
                Text {
                    x: 245; y: 84
                    text: "Ag"
                    font.pixelSize: 37
                    renderType: Text.CurveRendering
                    color: root.step % 2 ? "#ffffff" : "#f4a261"
                    style: Text.Outline
                    styleColor: "#54c6eb"
                }
            }
        )", QUrl());
#endif
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> object(component.create());
        auto *scene = qobject_cast<QQuickItem *>(object.get());
        QVERIFY(scene);
        scene->setParentItem(window.contentItem());
        const int startVerified = verified;
        const int startPartial = partial;
        const int startUnbounded = unboundedGeometry;
        for (int step = 0; step < 8; ++step) {
            scene->setProperty("step", step);
            output->handle()->frame_pending = false;
            window.render(&viewport, true);
            QCOMPARE(mismatches, 0);
        }
        QCOMPARE(verified - startVerified, 8);
        QVERIFY(partial > startPartial);
        QCOMPARE(unboundedGeometry, startUnbounded);
    }

    void compareExpandingCurveStroke(WOutputRenderWindow &window, WOutputViewport &viewport,
                                     WOutput *output)
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
#ifndef Q_MOC_RUN
        component.setData(R"(
            import QtQuick
            import QtQuick.Shapes
            Item {
                id: root
                property int step: 0
                Rectangle { anchors.fill: parent; color: "#1c2433" }
                Shape {
                    x: 62; y: 58; width: 132; height: 98
                    preferredRendererType: Shape.CurveRenderer
                    ShapePath {
                        fillColor: "transparent"
                        strokeColor: root.step % 2 ? "#ffd166" : "#6cd4ff"
                        strokeWidth: 10 + (root.step % 3) * 4
                        cosmeticStroke: true
                        joinStyle: ShapePath.MiterJoin
                        miterLimit: 4
                        PathPolyline {
                            path: [ Qt.point(12, 82), Qt.point(62, 10), Qt.point(118, 86) ]
                        }
                    }
                }
            }
        )", QUrl());
#endif
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> object(component.create());
        auto *scene = qobject_cast<QQuickItem *>(object.get());
        QVERIFY(scene);
        scene->setParentItem(window.contentItem());
        const int startVerified = verified;
        const int startPartial = partial;
        const int startUnbounded = unboundedGeometry;
        for (int step = 0; step < 8; ++step) {
            scene->setProperty("step", step);
            output->handle()->frame_pending = false;
            window.render(&viewport, true);
            QCOMPARE(mismatches, 0);
        }
        QCOMPARE(verified - startVerified, 8);
        QVERIFY(partial > startPartial);
        QCOMPARE(unboundedGeometry, startUnbounded);
    }

    void compareEffects(WOutputRenderWindow &window, WOutputViewport &viewport, WOutput *output)
    {
        // A render node cannot be replayed from a prepared batch. Drive a
        // deterministic sequence twice instead, with independent full clears
        // on the first run. Include transparent overlays above both blitters.
        qmlRegisterType<WRenderBufferBlitter>("DamageTest", 1, 0, "Blitter");
        QQmlEngine engine;
        QQmlComponent component(&engine);
#ifndef Q_MOC_RUN
        component.setData(R"(
            import QtQuick
            import QtQuick.Effects
            import DamageTest
            Item {
                property int step: 0
                property real angle: 0
                Rectangle { anchors.fill: parent; color: "#273349" }
                Rectangle { x: 22; y: 26; width: 51; height: 38; color: "#fa4622" }
                Rectangle { x: 26 + step; y: 16; width: 1; height: 56; color: "white" }
                Blitter {
                    id: a
                    boundedContent: true
                    x: 17.25 + parent.step * 0.5; y: 12.75; width: 58; height: 48
                    MultiEffect {
                        anchors.fill: parent
                        autoPaddingEnabled: false
                        source: a.content
                        blurEnabled: true
                        blurMax: 8
                        blur: 0.5 + (a.parent.step % 4) / 8
                        saturation: -1
                    }
                }
                Blitter {
                    id: b
                    boundedContent: true
                    x: 48; y: 39; width: 40; height: 39
                    MultiEffect {
                        anchors.fill: parent
                        autoPaddingEnabled: false
                        source: b.content
                        brightness: 0.25
                    }
                }
                Rectangle { x: 43 + step; y: 24; width: 19; height: 27; color: "#602878df" }
                Rectangle {
                    objectName: "foreground"
                    visible: false
                    x: 31; y: 29; width: 6; height: 8; color: "lime"
                }
                Repeater {
                    model: parent.step === 17 ? 257 : 0
                    Item {
                        id: mask
                        required property int index
                        x: index === 256 ? 126 : 106
                        y: index > 0 && index < 256 ? 46 : 15
                        width: 10; height: 10; rotation: 45; clip: true
                        Rectangle {
                            anchors.centerIn: parent
                            width: 80; height: 80
                            color: mask.index === 256 ? "yellow" : "blue"
                        }
                    }
                }
                Item {
                    id: outerClip
                    visible: parent.step === 12 || parent.step === 15
                    readonly property bool nested: parent.step === 15
                    x: 106; y: 36; width: 28; height: 28
                    clip: true; rotation: 45
                    Item {
                        anchors.fill: parent
                        rotation: -45
                        Blitter {
                            id: clipped
                            boundedContent: true
                            anchors.fill: parent
                            MultiEffect {
                                anchors.fill: parent
                                autoPaddingEnabled: false
                                source: clipped.content
                                brightness: 1
                            }
                            Item {
                                visible: outerClip.nested
                                anchors.centerIn: parent
                                width: 18; height: 18; clip: true; rotation: 45
                                Rectangle { anchors.fill: parent; color: "blue" }
                            }
                        }
                        Rectangle {
                            x: 14; width: 14; height: 28; color: "#ff00ff"
                            opacity: outerClip.nested ? 0.5 : 1
                        }
                    }
                }
                Blitter {
                    visible: parent.step === 13 || parent.step === 16
                    x: 106; y: 36; width: 28; height: 28
                    boundedContent: true
                    Item {
                        anchors.centerIn: parent
                        width: 18; height: 18; clip: true; rotation: 45
                        Rectangle {
                            anchors.centerIn: parent
                            width: 28; height: 28; rotation: -45; color: "#00ffff"
                        }
                    }
                }
                Item {
                    visible: parent.step === 16
                    x: 127; y: 45; width: 10; height: 10; clip: true; rotation: 45
                    Rectangle {
                        anchors.centerIn: parent
                        width: 44; height: 44; color: "yellow"; opacity: 0.5
                    }
                }
                Item {
                    visible: parent.step === 14
                    x: parent.width - 24; y: 58; width: 40; height: 40
                    Rectangle { width: 10; height: 40; color: "red" }
                    Rectangle { x: 10; width: 10; height: 40; color: "lime" }
                    Blitter {
                        id: edge
                        boundedContent: true
                        anchors.fill: parent
                        rotation: parent.parent.angle
                        MultiEffect {
                            anchors.fill: parent
                            autoPaddingEnabled: false
                            source: edge.content
                            saturation: -1
                        }
                    }
                }
                Item {
                    visible: parent.step === 18
                    width: 2560; height: 50
                    Rectangle { anchors.fill: parent; color: "red" }
                    Blitter {
                        id: wide
                        boundedContent: true
                        anchors.fill: parent
                        MultiEffect {
                            anchors.fill: parent
                            autoPaddingEnabled: false
                            source: wide.content
                            saturation: -1
                        }
                    }
                }
            }
        )", QUrl());
#endif
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *scene = qobject_cast<QQuickItem *>(root.get());
        QVERIFY(scene);
        scene->setParentItem(window.contentItem());
        for (qreal scale : {1.0, 1.25, 1.5, 1.75, 2.0, 3.0}) {
            viewport.setDevicePixelRatio(scale);
            viewport.setSize(QSizeF(451, 303) / scale);
            scene->setSize(viewport.size());
            QList<QImage> full;
            const auto start = partialEffects;
            for (int pass = 0; pass < 2; ++pass) {
                for (int i = -3; i < 12; ++i) {
                    scene->setProperty("step", qMax(0, i));
                    if (!pass)
                        window.invalidateOutputContents();
                    output->handle()->frame_pending = false;
                    const auto sequence = output->handle()->commit_seq;
                    const int before = injected;
                    window.render(&viewport, true);
                    if (injected != before) {
                        QVERIFY(pass);
                        QVERIFY(i >= 0);
                        QCOMPARE(output->handle()->commit_seq, sequence);
                        QTRY_VERIFY_WITH_TIMEOUT(output->handle()->commit_seq != sequence, 2000);
                    } else {
                        QCOMPARE(output->handle()->commit_seq, sequence + 1);
                    }
                    if (i < 0)
                        continue;
                    QImage image;
                    QCOMPARE(WBufferDumper::dumpBufferToImage(viewport.lastBuffer(), output->renderer(), image),
                             WBufferDumper::DumpResult::Success);
                    if (pass) {
                        QCOMPARE(image, full.at(i));
                    } else {
                        const auto gray = image.pixelColor(qRound(33 * scale), qRound(34 * scale));
                        QVERIFY2(gray.red() > 10 && gray.red() == gray.blue(), qPrintable(gray.name()));
                        full.append(image);
                    }
                }
            }
            QVERIFY(partialEffects > start);
            // Opaque foreground geometry must not enter the backdrop before
            // the blur. Only pixels inside the foreground itself can change.
            auto *foreground = scene->findChild<QQuickItem *>("foreground");
            QVERIFY(foreground);
            foreground->setVisible(true);
            output->handle()->frame_pending = false;
            window.render(&viewport, true);
            QImage covered;
            QCOMPARE(WBufferDumper::dumpBufferToImage(viewport.lastBuffer(), output->renderer(), covered),
                     WBufferDumper::DumpResult::Success);
            QCOMPARE(covered.pixelColor(qRound(34 * scale), qRound(33 * scale)).rgb(), QColor(Qt::green).rgb());
            for (int y = 25; y <= 41; ++y) {
                for (int x : {28, 29, 38, 39}) {
                    const QPoint p(qRound(x * scale), qRound(y * scale));
                    QCOMPARE(covered.pixel(p), full.last().pixel(p));
                }
            }
            foreground->setVisible(false);
            // The inline effect and the following batch share a rotated
            // ancestor, but the intervening pass break clears stencil.
            // Explicit Clear bypasses damage tracking. The inline renderer
            // still has to abort a failed canvas and let the output retry it.
            const bool untracked = qEnvironmentVariableIsSet("WAYLIB_TEST_CLEAR_CLIPS");
            if (untracked)
                viewport.setColorLoadPolicy(WGlobal::ColorLoadPolicy::Clear);
            const int beforeClips = partial;
            for (int step : {12, 12, 12, 13, 13, 12, 17, 16, 16, 15, 15, 12}) {
                scene->setProperty("step", step);
                output->handle()->frame_pending = false;
                const auto sequence = output->handle()->commit_seq;
                const int before = injected;
                window.render(&viewport, true);
                if (before != injected) {
                    QCOMPARE(output->handle()->commit_seq, sequence);
                    QTRY_VERIFY_WITH_TIMEOUT(output->handle()->commit_seq != sequence, 2000);
                } else {
                    QCOMPARE(output->handle()->commit_seq, sequence + 1);
                }
                QImage image;
                QCOMPARE(WBufferDumper::dumpBufferToImage(viewport.lastBuffer(), output->renderer(), image),
                         WBufferDumper::DumpResult::Success);
                const auto pixel = [&](int x, int y) {
                    return image.pixelColor(qRound(x * scale), qRound(y * scale)).rgb();
                };
                if (step == 12) {
                    QCOMPARE(pixel(114, 50), QColor(Qt::white).rgb());
                    QCOMPARE(pixel(126, 50), QColor(Qt::magenta).rgb());
                } else if (step == 13) {
                    // Only the inline tree has a clip. The canvas renderer
                    // cannot see it in its own shadow tree.
                    QCOMPARE(pixel(120, 50), QColor(Qt::cyan).rgb());
                } else if (step == 16) {
                    // An unrelated foreground clip must not pick up the
                    // inline pass's stencil reference outside its own mask.
                    QCOMPARE(pixel(120, 50), QColor(Qt::cyan).rgb());
                    // Stay clear of the cyan diamond's tip at 132.728.
                    const QColor overCyan = pixel(130, 50);
                    QVERIFY(overCyan.red() >= 127 && overCyan.red() <= 128);
                    QCOMPARE(overCyan.green(), 255);
                    QVERIFY(overCyan.blue() >= 127 && overCyan.blue() <= 128);
                    const QColor overBase = pixel(135, 50);
                    QVERIFY(overBase.red() >= 146 && overBase.red() <= 148);
                    QVERIFY(overBase.green() >= 152 && overBase.green() <= 154);
                    QVERIFY(overBase.blue() >= 36 && overBase.blue() <= 37);
                } else if (step == 17) {
                    // Stencil references are eight bits. The last clip
                    // must not accept pixels left by the first 256 masks.
                    QCOMPARE(pixel(111, 20), QColor(Qt::blue).rgb());
                    QCOMPARE(pixel(131, 20), QColor(Qt::yellow).rgb());
                    QCOMPARE(pixel(121, 20), QColor(39, 51, 73).rgb());
                } else {
                    // The nested stencil has changed the outer mask. A
                    // translucent foreground must still paint on top of it.
                    QCOMPARE(pixel(114, 50), QColor(Qt::blue).rgb());
                    const QColor mixed = pixel(126, 50);
                    QVERIFY(mixed.red() >= 127 && mixed.red() <= 128);
                    QCOMPARE(mixed.green(), 0);
                    QCOMPARE(mixed.blue(), 255);
                }
                QCOMPARE(pixel(108, 38), QColor(39, 51, 73).rgb());
                QCOMPARE(pixel(132, 38), QColor(39, 51, 73).rgb());
            }
            if (untracked) {
                QCOMPARE(partial, beforeClips);
                QCOMPARE(injected, 1);
                viewport.setColorLoadPolicy(WGlobal::ColorLoadPolicy::DontCare);
            }
            // A half turn maps the local origin outside the canvas even
            // though both stripes are visible. The backdrop must desaturate
            // them in place, also with a displaced, scaled viewport.
            scene->setProperty("step", 14);
            for (bool mapped : {false, true}) {
                const QRectF source(scene->width() / 2, 40, scene->width() / 2, scene->height() - 40);
                const QRectF target(21, 30, 430, 273);
                if (mapped) {
                    viewport.setSourceRect(source);
                    viewport.setTargetRect(QRectF(target.topLeft() / scale, target.size() / scale));
                }
                for (int angle : {0, -180, 180, 90, 45, 270, 0}) {
                    if (mapped && angle < 0)
                        continue;
                    const bool rotateOutput = angle < 0;
                    viewport.setRotation(rotateOutput ? 180 : 0);
                    scene->setProperty("angle", qMax(angle, 0));
                    output->handle()->frame_pending = false;
                    const auto sequence = output->handle()->commit_seq;
                    window.render(&viewport, true);
                    QCOMPARE(output->handle()->commit_seq, sequence + 1);
                    QImage image;
                    QCOMPARE(WBufferDumper::dumpBufferToImage(viewport.lastBuffer(), output->renderer(), image),
                             WBufferDumper::DumpResult::Success);
                    const auto stripe = [&](int offset) {
                        const qreal dx = mapped ? target.width() / source.width() : scale;
                        if (rotateOutput)
                            return image.pixelColor(qRound(offset * dx), qRound(303 - 78 * scale));
                        const qreal y = mapped ? target.y() + 38 * target.height() / source.height() : 78 * scale;
                        return image.pixelColor(qRound(451 - offset * dx), qRound(y));
                    };
                    const auto red = stripe(19);
                    const auto green = stripe(9);
                    QCOMPARE(red.red(), red.green());
                    QCOMPARE(green.green(), green.blue());
                    QVERIFY2(red.red() > 0 && green.green() > red.red(),
                             qPrintable(QString("DPR %1 mapped %2 angle %3 red %4 green %5")
                                 .arg(scale).arg(mapped).arg(angle).arg(red.name(), green.name())));
                }
            }
            viewport.setSourceRect({});
            viewport.setTargetRect({});
            // A 2560 logical pixel panel can temporarily extend beyond the
            // new output. At 125% the effect needs a 3200x63 scratch image.
            if (scale >= 1.25 && scale <= 2) {
                scene->setProperty("step", 18);
                output->handle()->frame_pending = false;
                const auto seq = output->handle()->commit_seq;
                window.render(&viewport, true);
                QCOMPARE(output->handle()->commit_seq, seq + 1);
                QImage image;
                QCOMPARE(WBufferDumper::dumpBufferToImage(viewport.lastBuffer(), output->renderer(), image),
                         WBufferDumper::DumpResult::Success);
                const auto gray = image.pixelColor(420, 24);
                QVERIFY(gray.red() > 0 && gray.red() == gray.green() && gray.green() == gray.blue());
            }
        }
        QCOMPARE(injected, qEnvironmentVariableIsEmpty("WAYLIB_DAMAGE_FAIL") ? 0 : 1);
    }

private Q_SLOTS:
    void replay()
    {
        WServer server;
        auto *backend = server.attach<WBackend>();
        server.start();
        auto *renderer = WRenderHelper::createRenderer(backend->handle());
        if (!renderer) {
            unavailable = true;
            QSKIP("GPU renderer unavailable on this backend");
        }
        const auto freeRenderer = qScopeGuard([&] { wlr_renderer_destroy(renderer); });
        auto *allocator = wlr_allocator_autocreate(backend->handle(), renderer);
        QVERIFY(allocator);
        const auto freeAllocator = qScopeGuard([&] { wlr_allocator_destroy(allocator); });
        QVERIFY(wlr_backend_start(backend->handle()));
        QCOMPARE(backend->outputList().size(), qEnvironmentVariableIntValue("WLR_HEADLESS_OUTPUTS"));
        auto *output = backend->outputList().first();
        WOutputRenderWindow window;
        window.setColor(Qt::black);
        window.setWidth(451);
        window.setHeight(303);
        window.init(renderer, allocator);
        previous = qInstallMessageHandler(inspect);
        const auto restore = qScopeGuard([] { qInstallMessageHandler(previous); });
        if (backend->outputList().size() == 4) {
            failedChain(window, backend->outputList());
            return;
        }
        WOutputViewport viewport(window.contentItem());
        viewport.setOutput(output);
        wlr_output_state state;
        wlr_output_state_init(&state);
        const auto freeState = qScopeGuard([&] { wlr_output_state_finish(&state); });
        wlr_output_state_set_custom_mode(&state, 451, 303, 60000);
        wlr_output_state_set_enabled(&state, true);
        QVERIFY(wlr_output_commit_state(output->handle(), &state));
        if (qEnvironmentVariableIsSet("WAYLIB_TEST_MODESET")) {
            modeRecovery(window, viewport, output);
            return;
        }
        if (backend->outputList().size() == 1) {
            interruptedReplacement(window, viewport, output);
            return;
        }
        if (backend->outputList().size() == 2) {
            compareEffects(window, viewport, output);
            return;
        }

        viewport.setSourceRect({12, 20, 158, 112});
        // Independent of the renderer's projection and reference replay:
        // the destination occupies [11,431) x [14,276) in the native buffer.
        Tile tl(window.contentItem(), Qt::red);
        Tile tr(window.contentItem(), Qt::green);
        Tile bl(window.contentItem(), Qt::blue);
        Tile br(window.contentItem(), Qt::yellow);
        for (Tile *tile : {&tl, &tr, &bl, &br})
            tile->setSize({5, 5});
        tl.setPosition({12, 20});
        tr.setPosition({165, 20});
        bl.setPosition({12, 127});
        br.setPosition({165, 127});
        Tile under(window.contentItem(), Qt::blue);
        under.setPosition({32, 39});
        compareDepthStencilToggle(window, viewport, output);
        compareOpaqueTextureOccluder(window, viewport, output);
        // The translucent batch is completely covered except while the
        // foreground is translucent or clipped. Check both transitions against
        // the independent full draw; a bounding box alone is not an occluder.
        Tile hidden(window.contentItem(), QColor(19, 127, 174, 103));
        hidden.setPosition({132, 95});
        hidden.setSize({6, 5});
        Tile cover(window.contentItem(), Qt::cyan);
        cover.setPosition({126, 90});
        cover.setSize({20, 16});
        QQuickItem clip(window.contentItem());
        clip.setPosition({21, 26});
        clip.setSize({121, 76});
        clip.setClip(true);
        Tile cursor(&clip, QColor(230, 80, 20, 117));
        Tile overlay(&clip, QColor(18, 45, 152, 163));
        overlay.setPosition({62, 27});
        QSignalSpy frames(&window, &WOutputRenderWindow::renderEnd);
        for (qreal scale : {1.0, 1.25, 1.5, 1.75, 2.0, 3.0}) {
            viewport.setDevicePixelRatio(scale);
            viewport.setTargetRect({11.25 / scale, 13.5 / scale, 419.5 / scale, 262.25 / scale});
            const int start = verified;
            const int partialBefore = partial;
            for (int i = 0; i < 35; ++i) {
                if (i < 25) {
                    hidden.setX(132 + (i % 3) * 0.25);
                    cover.setOpacity(i == 5 || i == 6 ? 0.45 : 1.0);
                    cover.setRotation(i == 9 ? 41 : 0);
                    cover.setVisible(i != 11);
                    cursor.setPosition({-10 + i * 4.25, i * 0.5});
                    clip.setRotation(i < 8 ? 0 : 13);
                    overlay.setVisible(i != 10);
                    overlay.setZ(i < 16 ? 1 : -1);
                    if (i == 18) {
                        under.fill = Qt::yellow;
                        under.update();
                    }
                }
                output->handle()->frame_pending = false;
                // Exercise a discarded frame followed by another acquisition.
                const auto seq = output->handle()->commit_seq;
                const auto failures = stencilFailures;
                window.render(&viewport, i != 13);
                if (stencilFailures != failures) {
                    QCOMPARE(output->handle()->commit_seq, seq);
                    output->handle()->frame_pending = false;
                    window.render(&viewport, true);
                    QVERIFY(output->handle()->commit_seq != seq);
                }
                QCOMPARE(mismatches, 0);
            }
            QCOMPARE(verified - start, 35);
            QVERIFY(partial > partialBefore);
            QImage image;
            QCOMPARE(WBufferDumper::dumpBufferToImage(viewport.lastBuffer(), renderer, image),
                     WBufferDumper::DumpResult::Success);
            QCOMPARE(image.size(), QSize(451, 303));
            QCOMPARE(image.pixelColor(11, 14).rgb(), QColor(Qt::red).rgb());
            QCOMPARE(image.pixelColor(430, 14).rgb(), QColor(Qt::green).rgb());
            QCOMPARE(image.pixelColor(11, 275).rgb(), QColor(Qt::blue).rgb());
            QCOMPARE(image.pixelColor(430, 275).rgb(), QColor(Qt::yellow).rgb());
            for (QPoint p : {QPoint(10, 14), QPoint(11, 13), QPoint(431, 275), QPoint(430, 276)})
                QCOMPARE(image.pixelColor(p).rgb(), QColor(Qt::black).rgb());
        }
        QVERIFY(idle > 0);
        QVERIFY(occluded > 0);
#ifdef QT_DEBUG
        if (QQuickWindow::graphicsApi() == QSGRendererInterface::OpenGL)
            QCOMPARE(stencilFailures, 1);
#endif
        QCOMPARE(frames.size(), 210 + stencilFailures);
        // No scene changes. A backend invalidation is already in physical
        // pixels even when the viewport DPR is 3 and has a nonzero origin.
        pixman_region32_t damage;
        pixman_region32_init_rect(&damage, 19, 27, 17, 13);
        wlr_output_event_damage event{output->handle(), &damage};
        wl_signal_emit_mutable(&output->handle()->events.damage, &event);
        pixman_region32_fini(&damage);
        output->handle()->frame_pending = false;
        window.render(&viewport, true);
        QCOMPARE(backendRepairs, 1);
        // A backend may invalidate pixels after the plan was recorded. The
        // current commit consumes needs_frame, so the pending repair needs
        // its own primary even if no client or animation changes anything.
        for (auto stage : {WOutputHelper::BeforeCommitStage, WOutputHelper::AfterCommitStage}) {
            auto *helper = window.getOutputHelper(&viewport);
            const int before = backendRepairs;
            const auto sequence = output->handle()->commit_seq;
            helper->scheduleCommitJob([output](bool, WOutputHelper::ExtraState) {
                pixman_region32_t damage;
                pixman_region32_init_rect(&damage, 19, 27, 17, 13);
                wlr_output_event_damage event{output->handle(), &damage};
                wl_signal_emit_mutable(&output->handle()->events.damage, &event);
                pixman_region32_fini(&damage);
            }, stage);
            output->handle()->frame_pending = false;
            window.render(&viewport, true);
            QCOMPARE(output->handle()->commit_seq, sequence + 1);
            QCOMPARE(backendRepairs, before);
            QTRY_COMPARE_WITH_TIMEOUT(backendRepairs, before + 1, 2000);
            QCOMPARE(mismatches, 0);
        }
        edgePixels(window, viewport, output);
        lateScaleChange(window, viewport, output);
        {
            // A render node disables the 2D depth sort, but the rotated
            // clip still needs stencil. Probe inside and outside its diamond
            // while the node prevents reference replay.
            QQuickItem diamond(window.contentItem());
            diamond.setPosition({60, 60});
            diamond.setSize({20, 20});
            diamond.setClip(true);
            diamond.setRotation(45);
            Tile paint(&diamond, Qt::magenta);
            paint.setPosition({-10, -10});
            paint.setSize({40, 40});
            ExternalItem external(window.contentItem());
            const int before = verified;
            for (int i = 1; i <= 3; ++i) {
                output->handle()->frame_pending = false;
                window.render(&viewport, true);
                QCOMPARE(external.calls, i);
                QCOMPARE(verified, before); // side effects prohibit reference replay
                QImage image;
                QCOMPARE(WBufferDumper::dumpBufferToImage(viewport.lastBuffer(), renderer, image),
                         WBufferDumper::DumpResult::Success);
                QCOMPARE(image.pixelColor(165, 131).rgb(), QColor(Qt::magenta).rgb());
                QVERIFY(image.pixelColor(139, 108).rgb() != QColor(Qt::magenta).rgb());
            }
        }
        compareTextAndLayers(window, viewport, output);
        compareOpaqueRectangleOccluder(window, viewport, output);
        compareCurveAndDerivedMaterial(window, viewport, output);
        compareExpandingCurveStroke(window, viewport, output);
        compareAnisotropicCurveStroke(window, viewport, output);

        // Sample the real producer on another output. The second viewport has
        // its own DPR and a 15x24 physical pixel border around the source.
        auto *sink = backend->outputList().at(1);
        wlr_output_state_set_custom_mode(&state, 481, 351, 144000);
        QVERIFY(wlr_output_commit_state(sink->handle(), &state));
        QQuickItem content(window.contentItem());
        WQuickTextureProxy proxy(&content);
        proxy.setSourceItem(&viewport);
        WOutputViewport mirror(window.contentItem());
        mirror.setInput(&content);
        mirror.setDepends({&viewport});
        mirror.setOutput(sink);
        for (qreal scale : {1.25, 2.0, 1.75, 1.5}) {
            mirror.setDevicePixelRatio(scale);
            content.setSize(QSizeF(481, 351) / scale);
            mirror.setSize(content.size());
            proxy.setPosition(QPointF(15, 24) / scale);
            proxy.setSize(QSizeF(451, 303) / scale);
            tl.fill = scale < 1.6 ? Qt::magenta : Qt::red;
            tl.update();
            output->handle()->frame_pending = false;
            window.render(&viewport, true);
#ifdef QT_DEBUG
            if (QQuickWindow::graphicsApi() == QSGRendererInterface::Vulkan && scale == 2.0) {
                // The previous snapshot has different pixels. A failed copy
                // must not present it or advance the sink's commit sequence.
                QCOMPARE(snapshotFailures, 1);
                const auto committed = sink->handle()->commit_seq;
                sink->handle()->frame_pending = false;
                window.render(&mirror, true);
                QCOMPARE(sink->handle()->commit_seq, committed);
                output->handle()->frame_pending = false;
                window.render(&viewport, true);
            }
#endif
            const auto beforeCopy = sink->handle()->commit_seq;
            sink->handle()->frame_pending = false;
            window.render(&mirror, true);
            QVERIFY(sink->handle()->commit_seq != beforeCopy);
            QImage copy;
            QCOMPARE(WBufferDumper::dumpBufferToImage(mirror.lastBuffer(), renderer, copy),
                     WBufferDumper::DumpResult::Success);
            QCOMPARE(copy.size(), QSize(481, 351));
            QCOMPARE(copy.pixelColor(30, 42).rgb(), tl.fill.rgb());
            QCOMPARE(copy.pixelColor(440, 42).rgb(), tr.fill.rgb());
            QCOMPARE(copy.pixelColor(30, 296).rgb(), bl.fill.rgb());
            QCOMPARE(copy.pixelColor(440, 296).rgb(), br.fill.rgb());
            QCOMPARE(copy.pixelColor(4, 42).rgb(), QColor(Qt::black).rgb());
        }
        // No feedback loop or sampling a partially written target on cycles.
        viewport.setDepends({&mirror});
        const auto before = output->handle()->commit_seq;
        window.render(&viewport, true);
        QCOMPARE(output->handle()->commit_seq, before);
        viewport.setDepends({});
        output->handle()->frame_pending = false;
        window.render(&viewport, true);
        QVERIFY(output->handle()->commit_seq != before);

        // A -> B -> C. Force the consumers individually: a slow C must be
        // able to sample B after A has returned its own swapchain image.
        auto *third = backend->outputList().last();
        wlr_output_state_set_custom_mode(&state, 497, 369, 165000);
        QVERIFY(wlr_output_commit_state(third->handle(), &state));
        QQuickItem contentC(window.contentItem());
        contentC.setSize({497, 369});
        WQuickTextureProxy proxyC(&contentC);
        proxyC.setSourceItem(&mirror);
        proxyC.setPosition({8, 9});
        proxyC.setSize({481, 351});
        WOutputViewport chain(window.contentItem());
        chain.setInput(&contentC);
        chain.setDepends({&mirror});
        chain.setOutput(third);
        const auto checkChain = [&](QColor color) {
            const auto last = third->handle()->commit_seq;
            sink->handle()->frame_pending = false;
            window.render(&mirror, true);
            third->handle()->frame_pending = false;
            window.render(&chain, true);
            QVERIFY(third->handle()->commit_seq != last);
            QImage image;
            QCOMPARE(WBufferDumper::dumpBufferToImage(chain.lastBuffer(), renderer, image),
                     WBufferDumper::DumpResult::Success);
            QCOMPARE(image.pixelColor(38, 51).rgb(), color.rgb());
            QCOMPARE(image.pixelColor(2, 10).rgb(), QColor(Qt::black).rgb());
        };
        checkChain(tl.fill);
        const auto startChain = verified;
        int partialChains = 0;
        for (int i = 0; i < 10; ++i) {
            tl.fill = i % 2 ? Qt::red : Qt::green;
            tl.update();
            output->handle()->frame_pending = false;
            window.render(&viewport, true);
            const auto count = partial;
            checkChain(tl.fill);
            partialChains += partial == count + 2;
        }
        QCOMPARE(verified - startChain, 30);
        QVERIFY(partialChains > 0);
        // Invalidate both direct and transitive snapshots across a lock.
        window.setRenderEnabled(false);
        tl.fill = Qt::cyan;
        tl.update();
        window.setRenderEnabled(true);
        const auto beforeLock = third->handle()->commit_seq;
        third->handle()->frame_pending = false;
        window.render(&chain, true);
        QCOMPARE(third->handle()->commit_seq, beforeLock);
        output->handle()->frame_pending = false;
        window.render(&viewport, true);
        checkChain(tl.fill);

        const auto lastB = sink->handle()->commit_seq;
        const auto lastC = third->handle()->commit_seq;
        wlr_output_destroy(output->handle());
        QCOMPARE(backend->outputList().size(), 2);
        QVERIFY(!viewport.output());
        sink->handle()->frame_pending = third->handle()->frame_pending = false;
        window.render(&mirror, true);
        window.render(&chain, true);
        QCOMPARE(sink->handle()->commit_seq, lastB);
        QCOMPARE(third->handle()->commit_seq, lastC);

        // Promote B to a new source. C must resume with the replacement.
        proxy.setSourceItem(nullptr);
        Tile replacement(&content, Qt::yellow);
        replacement.setSize(content.size());
        mirror.setDepends({});
        checkChain(replacement.fill);
        enabledDpr(window, mirror);
        // Explicit rendering holds a single-output request across sync. The
        // viewport may be detached by a job before acquisition starts.
        const auto beforeRemoval = sink->handle()->commit_seq;
        connect(&window, &QQuickWindow::beforeRendering, &window,
                [native = third->handle()] { wlr_output_destroy(native); }, Qt::SingleShotConnection);
        window.render(&chain, true);
        QCOMPARE(backend->outputList().size(), 1);
        QVERIFY(!chain.output());
        QVERIFY(!chain.lastBuffer());
        QCOMPARE(sink->handle()->commit_seq, beforeRemoval);
        QCOMPARE(mismatches, 0);
    }
};

int main(int argc, char **argv)
{
    if (qgetenv("WLR_RENDERER") == "vulkan" && !WRenderHelper::hasVulkanSupport())
        return 77;
#ifdef QT_DEBUG
    if (qgetenv("WAYLIB_DAMAGE") == "verify" && qEnvironmentVariableIntValue("WLR_HEADLESS_OUTPUTS") == 3) {
        const char *failure = "stencil:1";
        if (qgetenv("WLR_RENDERER") == "vulkan")
            failure = "snapshot:2";
        qputenv("WAYLIB_DAMAGE_FAIL", failure);
    }
#endif
    WServer::initializeQPA();
    if (qgetenv("WLR_RENDERER") == "vulkan")
        QQuickWindow::setGraphicsApi(QSGRendererInterface::Vulkan);
    else
        QGuiApplication::setAttribute(Qt::AA_UseOpenGLES);
    QGuiApplication app(argc, argv);
    WRenderHelper::setupRendererBackend();
    QLoggingCategory::setFilterRules(QStringLiteral("waylib.render.bufferrenderer.debug=true"));
    DamageGpuTest test;
    const int result = QTest::qExec(&test, argc, argv);
    return test.unavailable ? 77 : result;
}

#include "gpu.moc"
