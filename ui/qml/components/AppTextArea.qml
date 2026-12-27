import QtQuick
import QtQuick.Controls.Basic

// Multi-line sibling of AppTextField: same frame, padding and locked state (§3.2.5).
// FROZEN API:
//   text, placeholderText, locked
//   committed(value): on focus loss, and half a second after the last key, so that text typed
//     right before a recording hotkey is not lost
ScrollView {
    id: root
    property alias text: area.text
    property alias placeholderText: area.placeholderText
    property bool locked: false
    signal committed(string value)

    implicitWidth: 240
    implicitHeight: 96
    opacity: enabled ? 1.0 : 0.4
    clip: true

    function commit() {
        settle.stop();
        if (!root.locked)
            root.committed(area.text);
    }

    Timer {
        id: settle
        interval: 500
        onTriggered: root.commit()
    }

    background: Rectangle {
        radius: Theme.radiusSm
        color: root.locked ? Theme.bgApp : Theme.bgSurface2
        border.width: 1
        border.color: !root.locked && area.activeFocus ? Theme.accentDefault
                    : !root.locked && hover.hovered ? Theme.borderStrong
                    : Theme.borderDefault
    }

    TextArea {
        id: area
        objectName: "textAreaInput"
        readOnly: root.locked
        font: Theme.bodyFont
        color: root.locked ? Theme.textSecondary : Theme.textPrimary
        placeholderTextColor: Theme.textTertiary
        selectByMouse: true
        textFormat: TextEdit.PlainText
        wrapMode: TextEdit.Wrap
        leftPadding: Theme.space12
        rightPadding: Theme.space12
        topPadding: Theme.space8
        bottomPadding: Theme.space8
        background: null
        KeyNavigation.priority: KeyNavigation.BeforeItem
        KeyNavigation.tab: nextItemInFocusChain(true)
        onTextChanged: if (activeFocus) settle.restart()
        onActiveFocusChanged: if (!activeFocus) root.commit()
    }

    HoverHandler {
        id: hover
    }
    AppToolTip {
        visible: root.locked && hover.hovered
        text: qsTr("录制中不能修改")
    }
}
