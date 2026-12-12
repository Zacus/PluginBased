#pragma once

#include <QObject>
#include <QPointer>
#include <QQmlEngine>

class PlayPluginSession;
Q_MOC_INCLUDE("playback/PlayPluginSession.h")

// QML borrows a session published by the plugin. The context owns no player.
class PlaybackContext : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(PlayPluginSession* session READ session NOTIFY sessionChanged)

public:
    static PlaybackContext* create(QQmlEngine*, QJSEngine*);
    static PlaybackContext& instance();

    PlayPluginSession* session() const;
    bool install(PlayPluginSession* session);
    void clear(PlayPluginSession* session);

signals:
    void sessionChanged();

private:
    PlaybackContext() = default;

    QPointer<PlayPluginSession> m_session;
    bool m_clearing = false;
};
