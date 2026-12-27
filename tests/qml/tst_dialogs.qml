// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2024 AppImage Manager Contributors
import QtQuick
import QtTest
import appimagemanager

// Smoke tests for dialog instantiation.
// Verifies that UpdateSourceDialog, EnvironmentDialog and AboutDialog can be created without
// triggering binding loops (which cause SIGABRT via free(): invalid size).
//
// Run headlessly: QT_QPA_PLATFORM=offscreen ctest -R tst_qml
TestCase {
    id: root
    name: "DialogSmokeTests"
    when: windowShown

    // ── UpdateSourceDialog ────────────────────────────────────────────────────

    Component {
        id: updateSourceComp
        UpdateSourceDialog {}
    }

    function test_updateSourceDialog_opens_without_crash() {
        // openFor() needs the dashboard's proxyModel; plain open() checks the layout.
        var dlg = createTemporaryObject(updateSourceComp, root)
        verify(dlg !== null, "UpdateSourceDialog failed to instantiate")
        dlg.open()
        wait(50)
        dlg.close()
        wait(50)
        dlg.destroy()
    }

    // Stand in for the dashboard context properties while exercising the dialog.
    property QtObject listModel: QtObject {
        property int cancelled: 0
        function cancelTagMatch(id) { cancelled = id }
        signal installedTagReady(int requestId, string tag, string error)
        function describeUpdateSourceInput(input, type) {
            return { valid: !!input, type: input ? "github" : "", label: input, value: input.replace(/\.git$/, "") }
        }
    }
    property QtObject proxyModel: QtObject {
        property var saved: ({})
        function updateSource(row) {
            return { input: "owner/repo", type: "github", canSetTag: true, fileIdentity: "test",
                     installedTag: "daily-1", tagPrefix: "daily-", assetPattern: "Tool*.AppImage", prerelease: true }
        }
        function setUpdateSource(row, value, type, prerelease, options) {
            saved = options
            return true
        }
    }

    function test_updateSourceDialog_equivalentRepository() {
        const dlg = createTemporaryObject(updateSourceComp, root)
        dlg.openFor(0, "Tool")
        tryCompare(dlg, "opened", true)
        const field = findChild(dlg.contentItem, "sourceInput")
        const tag = findChild(dlg.contentItem, "installedTag")
        field.forceActiveFocus()
        field.cursorPosition = field.length
        keyClick(Qt.Key_Period)
        keyClick(Qt.Key_G)
        keyClick(Qt.Key_I)
        keyClick(Qt.Key_T)
        compare(field.text, "owner/repo.git")
        compare(tag.text, "daily-1")
        dlg.save()
        verify(!("installedTag" in proxyModel.saved))
        tryCompare(dlg, "opened", false)
    }

    function test_updateSourceDialog_undoPrefix() {
        const dlg = createTemporaryObject(updateSourceComp, root)
        dlg.openFor(0, "Tool")
        tryCompare(dlg, "opened", true)
        const prefix = findChild(dlg.contentItem, "tagPrefix")
        const tag = findChild(dlg.contentItem, "installedTag")
        compare(tag.text, "daily-1")
        dlg.matchRequest = 42
        prefix.forceActiveFocus()
        prefix.cursorPosition = prefix.length
        keyClick(Qt.Key_X)
        compare(tag.text, "")
        compare(listModel.cancelled, 42)
        keyClick(Qt.Key_Backspace)
        compare(tag.text, "daily-1")
        dlg.save()
        verify(!("installedTag" in proxyModel.saved))
        tryCompare(dlg, "opened", false)
    }

    function test_updateSourceDialog_changedEligibility() {
        const dlg = createTemporaryObject(updateSourceComp, root)
        verify(dlg !== null)
        dlg.openFor(0, "Tool")
        tryCompare(dlg, "opened", true)
        dlg.matchRequest = 1
        listModel.installedTagReady(1, "daily-pre", "")
        verify(dlg.suggestedTag)
        dlg.eligibilityChanged()
        verify(!dlg.tagEdited)
        dlg.save()
        verify(!("installedTag" in proxyModel.saved))
        tryCompare(dlg, "opened", false)
    }

    function test_updateSourceDialog_matchRequiresSave() {
        proxyModel.saved = ({})
        const dlg = createTemporaryObject(updateSourceComp, root)
        verify(dlg !== null)
        dlg.openFor(0, "Tool")
        tryCompare(dlg, "opened", true)
        verify(dlg.canSetTag && dlg.isRepository)
        dlg.matchRequest = 2
        listModel.installedTagReady(1, "daily-stale", "")
        verify(!dlg.tagEdited)
        listModel.installedTagReady(2, "daily-current", "")
        verify(dlg.tagEdited)
        verify(!proxyModel.saved.installedTag)
        dlg.save()
        compare(proxyModel.saved.installedTag, "daily-current")
        compare(proxyModel.saved.tagPrefix, "daily-")
        compare(proxyModel.saved.assetPattern, "Tool*.AppImage")
        compare(proxyModel.saved.fileIdentity, "test")
        tryCompare(dlg, "opened", false)
    }

    // ── EnvironmentDialog ─────────────────────────────────────────────────────

    Component {
        id: environmentComp
        EnvironmentDialog {}
    }

    function test_environmentDialog_opens_without_crash() {
        var dlg = createTemporaryObject(environmentComp, root)
        verify(dlg !== null, "EnvironmentDialog failed to instantiate")
        dlg.open()
        wait(50)
        dlg.close()
        wait(50)
        dlg.destroy()
    }

    // ── AboutDialog ───────────────────────────────────────────────────────────

    Component {
        id: aboutComp
        AboutDialog {}
    }

    function test_aboutDialog_instantiates() {
        var dlg = createTemporaryObject(aboutComp, root)
        verify(dlg !== null, "AboutDialog failed to instantiate")
        verify(dlg.preferredHeight > 0)
        verify(dlg.preferredHeight <= 800, "AboutDialog preferredHeight suspiciously large")
        dlg.destroy()
    }

    function test_aboutDialog_opens_without_crash() {
        var dlg = createTemporaryObject(aboutComp, root)
        verify(dlg !== null)
        dlg.open()
        wait(50)
        dlg.close()
        wait(50)
        dlg.destroy()
    }
}
