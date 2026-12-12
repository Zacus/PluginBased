#include "playback/PlaybackContext.h"

#include "playback/PlayPluginSession.h"

#include <QScopedValueRollback>

PlaybackContext* PlaybackContext::create(QQmlEngine*, QJSEngine*)
{
    auto& context = instance();
    QQmlEngine::setObjectOwnership(&context, QQmlEngine::CppOwnership);
    return &context;
}

PlaybackContext& PlaybackContext::instance()
{
    static PlaybackContext context;
    return context;
}

PlayPluginSession* PlaybackContext::session() const
{
    return m_session.data();
}

bool PlaybackContext::install(PlayPluginSession* session)
{
    if (!session || m_clearing || session->isClosing())
        return false;
    if (m_session)
        return m_session == session;

    m_session = session;
    emit sessionChanged();
    return m_session == session && !session->isClosing();
}

void PlaybackContext::clear(PlayPluginSession* session)
{
    if (!session || m_session != session)
        return;

    QScopedValueRollback clearing(m_clearing, true);
    m_session.clear();
    emit sessionChanged();
}
