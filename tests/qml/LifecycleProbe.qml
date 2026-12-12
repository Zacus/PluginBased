import QtQuick

Item {
    property var recorder: Window.window
    property int number: 0

    function setHostActive(active) {
        if (!number) {
            recorder = Window.window
            number = ++recorder.sequence
        }
        recorder.events += number + ":" + active + ","
        if (active && recorder.popDuringActivation)
            recorder.pop()
    }
}
