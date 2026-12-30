// TCISession/TCIClient against a simulated TCI server on localhost.

#include <QSignalSpy>
#include <QTcpServer>
#include <QThread>
#include <QtTest>

#include "TCISession.h"
#include "TCIStreamFrame.h"
#include "TciAudioPcm.h"
#include "TciSimServer.hpp"

using Dir = TciSimServer::Direction;

namespace {
void greet(TciSimServer &server, QString const &version = "1.9") {
    server.send_text("protocol:Thetis," + version);
    server.send_text("vfo:0,0,14074000");
    server.send_text("ready");
}

QByteArray rxFrame(quint32 receiver, quint32 channels, quint32 headerChannels,
                   QByteArray const &mono) {
    quint32 count = 0;
    auto const wire = TciAudioPcm::encodeFromMonoInt16(
        mono, TCIStream::FLOAT32, channels, &count);
    auto f = TCIStream::makeTxAudioFrameWithSampleCount(
        wire, count, receiver, 48000, TCIStream::FLOAT32, headerChannels);
    f[24] = char(TCIStream::RX_AUDIO_STREAM);
    return f;
}
} // namespace

class TciSessionTest final : public QObject {
    Q_OBJECT

    void connectReady(TCISession &session, TciSimServer &server,
                      QString const &version = "1.9") {
        QVERIFY(server.listen());
        session.connectToServer(QUrl(server.url()));
        QTRY_VERIFY(server.client_connected());
        greet(server, version);
        QTRY_VERIFY(session.client()->isReady());
    }

  private slots:
    void normalizesServerAddress_data() {
        QTest::addColumn<QString>("input");
        QTest::addColumn<QString>("expected");
        QTest::newRow("blank") << "" << "ws://127.0.0.1:40001";
        QTest::newRow("host") << "radio" << "ws://radio:40001";
        QTest::newRow("host and port") << " 10.0.0.5:50001 " << "ws://10.0.0.5:50001";
        QTest::newRow("full url") << "wss://radio/tci" << "wss://radio/tci";
        QTest::newRow("ipv6") << "[::1]:40001" << "ws://[::1]:40001";
        QTest::newRow("empty port") << "radio:" << "";
        QTest::newRow("bad port") << "radio:99999" << "";
        QTest::newRow("other scheme") << "http://radio" << "";
        QTest::newRow("password") << "ws://a:b@radio" << "";
    }
    void normalizesServerAddress() {
        QFETCH(QString, input);
        QFETCH(QString, expected);
        QCOMPARE(TCISession::serverUrl(input).toString(), expected);
    }

    void reportsServerState() {
        TciSimServer server;
        TCISession session;
        QSignalSpy freq(session.client(), &TCIClient::frequencyChanged);
        QSignalSpy txFreq(session.client(), &TCIClient::txFrequencyChanged);
        QSignalSpy split(session.client(), &TCIClient::splitChanged);
        QSignalSpy mode(session.client(), &TCIClient::modeChanged);
        QSignalSpy ptt(session.client(), &TCIClient::pttChanged);
        connectReady(session, server);
        QCOMPARE(freq.count(), 1);
        QCOMPARE(freq.at(0).at(0).toLongLong(), 14074000);

        // several commands in one message, and a frequency above 32 bits
        server.send_text("vfo:0,1,10368000000;split_enable:0,true;"
                         "modulation:0,digu;trx:0,true;");
        QTRY_COMPARE(ptt.count(), 1);
        QCOMPARE(txFreq.at(0).at(0).toLongLong(), 10368000000LL);
        QCOMPARE(split.at(0).at(0).toBool(), true);
        QCOMPARE(mode.at(0).at(0).toString(), QString("DIGU"));
        QCOMPARE(ptt.at(0).at(0).toBool(), true);
    }

    void usesSelectedReceiver() {
        TciSimServer server;
        TCISession session;
        session.client()->setReceiver(1);
        connectReady(session, server);
        QSignalSpy freq(session.client(), &TCIClient::frequencyChanged);
        QSignalSpy split(session.client(), &TCIClient::splitChanged);
        QSignalSpy ptt(session.client(), &TCIClient::pttChanged);
        QSignalSpy audio(session.client(), &TCIClient::rxAudioFrame);

        server.send_text("vfo:0,0,7000000;split_enable:0,true;trx:0,true;"
                         "vfo:1,0,7074000;split_enable:1,false;trx:1,false;");
        QTRY_COMPARE(ptt.count(), 1);
        QCOMPARE(ptt.at(0).at(0).toBool(), false);
        QCOMPARE(freq.count(), 1);
        QCOMPARE(freq.at(0).at(0).toLongLong(), 7074000);
        QCOMPARE(split.count(), 1);

        QByteArray const mine(4, '\1');
        QVERIFY(server.send_binary(rxFrame(0, 1, 1, QByteArray(4, '\2'))));
        QVERIFY(server.send_binary(rxFrame(1, 1, 1, mine)));
        QTRY_COMPARE(audio.count(), 1);
        QCOMPARE(audio.at(0).at(0).toByteArray(), mine);

        auto *c = session.client();
        c->setFrequency(7075000);
        c->setTxFrequency(7076000);
        c->setSplit(true);
        c->setMode("digu");
        c->setPtt(true, true);
        c->setPtt(true, false);
        c->setPtt(false, true);
        c->queryFrequency();
        c->queryPtt();
        c->startRxAudio();
        c->stopRxAudio();
        QTRY_COMPARE(server.count(Dir::ClientToServer), 11);
        QStringList sent;
        for (auto const &m : server.messages(Dir::ClientToServer))
            sent << m.raw;
        QCOMPARE(sent, (QStringList{"vfo:1,0,7075000", "vfo:1,1,7076000",
                                    "split_enable:1,true", "modulation:1,DIGU",
                                    "trx:1,true,tci", "trx:1,true",
                                    "trx:1,false", "vfo:1,0", "trx:1",
                                    "audio_start:1", "audio_stop:1"}));
    }

    void decodesOldServerAudio() {
        // Before protocol 1.9 the channels field is undefined.
        TciSimServer server;
        TCISession session;
        QSignalSpy audio(session.client(), &TCIClient::rxAudioFrame);
        connectReady(session, server, "1.6");
        QByteArray const mono(8, '\3');
        QVERIFY(server.send_binary(rxFrame(0, 2, 0, mono)));
        QTRY_COMPARE(audio.count(), 1);
        QCOMPARE(audio.at(0).at(0).toByteArray(), mono);
        QCOMPARE(session.client()->rxStatistics().invalidMessages, 0u);
    }

    void chronoRequestReachesConsumer() {
        TciSimServer server;
        TCISession session;
        std::vector<TciTxAudioPolicy> requests;
        connect(session.client(), &TCIClient::txChronoRequested, this,
                [&](TciTxAudioPolicy p) { requests.push_back(p); });
        connectReady(session, server, "2.0");

        auto make = [](quint32 receiver) {
            auto f = TCIStream::makeTxAudioFrameWithSampleCount(
                {}, 2048, receiver, 48000, TCIStream::FLOAT32, 2);
            f[24] = char(TCIStream::TX_CHRONO);
            return f;
        };
        QVERIFY(server.send_binary(make(1))); // another receiver's request
        QVERIFY(server.send_binary(make(0)));
        QTRY_VERIFY(!requests.empty());
        QTest::qWait(50);
        QCOMPARE(requests.size(), size_t(1));
        QCOMPARE(requests[0].samplesPerFrame, 2048);

        QByteArray reply;
        connect(&server, &TciSimServer::binary_received, this,
                [&](QByteArray const &d) { reply = d; });
        session.client()->sendTxAudio(QByteArray(2048, '\1'), requests[0]);
        QTRY_VERIFY(!reply.isEmpty());
        auto const f = TCIStream::parseFrame(reply);
        QVERIFY(f.valid);
        QCOMPARE(f.sampleCount, 2048u);
        QCOMPARE(f.streamType, quint32(TCIStream::TX_AUDIO_STREAM));
    }

    void reconnectsAfterLoss() {
        TciSimServer server;
        TCISession session;
        connectReady(session, server);
        QSignalSpy lost(session.client(), &TCIClient::disconnected);
        server.abort_client();
        QTRY_COMPARE(lost.count(), 1);
        QVERIFY(!session.client()->isConnected());
        QVERIFY(!session.client()->isReady());

        QTRY_VERIFY(server.client_disconnected());
        session.ensureConnection(QUrl(server.url()));
        QTRY_COMPARE(server.connection_generation(), 2);
        greet(server);
        QTRY_VERIFY(session.client()->isReady());
    }

    void refusedConnectionCanBeRetried() {
        TciSimServer server;
        QVERIFY(server.listen());
        QUrl const url(server.url());
        server.close();
        TCISession session;
        QSignalSpy error(session.client(), &TCIClient::error);
        session.connectToServer(url);
        QTRY_COMPARE(error.count(), 1);
        QTest::qWait(50); // one failure, one report
        QCOMPARE(error.count(), 1);
        QVERIFY(!error.at(0).at(0).toString().isEmpty());
        QVERIFY(!session.client()->isConnecting());
        session.connectToServer(url);
        QVERIFY(session.client()->isConnecting());
    }

    void silentHostTimesOut() {
        QTcpServer mute; // accepts TCP, never answers the handshake
        QVERIFY(mute.listen(QHostAddress::LocalHost));
        TCISession session;
        auto *timer = session.client()->findChild<QTimer *>();
        QVERIFY(timer);
        timer->setInterval(100);
        QSignalSpy error(session.client(), &TCIClient::error);
        session.connectToServer(
            QUrl(QString("ws://127.0.0.1:%1").arg(mute.serverPort())));
        QTRY_COMPARE(error.count(), 1);
        QVERIFY(!session.client()->isConnecting());
    }

    void disconnectWhileConnecting() {
        QTcpServer mute;
        QVERIFY(mute.listen(QHostAddress::LocalHost));
        TCISession session;
        session.connectToServer(
            QUrl(QString("ws://127.0.0.1:%1").arg(mute.serverPort())));
        QVERIFY(session.client()->isConnecting());
        session.disconnectFromServer();
        QVERIFY(!session.client()->isConnecting());
        QVERIFY(session.url().isEmpty());

        TciSimServer server; // and the session is still usable
        connectReady(session, server);
    }

    void worksFromAnotherThread() {
        // As in the application: session on the audio thread, CAT elsewhere.
        TciSimServer server;
        QVERIFY(server.listen());
        QThread thread;
        auto *session = new TCISession;
        session->moveToThread(&thread);
        connect(&thread, &QThread::finished, session, &QObject::deleteLater);
        thread.start();
        session->connectToServer(QUrl(server.url()));
        QTRY_VERIFY(server.client_connected());
        greet(server);
        QTRY_VERIFY(session->client()->isReady());
        session->client()->setFrequency(14078000);
        QTRY_COMPARE(server.count(Dir::ClientToServer, "vfo"), 1);
        session->disconnectFromServer();
        QTRY_VERIFY(server.client_disconnected());
        thread.quit();
        QVERIFY(thread.wait(5000));
    }
};

QTEST_GUILESS_MAIN(TciSessionTest)
#include "tci_session_test.moc"
