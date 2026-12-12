#pragma once

#include "IAppPlugin.h"

#include <QObject>
#include <QUrl>

#include <memory>

class PlayPluginSession;

// 插件独占播放会话。页面只在激活期间绑定视频输出。
class PlayPlugin : public QObject, public IAppPlugin
{
    Q_OBJECT
    Q_INTERFACES(IAppPlugin)
    Q_PLUGIN_METADATA(IID IAppPlugin_IID FILE "PlayPlugin.json")

public:
    explicit PlayPlugin(QObject* parent = nullptr);
    ~PlayPlugin() override;

    // ── 元信息 ────────────────────────────────────────────────────────────
    QString id()          const override { return QStringLiteral("play"); }
    QString name()        const override { return QStringLiteral("PlayPlugin"); }
    QString version()     const override { return QStringLiteral("1.0.0"); }
    QString description() const override { return tr("Built-in player: video + playlist"); }
    QString cardIcon()    const override { return QStringLiteral("▶"); }
    QString cardName()    const override { return tr("Video Player"); }

    // ── 生命周期 ──────────────────────────────────────────────────────────
    bool initialize() override;
    void shutdown() override;

    // ── QML UI ────────────────────────────────────────────────────────────
    bool hasQmlUI()        const override { return true; }
    QUrl qmlComponentUrl() const override;
    QStringList translationResourcePaths(const QString& languageName) const override;

private:
    enum class State { Idle, Initializing, Ready, Closing };
    void finishShutdown();

    State m_state = State::Idle;
    std::unique_ptr<PlayPluginSession> m_session;
};
