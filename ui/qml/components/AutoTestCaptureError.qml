import QtQuick

// COD-10: only instantiated by AppWindow in AutoTest. The native preview error
// overlay is state-driven and has no dismiss action; this compatibility surface
// preserves ui_probe's non-fatal error/clear/refresh contract without changing
// the normal interface or pretending its native overlay has a close button.
Rectangle {
    id: root
    objectName: "captureErrorBanner"
    visible: RecorderView.captureError.length > 0
    implicitHeight: Math.max(message.implicitHeight, dismiss.height) + Theme.space16 * 2
    color: Theme.dangerBg
    border.color: Theme.dangerBorder
    radius: Theme.radiusMd

    Column {
        id: message
        x: Theme.space16
        y: Theme.space16
        width: Math.max(0, root.width - dismiss.width - Theme.space16 * 3)
        spacing: Theme.space4
        Text {
            width: parent.width
            text: RecorderView.captureError
            color: Theme.textPrimary
            font: Theme.bodyStrongFont
            wrapMode: Text.Wrap
        }
        Text {
            width: parent.width
            visible: text.length > 0
            text: RecorderView.captureRemediation
            color: Theme.textSecondary
            font: Theme.captionFont
            wrapMode: Text.Wrap
        }
    }
    IconButton {
        id: dismiss
        objectName: "dismissCaptureError"
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.margins: Theme.space16
        iconName: "x"
        Accessible.name: "Dismiss capture error"
        onClicked: RecorderView.dismissCaptureError()
    }
}
