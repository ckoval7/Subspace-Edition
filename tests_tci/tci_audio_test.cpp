// SoundInput and SoundOutput on the TCI device, against a simulated server,
// on the threads the application uses: audio, TCI session, server.

#include <QMutex>
#include <QThread>
#include <QtEndian>
#include <QtTest>

#include "JS8_Audio/AudioDevice.h"
#include "JS8_Audio/SoundInput.h"
#include "JS8_Audio/SoundOutput.h"
#include "JS8_Network/TCISession.h"
#include "TciSimServer.hpp"

using Dir = TciSimServer::Direction;

namespace {
// Stands in for the Detector: keeps what it is given.
class Sink final : public AudioDevice {
  public:
    bool reset() override {
        QMutexLocker lock{&mutex};
        pcm.clear();
        ++resets;
        return true;
    }
    QList<qint16> samples() {
        QMutexLocker lock{&mutex};
        auto const *p = reinterpret_cast<qint16 const *>(pcm.constData());
        return {p, p + pcm.size() / 2};
    }
    std::atomic_int resets{0};

  protected:
    qint64 readData(char *, qint64) override { return -1; }
    qint64 writeData(char const *data, qint64 size) override {
        QMutexLocker lock{&mutex};
        pcm.append(data, size);
        return size;
    }

  private:
    QMutex mutex;
    QByteArray pcm;
};

// Stands in for the Modulator: counts up by 100, `length` samples long.
class Source final : public AudioDevice {
  public:
    explicit Source(int length) : left{length} {
        initialize(QIODevice::ReadOnly, Mono);
    }

  protected:
    qint64 readData(char *data, qint64 size) override {
        auto *out = reinterpret_cast<qint16 *>(data);
        int const n = qMin<int>(left, size / 2);
        for (int i = 0; i < n; ++i) out[i] = value += 100;
        left -= n;
        return n * 2;
    }
    qint64 writeData(char const *, qint64) override { return -1; }

  private:
    int left;
    qint16 value{0};
};

QByteArray frame(quint32 type, quint32 count, quint32 channels,
                 QByteArray const &payload = {}, quint32 receiver = 0) {
    quint32 header[16] = {receiver, 48000, TCIStream::FLOAT32, 0, 0,
                          count,    type,  channels};
    for (auto &h : header) h = qToLittleEndian(h);
    return QByteArray(reinterpret_cast<char const *>(header), 64) + payload;
}

QByteArray audio(QList<float> const &values, quint32 receiver = 0) {
    return frame(TCIStream::RX_AUDIO_STREAM, values.size(), 1,
                 QByteArray(reinterpret_cast<char const *>(values.constData()),
                            values.size() * 4),
                 receiver);
}

struct Bench {
    TciSimServer server;
    QThread audioThread, tciThread;
    TCISession *session{new TCISession};
    SoundInput *input{new SoundInput};
    SoundOutput *output{new SoundOutput};
    Sink sink;
    QList<QByteArray> sent; // binary frames from us
    bool greeted{false};

    Bench() {
        server.listen();
        QObject::connect(&server, &TciSimServer::binary_received, &server,
                         [this](QByteArray const &d) { sent << d; });
        session->moveToThread(&tciThread);
        QObject::connect(&tciThread, &QThread::finished, session,
                         &QObject::deleteLater);
        input->setTciSession(session);
        output->setTciSession(session);
        for (QObject *o : {static_cast<QObject *>(input),
                           static_cast<QObject *>(output),
                           static_cast<QObject *>(&sink)}) {
            o->moveToThread(&audioThread);
        }
        QObject::connect(&audioThread, &QThread::finished, input,
                         &QObject::deleteLater);
        QObject::connect(&audioThread, &QThread::finished, output,
                         &QObject::deleteLater);
        tciThread.start();
        audioThread.start();
    }
    ~Bench() {
        audioThread.quit();
        audioThread.wait();
        tciThread.quit();
        tciThread.wait();
    }

    template <typename F> void onAudio(F f) {
        QMetaObject::invokeMethod(input, f, Qt::BlockingQueuedConnection);
    }
    void listen() {
        onAudio([this] {
            input->start(AudioDeviceInfo::tci(AudioDeviceInfo::Input), 512,
                         &sink);
        });
    }
    void play(QIODevice *source) {
        onAudio([this, source] {
            output->setFormat(AudioDeviceInfo::tci(AudioDeviceInfo::Output), 1);
            output->restart(source);
        });
    }
    void connect() {
        session->connectToServer(QUrl{server.url()});
        QTRY_VERIFY(server.client_connected());
        greet();
    }
    void greet() {
        server.send_text("protocol:Thetis,2.0");
        server.send_text("trx:0,false");
        server.send_text("ready");
    }
    int count(QString const &verb) {
        return server.count(Dir::ClientToServer, verb);
    }
};
} // namespace

class TciAudioTest final : public QObject {
    Q_OBJECT

  private slots:
    void receives() {
        Bench b;
        b.listen(); // as at startup: before the rig connects
        b.connect();
        QTRY_COMPARE(b.count("audio_start"), 1);
        QVERIFY(b.server.occurs_before(Dir::ClientToServer, "audio_samplerate",
                                       Dir::ClientToServer, "audio_start"));
        b.server.send_binary(audio({0.5f, -0.5f}));
        b.server.send_binary(audio({0.9f}, 1)); // the other receiver
        b.server.send_binary(audio({0.25f}));
        QTRY_COMPARE(b.sink.samples().size(), 3);
        auto const got = b.sink.samples();
        QVERIFY(qAbs(got[0] - 16384) < 2);
        QVERIFY(qAbs(got[1] + 16384) < 2);
        QVERIFY(qAbs(got[2] - 8192) < 2);
        QCOMPARE(b.sink.resets.load(), 1);
        bool started = false;
        b.onAudio([&] { started = b.input->isStarted(); });
        QVERIFY(started);
    }

    void receiveLevel() {
        Bench b;
        b.listen();
        b.connect();
        b.session->client()->setRxLevel(-20);
        QTRY_COMPARE(b.count("audio_start"), 1);
        b.server.send_binary(audio({0.5f, 2.0f})); // 2.0 would clip at 0 dB
        QTRY_COMPARE(b.sink.samples().size(), 2);
        QVERIFY(qAbs(b.sink.samples()[0] - 1638) < 2);
        QVERIFY(qAbs(b.sink.samples()[1] - 6554) < 2);
        b.session->client()->setRxLevel(0); // takes effect while running
        b.server.send_binary(audio({0.5f}));
        QTRY_COMPARE(b.sink.samples().size(), 3);
        QVERIFY(qAbs(b.sink.samples()[2] - 16384) < 2);
    }

    void startsWhenAlreadyConnected() {
        Bench b;
        b.connect();
        QTest::qWait(50);
        QCOMPARE(b.count("audio_start"), 0); // nobody asked
        b.listen();
        QTRY_COMPARE(b.count("audio_start"), 1);
        b.onAudio([&] { b.input->stop(); });
        QTRY_COMPARE(b.count("audio_stop"), 1);
        b.server.send_binary(audio({0.5f}));
        QTest::qWait(50);
        QVERIFY(b.sink.samples().isEmpty());
    }

    void comesBackAfterReconnecting() {
        Bench b;
        b.listen();
        b.connect();
        b.server.send_binary(audio({0.5f, 0.5f}));
        QTRY_COMPARE(b.sink.samples().size(), 2);
        b.server.abort_client();
        QTRY_VERIFY(!b.session->client()->isConnected());
        b.connect();
        QTRY_COMPARE(b.count("audio_start"), 2);
        b.server.send_binary(audio({0.5f}));
        QTRY_COMPARE(b.sink.resets.load(), 2); // lined up with the clock again
        QTRY_COMPARE(b.sink.samples().size(), 1);
    }

    void monitorOffDropsAudio() {
        Bench b;
        b.listen();
        b.connect();
        b.onAudio([&] { b.input->suspend(); });
        b.server.send_binary(audio({0.5f}));
        QTest::qWait(50);
        QVERIFY(b.sink.samples().isEmpty());
        b.onAudio([&] { b.input->resume(); });
        b.server.send_binary(audio({0.5f, 0.5f}));
        QTRY_COMPARE(b.sink.samples().size(), 2);
    }

    void transmitGapIsFilledAtClockPace() {
        Bench b;
        b.listen();
        b.connect();
        b.server.send_binary(audio({0.5f}));
        QTRY_COMPARE(b.sink.samples().size(), 1);
        QTest::qWait(400);
        QCOMPARE(b.sink.samples().size(), 1); // not transmitting: no filling
        b.server.send_binary(audio({0.5f}));
        b.server.send_text("trx:0,true");
        QElapsedTimer clock;
        clock.start();
        QTest::qWait(1000);
        b.server.send_text("trx:0,false");
        QTest::qWait(50);
        qint64 const filled = b.sink.samples().size() - 2;
        qint64 const due = clock.elapsed() * 48;
        QVERIFY2(filled <= due && filled > due - 400 * 48,
                 qPrintable(QString("%1 of %2").arg(filled).arg(due)));
        QCOMPARE(b.sink.samples().last(), qint16(0));
    }

    void answersEveryRequest() {
        Bench b;
        Source source{700};
        b.play(&source);
        QVERIFY(b.session->txAudio());
        b.connect();
        QTRY_COMPARE(b.count("audio_samplerate"), 1);
        QCOMPARE(b.count("audio_start"), 0); // transmit only
        bool streaming = false;
        b.onAudio([&] {
            streaming = b.output->isStreaming();
            b.output->setAttenuation(20.0 * std::log10(2.0)); // half
        });
        QVERIFY(streaming);

        b.server.send_binary(frame(TCIStream::TX_CHRONO, 512, 1));
        b.server.send_binary(frame(TCIStream::TX_CHRONO, 512, 1));
        QTRY_COMPARE(b.sent.size(), 2);
        auto const first = TCIStream::parseFrame(b.sent[0]);
        QVERIFY(first.valid);
        QCOMPARE(first.streamType, quint32(TCIStream::TX_AUDIO_STREAM));
        QCOMPARE(first.sampleRate, 48000u);
        QCOMPARE(first.sampleCount, 512u);
        auto const *f =
            reinterpret_cast<float const *>(first.payload.constData());
        QVERIFY(qAbs(f[0] - 50 / 32768.f) < 1e-4f);
        QVERIFY(qAbs(f[9] - 500 / 32768.f) < 1e-4f);
        // the end of the source is padded, not cut short
        auto const second = TCIStream::parseFrame(b.sent[1]);
        QCOMPARE(second.sampleCount, 512u);
        QCOMPARE(reinterpret_cast<float const *>(
                     second.payload.constData())[511], 0.f);
    }

    void stereoRequest() {
        Bench b;
        Source source{4096};
        b.play(&source);
        b.connect();
        b.server.send_binary(frame(TCIStream::TX_CHRONO, 1024, 2));
        QTRY_COMPARE(b.sent.size(), 1);
        auto const got = TCIStream::parseFrame(b.sent[0]);
        QCOMPARE(got.channels, 2u);
        QCOMPARE(got.sampleCount, 1024u);
        auto const *f =
            reinterpret_cast<float const *>(got.payload.constData());
        QCOMPARE(f[0], f[1]);
        QVERIFY(qAbs(f[2 * 299] - 30000 / 32768.f) < 1e-4f);
    }

    void silentWhenStopped() {
        Bench b;
        Source source{4096}, next{4096};
        b.play(&source);
        b.connect();
        b.onAudio([&] { b.output->reset(); });
        b.server.send_binary(frame(TCIStream::TX_CHRONO, 512, 1));
        QTest::qWait(50);
        QVERIFY(b.sent.isEmpty());
        b.onAudio([&] { b.output->restart(&next); });
        b.server.send_binary(frame(TCIStream::TX_CHRONO, 512, 1));
        QTRY_COMPARE(b.sent.size(), 1); // one answer, not one per restart
        QTest::qWait(50);
        QCOMPARE(b.sent.size(), 1);
        // back to a sound device: keying must not ask for TCI audio
        b.onAudio([&] { b.output->setFormat(AudioDeviceInfo{}, 1); });
        QVERIFY(!b.session->txAudio());
    }
};

QTEST_GUILESS_MAIN(TciAudioTest)
#include "tci_audio_test.moc"
