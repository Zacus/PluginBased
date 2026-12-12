import QtQuick
import QtQuick.Controls.Basic

Item {
    id: root

    property alias source: loader.source
    property alias active: loader.active
    readonly property alias status: loader.status
    readonly property alias item: loader.item

    property Item notifiedItem: null
    readonly property Item activeItem: StackView.status === StackView.Active
                                       && StackView.view && StackView.view.currentItem === root
                                       && !StackView.view.busy && loader.status === Loader.Ready
                                       ? loader.item : null

    function deactivate() {
        const previous = notifiedItem
        notifiedItem = null
        if (previous)
            previous.setHostActive(false)
    }

    function activate() {
        const target = activeItem
        if (target && !notifiedItem && typeof target.setHostActive === "function") {
            notifiedItem = target
            target.setHostActive(true)
        }
    }

    onActiveItemChanged: {
        if (notifiedItem && notifiedItem !== activeItem)
            deactivate()
        // 立即返回会同步结束入栈动画，下一轮再确认页面仍在栈顶。
        if (activeItem)
            Qt.callLater(activate)
    }

    Component.onDestruction: deactivate()

    Loader {
        id: loader
        anchors.fill: parent
    }
}
