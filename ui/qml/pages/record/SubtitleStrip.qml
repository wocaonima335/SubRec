import QtQuick

// P1 live-subtitle strip: one film-style subtitle line in its own dark band right under the
// preview. The words of the current line appear while they are spoken; when the line is full
// or its clause ends, the next line takes its place. No earlier text, no second row.
// The band keeps its height in every state, so the page never moves. RecordPage gives it no
// space unless `wanted`.
Rectangle {
    id: root
    objectName: "subtitleStrip"

    // Live subtitles on and the 录制中显示 switch on. "After" mode has nothing to show live.
    readonly property bool wanted: SubtitleView.serviceAttached && SubtitleView.mode === "live"
        && SubtitleView.showControlBarLine
    readonly property string state: RecorderView.uiState
    readonly property bool live: state === "running" && SubtitleView.degradeLevel < 2
    // Text of the open sentence: draft while it is spoken, final once it is recognised.
    readonly property string sentence: live ? SubtitleView.currentConfirmed + SubtitleView.currentTentative : ""

    property string line: ""   // on screen
    property string next: ""   // waits until `line` has been seen complete
    property bool started: false // this recording has shown a line already

    implicitHeight: 48
    visible: wanted
    radius: Theme.radiusMd
    color: Theme.bgPreview
    border.width: 1
    border.color: Theme.borderDefault

    // Splits a sentence into subtitle lines: after 。？！； always, after ，、： once the line
    // has 6 characters, and at 20 characters at the latest (Latin letters count half and stay
    // together as words). Only depends on the text before the break, so lines that are already
    // complete keep their breaks while the sentence grows.
    function linesOf(text: string): var {
        const lines = []
        let current = "", size = 0
        const flush = function () {
            const shown = current.trim().replace(/[，。、；：,;:]+$/, "")
            if (shown.length > 0)
                lines.push(shown)
            current = ""
            size = 0
        }
        for (const part of text.match(/[A-Za-z0-9'%.\-]+\s*|[\s\S]/g) || []) {
            const mark = /^[，。？！、；：,;:?!]$/.test(part)
            const width = part.charCodeAt(0) < 0x2e80 ? part.length / 2 : 1
            if (!mark && size + width > 20)
                flush()
            current += part
            size += width
            if (/^[。？！；;?!]$/.test(part) || (mark && size > 6))
                flush()
        }
        flush()
        return lines
    }

    onSentenceChanged: {
        const lines = root.linesOf(root.sentence)
        if (lines.length === 0)
            return // a cleared sentence stays readable until it is replaced or goes quiet
        const newest = lines[lines.length - 1]
        const before = lines.length > 1 ? lines[lines.length - 2] : ""
        quiet.restart()
        root.started = true
        if (finish.running) {
            root.next = newest
        } else if (before.length > root.line.length && root.line.length > 0 && before.startsWith(root.line)) {
            // The last words of this line and the first of the next came in one update.
            root.line = before
            root.next = newest
            finish.start()
        } else {
            root.line = newest
        }
    }
    onLiveChanged: {
        finish.stop()
        quiet.stop()
        root.line = ""
        root.started = false
    }

    Timer {
        id: finish
        interval: 300
        onTriggered: root.line = root.next
    }
    // Like a film: the line leaves the screen when nobody has spoken for a while.
    Timer {
        id: quiet
        interval: 4000
        onTriggered: root.line = ""
    }

    // What the band says while there is no subtitle.
    readonly property string hint: {
        switch (SubtitleView.uiState) {
        case "needModel":
            return qsTr("需要先下载字幕模型")
        case "downloading":
            return qsTr("正在下载字幕模型…")
        case "unavailable":
        case "failed":
            return SubtitleView.lastError.length > 0 ? SubtitleView.lastError : qsTr("字幕不可用")
        }
        if (root.state === "paused")
            return qsTr("已暂停")
        if (root.state === "running") {
            if (SubtitleView.degradeLevel >= 2)
                return SubtitleView.degradeReason.length > 0 ? SubtitleView.degradeReason
                                                             : qsTr("字幕将在录完后生成")
            return root.started ? "" : qsTr("正在听…")
        }
        if (root.state === "stopping")
            return qsTr("正在保存…")
        return qsTr("开始录制后，字幕会显示在这里")
    }

    Text {
        objectName: "subtitleStripText"
        visible: root.line.length > 0
        anchors.centerIn: parent
        width: parent.width - Theme.space24 * 2
        horizontalAlignment: Text.AlignHCenter
        textFormat: Text.PlainText
        text: root.line
        font.family: Theme.fontFamily
        font.pixelSize: 20
        // A window under the 960 minimum can be narrower than 20 characters.
        fontSizeMode: Text.HorizontalFit
        minimumPixelSize: 12
        color: Theme.textOnAccent
    }

    Text {
        objectName: "subtitleStripHint"
        visible: root.line.length === 0
        anchors.centerIn: parent
        width: parent.width - Theme.space24 * 2
        horizontalAlignment: Text.AlignHCenter
        elide: Text.ElideRight
        textFormat: Text.PlainText
        text: root.hint
        font: Theme.bodyFont
        color: Qt.alpha(Theme.textOnAccent, 0.5)
    }
}
