#pragma once

#include <QObject>
#include <QQmlEngine>

#include <memory>

class FFmpegSurface;
class PlayerEngine;
class PlaylistModel;

Q_MOC_INCLUDE("video/FFmpegSurface.h")
Q_MOC_INCLUDE("playback/PlayerEngine.h")
Q_MOC_INCLUDE("model/PlaylistModel.h")

class PlayPluginSession : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("PlayPlugin owns the playback session")

    Q_PROPERTY(PlayerEngine* engine READ engine CONSTANT)
    Q_PROPERTY(PlaylistModel* playlist READ playlist CONSTANT)
    Q_PROPERTY(bool playlistOpen READ playlistOpen WRITE setPlaylistOpen NOTIFY playlistOpenChanged)
    Q_PROPERTY(FFmpegSurface* activeSurface READ activeSurface NOTIFY activeSurfaceChanged)

public:
    explicit PlayPluginSession(std::unique_ptr<PlayerEngine> engine);
    ~PlayPluginSession() override;

    PlayerEngine* engine() const { return m_engine.get(); }
    PlaylistModel* playlist() const { return m_playlist.get(); }
    bool playlistOpen() const { return m_playlistOpen; }
    void setPlaylistOpen(bool open);
    FFmpegSurface* activeSurface() const;
    Q_INVOKABLE bool activateSurface(FFmpegSurface* surface);
    Q_INVOKABLE bool deactivateSurface(FFmpegSurface* surface);

    bool isClosing() const { return m_closing; }
    void beginClose();
    void shutdown();

signals:
    void playlistOpenChanged();
    void activeSurfaceChanged();

private:
    void suspendForNavigation();

    std::unique_ptr<PlayerEngine> m_engine;
    std::unique_ptr<PlaylistModel> m_playlist;
    quint64 m_bindingRevision = 0;
    bool m_resumePending = false;
    bool m_playlistOpen = false;
    bool m_closing = false;
    bool m_shutdown = false;
};
