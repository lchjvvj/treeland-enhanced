// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include <scenegraph/wsgdamage_p.h>

#include <QRandomGenerator>
#include <QTest>

using namespace WSGBatchRenderer;

class SceneDamageTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void fractionalEdges_data()
    {
        QTest::addColumn<qreal>("scale");
        QTest::addColumn<QRect>("outer");
        QTest::addColumn<QRect>("inner");
        QTest::newRow("100") << 1.0 << QRect(1, 1, 4, 4) << QRect(1, 1, 4, 4);
        QTest::newRow("125") << 1.25 << QRect(1, 1, 6, 6) << QRect(2, 2, 4, 4);
        QTest::newRow("150") << 1.5 << QRect(1, 1, 7, 7) << QRect(2, 2, 5, 5);
        QTest::newRow("175") << 1.75 << QRect(1, 1, 8, 8) << QRect(2, 2, 6, 6);
        QTest::newRow("200") << 2.0 << QRect(2, 2, 8, 8) << QRect(2, 2, 8, 8);
        QTest::newRow("300") << 3.0 << QRect(3, 3, 12, 12) << QRect(3, 3, 12, 12);
    }

    void fractionalEdges()
    {
        QFETCH(qreal, scale);
        QFETCH(QRect, outer);
        QFETCH(QRect, inner);
        const PixelMap map({2560, 1440}, scale, {}, {});
        const auto physical = map.sourceToTarget().mapRect(QRectF(1, 1, 4, 4));
        QCOMPARE(map.pixels(physical), outer);
        QCOMPARE(map.pixels(physical, true), inner);
        QCOMPARE(map.viewport.size(), QSize(2560, 1440));
        const auto left = PixelMap::aligned({0.25, 0, 29.25, 20}, scale);
        const auto right = PixelMap::aligned({29.5, 0, 12.75, 20}, scale);
        QCOMPARE(left.x() + left.width(), right.x());
    }

    void nonzeroOriginAndScissor()
    {
        const PixelMap map({1920, 1080}, 1.25, {100, -10, 1000, 800}, {16, 32, 500, 400});
        const auto t = map.sourceToTarget(1.25);
        QCOMPARE(t.map(QPointF(100, -10)), QPointF(16, 32));
        QCOMPARE(t.map(QPointF(1100, 790)), QPointF(516, 432));
        QCOMPARE(t.inverted().map(QPointF(266, 232)), QPointF(600, 390));
        QCOMPARE(map.scissor({20, 40, 100, 50}), QRect(20, 990, 100, 50));
        const PixelMap gl({1920, 1080}, 2, {}, {}, true);
        QCOMPARE(gl.scissor({20, 40, 100, 50}), QRect(20, 40, 100, 50));
        QCOMPARE(gl.pixels(gl.sourceToTarget().mapRect(QRectF(0.25, 0, 1, 1))), QRect(0, 0, 3, 2));
        QCOMPARE(gl.pixels({-2.25, -4, 4.5, 5.1}), QRect(0, 0, 3, 2));
        QVERIFY(PixelMap::aligned({1, 1, 0.01, 100}, 1.25).isEmpty());
        QCOMPARE(gl.pixels({0, 0, qInf(), 4}), QRect(0, 0, 1920, 1080));
    }

    void thinOccluders()
    {
        const PixelMap map({41, 29}, 1, {}, {});
        for (const QRectF strip : {QRectF(6.125, 4, 0.125, 12), QRectF(2, 5.125, 12, 0.125)}) {
            QVERIFY(!map.pixels(strip).isEmpty());
            QVERIFY(map.pixels(strip, true).isEmpty());
            QVERIFY(map.pixels(strip.adjusted(1, 1, -1, -1), true).isEmpty());
        }
    }

    void randomizedCoverage()
    {
        QRandomGenerator rng(0x9f561);
        const PixelMap map({41, 29}, 1, {}, {});
        for (int i = 0; i < 500; ++i) {
            const QRectF rect(rng.generateDouble() * 55 - 8, rng.generateDouble() * 44 - 9,
                              rng.generateDouble() * 30, rng.generateDouble() * 26);
            const auto outer = map.pixels(rect);
            const auto inner = map.pixels(rect, true);
            for (int y = 0; y < 29; ++y) {
                for (int x = 0; x < 41; ++x) {
                    const QRectF pixel(x, y, 1, 1);
                    QCOMPARE(outer.contains(x, y), rect.intersects(pixel));
                    QCOMPARE(inner.contains(x, y), rect.contains(pixel));
                }
            }
        }
    }

    void transformedCoverage()
    {
        QRandomGenerator rng(0xacf43);
        for (qreal dpr : {1., 1.25, 1.5, 1.75, 2., 3.}) {
            const PixelMap map({61, 47}, dpr, {-7.25, 4.75, 38, 23},
                               {-3.25 / dpr, 2.5 / dpr, 60.5 / dpr, 48.75 / dpr});
            QCOMPARE(map.viewport, QRect(-3, 3, 60, 48));
            for (int i = 0; i < 100; ++i) {
                QTransform m;
                m.translate(rng.generateDouble() * 46 - 10, rng.generateDouble() * 35);
                m.rotate(rng.generateDouble() * 360);
                m.shear(0.35, -0.16);
                m.scale(i % 2 ? -1 : 1, 0.8);
                const QRectF local(-5.25, -3.5, 13.5, 9.75);
                const auto outer = map.pixels(map.sourceToTarget().mapRect(m.mapRect(local)))
                                       & map.viewport;
                // Independently invert the integer viewport at each sample.
                // Do not use the transform under test to decide membership.
                const auto inverse = m.inverted();
                for (int y = 3; y < 47; ++y) {
                    for (int x = 0; x < 57; ++x) {
                        const QPointF source(-7.25 + (x + 3.5) * 38 / 60,
                                            4.75 + (y - 2.5) * 23 / 48);
                        if (local.contains(inverse.map(source)))
                            QVERIFY(outer.contains(x, y));
                    }
                }
            }
        }
    }

    void backdropPhase()
    {
        const auto a = BackdropMap::from({1.25, 4.75, 5, 2.5}, {13, 10});
        QVERIFY(a.resample);
        QCOMPARE(a.copy, QRect(0, 3, 8, 6));
        QCOMPARE(a.localSample(), QRectF(1.25, 1.75, 5, 2.5));
        const auto b = BackdropMap::from({-1.25, 8, 6, 5}, {13, 10});
        QVERIFY(b.resample);
        QCOMPARE(b.copy, QRect(0, 7, 6, 3));
        QCOMPARE(b.localSample(), QRectF(-1.25, 1, 6, 5));
        QVERIFY(!BackdropMap::from({3, 2, 9, 8}, {13, 10}).resample);
        QVERIFY(BackdropMap::from({30, 20, 2, 3}, {13, 10}).copy.isEmpty());
    }

    void swapchainAndFailedCommit()
    {
        DamageHistory history;
        const QRegion full(0, 0, 801, 601);
        const QRegion x(5, 0, 9, 12), y(6, 33, 4, 8), z(50, 34, 10, 10);
        history.reset(full.boundingRect().size());
        history.publish(full);
        const auto a = history.version();
        history.accept(a);
        history.publish(x);
        QCOMPARE(history.since(0), full);
        QCOMPARE(history.pending(), x);
        const auto b = history.version();
        history.accept(b);
        history.publish(y);
        QCOMPARE(history.since(a), x + y);
        QCOMPARE(history.pending(), y);
        // A is written, but this commit is rejected.
        const auto rejected = history.version();
        history.publish(z);
        QCOMPARE(history.pending(), y + z);
        QCOMPARE(history.since(rejected), z);
        QCOMPARE(history.since(b), y + z);
        const auto submitting = history.version();
        history.publish(z);
        history.accept(submitting);
        QCOMPARE(history.pending(), z);
        history.reset({800, 601});
        QCOMPARE(history.since(submitting), QRegion(0, 0, 800, 601));
        QCOMPARE(history.pending(), QRegion(0, 0, 800, 601));
    }

    void delayedConsumers()
    {
        DamageHistory history;
        history.reset({1920, 1080});
        const auto slow = history.version();
        for (int i = 0; i <= DamageHistory::MaxEntries; ++i) {
            const auto fast = history.version();
            const QRegion change(i * 4, i, 3, 4);
            history.publish(change);
            QCOMPARE(history.since(fast), change);
            history.accept(history.version());
            QVERIFY(history.pending().isEmpty());
        }
        QCOMPARE(history.since(slow), QRegion(0, 0, 1920, 1080));
    }

    void drawPlans_data()
    {
        QTest::addColumn<PassCost>("cost");
        QTest::newRow("gles2") << GlesPassCost;
        QTest::newRow("vulkan") << VulkanPassCost;
    }

    void drawPlans()
    {
        QFETCH(PassCost, cost);
        const QSize size(1920, 1080);
        QRegion writes;
        QCOMPARE(planDamage(writes, size, true, 10), DrawPlan::NoDraw);
        writes = QRegion(0, 0, 4, 4) + QRegion(1500, 500, 4, 4);
        QCOMPARE(planDamage(writes, size, true, 10), DrawPlan::PartialReplace);
        QCOMPARE(pixelCount(writes), 32);
        QCOMPARE(planDamage(writes, size, false, 10), DrawPlan::FullClear);
        QCOMPARE(writes, QRegion(0, 0, 1920, 1080));
        writes = QRegion(0, 0, 960, 1080) + QRegion(960, 0, 960, 1080);
        QCOMPARE(planDamage(writes, size, true, 10), DrawPlan::FullClear);

        QRegion sparse;
        for (int i = 0; i < 20; ++i)
            sparse += QRect((i % 2) * 1600 + i, i * 5, 2, 2);
        writes = sparse;
        QCOMPARE(planDamage(writes, size, true, 10), DrawPlan::PartialReplace);
        QVERIFY((sparse - writes).isEmpty());
        QVERIFY(pixelCount(writes) < 10000);
        QCOMPARE(planDamage(writes, size, true, 10, {}, cost, 0, 1001), DrawPlan::FullClear);
        QCOMPARE(writes, QRegion(QRect(QPoint(), size)));

        // Same damage, different work avoided. A full-window update still
        // benefits from scissoring if it sits on a full-screen background.
        const QRect window(340, 150, 804, 530);
        writes = window;
        QCOMPARE(planDamage(writes, size, true, 2, {}, cost, 0, 0, QRect({}, size)),
                 DrawPlan::PartialReplace);
        QCOMPARE(planDamage(writes, size, true, 1, {}, cost, 0, 0, window), DrawPlan::FullClear);
        writes = QRegion(window) + window.translated(-19, 7);
        QCOMPARE(planDamage(writes, size, true, 1, {}, cost, 0, 0, window), DrawPlan::FullClear);
        writes = QRegion(window.topLeft().x(), window.topLeft().y(), 4, 4)
            + QRect(window.right() - 3, window.bottom() - 3, 4, 4);
        QCOMPARE(planDamage(writes, size, true, 1, {}, cost, 0, 0, window), DrawPlan::PartialReplace);
        QCOMPARE(pixelCount(writes), 32);
        writes = QRect(350, 170, 12, 19);
        QCOMPARE(planDamage(writes, size, true, 1, {}, cost, 0, 0, window), DrawPlan::PartialReplace);
    }
};

QTEST_GUILESS_MAIN(SceneDamageTest)
#include "main.moc"
