// SPDX-License-Identifier: GPL-3.0-or-later
// The primary instance must assemble a command that arrives in pieces.
#include "SingleInstanceServer.h"

#include <QCoreApplication>
#include <QLocalSocket>
#include <QSignalSpy>
#include <QtTest>

#include <unistd.h>

class SingleInstanceTest : public QObject {
    Q_OBJECT
    // Abstract-namespace name unique to this process; never the app's own.
    const QString name_ = QStringLiteral("everything.unit-test.%1").arg(::getpid());

    void send(const QList<QByteArray> &pieces, bool closeAfter) {
        QLocalSocket socket;
        socket.setSocketOptions(QLocalSocket::AbstractNamespaceOption);
        socket.connectToServer(name_);
        QVERIFY(socket.waitForConnected(2000));
        for (const auto &piece : pieces) {
            socket.write(piece);
            QVERIFY(socket.waitForBytesWritten(2000));
            // Let the server see each fragment as its own readyRead.
            QTest::qWait(30);
        }
        if (closeAfter) socket.disconnectFromServer();
        else QTest::qWait(50);
    }

  private Q_SLOTS:
    void fragmentedCommands() {
        SingleInstanceServer server(name_);
        QVERIFY(server.isPrimary());
        QSignalSpy open(&server, &SingleInstanceServer::requestOpenWindow);
        QSignalSpy command(&server, &SingleInstanceServer::requestCommand);

        send({"OPEN_", "WIN", "DOW\n"}, false);
        QTRY_COMPARE(open.count(), 1);
        QCOMPARE(command.count(), 0);

        send({"SHOW_", "PREFS\n"}, false);
        QTRY_COMPARE(command.count(), 1);
        QCOMPARE(command.at(0).at(0).toString(), QStringLiteral("SHOW_PREFS"));

        // EOF without a newline still delivers the command once.
        send({"OPEN_WIN", "DOW"}, true);
        QTRY_COMPARE(open.count(), 2);

        // notifyPrimary() itself.
        SingleInstanceServer secondary(name_);
        QVERIFY(!secondary.isPrimary());
        QVERIFY(secondary.notifyPrimary());
        QTRY_COMPARE(open.count(), 3);
        QCOMPARE(command.count(), 1);
    }

    void searchCommandEncoding() {
        // Newlines, quotes, spaces and non-ASCII survive the one-line protocol.
        const QStringList queries = {
            QStringLiteral("foo"),
            QStringLiteral("\"/home/me/My Music/\" *.flac"),
            QStringLiteral("line1\nline2\r\n"),
            QStringLiteral("naïve café 日本 'quoted' $HOME"),
            QStringLiteral("OPEN_WINDOW"),
        };
        for (const auto &query : queries) {
            const QString command = SingleInstanceServer::searchCommand(query);
            QVERIFY(!command.contains(u'\n'));
            QVERIFY(command.startsWith(QStringLiteral("OPEN_WINDOW_SEARCH ")));
            const auto decoded = SingleInstanceServer::parseSearchCommand(command);
            QVERIFY(decoded.has_value());
            QCOMPARE(*decoded, query);
        }
        QVERIFY(!SingleInstanceServer::parseSearchCommand(QStringLiteral("OPEN_WINDOW")));
        QVERIFY(!SingleInstanceServer::parseSearchCommand(QStringLiteral("SHOW_PREFS")));
        QVERIFY(!SingleInstanceServer::parseSearchCommand(QStringLiteral("OPEN_WINDOW_SEARCH !!not*base64")));
    }

    void searchCommandsRoundTrip() {
        SingleInstanceServer server(name_);
        QVERIFY(server.isPrimary());
        QSignalSpy open(&server, &SingleInstanceServer::requestOpenWindow);
        QSignalSpy search(&server, &SingleInstanceServer::requestOpenWindowWithSearch);
        QSignalSpy command(&server, &SingleInstanceServer::requestCommand);

        // As a second `everything -s "a b" --path ~/x` sends it, in fragments.
        const QString query = QStringLiteral("\"/home/me/x/\" a b\nc");
        const QByteArray line = SingleInstanceServer::searchCommand(query).toUtf8() + '\n';
        send({line.left(7), line.mid(7, 9), line.mid(16)}, false);
        QTRY_COMPARE(search.count(), 1);
        QCOMPARE(search.at(0).at(0).toString(), query);
        QCOMPARE(open.count(), 0);
        QCOMPARE(command.count(), 0);

        // The plain launch command is unchanged.
        send({"OPEN_WINDOW\n"}, false);
        QTRY_COMPARE(open.count(), 1);
        QCOMPARE(search.count(), 1);

        // A malformed search payload is not dispatched as a search.
        send({"OPEN_WINDOW_SEARCH @@@\n"}, false);
        QTRY_COMPARE(command.count(), 1);
        QCOMPARE(search.count(), 1);

        SingleInstanceServer secondary(name_);
        QVERIFY(!secondary.isPrimary());
        QVERIFY(secondary.notifyPrimary(SingleInstanceServer::searchCommand(QStringLiteral("ünïcode"))));
        QTRY_COMPARE(search.count(), 2);
        QCOMPARE(search.at(1).at(0).toString(), QStringLiteral("ünïcode"));
        QVERIFY(secondary.notifyPrimary());
        QTRY_COMPARE(open.count(), 2);
    }
};

QTEST_GUILESS_MAIN(SingleInstanceTest)
#include "tst_singleinstance.moc"
