// Copyright (C) 2024-2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

import QtQuick
import Treeland
import Waylib.Server

OutputItem {
    id: outputItem

    required property SourceOutput targetOutputItem
    // Treeland::Output wrapper, assigned by Output::createCopy().
    property QtObject treelandOutput
    property OutputViewport screenViewport: viewport

    property OutputViewport sourceScreenViewport: targetOutputItem?.screenViewport ?? null

    // Constants for fallback and precision thresholds
    readonly property int fallbackSize: 100
    readonly property real sizeMatchTolerance: 0.1
    readonly property real scaleEpsilon: 0.001

    // The logical output size is truncated at fractional scale. The producer's
    // untransformed buffer size already accounts for the source orientation.
    readonly property size sourcePixelSize: {
        if (!sourceScreenViewport || !sourceScreenViewport.output) {
            console.warn("MirrorOutput: Source viewport not ready, using fallback size");
            return Qt.size(fallbackSize, fallbackSize);
        }
        return sourceScreenViewport.output.pixelSize;
    }

    devicePixelRatio: output?.scale ?? devicePixelRatio

    Rectangle {
        id: content
        anchors.fill: parent
        color: "black"

        TextureProxy {
            id: proxy
            sourceItem: sourceScreenViewport
            anchors.centerIn: parent
            rotation: sourceScreenViewport?.rotation ?? 0

            width: sourcePixelSize.width
            height: sourcePixelSize.height
            // Default sourceRect takes the whole current texture, including
            // during a mode change before modeChanged has reached QML.

            smooth: true
            transformOrigin: Item.Center

            scale: {
                if (!sourceScreenViewport || !sourceScreenViewport.output) {
                    return 1.0;
                }
                if (!content.width || !content.height) {
                    return 1.0;
                }
                // Wait for TextureProxy size to sync with source pixel size
                if (Math.abs(width - sourcePixelSize.width) > sizeMatchTolerance ||
                    Math.abs(height - sourcePixelSize.height) > sizeMatchTolerance) {
                    return 1.0;
                }

                const proxyRotation = rotation;
                const isRotated90or270 = (Math.abs(proxyRotation % 180) === 90);
                const visualWidth = isRotated90or270 ? height : width;
                const visualHeight = isRotated90or270 ? width : height;

                if (visualWidth <= 0 || visualHeight <= 0) {
                    return 1.0;
                }

                const scaleX = content.width / visualWidth;
                const scaleY = content.height / visualHeight;
                const finalScale = Math.min(scaleX, scaleY);

                // Fix floating-point precision issues
                return Math.abs(finalScale - 1.0) < scaleEpsilon ? 1.0 : finalScale;
            }
        }
    }

    OutputViewport {
        id: viewport

        anchors.centerIn: parent
        depends: sourceScreenViewport ? [sourceScreenViewport] : []
        devicePixelRatio: outputItem.devicePixelRatio
        input: content
        output: outputItem.output
    }

    function invalidate() {
        viewport.invalidate()
    }
}
