import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import DvrPlayer 1.0

ApplicationWindow {
    id: root
    width: 360; height: 640
    visible: true
    title: "StreamRec v0.1"
    color: "#eef1f5"

    property int pageIdx: 0
    property bool driving: RecEngine.statusText === "DRIVING"
    property bool busy: RecEngine.statusText === "PREPARING"
    property string currentUrl: ""   // 当前正在播放/上次播放的文件

    function addLog(line) {
        var ts = Qt.formatDateTime(new Date(), "hh:mm:ss")
        log.text = ts + " " + line + "\n" + log.text
        var lines = log.text.split("\n")
        if (lines.length > 60) log.text = lines.slice(0, 60).join("\n")
    }

    Component.onCompleted: addLog("StreamRec ready")

    Connections {
        target: RecEngine
        function onStatusChanged(text) {
            addLog("[state] " + text)
            if (text === "IDLE") {
                previewImg.source = ""
                previewHint.visible = true
            }
        }
        function onLogMessage(msg) { addLog(msg) }
        function onErrorOccurred(msg) { addLog("[error] " + msg) }
        function onSegmentFinished(name, durUs, bytes) {
            addLog("[seg] " + name + " " + (durUs / 1000000.0).toFixed(1) + "s "
                   + (bytes / 1048576.0).toFixed(1) + "MB")
            playList.reload()
        }
        function onStreamUrlChanged(url) { addLog("[stream] " + url) }
        function onStreamProtocolChanged(p) { addLog("[settings] protocol = " + p) }
        function onPushStatusChanged(status) {
            pushLabel.text = "推流: " + (status && status.length ? status : "未启动")
        }
        function onPreviewUrlChanged(url) { previewImg.source = url }
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 12
        spacing: 10

        // ================= 顶部页签 =================
        RowLayout {
            Layout.fillWidth: true
            spacing: 8
            Repeater {
                model: [ { t: "◉ 录像" }, { t: "▶ 回归" }, { t: "⚙ 设置" } ]
                delegate: Button {
                    text: modelData.t
                    checkable: true
                    checked: root.pageIdx === index
                    Layout.preferredWidth: (root.width - 24 - 16) / 3
                    height: 44
                    onClicked: root.pageIdx = index
                    background: Rectangle {
                        radius: 8
                        color: parent.checked ? "#7ec8f0" : "#ffffff"
                        border.color: "#dde3ea"
                    }
                    contentItem: Text {
                        text: parent.text
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                        font.pixelSize: 15
                        font.bold: parent.checked
                        color: parent.checked ? "#ffffff" : "#3a4450"
                    }
                }
            }
        }

        StackLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            currentIndex: root.pageIdx

            // ================= 页0：录像 =================
            Rectangle {
                Layout.fillWidth: true
                Layout.fillHeight: true
                color: "transparent"

                ColumnLayout {
                    anchors.fill: parent
                    anchors.margins: 8
                    spacing: 10

                    Rectangle {
                        id: previewArea
                        Layout.fillWidth: true
                        Layout.preferredHeight: 300
                        color: "#000000"
                        radius: 8
                        clip: true

                        Image {
                            id: previewImg
                            anchors.fill: parent
                            fillMode: Image.PreserveAspectCrop
                            source: RecEngine.previewUrl
                            visible: root.driving
                        }
                        Text {
                            id: previewHint
                            anchors.centerIn: parent
                            text: root.driving ? "" : "点击「开始录像」开启预览"
                            color: "#888888"
                            font.pixelSize: 14
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 10

                        Button {
                            id: recBtn
                            Layout.fillWidth: true
                            Layout.preferredHeight: 52
                            text: root.driving ? "关闭录像" : "开始录像"
                            enabled: !root.busy
                            onClicked: {
                                if (root.driving) {
                                    root.addLog("[ui] 关闭录像")
                                    RecEngine.stop()
                                } else {
                                    root.addLog("[ui] 开始录像")
                                    previewHint.visible = false
                                    RecEngine.start()
                                }
                            }
                            background: Rectangle {
                                radius: 8
                                color: !parent.enabled ? "#d8dde4"
                                                       : root.driving ? "#4a5568" : "#7ec8f0"
                            }
                            contentItem: Text {
                                text: parent.text
                                horizontalAlignment: Text.AlignHCenter
                                verticalAlignment: Text.AlignVCenter
                                font.pixelSize: 16
                                color: parent.enabled ? "#ffffff" : "#9aa2ad"
                            }
                        }

                        Button {
                            id: lockBtn
                            Layout.preferredWidth: 120
                            Layout.preferredHeight: 52
                            text: "锁定当前段"
                            enabled: root.driving
                            onClicked: {
                                root.addLog("[ui] 锁定当前段")
                                RecEngine.lockCurrentSegment()
                            }
                            background: Rectangle {
                                radius: 8
                                color: parent.enabled ? "#f0a020" : "#d8dde4"
                            }
                            contentItem: Text {
                                text: parent.text
                                horizontalAlignment: Text.AlignHCenter
                                verticalAlignment: Text.AlignVCenter
                                font.pixelSize: 15
                                color: parent.enabled ? "#ffffff" : "#9aa2ad"
                            }
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        Item { Layout.fillWidth: true }
                        Text {
                            id: pushLabel
                            text: "推流: " + (RecEngine.pushStatus && RecEngine.pushStatus.length
                                             ? RecEngine.pushStatus : "未启动")
                            font.pixelSize: 13
                            color: "#c07020"
                        }
                    }

                    Rectangle {
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        color: "#ffffff"
                        radius: 8
                        border.color: "#dde3ea"
                        clip: true

                        ScrollView {
                            anchors.fill: parent
                            anchors.margins: 6
                            TextArea {
                                id: log
                                readOnly: true
                                wrapMode: TextArea.Wrap
                                font.pixelSize: 11
                                color: "#3a4450"
                                text: ""
                            }
                        }
                    }
                }
            }

            // ================= 页1：回归（回放） =================
            Rectangle {
                Layout.fillWidth: true
                Layout.fillHeight: true
                color: "transparent"

                ColumnLayout {
                    anchors.fill: parent
                    spacing: 10

                    Rectangle {
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        color: "#000000"
                        radius: 8
                        clip: true

                        VideoPlayer {
                            id: player
                            anchors.fill: parent
                            anchors.bottomMargin: 64
                            onStateChanged: {
                                if (state === "EOF") root.addLog("[player] 播放结束")
                            }
                        }

                        Text {
                            anchors.centerIn: parent
                            text: player.state === "IDLE" && player.durationMs === 0
                                  ? "点击下方列表中的视频进行播放" : ""
                            color: "#aaaaaa"
                            font.pixelSize: 16
                        }

                        Button {
                            anchors.top: parent.top
                            anchors.right: parent.right
                            anchors.margins: 10
                            visible: player.state !== "IDLE"
                            text: "✕"
                            width: 40; height: 40
                            onClicked: player.stop()
                            background: Rectangle { radius: 8; color: "#66000000" }
                            contentItem: Text {
                                text: parent.text; color: "#ffffff"
                                horizontalAlignment: Text.AlignHCenter
                                verticalAlignment: Text.AlignVCenter
                            }
                        }

                        RowLayout {
                            anchors.left: parent.left
                            anchors.right: parent.right
                            anchors.bottom: parent.bottom
                            anchors.margins: 10
                            spacing: 10

                            Button {
                                Layout.preferredWidth: 88
                                Layout.preferredHeight: 44
                                text: player.state === "PAUSED" ? "▶ 播放" : "⏸ 暂停"
                                enabled: player.durationMs > 0
                                onClicked: player.state === "PAUSED" ? player.play() : player.pause()
                                background: Rectangle {
                                    radius: 8
                                    color: parent.enabled ? "#4a5568" : "#d8dde4"
                                }
                                contentItem: Text {
                                    text: parent.text
                                    horizontalAlignment: Text.AlignHCenter
                                    verticalAlignment: Text.AlignVCenter
                                    font.pixelSize: 13
                                    color: parent.enabled ? "#ffffff" : "#9aa2ad"
                                }
                            }

                            Button {
                                Layout.preferredWidth: 60
                                Layout.preferredHeight: 44
                                text: "↻ 重播"
                                enabled: root.currentUrl.length > 0
                                onClicked: {
                                    root.addLog("[play] 重播")
                                    player.stop()
                                    player.open(root.currentUrl)
                                }
                                background: Rectangle {
                                    radius: 8
                                    color: parent.enabled ? "#f0a020" : "#d8dde4"
                                }
                                contentItem: Text {
                                    text: parent.text
                                    horizontalAlignment: Text.AlignHCenter
                                    verticalAlignment: Text.AlignVCenter
                                    font.pixelSize: 13
                                    color: parent.enabled ? "#ffffff" : "#9aa2ad"
                                }
                            }

                            Slider {
                                id: seekBar
                                Layout.fillWidth: true
                                from: 0
                                to: Math.max(player.durationMs, 1)
                                value: player.positionMs
                                enabled: player.durationMs > 0
                                onMoved: player.seek(value)
                            }

                            Label {
                                color: "#ffffff"
                                font.pixelSize: 12
                                text: fmt(player.positionMs) + " / " + fmt(player.durationMs)
                                function fmt(ms) {
                                    var s = Math.floor(ms / 1000)
                                    return Math.floor(s / 60) + ":" + (s % 60 < 10 ? "0" : "") + (s % 60)
                                }
                            }
                        }
                    }

                    // ---------- 文件列表 ----------
                    Rectangle {
                        Layout.fillWidth: true
                        Layout.preferredHeight: 180
                        color: "#ffffff"
                        radius: 8
                        border.color: "#dde3ea"
                        clip: true

                        Text {
                            anchors.centerIn: parent
                            text: playList.count === 0 ? "暂无录像文件" : ""
                            color: "#aaaaaa"
                            font.pixelSize: 15
                        }

                        ListView {
                            id: playList
                            anchors.fill: parent
                            anchors.margins: 4
                            spacing: 4
                            model: Playback ? Playback.list() : []
                            function reload() { model = Playback.list() }

                            delegate: Rectangle {
                                id: itemRoot
                                width: playList.width
                                height: 52
                                radius: 8

                                // ★ 当前选中（正在播放）的项 → 深色底
                                property bool isSelected: root.currentUrl === modelData.url
                                color: isSelected ? "#2c3e50"
                                                  : (nameMa.containsMouse ? "#e8eef6" : "#ffffff")
                                border.color: isSelected ? "#2c3e50" : "#dde3ea"

                                MouseArea {
                                    id: nameMa
                                    anchors.fill: parent
                                    hoverEnabled: true
                                    onClicked: {
                                        root.addLog("[play] 打开 " + modelData.name + " url=" + modelData.url)
                                        root.currentUrl = modelData.url
                                        player.stop()
                                        player.open(modelData.url)
                                    }
                                }

                                ColumnLayout {
                                    anchors.verticalCenter: parent.verticalCenter
                                    anchors.left: parent.left
                                    anchors.leftMargin: 8
                                    spacing: 0

                                    Text {
                                        text: (index + 1) + ". "
                                              + (modelData.locked ? "🔒 " : "") + modelData.name
                                        font.pixelSize: 13
                                        color: itemRoot.isSelected ? "#ffffff" : "#3a4450"
                                        elide: Text.ElideMiddle
                                        Layout.preferredWidth: playList.width - 120
                                    }
                                    Text {
                                        text: modelData.modified + " " + modelData.sizeMB + "MB"
                                              + (modelData.locked ? " 🔒锁定" : "")
                                        font.pixelSize: 10
                                        color: itemRoot.isSelected ? "#b0bec5" : "#8a94a0"
                                    }
                                }

                                Button {
                                    anchors.verticalCenter: parent.verticalCenter
                                    anchors.right: parent.right
                                    anchors.rightMargin: 8
                                    text: "删除"
                                    flat: true
                                    onClicked: {
                                        if (root.currentUrl === modelData.url) root.currentUrl = ""
                                        Playback.remove(modelData.path)
                                        root.addLog("[play] 已删除 " + modelData.name)
                                        playList.reload()
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // ================= 页2：设置 =================
            Rectangle {
                Layout.fillWidth: true
                Layout.fillHeight: true
                color: "transparent"

                ColumnLayout {
                    anchors.fill: parent
                    anchors.margins: 8
                    spacing: 12

                    Text { text: "推流 (RTSP/RTMP)"; font.pixelSize: 15; font.bold: true; color: "#3a4450" }

                    // ★ 推流协议选择：切换时同步输入框前缀与默认端口
                    RowLayout {
                        Layout.fillWidth: true
                        Text { text: "推流协议"; font.pixelSize: 13; Layout.preferredWidth: 90 }
                        ComboBox {
                            id: protoBox
                            Layout.fillWidth: true
                            model: ["RTSP", "RTMP"]
                            currentIndex: RecEngine.streamProtocol === "RTMP" ? 1 : 0
                            onActivated: {
                                RecEngine.streamProtocol = model[currentIndex]
                                // ① 去掉已有协议前缀
                                var t = urlField.text.trim().replace(/^rt[s]p:\/\//, "")
                                // ② 按新协议替换默认端口：8554 ↔ 1935
                                if (currentIndex === 1) t = t.replace(":8554", ":1935")
                                else t = t.replace(":1935", ":8554")
                                // ③ 更新输入框
                                urlField.text = t
                                root.addLog("[ui] 协议切换为 " + model[currentIndex])
                            }
                            font.pixelSize: 12
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        Text { text: "推流地址"; font.pixelSize: 13; Layout.preferredWidth: 90 }
                        TextField {
                            id: urlField
                            Layout.fillWidth: true
                            // ★ 初始显示剥掉保存串里的前缀，框内统一只填 host:port/path
                            Component.onCompleted: text = RecEngine.streamUrl.replace(/^rt[s]p:\/\//, "")
                            font.pixelSize: 12
                            placeholderText: "192.168.10.8:8554/live（前缀自动按协议添加）"
                        }
                    }

                    Button {
                        text: "保存推流设置"
                        Layout.fillWidth: true
                        height: 48
                        onClicked: {
                            root.addLog("[ui] 保存推流设置")
                            RecEngine.streamProtocol = protoBox.model[protoBox.currentIndex]
                            RecEngine.streamUrl = urlField.text.trim()
                            urlField.text = RecEngine.streamUrl.replace(/^rt[s]p:\/\//, "")
                            root.addLog("[settings] streamUrl = " + RecEngine.streamUrl)
                        }
                        background: Rectangle { radius: 8; color: "#4a5568" }
                        contentItem: Text {
                            text: parent.text
                            horizontalAlignment: Text.AlignHCenter
                            verticalAlignment: Text.AlignVCenter
                            font.pixelSize: 15
                            color: "#ffffff"
                        }
                    }

                    // 已保存地址卡片：高度随内容自适应，URL 不溢出框外
                    Rectangle {
                        Layout.fillWidth: true
                        implicitHeight: savedCol.implicitHeight + 16
                        radius: 8
                        color: "#f4f7fb"
                        border.color: "#dde3ea"

                        ColumnLayout {
                            id: savedCol
                            anchors.left: parent.left
                            anchors.right: parent.right
                            anchors.top: parent.top
                            anchors.margins: 8
                            spacing: 4

                            Text {
                                text: "已保存的推流配置："
                                font.pixelSize: 12
                                color: "#8a94a0"
                            }
                            Text {
                                id: savedLabel
                                Layout.fillWidth: true
                                text: {
                                    var p = RecEngine.streamProtocol || "RTSP"
                                    var u = (RecEngine.streamUrl && RecEngine.streamUrl.length)
                                            ? RecEngine.streamUrl : "（尚未保存）"
                                    var prefix = (p === "RTMP") ? "rtmp://" : "rtsp://"
                                    return p + " → " + prefix + u.replace(/^rt[s]p:\/\//, "")
                                }
                                font.pixelSize: 13
                                color: (RecEngine.streamUrl && RecEngine.streamUrl.length)
                                       ? "#2e7d32" : "#c04030"
                                wrapMode: Text.WrapAnywhere
                            }
                        }
                    }

                    Text {
                        text: "说明：\n· RTSP 默认端口 8554，RTMP 默认端口 1935\n"
                              + "· 地址可不带协议前缀，启动推流时按所选协议自动添加\n"
                              + "· 切换协议时端口自动跟随（8554 ↔ 1935）\n"
                              + "· 推流在录像开始后自动连接"
                        font.pixelSize: 12
                        color: "#8a94a0"
                        Layout.fillWidth: true
                        wrapMode: Text.Wrap
                    }

                    Item { Layout.fillHeight: true }

                    Text {
                        text: "v0.1 视频保存于 app 私有目录 files/records/ 下\nnormal/ = 普通段  event/ = 锁定段"
                        font.pixelSize: 11
                        color: "#8a94a0"
                        Layout.alignment: Qt.AlignHCenter
                        horizontalAlignment: Text.AlignHCenter
                    }
                }
            }
        }
    }
}
