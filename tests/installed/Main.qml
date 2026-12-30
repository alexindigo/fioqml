// SPDX-License-Identifier: LGPL-3.0-or-later
import QtQuick
import Fio

Window {
    required property string startPath
    visible: true
    width: 320
    height: 200
    property bool operated: false
    // Every operation through the installed module; the folder ends as it began.
    function operate() {
        const place = Files.location(startPath)
        const steps = [
            () => Files.makeFolder(place, "made"),
            result => Files.rename(result.entry, "renamed"),
            result => Files.remove(result.entry),
            () => Files.makeFolder(place, "unwanted"),
            result => Files.trash(result.entry)
        ]
        const next = previous => {
            if (previous && previous.status !== "done")
                return
            const step = steps.shift()
            if (step)
                step(previous).finished.connect(next)
            else
                operated = true
        }
        next(null)
    }
    Component.onCompleted: operate()
    property bool verified: operated && listing.status === DirectoryModel.Ready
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
