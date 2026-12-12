#include "playback/PlayPluginSession.h"

#include "model/PlaylistModel.h"
#include "playback/PlayerEngine.h"
#include "video/FFmpegSurface.h"

#include <QPointer>

#include <utility>

PlayPluginSession::PlayPluginSession(std::unique_ptr<PlayerEngine> engine)
    : m_engine(std::move(engine))
    , m_playlist(std::make_unique<PlaylistModel>())
{
    Q_ASSERT(m_engine && !m_engine->parent());
    QQmlEngine::setObjectOwnership(this, QQmlEngine::CppOwnership);
    QQmlEngine::setObjectOwnership(m_engine.get(), QQmlEngine::CppOwnership);
    QQmlEngine::setObjectOwnership(m_playlist.get(), QQmlEngine::CppOwnership);

    connect(m_playlist.get(), &PlaylistModel::currentMediaRequested, this, [this](const QUrl& url) {
        if (activeSurface())
            m_engine->open(url);
    });
    connect(m_engine.get(), &PlayerEngine::surfaceLost,
            this, &PlayPluginSession::suspendForNavigation);
    // A replacement media always leaves Paused. Its intent cannot be inherited.
    connect(m_engine.get(), &PlayerEngine::playbackStateChanged, this, [this](int state) {
        if (state != PlayerEngine::Paused)
            m_resumePending = false;
    });
    connect(m_engine.get(), &PlayerEngine::endOfMedia, this, [this] {
        m_resumePending = false;
    });
}

PlayPluginSession::~PlayPluginSession()
{
    shutdown();
}

void PlayPluginSession::setPlaylistOpen(bool open)
{
    if (m_closing || m_playlistOpen == open)
        return;

    m_playlistOpen = open;
    emit playlistOpenChanged();
}

FFmpegSurface* PlayPluginSession::activeSurface() const
{
    return m_closing ? nullptr : m_engine->surface();
}

bool PlayPluginSession::activateSurface(FFmpegSurface* surface)
{
    if (!surface || m_closing)
        return false;
    if (activeSurface() == surface)
        return true;

    QPointer<PlayPluginSession> self(this);
    QPointer<FFmpegSurface> target(surface);
    if (auto* previous = activeSurface()) {
        const auto revision = m_bindingRevision;
        if (!deactivateSurface(previous) || !self || m_closing || !target
            || m_bindingRevision != revision + 1)
            return false;
    }

    const auto revision = ++m_bindingRevision;
    const auto stillActive = [&] {
        return self && target && revision == m_bindingRevision && activeSurface() == target;
    };
    if (!m_engine->attachSurface(target) || !stillActive())
        return false;

    emit activeSurfaceChanged();
    if (!stillActive())
        return false;

    if (std::exchange(m_resumePending, false) && m_engine->canResumeAfterNavigation())
        m_engine->play();
    return stillActive();
}

bool PlayPluginSession::deactivateSurface(FFmpegSurface* surface)
{
    if (!surface || activeSurface() != surface || !m_engine->detachSurface(surface))
        return false;

    suspendForNavigation();
    return true;
}

void PlayPluginSession::suspendForNavigation()
{
    if (m_closing)
        return;

    const auto revision = ++m_bindingRevision;
    QPointer<PlayPluginSession> self(this);
    if (m_engine->playbackState() == PlayerEngine::Playing) {
        m_resumePending = true;
        m_engine->pause();
    }
    if (self && revision == m_bindingRevision)
        emit activeSurfaceChanged();
}

void PlayPluginSession::beginClose()
{
    if (m_closing)
        return;

    const bool wasBound = activeSurface() != nullptr;
    m_closing = true;
    ++m_bindingRevision;
    m_resumePending = false;
    m_engine->beginClose();
    if (wasBound)
        emit activeSurfaceChanged();
}

void PlayPluginSession::shutdown()
{
    if (m_shutdown)
        return;

    m_shutdown = true;
    beginClose();
    m_engine->stop();
}
