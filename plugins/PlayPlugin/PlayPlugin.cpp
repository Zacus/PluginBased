#include "PlayPlugin.h"
#include "playback/PlayPluginSession.h"
#include "playback/PlaybackContext.h"
#include "playback/PlayerEngine.h"
#include "Logger.h"

// FFmpeg — C 库，必须用 extern "C" 包裹
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
}

// 编译期版本断言：要求 FFmpeg >= 5.0（libavutil major >= 57）
static_assert(LIBAVUTIL_VERSION_MAJOR >= 57,
    "FFmpeg >= 5.0 is required (libavutil major >= 57)");

// ─────────────────────────────────────────────────────────────────────────────
// 构造 / 析构
// ─────────────────────────────────────────────────────────────────────────────
PlayPlugin::PlayPlugin(QObject* parent)
    : QObject(parent)
{}

PlayPlugin::~PlayPlugin()
{
    shutdown();
}

// ─────────────────────────────────────────────────────────────────────────────
// 生命周期
// ─────────────────────────────────────────────────────────────────────────────
bool PlayPlugin::initialize()
{
    if (m_state != State::Idle)
        return m_state == State::Ready;

    m_state = State::Initializing;
    LOG_INFO("PlayPlugin::initialize()");
    m_session = std::make_unique<PlayPluginSession>(std::make_unique<PlayerEngine>());
    if (!PlaybackContext::instance().install(m_session.get()) || m_state == State::Closing) {
        finishShutdown();
        return false;
    }

    m_state = State::Ready;
    return true;
}

void PlayPlugin::shutdown()
{
    if (m_state == State::Idle || m_state == State::Closing)
        return;

    if (m_state == State::Initializing) {
        // The outer initialize() owns cleanup until sessionChanged() returns.
        m_state = State::Closing;
        m_session->beginClose();
        return;
    }
    finishShutdown();
}

void PlayPlugin::finishShutdown()
{
    m_state = State::Closing;
    LOG_INFO("PlayPlugin::shutdown()");
    m_session->beginClose();
    PlaybackContext::instance().clear(m_session.get());
    m_session->shutdown();
    m_session.reset();
    m_state = State::Idle;
}

// ─────────────────────────────────────────────────────────────────────────────
// QML UI
// ─────────────────────────────────────────────────────────────────────────────
QUrl PlayPlugin::qmlComponentUrl() const
{
    return QUrl(QStringLiteral("qrc:/PlayPlugin/qml/PlayPluginView.qml"));
}

QStringList PlayPlugin::translationResourcePaths(const QString& languageName) const
{
    if (languageName == QStringLiteral("zh_CN"))
        return { QStringLiteral(":/PlayPlugin/i18n/PlayPlugin_zh_CN.qm") };

    return {};
}
