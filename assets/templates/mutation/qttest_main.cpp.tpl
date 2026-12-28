#include <QTest>

class smoke_test : public QObject {
    Q_OBJECT

private slots:
    void smoke() { QVERIFY(true); }
};

QTEST_APPLESS_MAIN(smoke_test)
#include "test_main.moc"
