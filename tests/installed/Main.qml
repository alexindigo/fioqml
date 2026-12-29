// SPDX-License-Identifier: LGPL-3.0-or-later
import QtQuick
import Fio

Window {
    required property string startPath
    visible: true
    width: 320
    height: 200
    property bool verified: listing.status === DirectoryModel.Ready
        && listing.count === 2 && listing.get(0).name === "first.txt"
        && listing.get(1).name === "second.txt"
        && listing.loadedPath.uri === Files.location(startPath).uri
        && watcher.ready && watcher.watching === PathWatcher.Live
        && Files.matches("first.txt", [{glob: "*.txt"}])
        && Files.suffixes([{glob: "*.txt"}])[0] === "txt"
    DirectoryModel {
        id: listing
        path: startPath
    }
    PathWatcher {
        id: watcher
        paths: [Files.location(startPath).child("first.txt")]
    }
    ListView {
        anchors.fill: parent
        model: listing
        delegate: Text {
            required property string name
            text: name
        }
    }
}
