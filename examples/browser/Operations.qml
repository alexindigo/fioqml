// SPDX-License-Identifier: LGPL-3.0-or-later
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Fio

ColumnLayout {
    id: operations
    required property var directory
    property var entry: null
    property var running: null
    property string message
    // Asks to select an entry, or nothing.
    signal select(var entry)
    readonly property var reasons: ({
        "busy": "too many changes are running",
        "changed": "another program changed it",
        "exists": "the name is already taken",
        "in-trash": "it is already in the trash",
        "invalid": "this name can't be used",
        "missing": "it is no longer there",
        "mounted": "a drive or share is mounted there",
        "name-too-long": "the name is too long",
        "no-space": "the disk is full",
        "no-trash": "this disk has no usable trash",
        "not-empty": "new files keep appearing in it",
        "not-responding": "the disk doesn't answer",
        "permission": "you may not change it",
        "read-only": "the disk is read-only",
        "unknown": "it isn't clear what happened",
        "unsupported": "this disk can't do that safely"
    })

    // Plain words for everything that isn't done, with the places to look.
    function resultText(action, result) {
        if (result.status === "done")
            return ""
        const places = []
        for (const item of result.items || [])
            places.push(...item.places)
        if (result.location.valid)
            places.push(result.location)
        const texts = places.map(place => place.text)
            .filter((text, index, all) => all.indexOf(text) === index)
        return action + (result.status === "partial" ? " is only partly done: " : " failed: ")
            + (reasons[result.code] || "the disk reports an error")
            + (texts.length ? ". Look at " + texts.join(" and ") : "")
    }
    function deleteQuestion(entry) {
        return entry ? "Delete \"" + entry.name + "\""
            + (entry.isFolder && !entry.isLink ? " and everything in it" : "")
            + " permanently? This can't be undone.\n" + entry.path.text : ""
    }
    // The selection is left alone when another folder is shown by the time it ends.
    function run(action, operation, ended) {
        const folder = directory.loadedPath.uri
        message = ""
        running = operation
        operation.finished.connect(result => {
            running = null
            message = resultText(action, result)
            if (directory.loadedPath.uri === folder)
                ended(result)
        })
    }
    function create(name) {
        run("New folder", Files.makeFolder(directory.loadedPath, name), result => {
            if (result.status === "done")
                select(result.entry)
        })
    }
    // The model moves the row, and the selection with it.
    function rename(entry, name) {
        run("Rename", Files.rename(entry, name), () => {})
    }
    // Nothing is selected afterwards, so a second press can't hit the next entry.
    function discard(action, entry, operation) {
        select(null)
        run(action, operation, result => {
            if (result.status !== "done")
                select(entry)
        })
    }

    RowLayout {
        spacing: 4
        Button {
            objectName: "newFolder"
            text: "New folder"
            enabled: !operations.running && operations.directory.canWrite
            onClicked: nameDialog.ask(null)
        }
        Button {
            objectName: "rename"
            text: "Rename"
            enabled: !operations.running && operations.entry !== null
            onClicked: nameDialog.ask(operations.entry)
        }
        Button {
            objectName: "trash"
            text: "Move to trash"
            enabled: !operations.running && operations.entry !== null
            onClicked: {
                const entry = operations.entry
                operations.discard("Move to trash", entry, Files.trash(entry))
            }
        }
        Button {
            objectName: "delete"
            text: "Delete"
            enabled: !operations.running && operations.entry !== null
            onClicked: deleteDialog.ask(operations.entry)
        }
    }
    Label {
        objectName: "message"
        Layout.fillWidth: true
        visible: text !== ""
        text: operations.message
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
    }

    Dialog {
        id: nameDialog
        objectName: "nameDialog"
        property var entry: null
        property string before
        function ask(entry) {
            nameDialog.entry = entry
            before = entry ? entry.name : ""
            nameField.text = before
            open()
            nameField.selectAll()
            nameField.forceActiveFocus()
        }
        parent: Overlay.overlay
        anchors.centerIn: parent
        width: Math.min(parent.width - 40, 480)
        modal: true
        title: entry ? "Rename" : "New folder"
        onAccepted: {
            // An unedited name stays as it is, also one that can't be shown exactly.
            if (nameField.text === before)
                return
            if (entry)
                operations.rename(entry, nameField.text)
            else
                operations.create(nameField.text)
        }
        contentItem: TextField {
            id: nameField
            objectName: "nameField"
            onAccepted: nameDialog.accept()
        }
        footer: DialogButtonBox {
            Button {
                objectName: "nameAccept"
                text: nameDialog.entry ? "Rename" : "Create"
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
            }
            Button {
                text: "Cancel"
                DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
            }
        }
    }
    Dialog {
        id: deleteDialog
        objectName: "deleteDialog"
        property var entry: null
        function ask(entry) {
            deleteDialog.entry = entry
            open()
        }
        parent: Overlay.overlay
        anchors.centerIn: parent
        width: Math.min(parent.width - 40, 480)
        modal: true
        title: "Delete"
        onAccepted: operations.discard("Delete", entry, Files.remove(entry))
        contentItem: Label {
            objectName: "deleteQuestion"
            text: operations.deleteQuestion(deleteDialog.entry)
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
        }
        footer: DialogButtonBox {
            Button {
                objectName: "deleteAccept"
                text: "Delete"
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
            }
            Button {
                objectName: "deleteCancel"
                text: "Cancel"
                focus: true
                DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
            }
        }
    }
}
