// SPDX-License-Identifier: LGPL-3.0-or-later
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

ListView {
    id: list
    required property var directory
    readonly property var currentEntry: currentItem ? currentItem.entry : null
    signal activated(var location, bool folder)
    function select(entry) {
        currentIndex = entry ? directory.indexOf(entry) : -1
        if (currentIndex >= 0)
            positionViewAtIndex(currentIndex, ListView.Contain)
    }
    function displaySize(value) {
        return value === undefined ? "" : String(value)
    }
    function displayModified(value) {
        return isNaN(value.getTime()) ? "" : value.toLocaleString(Qt.locale(), Locale.ShortFormat)
    }
    model: directory
    clip: true
    currentIndex: -1
    reuseItems: true
    boundsBehavior: Flickable.StopAtBounds
    ScrollBar.vertical: ScrollBar {}

    delegate: ItemDelegate {
        id: row
        required property int index
        required property var entry
        required property string name
        required property var path
        required property bool isFolder
        required property var size
        required property date modified
        width: ListView.view.width
        height: 36
        highlighted: ListView.isCurrentItem
        onClicked: list.currentIndex = index
        onDoubleClicked: list.activated(path, isFolder)
        contentItem: RowLayout {
            Label {
                objectName: "nameCell"
                text: row.name + (row.isFolder ? "/" : "")
                textFormat: Text.PlainText
                elide: Text.ElideRight
                clip: true
                Layout.minimumWidth: 0
                Layout.preferredWidth: 0
                Layout.fillWidth: true
            }
            Label {
                objectName: "sizeCell"
                text: list.displaySize(row.size)
                horizontalAlignment: Text.AlignRight
                elide: Text.ElideRight
                clip: true
                Layout.minimumWidth: 0
                Layout.preferredWidth: 100
            }
            Label {
                objectName: "dateCell"
                text: list.displayModified(row.modified)
                horizontalAlignment: Text.AlignRight
                elide: Text.ElideRight
                clip: true
                Layout.minimumWidth: 0
                Layout.preferredWidth: 210
            }
        }
    }
}
