// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2024 AppImage Manager Contributors
import QtQuick
import QtQuick.Controls as Controls
import QtQuick.Layouts
import org.kde.kirigami as Kirigami

// Per-AppImage update source that overrides (or supplies) the AppImage's embedded
// update information: a GitHub, Codeberg or Forgejo/Gitea repository, a .zsync file
// or a direct download URL. One field; the kind is detected and can be overridden.
Kirigami.Dialog {
    id: dialog

    property int    proxyRow: -1
    property string appName: ""
    property string embedded: ""       // the AppImage's own update info
    property string embeddedLabel: ""  // e.g. "GitHub · owner/repo"
    property bool   hasOverride: false
    property bool   canSetTag: false
    property string filePath: ""
    property string fileIdentity: ""
    property int    matchRequest: 0
    property string matchMessage: ""
    property string originalTag: ""
    property string originalSource: ""
    property bool   tagEdited: false
    property bool   suggestedTag: false
    property string forcedType: ""     // "" = detect

    signal saved(bool cleared)

    readonly property string embeddedRepo: {
        const parts = embedded.split("|")
        return parts[0] === "gh-releases-zsync" && parts.length >= 3 ? parts[1] + "/" + parts[2] : ""
    }
    // listModel is the dashboard's context property (absent in isolated tests).
    readonly property var detected: typeof listModel !== "undefined"
        ? listModel.describeUpdateSourceInput(repoField.text, forcedType)
        : ({ valid: false, type: "", label: "" })
    readonly property bool isRepository: detected.type === "github" || detected.type === "forgejo"

    readonly property var typeNames: ({
        "": i18n("Detect Automatically"),
        "github": i18n("GitHub Repository"),
        "forgejo": i18n("Codeberg, Forgejo or Gitea Repository"),
        "zsync": i18n("zsync File"),
        "url": i18n("Direct Download")
    })

    title: dialog.appName ? i18n("Update Source — %1", dialog.appName) : i18n("Update Source")
    padding: Kirigami.Units.largeSpacing
    standardButtons: Kirigami.Dialog.Cancel
    preferredWidth: Kirigami.Units.gridUnit * 26

    Kirigami.Theme.colorSet: Kirigami.Theme.Window
    Kirigami.Theme.inherit: false

    customFooterActions: [
        Kirigami.Action {
            text: i18n("Use Built-in")
            icon.name: "edit-undo"
            visible: dialog.hasOverride
            onTriggered: {
                repoField.text = ""
                prereleaseBox.checked = false
                dialog.forcedType = ""
                dialog.save()
            }
        },
        Kirigami.Action {
            text: i18n("Save")
            icon.name: "document-save"
            enabled: dialog.proxyRow >= 0 && (repoField.text.trim() === "" || dialog.detected.valid)
            onTriggered: dialog.save()
        }
    ]

    function openFor(row, name) {
        const src = proxyModel.updateSource(row)
        proxyRow = row
        appName = name
        embedded = src.embedded ?? ""
        embeddedLabel = src.embeddedLabel ?? ""
        hasOverride = (src.type ?? "") !== ""
        forcedType = ""
        repoField.text = hasOverride ? src.input : embeddedRepo
        prereleaseBox.checked = src.prerelease ?? false
        prefixField.text = src.tagPrefix ?? ""
        assetField.text = src.assetPattern ?? ""
        releaseOnlyBox.checked = src.releaseOnly ?? false
        canSetTag = src.canSetTag ?? false
        filePath = src.filePath ?? ""
        fileIdentity = src.fileIdentity ?? ""
        originalTag = isRepository ? (src.installedTag ?? "") : ""
        originalSource = sourceKey()
        tagField.text = originalTag
        tagEdited = false
        suggestedTag = false
        cancelMatch()
        matchMessage = ""
        errorMessage.visible = false
        open()
    }

    function save() {
        const trimmed = repoField.text.trim()
        const options = { filePath: filePath, tagPrefix: prefixField.text.trim(), assetPattern: assetField.text.trim(),
                          releaseOnly: releaseOnlyBox.checked, fileIdentity: fileIdentity }
        if (!trimmed && embeddedRepo && canSetTag)
            options.installedTag = ""
        else if (tagEdited && tagOptions.visible)
            options.installedTag = tagField.text.trim()
        // Unchanged built-in GitHub repo without pre-releases needs no override.
        const unchanged = trimmed === embeddedRepo && !prereleaseBox.checked && forcedType === ""
            && !options.tagPrefix && !options.assetPattern && !options.releaseOnly
        const value = unchanged ? "" : trimmed
        if (!proxyModel.setUpdateSource(proxyRow, value, forcedType, isRepository && prereleaseBox.checked, options)) {
            errorMessage.visible = true
            return
        }
        saved(value === "")
        close()
    }

    function sourceKey() {
        const parsed = listModel.describeUpdateSourceInput(repoField.text, forcedType)
        return JSON.stringify([parsed.value ?? repoField.text.trim(), parsed.type,
                               prefixField.text.trim(), assetField.text.trim()])
    }

    function cancelMatch() {
        if (matchRequest)
            listModel.cancelTagMatch(matchRequest)
        matchRequest = 0
    }

    function clearTag() {
        // Undoing a filter edit must show the value Save will keep.
        tagField.text = sourceKey() === originalSource ? originalTag : ""
        tagEdited = false
        suggestedTag = false
        cancelMatch()
        matchMessage = ""
    }

    function eligibilityChanged() {
        cancelMatch()
        matchMessage = ""
        if (suggestedTag)
            clearTag()
    }

    Connections {
        target: typeof listModel !== "undefined" ? listModel : null
        function onInstalledTagReady(requestId, tag, error) {
            if (!dialog.matchRequest || requestId !== dialog.matchRequest)
                return
            dialog.matchRequest = 0
            dialog.matchMessage = error
            if (tag !== "") {
                tagField.text = tag
                dialog.tagEdited = true
                dialog.suggestedTag = true
                dialog.matchMessage = i18n("SHA-256 matched. Save to use this tag.")
            }
        }
    }

    onClosed: {
        cancelMatch()
        proxyRow = -1
        appName = ""
        embedded = ""
        embeddedLabel = ""
        hasOverride = false
        forcedType = ""
    }

    ColumnLayout {
        spacing: Kirigami.Units.largeSpacing

        Controls.Label {
            Layout.fillWidth: true
            Layout.preferredWidth: 0
            wrapMode: Text.WordWrap
            color: Kirigami.Theme.disabledTextColor
            text: dialog.embeddedLabel !== ""
                ? i18n("Built-in source: %1", dialog.embeddedLabel)
                : i18n("This AppImage has no built-in update source. Enter where it is released.")
        }

        ColumnLayout {
            spacing: Kirigami.Units.smallSpacing

            Controls.Label { text: i18n("Source") }

            Controls.TextField {
                id: repoField
                objectName: "sourceInput"
                Layout.fillWidth: true
                placeholderText: i18n("owner/repo, a repository URL, or a download URL")
                onTextEdited: {
                    errorMessage.visible = false
                    dialog.clearTag()
                }
                onAccepted: dialog.save()
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: Kirigami.Units.smallSpacing

                Kirigami.Icon {
                    source: dialog.detected.valid ? "dialog-ok" : "dialog-warning"
                    implicitWidth: Kirigami.Units.iconSizes.small
                    implicitHeight: Kirigami.Units.iconSizes.small
                    visible: repoField.text.trim() !== ""
                }

                Controls.Label {
                    Layout.fillWidth: true
                    elide: Text.ElideRight
                    color: Kirigami.Theme.disabledTextColor
                    text: repoField.text.trim() === ""
                        ? i18n("Empty: use the built-in source")
                        : dialog.detected.valid ? dialog.detected.label
                                                : i18n("Not a repository or download URL")
                }

                Controls.ToolButton {
                    id: typeButton
                    text: i18n("Type: %1", dialog.typeNames[dialog.forcedType])
                    font: Kirigami.Theme.smallFont
                    down: typeMenu.visible
                    onPressed: typeMenu.visible ? typeMenu.close() : typeMenu.popup(typeButton, 0, typeButton.height)

                    Controls.Menu {
                        id: typeMenu
                        Repeater {
                            model: ["", "github", "forgejo", "zsync", "url"]
                            Controls.MenuItem {
                                required property string modelData
                                text: dialog.typeNames[modelData]
                                checkable: true
                                autoExclusive: true
                                checked: dialog.forcedType === modelData
                                onTriggered: {
                                    dialog.forcedType = modelData
                                    dialog.clearTag()
                                    errorMessage.visible = false
                                }
                            }
                        }
                    }
                }
            }

            Controls.CheckBox {
                id: prereleaseBox
                onToggled: dialog.eligibilityChanged()
                visible: dialog.isRepository
                text: i18n("Include pre-releases")
            }

            ColumnLayout {
                visible: dialog.detected.type === "github"
                Layout.fillWidth: true

                Controls.CheckBox {
                    id: releaseOnlyBox
                    onToggled: dialog.eligibilityChanged()
                    text: i18n("Release notifications only")
                }

                Controls.Label { text: i18n("Tag prefix (optional)") }
                Controls.TextField {
                    id: prefixField
                    objectName: "tagPrefix"
                    onTextEdited: dialog.clearTag()
                    Layout.fillWidth: true
                    placeholderText: i18n("All tags")
                }

                Controls.Label {
                    visible: !releaseOnlyBox.checked
                    text: i18n("Asset filename or glob (optional)")
                }
                Controls.TextField {
                    id: assetField
                    onTextEdited: dialog.clearTag()
                    visible: !releaseOnlyBox.checked
                    Layout.fillWidth: true
                    placeholderText: i18n("For example, MyApp-*-x86_64.AppImage")
                }
            }

            ColumnLayout {
                id: tagOptions
                Layout.fillWidth: true
                visible: dialog.canSetTag && dialog.isRepository
                    && (dialog.detected.type !== "github" || !releaseOnlyBox.checked)

                Controls.Label { text: i18n("Installed release tag (optional)") }
                RowLayout {
                    Controls.TextField {
                        id: tagField
                        objectName: "installedTag"
                        Layout.fillWidth: true
                        placeholderText: i18n("For example, v1.2.0")
                        onTextEdited: {
                            errorMessage.visible = false
                            dialog.tagEdited = true
                            dialog.suggestedTag = false
                            dialog.cancelMatch()
                            dialog.matchMessage = ""
                        }
                    }
                    Controls.Button {
                        visible: dialog.detected.type === "github"
                        text: dialog.matchRequest ? i18n("Matching…") : i18n("Match File")
                        enabled: !dialog.matchRequest
                        onClicked: {
                            dialog.matchMessage = ""
                            dialog.matchRequest = listModel.findInstalledTag(dialog.filePath, repoField.text,
                                prereleaseBox.checked, prefixField.text, assetField.text)
                        }
                    }
                }
                Controls.Label {
                    Layout.fillWidth: true
                    Layout.preferredWidth: 0
                    wrapMode: Text.WordWrap
                    visible: text !== ""
                    text: dialog.matchMessage
                }
            }
        }

        Kirigami.InlineMessage {
            id: errorMessage
            Layout.fillWidth: true
            type: Kirigami.MessageType.Error
            text: i18n("Could not save. Check the source and tag prefix, or reopen the dialog if the file changed.")
            visible: false
        }

        Controls.Label {
            Layout.fillWidth: true
            Layout.preferredWidth: 0
            wrapMode: Text.WordWrap
            color: Kirigami.Theme.disabledTextColor
            font: Kirigami.Theme.smallFont
            text: dialog.detected.type === "github" && releaseOnlyBox.checked
                ? i18n("Show the latest GitHub release and a link to it. This app is excluded from downloads and Update All.")
                : dialog.detected.type === "github" && assetField.text.trim()
                ? i18n("The filename must match exactly, including case. Use * for any text or ? for one character. A missing match fails the check.")
                : dialog.isRepository
                ? i18n("The release file matching this computer's architecture is downloaded. Delta updates are used when the release also publishes a .zsync file.")
                : dialog.detected.type === "url"
                    ? i18n("The file is downloaded again whenever the server reports a newer build. Web pages are refused.")
                    : ""
            visible: text !== ""
        }
    }
}
