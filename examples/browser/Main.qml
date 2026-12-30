// SPDX-License-Identifier: LGPL-3.0-or-later
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Fio

ApplicationWindow {
    id: window
    required property string initialPath
    width: 960
    height: 640
    visible: true
    title: "fioqml browser"
    function navigateFolder(location, folder) {
        if (folder)
            listing.path = location
    }

    DirectoryModel {
        id: listing
        objectName: "directory"
        path: window.initialPath
        queries: [filter.text]
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 12
        spacing: 8
        RowLayout {
            Layout.fillWidth: true
            TextField {
                id: pathField
                Layout.fillWidth: true
                text: listing.loadedPath.uri
                placeholderText: "Absolute path or file:// URI"
                onAccepted: listing.path = text
            }
            Button {
                text: "Refresh"
                onClicked: listing.refresh()
            }
        }
        Flow {
            Layout.fillWidth: true
            spacing: 4
            Repeater {
                model: listing.loadedPath.ancestors
                Button {
                    id: folderButton
                    required property var modelData
                    text: modelData.isRoot ? "/" : modelData.name
                    contentItem: Label {
                        text: folderButton.text
                        textFormat: Text.PlainText
                        color: folderButton.palette.buttonText
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                    }
                    onClicked: listing.path = modelData
                }
            }
            Label {
                text: listing.loadedPath.name
                textFormat: Text.PlainText
                padding: 8
            }
        }
        TextField {
            id: filter
            objectName: "filter"
            Layout.fillWidth: true
            placeholderText: "Filter names"
        }
        Operations {
            objectName: "operations"
            Layout.fillWidth: true
            directory: listing
            entry: files.currentEntry
            onSelect: entry => files.select(entry)
        }
        FileList {
            id: files
            objectName: "files"
            Layout.fillWidth: true
            Layout.fillHeight: true
            directory: listing
            onActivated: (location, folder) => window.navigateFolder(location, folder)
        }
        Label {
            Layout.fillWidth: true
            wrapMode: Text.Wrap
            text: "status: " + ["Empty", "Loading", "Ready", "Error"][listing.status]
                + " | watching: " + ["Live", "Polling", "Off"][listing.watching]
                + " | " + listing.count + " shown, " + listing.hiddenCount
                + " hidden, " + listing.excludedCount + " excluded"
                + (listing.refreshing ? " | refreshing" : "")
                + (listing.stale ? " | stale" : "")
                + (listing.error.code ? " | " + listing.error.code : "")
                + (listing.refreshError.code ? " | " + listing.refreshError.code : "")
        }
    }
}
