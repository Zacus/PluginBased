import QtQuick
import QtQuick.Controls.Basic
import "../../app/qml" as Host

Window {
    id: harness
    width: 900
    height: 600
    visible: true

    property string events: ""
    property bool popDuringActivation: false
    readonly property Item page: stack.currentItem && stack.currentItem !== home ? stack.currentItem : null
    readonly property Item plugin: page ? page.item : null
    readonly property bool settled: !stack.busy
    property int sequence: 0

    function push(url, load, animated) {
        stack.push(wrapper, { source: url, active: load },
                   animated ? StackView.PushTransition : StackView.Immediate)
    }

    function pop() {
        stack.pop(StackView.Immediate)
    }

    Component {
        id: wrapper
        Host.PluginPage {}
    }

    StackView {
        id: stack
        anchors.fill: parent
        initialItem: Item { id: home }
        pushEnter: Transition { NumberAnimation { property: "opacity"; from: 0; to: 1; duration: 80 } }
        pushExit: Transition { NumberAnimation { property: "opacity"; from: 1; to: 0; duration: 80 } }
    }
}
