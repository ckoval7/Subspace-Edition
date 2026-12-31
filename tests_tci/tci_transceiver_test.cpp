// TCITransceiver against a simulated radio, on the threads the application
// uses: rig, TCI session, and the server on the test's own.

#include <QSignalSpy>
#include <QThread>
#include <QtTest>

#include "JS8_Network/TCISession.h"
#include "JS8_Transceiver/TCITransceiver.h"
#include "TciSimServer.hpp"

using Dir = TciSimServer::Direction;
using State = Transceiver::TransceiverState;

namespace {
// Answers like Thetis: a set is applied and pushed, a query is answered.
struct SimRadio {
    TciSimServer server;
    bool power{true};
    bool rx2{false};
    qint64 vfo[2]{14074000, 14075000};
    bool split{false};
    QString mode{"USB"};
    bool ptt{false};

    bool obey_vfo_a{true};
    bool obey_vfo_b{true};
    bool obey_split{true};
    bool obey_ptt{true};
    bool push{true}; // false: changes are only seen by asking
    QString meters;  // what tx_sensors_enable was last given
    QStringList sets; // commands that change something, in order

    SimRadio() {
        QObject::connect(&server, &TciSimServer::client_arrived, &server,
                         [this] { greet(); });
        QObject::connect(&server, &TciSimServer::text_received, &server,
                         [this](QString const &t) { handle(t); });
    }

    static QString b(bool on) { return on ? "true" : "false"; }
    void say(QString const &s) { server.send_text(s); }
    void sayVfo(int c) {
        say(QString("vfo:0,%1,%2").arg(c).arg(vfo[c]));
        // RX2 has only VFO B, reported as both of its channels
        if (c == 1)
            for (int i : {0, 1})
                say(QString("vfo:1,%1,%2").arg(i).arg(vfo[1]));
    }

    void greet() {
        say("protocol:Thetis,2.0");
        say("trx:0," + b(ptt));
        say(power ? "start" : "stop");
        say("ready");
    }

    void handle(QString text) {
        text.chop(1);
        QString const verb = text.section(':', 0, 0);
        QStringList const a = text.section(':', 1).split(',');
        QString const rx = a[0];
        if (verb == "vfo") {
            int const c = rx == "1" ? 1 : a[1].toInt();
            if (a.size() == 3) {
                sets << text;
                if (!(c ? obey_vfo_b : obey_vfo_a)) return;
                vfo[c] = a[2].toLongLong();
                if (push) sayVfo(c);
            } else
                sayVfo(c);
        } else if (verb == "split_enable") {
            if (a.size() == 2) {
                sets << text;
                if (obey_split) split = a[1] == "true";
                if (push) say("split_enable:" + rx + "," + b(split));
            } else
                say("split_enable:" + rx + "," + b(split));
        } else if (verb == "modulation") {
            if (a.size() == 2) {
                sets << text;
                mode = a[1];
            }
            say("modulation:" + rx + "," + mode);
        } else if (verb == "trx") {
            if (a.size() >= 2) {
                sets << text;
                if (obey_ptt) ptt = a[1] == "true";
            }
            say("trx:" + rx + "," + b(ptt));
        } else if (verb == "rx_enable") {
            if (a.size() == 2) {
                sets << text;
                rx2 = a[1] == "true";
            }
            say("rx_enable:1," + b(rx2));
        } else if (verb == "tx_sensors_enable") {
            meters = rx;
        }
    }
};

struct Bench {
    QThread rigThread, tciThread;
    TCISession *session{new TCISession};
    TCITransceiver *rig{nullptr};
    QList<State> updates;
    QStringList failures;
    bool finished{false};
    QObject here;
    unsigned seq{0};

    explicit Bench(QString const &server, int receiver = 0) {
        session->moveToThread(&tciThread);
        QObject::connect(&tciThread, &QThread::finished, session,
                         &QObject::deleteLater);
        tciThread.start();
        rigThread.start();
        make(server, receiver);
    }
    ~Bench() {
        rigThread.quit();
        rigThread.wait();
        tciThread.quit();
        tciThread.wait();
    }

    void make(QString const &server, int receiver = 0) {
        rig = new TCITransceiver{nullptr, session, receiver, server, true, 1};
        rig->moveToThread(&rigThread);
        QObject::connect(&rigThread, &QThread::finished, rig,
                         &QObject::deleteLater);
        QObject::connect(rig, &Transceiver::update, &here,
                         [this](State const &s, unsigned) { updates << s; });
        QObject::connect(rig, &Transceiver::failure, &here,
                         [this](QString const &r) { failures << r; });
        QObject::connect(rig, &Transceiver::finished, &here,
                         [this] { finished = true; });
        auto *r = rig;
        QMetaObject::invokeMethod(r, [r] { r->start(0); });
    }

    bool online() const {
        return !updates.isEmpty() && updates.last().online();
    }
    void set(State s) {
        s.online(true);
        auto *r = rig;
        QMetaObject::invokeMethod(r, [r, s, n = ++seq] { r->set(s, n); });
    }
    void stop() {
        auto *r = rig;
        QMetaObject::invokeMethod(r, [r] { r->stop(); });
    }
};

State want(qint64 rx, qint64 tx = 0, bool ptt = false,
           Transceiver::MODE mode = Transceiver::UNK) {
    State s;
    s.frequency(rx);
    s.tx_frequency(tx);
    s.split(tx != 0);
    s.ptt(ptt);
    s.mode(mode);
    return s;
}
} // namespace

#define OPEN(radio, bench)                                                     \
    QVERIFY(radio.server.listen());                                            \
    Bench bench{radio.server.url()};                                           \
    QTRY_VERIFY(bench.online())

class TciTransceiverTest final : public QObject {
    Q_OBJECT

  private slots:
    void opensAndReportsTheRadio() {
        SimRadio radio;
        radio.mode = "DIGU";
        OPEN(radio, bench);
        QCOMPARE(bench.updates.last().frequency(), 14074000u);
        QCOMPARE(bench.updates.last().mode(), Transceiver::DIG_U);
        QVERIFY(!bench.updates.last().split());
        QVERIFY(radio.sets.isEmpty()); // opening changes nothing
        QVERIFY(bench.failures.isEmpty());
    }

    void simplexTransmission() {
        SimRadio radio;
        OPEN(radio, bench);
        bench.set(want(14078000, 0, false, Transceiver::DIG_U));
        QTRY_COMPARE(radio.mode, QString("DIGU"));
        bench.set(want(14078000, 0, true));
        QTRY_VERIFY(radio.ptt);
        QTRY_VERIFY(bench.updates.last().ptt());
        bench.set(want(14078000));
        QTRY_VERIFY(!radio.ptt);
        // no "tci": the audio comes from the sound card
        QCOMPARE(radio.sets, (QStringList{"vfo:0,0,14078000",
                                          "modulation:0,DIGU", "trx:0,true",
                                          "trx:0,false"}));
        QTRY_VERIFY(!bench.session->keyed());
        QVERIFY(bench.failures.isEmpty());
    }

    void asksForTciAudioWhenThatIsTheOutput() {
        SimRadio radio;
        OPEN(radio, bench);
        bench.session->setTxAudio(true);
        bench.set(want(14074000, 0, true));
        QTRY_VERIFY(radio.ptt);
        QCOMPARE(radio.sets.last(), QString("trx:0,true,tci"));
        bench.set(want(14074000));
        QTRY_VERIFY(!radio.ptt);
        QCOMPARE(radio.sets.last(), QString("trx:0,false"));
    }

    void metersOnlyWhileKeyedAndWanted() {
        SimRadio radio;
        OPEN(radio, bench);
        bench.set(want(14074000, 0, true)); // no phone connected
        QTRY_VERIFY(bench.updates.last().ptt());
        QVERIFY(radio.meters.isEmpty());
        bench.set(want(14074000));
        QTRY_VERIFY(!bench.updates.last().ptt());

        State keyed = want(14074000, 0, true);
        keyed.want_meters(true);
        bench.set(keyed);
        QTRY_VERIFY(bench.updates.last().ptt());
        QCOMPARE(radio.meters, QString("true"));
        QCOMPARE(bench.updates.last().tx_power_w(), -1.f);
        radio.say("tx_sensors:1,-20.0,1.0,1.0,9.9"); // the other receiver
        radio.say("tx_sensors:0,-20.0,48.5,48.5,1.3");
        QTRY_COMPARE(bench.updates.last().tx_power_w(), 48.5f);
        QCOMPARE(bench.updates.last().swr(), 1.3f);
        // decimal commas, and a later reading replaces the first
        radio.say("tx_sensors:0,-20,0,50,2,50,2,1,5");
        QTRY_COMPARE(bench.updates.last().tx_power_w(), 50.2f);
        QCOMPARE(bench.updates.last().swr(), 1.5f);

        bench.set(want(14074000));
        QTRY_VERIFY(!bench.updates.last().ptt());
        QTRY_COMPARE(radio.meters, QString("false"));

        // the next transmission does not start with the old reading
        qsizetype const before = bench.updates.size();
        bench.set(keyed);
        QTRY_VERIFY(bench.updates.last().ptt());
        for (auto i = before; i < bench.updates.size(); ++i)
            if (bench.updates[i].ptt())
                QCOMPARE(bench.updates[i].tx_power_w(), -1.f);
    }

    void splitTransmission() {
        SimRadio radio;
        OPEN(radio, bench);
        bench.set(want(14074000, 14076500, true));
        QTRY_VERIFY(radio.ptt);
        QVERIFY(radio.split);
        QCOMPARE(radio.vfo[1], 14076500);
        QCOMPARE(radio.sets, (QStringList{"split_enable:0,true",
                                          "vfo:0,1,14076500", "trx:0,true"}));
        bench.set(want(14074000, 14076500));
        QTRY_VERIFY(!radio.ptt);
        bench.set(want(14074000));
        QTRY_VERIFY(!radio.split);
    }

    void droppedReportsAreAskedFor() {
        SimRadio radio;
        OPEN(radio, bench);
        radio.push = false;
        bench.set(want(7078000, 7079000, true));
        QTRY_VERIFY(radio.ptt);
        QVERIFY(bench.failures.isEmpty());
    }

    void neverKeysOnAnUnconfirmedFrequency_data() {
        QTest::addColumn<int>("stuck");
        QTest::newRow("split does not come on") << 0;
        QTest::newRow("transmit VFO does not move") << 1;
        QTest::newRow("simplex VFO does not move") << 2;
    }
    void neverKeysOnAnUnconfirmedFrequency() {
        QFETCH(int, stuck);
        SimRadio radio;
        OPEN(radio, bench);
        radio.obey_split = stuck != 0;
        radio.obey_vfo_b = stuck != 1;
        radio.obey_vfo_a = stuck != 2;
        bench.set(want(14078000, stuck == 2 ? 0 : 14079000, true));
        QTRY_COMPARE_WITH_TIMEOUT(bench.failures.size(), 1, 8000);
        for (auto const &s : radio.sets)
            QVERIFY2(!s.contains("true,") && s != "trx:0,true",
                     qPrintable(s));
        QVERIFY(!radio.ptt);
    }

    void retunedRadioIsPutBackBeforeKeying() {
        SimRadio radio;
        OPEN(radio, bench);
        bench.set(want(14074000, 14076500));
        QTRY_COMPARE(radio.vfo[1], 14076500);
        // the radio drops split and moves its transmit VFO by itself
        radio.split = false;
        radio.vfo[1] = 14001000;
        radio.say("split_enable:0,false");
        radio.sayVfo(1);
        QTest::qWait(50);
        bench.set(want(14074000, 14076500, true));
        QTRY_VERIFY(radio.ptt);
        QVERIFY(radio.split);
        QCOMPARE(radio.vfo[1], 14076500);
    }

    void missWhileReceivingIsNotAFailure() {
        SimRadio radio;
        OPEN(radio, bench);
        radio.obey_vfo_a = false;
        bench.updates.clear();
        bench.set(want(14078000));
        QTRY_VERIFY_WITH_TIMEOUT(!bench.updates.isEmpty(), 6000);
        QCOMPARE(bench.updates.last().frequency(), 14074000u);
        QVERIFY(bench.failures.isEmpty());
    }

    void refusedPttIsAFailure() {
        SimRadio radio;
        OPEN(radio, bench);
        radio.obey_ptt = false;
        bench.set(want(14074000, 0, true));
        QTRY_COMPARE(bench.failures.size(), 1);
        QCOMPARE(radio.sets.last(), QString("trx:0,false"));
    }

    void followsTheDialAndForeignPtt() {
        SimRadio radio;
        OPEN(radio, bench);
        radio.vfo[0] = 7074000;
        radio.sayVfo(0);
        QTRY_COMPARE(bench.updates.last().frequency(), 7074000u);
        radio.ptt = true;
        radio.say("trx:0,true");
        QTRY_VERIFY(bench.updates.last().ptt());
        // someone else's transmission is not cut off by closing
        bench.stop();
        QTRY_VERIFY(bench.finished);
        QVERIFY(radio.ptt);
    }

    void stopUnkeysAndDisconnects() {
        SimRadio radio;
        OPEN(radio, bench);
        bench.set(want(14074000, 14076500, true));
        QTRY_VERIFY(radio.ptt);
        bench.stop();
        QTRY_VERIFY(bench.finished);
        QVERIFY(!radio.ptt);
        QVERIFY(!radio.split);
        QTRY_VERIFY(radio.server.client_disconnected());
        QVERIFY(bench.failures.isEmpty());
    }

    void lostConnectionIsReportedOnceAndUnkeyedOnReturn() {
        SimRadio radio;
        OPEN(radio, bench);
        bench.set(want(14074000, 0, true));
        QTRY_VERIFY(radio.ptt);
        QTRY_VERIFY(bench.updates.last().ptt());
        radio.server.abort_client();
        QTRY_COMPARE(bench.failures.size(), 1);
        QTest::qWait(100);
        QCOMPARE(bench.failures.size(), 1);
        QVERIFY(radio.ptt); // still keyed, and nobody could tell it

        bench.updates.clear();
        bench.make(radio.server.url()); // what a retry does
        QTRY_VERIFY(bench.online());
        QVERIFY(!radio.ptt);
        QVERIFY(!bench.session->keyed());
    }

    void replacedRigKeepsItsNewConnection() {
        // OK in the settings: old rig stopped, new one started at once.
        SimRadio radio;
        OPEN(radio, bench);
        bench.updates.clear();
        bench.stop();
        bench.make(radio.server.url());
        QTRY_VERIFY(bench.online());
        QTest::qWait(200);
        QVERIFY(radio.server.client_connected());
        QVERIFY(bench.failures.isEmpty());
    }

    void switchedOffRadio() {
        SimRadio radio;
        radio.power = false;
        QVERIFY(radio.server.listen());
        Bench bench{radio.server.url()};
        QTRY_COMPARE(bench.failures.size(), 1);
        QVERIFY(bench.failures[0].contains("switched off"));
    }

    void badAddressAndNoServer() {
        Bench bad{"http://radio"};
        QTRY_COMPARE(bad.failures.size(), 1);
        Bench none{"127.0.0.1:1"};
        QTRY_COMPARE(none.failures.size(), 1);
        QVERIFY(none.failures[0].contains("refused", Qt::CaseInsensitive));
    }

    void secondReceiver() {
        SimRadio radio;
        QVERIFY(radio.server.listen());
        {
            Bench bench{radio.server.url(), 1};
            QTRY_VERIFY(bench.online());
            QVERIFY(radio.rx2);
            QCOMPARE(bench.updates.last().frequency(), 14075000u);
            bench.set(want(7078000, 0, true));
            QTRY_VERIFY(radio.ptt);
            QCOMPARE(radio.vfo[0], 14074000);
            QCOMPARE(radio.sets, (QStringList{"rx_enable:1,true",
                                              "vfo:1,0,7078000",
                                              "trx:1,true"}));
            bench.stop();
            QTRY_VERIFY(bench.finished);
        }
        QTRY_VERIFY(!radio.rx2); // put back as it was
    }
};

QTEST_GUILESS_MAIN(TciTransceiverTest)
#include "tci_transceiver_test.moc"
