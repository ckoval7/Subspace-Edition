// Frame parsing, sample conversion and transmit policy. No network.

#include <QtEndian>
#include <QtTest>

#include "TCIStreamFrame.h"
#include "TciAudioPcm.h"
#include "TciProtocolHandler.h"

namespace {
QByteArray frame(quint32 type, quint32 sampleType, quint32 count,
                 quint32 channels, QByteArray const &payload,
                 quint32 codec = 0) {
    quint32 const words[16] = {0, 48000, sampleType, codec,   0,
                               count, type, channels};
    QByteArray out(64, '\0');
    for (int i = 0; i < 16; ++i)
        qToLittleEndian(words[i], out.data() + 4 * i);
    return out + payload;
}

QByteArray pcm(std::initializer_list<qint16> samples) {
    QByteArray out;
    for (auto const s : samples) {
        out.append(char(s & 0xff));
        out.append(char((s >> 8) & 0xff));
    }
    return out;
}
} // namespace

class TciStreamTest final : public QObject {
    Q_OBJECT

  private slots:
    void versionDecidesChannelsField_data() {
        QTest::addColumn<QString>("version");
        QTest::addColumn<bool>("expected");
        QTest::newRow("1.4") << "1.4" << false;
        QTest::newRow("1.8") << "1.8" << false;
        QTest::newRow("1.9") << "1.9" << true;
        QTest::newRow("1.10 is after 1.9") << "1.10" << true;
        QTest::newRow("2.0") << "2.0" << true;
        QTest::newRow("blank") << "" << false;
        QTest::newRow("junk") << "abc" << false;
    }
    void versionDecidesChannelsField() {
        QFETCH(QString, version);
        QFETCH(bool, expected);
        QCOMPARE(TCIStream::protocolHasChannelsField(version), expected);
    }

    void oldServerAudioIsStereo() {
        // Undefined channels field: 0 must not reject the frame, and 1 must
        // not turn two channels into double-length audio.
        for (quint32 const junk : {0u, 1u, 77u}) {
            auto const f = TCIStream::parseFrame(
                frame(TCIStream::RX_AUDIO_STREAM, TCIStream::INT16, 4, junk,
                      pcm({100, 300, -100, -300})),
                false);
            QVERIFY(f.valid);
            QCOMPARE(f.channels, 2u);
            QCOMPARE(TciAudioPcm::decodeToMonoInt16(f), pcm({200, -200}));
        }
    }

    void rejectsBadFrames() {
        using namespace TCIStream;
        auto const four = pcm({1, 2, 3, 4});
        QVERIFY(!parseFrame(QByteArray(63, '\0')).valid);
        QVERIFY(!parseFrame(frame(RX_AUDIO_STREAM, INT16, 5, 1, four)).valid);
        QVERIFY(!parseFrame(frame(RX_AUDIO_STREAM, INT16, 4, 0, four)).valid);
        QVERIFY(!parseFrame(frame(RX_AUDIO_STREAM, INT16, 3, 2, four)).valid);
        QVERIFY(!parseFrame(frame(RX_AUDIO_STREAM, 9, 4, 1, four)).valid);
        QVERIFY(!parseFrame(frame(RX_AUDIO_STREAM, INT16, 4, 1, four, 1)).valid);
        QVERIFY(!parseFrame(frame(RX_AUDIO_STREAM, INT16, 0xffffffff, 1, four)).valid);
    }

    void ignoresPadding() {
        auto const f = TCIStream::parseFrame(
            frame(TCIStream::RX_AUDIO_STREAM, TCIStream::INT16, 2, 1,
                  pcm({5, 6, 7, 8})));
        QVERIFY(f.valid);
        QCOMPARE(TciAudioPcm::decodeToMonoInt16(f), pcm({5, 6}));
    }

    void chronoNeedsNoPayload() {
        auto const f = TCIStream::parseFrame(
            frame(TCIStream::TX_CHRONO, TCIStream::FLOAT32, 2048, 2, {}));
        QVERIFY(f.valid);
        QCOMPARE(f.sampleCount, 2048u);
    }

    void roundTripsEveryFormat() {
        auto const mono = pcm({0, 1, -1, 12345, -12345, 32767, -32768});
        for (quint32 type : {0u, 1u, 2u, 3u})
            for (quint32 channels : {1u, 2u}) {
                quint32 count = 0;
                auto const wire = TciAudioPcm::encodeFromMonoInt16(
                    mono, type, channels, &count);
                QCOMPARE(count, 7 * channels);
                auto const f = TCIStream::parseFrame(
                    TCIStream::makeTxAudioFrameWithSampleCount(
                        wire, count, 1, 48000, type, channels));
                QVERIFY(f.valid);
                QCOMPARE(f.receiver, 1u);
                QCOMPARE(TciAudioPcm::decodeToMonoInt16(f), mono);
            }
    }

    void policyFollowsChrono() {
        TciProtocolLegacyV1Handler handler;
        TciCapabilities caps;
        QVERIFY(handler.deriveTxAudioPolicy({}, caps).timing ==
                TciTxAudioPolicy::Timing::ClientPaced);

        handler.handleBinaryFrame(
            TCIStream::parseFrame(
                frame(TCIStream::TX_CHRONO, TCIStream::FLOAT32, 2048, 0, {}),
                false),
            caps);
        auto const p = handler.deriveTxAudioPolicy({}, caps);
        QVERIFY(p.timing == TciTxAudioPolicy::Timing::ChronoDriven);
        QCOMPARE(p.channels, 2);
        QCOMPARE(p.samplesPerFrame, 2048);
        QVERIFY(p.sampleType == TCIStream::FLOAT32);
        QVERIFY(p.sampleCountMeaning ==
                TciTxAudioPolicy::SampleCountMeaning::TotalSampleValues);
    }
};

QTEST_GUILESS_MAIN(TciStreamTest)
#include "tci_stream_test.moc"
