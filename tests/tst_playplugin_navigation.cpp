#include "IAppPlugin.h"

#include <QPluginLoader>
#include <QPointer>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QtTest>

#include <memory>
#include <utility>

namespace {

QObject* objectProperty(QObject* source, const char* property)
{
    return source->property(property).value<QObject*>();
}

} // namespace

class PlayPluginNavigationTest : public QObject
{
    Q_OBJECT

private:
    QObject* page() const { return objectProperty(m_root.get(), "plugin"); }

    bool push(bool animated = false)
    {
        if (!m_root) {
            const auto url = QUrl::fromLocalFile(
                QStringLiteral(TEST_SOURCE_DIR "/tests/qml/PluginNavigationHarness.qml"));
            QQmlComponent component(m_engine.get(), url);
            if (component.isReady())
                m_root.reset(component.create());
            if (!m_root) {
                m_warnings.append(component.errorString());
                return false;
            }
        }
        return QMetaObject::invokeMethod(m_root.get(), "push",
            Q_ARG(QVariant, m_plugin->qmlComponentUrl()),
            Q_ARG(QVariant, true), Q_ARG(QVariant, animated))
            && page() && page()->objectName() == QStringLiteral("playPluginView");
    }

    void pop()
    {
        QVERIFY(QMetaObject::invokeMethod(m_root.get(), "pop"));
    }

    void setHostActive(QObject* view, bool active)
    {
        QVERIFY(QMetaObject::invokeMethod(view, "setHostActive", Q_ARG(QVariant, active)));
    }

    void append(QObject* playlist, const QUrl& url)
    {
        QVERIFY(QMetaObject::invokeMethod(playlist, "append", Q_ARG(QUrl, url)));
    }

    std::unique_ptr<QObject> createObserver()
    {
        QQmlComponent component(m_engine.get());
        component.setData(R"(
            import QtQml
            import PlayPlugin 1.0
            QtObject {
                readonly property QtObject session: PlaybackContext.session ?? null
            }
        )", QUrl());
        return std::unique_ptr<QObject>(component.create());
    }

private slots:
    void initTestCase()
    {
        QQuickStyle::setStyle("Basic");
        m_loader.setFileName(QStringLiteral(PLAYPLUGIN_LIBRARY));
        m_plugin = qobject_cast<IAppPlugin*>(m_loader.instance());
        QVERIFY2(m_plugin, qPrintable(m_loader.errorString()));
        QVERIFY(m_plugin->initialize());
        QVERIFY(m_plugin->initialize());

        m_engine = std::make_unique<QQmlEngine>();
        m_engine->addImportPath(QStringLiteral(TEST_BUILD_DIR));
        connect(m_engine.get(), &QQmlEngine::warnings, this,
                [this](const QList<QQmlError>& warnings) {
                    for (const auto& warning : warnings)
                        m_warnings.append(warning.toString());
                });
    }

    void cleanupTestCase()
    {
        m_engine.reset();
        if (m_plugin)
            m_plugin->shutdown();
        m_loader.unload();
    }

    void cleanup()
    {
        m_root.reset();
        m_plugin->shutdown();
        QVERIFY(m_plugin->initialize());
        const auto warnings = std::exchange(m_warnings, QStringList{});
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
    }

    void pluginOwnsSession()
    {
        auto first = createObserver();
        QVERIFY(first);
        QPointer<QObject> session = objectProperty(first.get(), "session");
        QVERIFY(session);
        QPointer<QObject> engine = objectProperty(session, "engine");
        QPointer<QObject> playlist = objectProperty(session, "playlist");
        QVERIFY(engine && playlist);
        for (auto* object : { session.data(), engine.data(), playlist.data() })
            QCOMPARE(QQmlEngine::objectOwnership(object), QQmlEngine::CppOwnership);

        first.reset();
        m_engine->collectGarbage();
        auto second = createObserver();
        QVERIFY(second);
        QVERIFY(session && engine && playlist);
        QCOMPARE(objectProperty(second.get(), "session"), session.data());
        QCOMPARE(objectProperty(session, "engine"), engine.data());
        QCOMPARE(objectProperty(session, "playlist"), playlist.data());

        QQmlComponent external(m_engine.get());
        external.setData("import PlayPlugin 1.0\nPlayerEngine {}", QUrl());
        std::unique_ptr<QObject> standalone(external.create());
        QVERIFY2(standalone, qPrintable(external.errorString()));
        QVERIFY(standalone.get() != engine);
        QCOMPARE(objectProperty(session, "engine"), engine.data());
        standalone.reset();
        QCOMPARE(objectProperty(second.get(), "session"), session.data());

        m_plugin->shutdown();
        m_plugin->shutdown();
        QVERIFY(!objectProperty(second.get(), "session"));
        QVERIFY(!session && !engine && !playlist);
        QVERIFY(m_plugin->initialize());
        QVERIFY(objectProperty(second.get(), "session"));
    }

    void realPageRoundTrip()
    {
        QVERIFY2(push(), qPrintable(m_warnings.join('\n')));
        QTRY_VERIFY(page()->property("interactive").toBool());
        QPointer<QObject> oldPage = page();
        QPointer<QObject> oldSurface = page()->findChild<QObject*>("videoSurface");
        auto* bar = page()->findChild<QObject*>("controlBar");
        QVERIFY(oldSurface && bar);

        QPointer<QObject> session = objectProperty(page(), "session");
        QVERIFY(session);
        QCOMPARE(objectProperty(session, "activeSurface"), oldSurface.data());
        QPointer<QObject> engine = objectProperty(session, "engine");
        QPointer<QObject> playlist = objectProperty(session, "playlist");
        QVERIFY(engine && playlist);
        QSignalSpy requested(playlist, SIGNAL(currentMediaRequested(QUrl)));
        QVERIFY(requested.isValid());
        const auto first = QUrl::fromLocalFile("/tmp/first.mov");
        const auto second = QUrl::fromLocalFile("/tmp/second.mov");
        append(playlist, first);
        append(playlist, second);
        QVERIFY(engine->setProperty("volume", 0.35f));
        QVERIFY(engine->setProperty("muted", true));
        QVERIFY(engine->setProperty("playbackRate", 1.5));
        QVERIFY(QMetaObject::invokeMethod(bar, "playlistRequested"));
        QCOMPARE(bar->property("volume").toFloat(), 0.35f);
        QVERIFY(bar->property("playlistOpen").toBool());

        pop();
        QTRY_VERIFY(!oldPage && !oldSurface);
        QVERIFY(session && engine && playlist);
        QVERIFY(!objectProperty(session, "activeSurface"));
        QVERIFY2(push(), qPrintable(m_warnings.join('\n')));
        QTRY_VERIFY(page()->property("interactive").toBool());
        auto* surface = page()->findChild<QObject*>("videoSurface");
        bar = page()->findChild<QObject*>("controlBar");
        auto* drawer = page()->findChild<QQuickItem*>("playlistDrawer");
        auto* list = page()->findChild<QObject*>("playlistView");
        QVERIFY(surface && bar && drawer && list);
        QCOMPARE(objectProperty(page(), "session"), session.data());
        QCOMPARE(objectProperty(session, "activeSurface"), surface);
        QCOMPARE(objectProperty(session, "engine"), engine.data());
        QCOMPARE(objectProperty(session, "playlist"), playlist.data());
        QCOMPARE(objectProperty(list, "playlistModel"), playlist.data());
        QCOMPARE(playlist->property("count").toInt(), 2);
        QCOMPARE(playlist->property("currentIndex").toInt(), -1);
        for (int i = 0; i < 2; ++i) {
            QUrl actual;
            QVERIFY(QMetaObject::invokeMethod(playlist, "urlAt", Q_RETURN_ARG(QUrl, actual),
                                               Q_ARG(int, i)));
            QCOMPARE(actual, i == 0 ? first : second);
        }
        QCOMPARE(requested.count(), 0);
        QVERIFY(!objectProperty(engine, "currentMedia"));
        QCOMPARE(bar->property("volume").toFloat(), 0.35f);
        QVERIFY(bar->property("muted").toBool());
        QCOMPARE(bar->property("playbackRate").toDouble(), 1.5);
        QVERIFY(!bar->property("canChangeRate").toBool());
        QVERIFY(bar->property("playlistOpen").toBool());
        QVERIFY(session->property("playlistOpen").toBool());
        QTRY_COMPARE(drawer->x(), drawer->parentItem()->width() - drawer->width());
    }

    void accessibleVolumeRoundTrip()
    {
        QVERIFY2(push(), qPrintable(m_warnings.join('\n')));
        QTRY_VERIFY(page()->property("interactive").toBool());
        auto* session = objectProperty(page(), "session");
        auto* engine = objectProperty(session, "engine");
        QPointer<QObject> slider = page()->findChild<QObject*>("volumeSlider");
        QVERIFY(slider && engine);
        // Accessibility actions set the control value without emitting moved().
        QVERIFY(slider->setProperty("value", 0.35));
        QCOMPARE(engine->property("volume").toFloat(), 0.35f);
        QVERIFY(engine->setProperty("muted", true));
        QCOMPARE(slider->property("value").toDouble(), 0.0);
        QCOMPARE(engine->property("volume").toFloat(), 0.35f);
        pop();
        QTRY_VERIFY(!slider);
        QVERIFY2(push(), qPrintable(m_warnings.join('\n')));
        QTRY_VERIFY(page()->property("interactive").toBool());
        slider = page()->findChild<QObject*>("volumeSlider");
        QVERIFY(slider);
        QCOMPARE(slider->property("value").toDouble(), 0.0);
        QVERIFY(engine->setProperty("muted", false));
        QCOMPARE(slider->property("value").toFloat(), 0.35f);
    }

    void inactivePageCannotIssueCommands()
    {
        auto observer = createObserver();
        QVERIFY(observer);
        auto* session = objectProperty(observer.get(), "session");
        QVERIFY(session);
        QSignalSpy bindings(session, SIGNAL(activeSurfaceChanged()));
        QVERIFY(bindings.isValid());
        QVERIFY2(push(true), qPrintable(m_warnings.join('\n')));
        QPointer<QObject> cancelled = page();
        QVERIFY(!cancelled->property("interactive").toBool());
        pop();
        QTRY_VERIFY(!cancelled);
        QCOMPARE(bindings.count(), 0);

        QVERIFY2(push(), qPrintable(m_warnings.join('\n')));
        QTRY_VERIFY(page()->property("interactive").toBool());
        auto* bar = page()->findChild<QObject*>("controlBar");
        auto* dialog = page()->findChild<QObject*>("fileDialog");
        auto* list = page()->findChild<QObject*>("playlistView");
        auto* slider = page()->findChild<QQuickItem*>("seekBar");
        auto* window = qobject_cast<QQuickWindow*>(m_root.get());
        QVERIFY(bar && dialog && list && slider && window);
        auto* playlist = objectProperty(session, "playlist");
        auto* engine = objectProperty(session, "engine");
        QVERIFY(playlist && engine);
        append(playlist, QUrl::fromLocalFile("/tmp/first.mov"));
        QSignalSpy requested(playlist, SIGNAL(currentMediaRequested(QUrl)));
        QSignalSpy seeks(bar, SIGNAL(seekRequested(double)));
        QVERIFY(seeks.isValid() && requested.isValid());

        // Stage a pending selection without opening a native platform dialog.
        QVERIFY(dialog->setProperty("issuingSession", page()->property("session")));
        QVERIFY(bar->setProperty("duration", 60000.0));
        QTRY_VERIFY(slider->width() > 0 && slider->isEnabled());
        const auto point = slider->mapToScene(slider->boundingRect().center()).toPoint();
        QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, point);
        QVERIFY(slider->property("pressed").toBool());
        setHostActive(page(), false);
        QVERIFY(!page()->property("interactive").toBool());
        QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, point);
        QCOMPARE(seeks.count(), 0);
        QVERIFY(!objectProperty(dialog, "issuingSession"));
        QVERIFY(QMetaObject::invokeMethod(dialog, "accepted"));
        QVERIFY(QMetaObject::invokeMethod(list, "selectItem", Q_ARG(QVariant, 0)));
        QVERIFY(QMetaObject::invokeMethod(bar, "nextRequested"));
        QVERIFY(QMetaObject::invokeMethod(bar, "volumeRequested", Q_ARG(double, 0.3)));
        QVERIFY(QMetaObject::invokeMethod(bar, "playlistRequested"));
        QCOMPARE(playlist->property("count").toInt(), 1);
        QCOMPARE(playlist->property("currentIndex").toInt(), -1);
        QCOMPARE(requested.count(), 0);
        QCOMPARE(engine->property("volume").toFloat(), 1.0f);
        QVERIFY(!session->property("playlistOpen").toBool());
        setHostActive(page(), true);
        QVERIFY(QMetaObject::invokeMethod(dialog, "accepted"));
        QCOMPARE(playlist->property("count").toInt(), 1);
    }

    void contextReplacement()
    {
        QVERIFY2(push(), qPrintable(m_warnings.join('\n')));
        QTRY_VERIFY(page()->property("interactive").toBool());
        auto* list = page()->findChild<QObject*>("playlistView");
        auto* bar = page()->findChild<QQuickItem*>("controlBar");
        auto* surface = page()->findChild<QObject*>("videoSurface");
        QVERIFY(list && bar && surface);
        QPointer<QObject> oldSession = objectProperty(page(), "session");
        QSignalSpy interaction(page(), SIGNAL(interactiveChanged()));
        QVERIFY(interaction.isValid());
        m_plugin->shutdown();
        QVERIFY(!oldSession && !objectProperty(page(), "session"));
        QVERIFY(!objectProperty(list, "playlistModel"));
        QVERIFY(!page()->property("interactive").toBool() && !bar->isEnabled());
        QVERIFY(m_plugin->initialize());
        QVERIFY(m_plugin->initialize());
        QTRY_VERIFY(page()->property("interactive").toBool());
        auto* session = objectProperty(page(), "session");
        QVERIFY(session && bar->isEnabled());
        QCOMPARE(objectProperty(session, "activeSurface"), surface);
        QCOMPARE(objectProperty(list, "playlistModel"), objectProperty(session, "playlist"));
        QCOMPARE(interaction.count(), 2);
    }

    void activationAndWindowOrder_data()
    {
        QTest::addColumn<bool>("activateFirst");
        QTest::newRow("window-first") << false;
        QTest::newRow("host-first") << true;
    }

    void deactivateDuringBinding()
    {
        QQuickWindow window;
        QQmlComponent viewComponent(m_engine.get(), m_plugin->qmlComponentUrl());
        std::unique_ptr<QObject> view(viewComponent.create());
        QVERIFY2(view, qPrintable(viewComponent.errorString()));
        auto* item = qobject_cast<QQuickItem*>(view.get());
        QVERIFY(item);
        item->setParentItem(window.contentItem());

        QQmlComponent observer(m_engine.get());
        observer.setData(R"(
            import QtQml
            import PlayPlugin 1.0
            Connections {
                property QtObject page
                property bool detachedDuringNotification: false
                target: PlaybackContext.session
                function onActiveSurfaceChanged() {
                    if (target.activeSurface) {
                        page.setHostActive(false)
                        detachedDuringNotification = !target.activeSurface
                    }
                }
            }
        )", QUrl());
        std::unique_ptr<QObject> listener(observer.create());
        QVERIFY2(listener, qPrintable(observer.errorString()));
        QVERIFY(listener->setProperty("page", QVariant::fromValue(view.get())));
        setHostActive(item, true);
        QVERIFY(listener->property("detachedDuringNotification").toBool());
        QVERIFY(!item->property("interactive").toBool());
    }

    void activationAndWindowOrder()
    {
        QFETCH(bool, activateFirst);
        QQuickWindow window;
        QQmlComponent component(m_engine.get(), m_plugin->qmlComponentUrl());
        std::unique_ptr<QObject> view(component.create());
        QVERIFY2(view, qPrintable(component.errorString()));
        auto* item = qobject_cast<QQuickItem*>(view.get());
        auto* surface = view->findChild<QObject*>("videoSurface");
        auto* session = objectProperty(view.get(), "session");
        QVERIFY(item && surface && session);
        QSignalSpy bindings(session, SIGNAL(activeSurfaceChanged()));
        QVERIFY(bindings.isValid());
        if (activateFirst)
            setHostActive(item, true);
        else
            item->setParentItem(window.contentItem());
        QVERIFY(!item->property("interactive").toBool());
        QCOMPARE(bindings.count(), 0);
        if (activateFirst)
            item->setParentItem(window.contentItem());
        else
            setHostActive(item, true);
        QTRY_COMPARE(objectProperty(session, "activeSurface"), surface);
        setHostActive(item, true);
        QCOMPARE(bindings.count(), 1);
        item->setParentItem(nullptr);
        QTRY_VERIFY(!objectProperty(session, "activeSurface"));
        QVERIFY(!item->property("interactive").toBool());
        QCOMPARE(bindings.count(), 2);
        item->setParentItem(window.contentItem());
        QTRY_VERIFY(item->property("interactive").toBool());
        QCOMPARE(bindings.count(), 3);
        view.reset();
        QVERIFY(!objectProperty(session, "activeSurface"));
        QCOMPARE(bindings.count(), 4);
    }

private:
    QPluginLoader m_loader;
    IAppPlugin* m_plugin = nullptr;
    std::unique_ptr<QQmlEngine> m_engine;
    std::unique_ptr<QObject> m_root;
    QStringList m_warnings;
};

QTEST_MAIN(PlayPluginNavigationTest)
#include "tst_playplugin_navigation.moc"
