// SPDX-License-Identifier: LGPL-3.0-or-later
import QtQuick
import "qrc:/browser"

Window {
    id: window
    required property var directory
    width: 900
    height: 432
    visible: true
    FileList {
        objectName: "files"
        anchors.fill: parent
        directory: window.directory
    }
}
