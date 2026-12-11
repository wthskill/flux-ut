import QtQuick 2.12
import Lomiri.Components 1.3
import Lomiri.Content 1.3

import Audiobook 1.0
import "."

// Asks another app (normally the File Manager) for files via Content Hub and
// hands them to Library.importFiles(). The files arrive as copies in the
// app's persistent store, so they stay available after the transfer ends.
Rectangle {
    id: picker
    color: Theme.background
    visible: false

    property var activeTransfer: null

    function open() { visible = true }
    function close() { visible = false }

    ContentStore {
        id: appStore
        scope: ContentScope.App
    }

    // Created only when shown: the picker queries all installed apps.
    Loader {
        anchors.fill: parent
        active: picker.visible
        sourceComponent: ContentPeerPicker {
            showTitle: true
            headerText: i18n.tr("Add audiobooks from")
            contentType: ContentType.All
            handler: ContentHandler.Source

            onPeerSelected: {
                peer.selectionType = ContentTransfer.Multiple
                picker.activeTransfer = peer.request(appStore)
                picker.close()
            }
            onCancelPressed: picker.close()
        }
    }

    Connections {
        target: picker.activeTransfer
        ignoreUnknownSignals: true
        function onStateChanged() {
            var transfer = picker.activeTransfer
            if (!transfer)
                return
            if (transfer.state === ContentTransfer.Charged) {
                var urls = []
                for (var i = 0; i < transfer.items.length; i++)
                    urls.push(transfer.items[i].url.toString())
                picker.activeTransfer = null
                Library.importFiles(urls)
                transfer.finalize()
            } else if (transfer.state === ContentTransfer.Aborted) {
                picker.activeTransfer = null
            }
        }
    }
}
