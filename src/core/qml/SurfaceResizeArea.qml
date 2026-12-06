// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

import QtQuick
import Waylib.Server
import Treeland

// Compositor-side resize band for client-side decorated toplevels.
//
// A CSD client is expected to provide its own interactive resize border, but
// Chromium stops reporting resize hit-tests after an initially-maximized
// restore under fractional scaling.  The client input region still covers the
// decoration shadow, so put a resize-only band above the surface item and
// exclude the content rect through FrameInputMask.  SSD windows keep using
// Decoration.qml; this item is invisible when the compositor draws decoration.
Item {
    id: root

    required property SurfaceWrapper surface

    readonly property real edgeSize: 10
    readonly property Item surfaceItem: surface ? surface.surfaceItem : null
    readonly property bool eligible: surface
        && surface.type === SurfaceWrapper.Type.XdgToplevel
        && surface.decoration === null

    x: surfaceItem ? surfaceItem.x - edgeSize : 0
    y: surfaceItem ? surfaceItem.y - edgeSize : 0
    width: surfaceItem ? surfaceItem.width + 2 * edgeSize : 0
    height: surfaceItem ? surfaceItem.height + 2 * edgeSize : 0

    visible: eligible && surface.visible && surface.surfaceState === SurfaceWrapper.State.Normal
             && surface.isResizable && !surface.prelaunchSplash
    enabled: visible

    MouseArea {
        id: resizeArea

        anchors.fill: parent

        containmentMask: FrameInputMask {
            id: resizeMask
            property frameGeometry emptyGeometry
            geometry: root.surface?.frameGeometry ?? emptyGeometry
            frameItem: root.surface?.frameItem ?? null
            target: resizeArea
            resizeMargin: root.edgeSize
        }

        property int edges: 0

        hoverEnabled: true
        Cursor.shape: {
            switch (edges) {
            case Qt.TopEdge:
                return CursorShape.TopSide
            case Qt.RightEdge:
                return CursorShape.RightSide
            case Qt.BottomEdge:
                return CursorShape.BottomSide
            case Qt.LeftEdge:
                return CursorShape.LeftSide
            case Qt.TopEdge | Qt.LeftEdge:
                return CursorShape.TopLeftCorner
            case Qt.TopEdge | Qt.RightEdge:
                return CursorShape.TopRightCorner
            case Qt.BottomEdge | Qt.LeftEdge:
                return CursorShape.BottomLeftCorner
            case Qt.BottomEdge | Qt.RightEdge:
                return CursorShape.BottomRightCorner
            }

            return Qt.ArrowCursor;
        }

        onPositionChanged: function (event) {
            edges = resizeMask.edgesAt(Qt.point(event.x, event.y))
        }

        onPressed: function (event) {
            // Touch presses need not have a preceding hover event.
            edges = resizeMask.edgesAt(Qt.point(event.x, event.y))
            if (edges)
                root.surface.resizeRequested(edges, /*overrideCursor=*/true)
        }
    }
}
