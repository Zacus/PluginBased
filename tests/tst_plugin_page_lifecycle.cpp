#include <QPointer>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QtTest>

#include <memory>

class PluginPageLifecycleTest : public QObject
{
    Q_OBJECT

private:
    QUrl fixture(const QString& name) const
    {
        return QUrl::fromLocalFile(QStringLiteral(TEST_QML_DIR "/") + name);
    }

    void push(bool load, bool animated, const QString& file = QStringLiteral("LifecycleProbe.qml"))
    {
        QVERIFY(QMetaObject::invokeMethod(m_root.get(), "push",
            Q_ARG(QVariant, fixture(file)), Q_ARG(QVariant, load), Q_ARG(QVariant, animated)));
    }

    void pop()
    {
        QVERIFY(QMetaObject::invokeMethod(m_root.get(), "pop"));
    }

    QString events() const { return m_root->property("events").toString(); }
    QObject* page() const { return m_root->property("page").value<QObject*>(); }
    QObject* plugin() const { return m_root->property("plugin").value<QObject*>(); }

private slots:
    void init()
    {
        m_engine = std::make_unique<QQmlEngine>();
        m_engine->setOutputWarningsToStandardError(false);
        connect(m_engine.get(), &QQmlEngine::warnings, this,
                [this](const QList<QQmlError>& warnings) {
                    for (const auto& warning : warnings)
                        m_warnings.append(warning.toString());
                });
        QQmlComponent component(m_engine.get(), fixture("PluginNavigationHarness.qml"));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        m_root.reset(component.create());
        QVERIFY2(m_root, qPrintable(component.errorString()));
    }

    void cleanup()
    {
        m_root.reset();
        m_engine.reset();
        const auto warnings = std::exchange(m_warnings, QStringList{});
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
    }

    void readyBeforeActive()
    {
        push(true, true);
        QVERIFY(plugin());
        QVERIFY(events().isEmpty());
        QTRY_COMPARE(events(), QString("1:true,"));
        QPointer<QObject> old = plugin();
        pop();
        QCOMPARE(events(), QString("1:true,1:false,"));
        QTRY_VERIFY(!old);
    }

    void activeBeforeReady()
    {
        push(false, false);
        QVERIFY(page());
        QVERIFY(!plugin());
        QVERIFY(events().isEmpty());
        QVERIFY(page()->setProperty("active", true));
        QTRY_COMPARE(events(), QString("1:true,"));
        pop();
        QCOMPARE(events(), QString("1:true,1:false,"));
    }

    void cancelEntry()
    {
        push(true, true);
        QPointer<QObject> old = plugin();
        QVERIFY(old);
        pop();
        QTRY_VERIFY(!old);
        QVERIFY(events().isEmpty());
    }

    void replaceWhileActive()
    {
        push(true, false);
        QTRY_COMPARE(events(), QString("1:true,"));
        QPointer<QObject> old = plugin();
        QVERIFY(page()->setProperty("source", fixture("PlainPage.qml")));
        QTRY_VERIFY(!old);
        QVERIFY(page()->setProperty("source", fixture("LifecycleProbe.qml")));
        QTRY_COMPARE(events(), QString("1:true,1:false,2:true,"));
        pop();
        QCOMPARE(events(), QString("1:true,1:false,2:true,2:false,"));
    }

    void popDuringActivation()
    {
        QVERIFY(m_root->setProperty("popDuringActivation", true));
        push(true, false);
        QPointer<QObject> old = plugin();
        QVERIFY(old);
        QTRY_VERIFY(!old);
        QCOMPARE(events(), QString("1:true,1:false,"));
        QVERIFY(!page());
    }

    void reloadWhileActive()
    {
        push(true, false);
        QTRY_COMPARE(events(), QString("1:true,"));
        QPointer<QObject> old = plugin();
        QVERIFY(page()->setProperty("active", false));
        QTRY_VERIFY(!old);
        QCOMPARE(events(), QString("1:true,1:false,"));
        QVERIFY(page()->setProperty("active", true));
        QTRY_COMPARE(events(), QString("1:true,1:false,2:true,"));
    }

    void failedLoadAndPlainPage()
    {
        push(true, false, "MissingFixture.qml");
        QVERIFY(!plugin());
        QTRY_COMPARE(m_warnings.size(), 1);
        QVERIFY(m_warnings.takeFirst().contains("MissingFixture.qml"));
        QVERIFY(page()->setProperty("source", fixture("PlainPage.qml")));
        QTRY_VERIFY(plugin());
        pop();
        QVERIFY(events().isEmpty());
    }

private:
    std::unique_ptr<QQmlEngine> m_engine;
    std::unique_ptr<QObject> m_root;
    QStringList m_warnings;
};

QTEST_MAIN(PluginPageLifecycleTest)
#include "tst_plugin_page_lifecycle.moc"
