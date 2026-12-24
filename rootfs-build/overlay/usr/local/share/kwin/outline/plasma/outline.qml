/*
    SPDX-License-Identifier: GPL-2.0-or-later

    NX2PC: KWin's quick-tiling outline (the frame shown while a
    window is dragged to a screen edge or corner) without Kirigami and KSvg.

    KWin finds this file through QStandardPaths (GenericDataLocation,
    "kwin/outline/plasma/outline.qml"); /usr/local/share comes before
    /usr/share, so it replaces Plasma's outline.qml without touching the
    package. Plasma's version imports org.kde.kirigami and org.kde.ksvg and
    draws the theme's translucent frame SVG: the first edge drag of a session
    loaded both QML modules and their libraries into KWin and rendered the
    SVG on the CPU - a freeze of seconds exactly while the window was being
    docked. The outline also animated from the window's geometry to the tile
    on every change. This one is a plain Qt Quick rectangle in the Breeze
    highlight colour, shown at once at the tile's geometry.
    The interface is the one KWin's CompositedOutlineVisual gives the scene:
    the context property "outline" (active, geometry, unifiedGeometry).
*/
import QtQuick
import QtQuick.Window as QuickWindow

QuickWindow.Window {
    id: window

    flags: Qt.BypassWindowManagerHint | Qt.FramelessWindowHint
    color: "transparent"

    x: outline.unifiedGeometry.x
    y: outline.unifiedGeometry.y
    width: outline.unifiedGeometry.width
    height: outline.unifiedGeometry.height

    visible: outline.active

    onSceneGraphError: (error, message) => {
        console.warn("nx2 outline: scene graph error:", message);
    }

    Rectangle {
        // the tile inside the unified geometry (tile + window)
        x: outline.geometry.x - outline.unifiedGeometry.x
        y: outline.geometry.y - outline.unifiedGeometry.y
        width: outline.geometry.width
        height: outline.geometry.height
        radius: 6
        color: Qt.rgba(61 / 255, 174 / 255, 233 / 255, 0.16)
        border.color: Qt.rgba(61 / 255, 174 / 255, 233 / 255, 0.85)
        border.width: 2
        antialiasing: false
    }
}
