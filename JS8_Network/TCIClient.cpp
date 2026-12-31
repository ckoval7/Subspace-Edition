/**
 * @file TCIClient.cpp
 * @brief WebSocket transport, CAT commands and audio streams for TCI.
 *
 * Ported from JS8Call-improved (GPLv3), master 537e405, 2026-12-22.
 */

#include "TCIClient.h"
#include "TCIStreamFrame.h"
#include "TciAudioPcm.h"

#include <QDebug>
#include <QMetaObject>
#include <QThread>
#include <QVersionNumber>

#include <cmath>

#include <QLoggingCategory>

Q_DECLARE_LOGGING_CATEGORY(tcinetworking_js8)

TCIClient::TCIClient(QObject *parent)
    : QObject(parent),
      connect_timer_(new QTimer(this))
{
    connect_timer_->setSingleShot(true);
    connect_timer_->setInterval(CONNECT_TIMEOUT_MS);
    connect(connect_timer_, &QTimer::timeout,
            this, &TCIClient::onConnectTimeout);
}

void TCIClient::createSocket()
{
    if (socket_)
        return;

    socket_ = new QWebSocket(QString(), QWebSocketProtocol::VersionLatest, this);

    connect(socket_, &QWebSocket::connected,
            this, &TCIClient::onConnected);

    connect(socket_, &QWebSocket::disconnected,
            this, &TCIClient::onDisconnected);

    connect(socket_, &QWebSocket::textMessageReceived,
            this, &TCIClient::onTextMessageReceived);

    connect(socket_, &QWebSocket::binaryMessageReceived,
            this, &TCIClient::onBinaryMessageReceived);

#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
    connect(socket_, &QWebSocket::errorOccurred,
            this, &TCIClient::onErrorOccurred);
#else
    connect(socket_,
            QOverload<QAbstractSocket::SocketError>::of(&QWebSocket::error),
            this, &TCIClient::onErrorOccurred);
#endif
}

void TCIClient::destroySocket()
{
    connect_timer_->stop();

    if (!socket_)
        return;

    QWebSocket *socket = socket_;
    socket_ = nullptr;

    bool disconnected = socket->disconnect(this);
    Q_UNUSED(disconnected);

    socket->deleteLater();
}

void TCIClient::connectToServer(QUrl const &url)
{
    if (QThread::currentThread() != thread()) {
        QMetaObject::invokeMethod(
            this,
            [this, url]() {
                connectToServer(url);
            },
            Qt::QueuedConnection);
        return;
    }

    if (url_ == url && (connected_ || connecting_)) {
        qCInfo(tcinetworking_js8) << "TCI connection already active or pending:"
                << url;

        emitReadyIfReady();
        return;
    }

    connected_ = false;
    connecting_ = true;
    ready_ = false;
    const bool endpoint_changed = url_ != url;
    url_ = url;

    resetProtocolState();
    push_policy_logged_ = false;

    destroySocket();
    if (endpoint_changed)
        Q_EMIT endpointChanged(url_);
    createSocket();

    qCInfo(tcinetworking_js8) << "Opening TCI connection:"
            << url;

    connect_timer_->start();
    socket_->open(url);
}

void TCIClient::disconnectFromServer()
{
    if (thread() != QThread::currentThread()) {
        QMetaObject::invokeMethod(
            this,
            [this]() {
                disconnectFromServer();
            },
            Qt::QueuedConnection
        );
        return;
    }

    if (!socket_)
        return;

    // Let go of the socket now, whatever its state, so that a new connection
    // can be opened at once and is never confused with this one. An open
    // socket finishes its closing handshake by itself.
    if (connected_) {
        QWebSocket *closing = socket_;
        socket_ = nullptr;
        closing->disconnect(this);
        connect(closing, &QWebSocket::disconnected,
                closing, &QObject::deleteLater);
        QTimer::singleShot(2000, closing, &QObject::deleteLater);
        closing->close();
    }

    destroySocket();
    connected_ = false;
    connecting_ = false;
    ready_ = false;
    Q_EMIT disconnected(url_);
}

void TCIClient::onConnectTimeout()
{
    if (connected_ || !connecting_)
        return;

    connecting_ = false;
    destroySocket();
    qCWarning(tcinetworking_js8) << "TCI connection attempt timed out:" << url_;
    Q_EMIT error(tr("TCI server did not answer."), url_);
}

void TCIClient::setReceiver(int receiver)
{
    if (QThread::currentThread() != thread()) {
        QMetaObject::invokeMethod(
            this,
            [this, receiver]() {
                setReceiver(receiver);
            },
            Qt::QueuedConnection);
        return;
    }

    if (receiver < 0 || receiver == receiver_)
        return;

    receiver_ = receiver;
    ptt_state_seen_ = false;
    ptt_state_ = false;
}

bool TCIClient::isConnected() const
{
    return connected_;
}

bool TCIClient::isReady() const
{
    return ready_;
}

void TCIClient::setFrequency(qint64 hz)
{
    sendText(QStringLiteral("vfo:%1,0,%2;").arg(receiver_.load()).arg(hz));
}

void TCIClient::queryFrequency()
{
    sendText(QStringLiteral("vfo:%1,0;").arg(receiver_.load()));
}

void TCIClient::setTxFrequency(qint64 hz)
{
    sendText(QStringLiteral("vfo:%1,1,%2;").arg(receiver_.load()).arg(hz));
}

void TCIClient::queryTxFrequency()
{
    sendText(QStringLiteral("vfo:%1,1;").arg(receiver_.load()));
}

void TCIClient::setSplit(bool enabled)
{
    sendText(QStringLiteral("split_enable:%1,%2;")
                 .arg(receiver_.load())
                 .arg(enabled ? "true" : "false"));
}

void TCIClient::querySplit()
{
    sendText(QStringLiteral("split_enable:%1;").arg(receiver_.load()));
}

void TCIClient::setMode(const QString &mode)
{
    sendText(QStringLiteral("modulation:%1,%2;")
                 .arg(receiver_.load())
                 .arg(mode.trimmed().toUpper()));
}

void TCIClient::queryMode()
{
    sendText(QStringLiteral("modulation:%1;").arg(receiver_.load()));
}

void TCIClient::setPtt(bool enabled, bool tciAudio)
{
    QString const command =
        !enabled   ? QStringLiteral("trx:%1,false;")
        : tciAudio ? QStringLiteral("trx:%1,true,tci;")
                   : QStringLiteral("trx:%1,true;");
    sendText(command.arg(receiver_.load()));
}

void TCIClient::queryPtt()
{
    sendText(QStringLiteral("trx:%1;").arg(receiver_.load()));
}

void TCIClient::setTxMeters(bool enabled)
{
    // The interval in ms: at least one new report for each poll.
    sendText(enabled ? QStringLiteral("tx_sensors_enable:true,500;")
                     : QStringLiteral("tx_sensors_enable:false;"));
}

void TCIClient::setReceiverEnabled(int receiver, bool enabled)
{
    sendText(QStringLiteral("rx_enable:%1,%2;")
                 .arg(receiver)
                 .arg(enabled ? "true" : "false"));
}

void TCIClient::queryReceiverEnabled(int receiver)
{
    sendText(QStringLiteral("rx_enable:%1;").arg(receiver));
}

void TCIClient::setRxLevel(int dB)
{
    rx_gain_ = std::pow(10.0, dB / 20.0);
}

void TCIClient::configureAudio(int sampleRate, int channels, int samplesPerFrame)
{
    if (QThread::currentThread() != thread()) {
        QMetaObject::invokeMethod(this, [this, sampleRate, channels, samplesPerFrame]() {
            configureAudio(sampleRate, channels, samplesPerFrame);
        }, Qt::QueuedConnection);
        return;
    }

    audio_sample_rate_ = sampleRate;
    audio_channels_ = channels;
    audio_samples_per_frame_ = samplesPerFrame;

    sendText("audio_stream_sample_type:float32;");
    sendText(QStringLiteral("audio_stream_channels:%1;").arg(audio_channels_));
    sendText(QStringLiteral("audio_stream_samples:%1;").arg(audio_samples_per_frame_));
    sendText(QStringLiteral("audio_samplerate:%1;").arg(audio_sample_rate_));
}

void TCIClient::startRxAudio()
{
    sendText(QStringLiteral("audio_start:%1;").arg(receiver_.load()));
}

void TCIClient::stopRxAudio()
{
    sendText(QStringLiteral("audio_stop:%1;").arg(receiver_.load()));
}

void TCIClient::sendTxAudio(QByteArray const &monoInt16Pcm,
                            TciTxAudioPolicy const &policy)
{
    if (QThread::currentThread() != thread()) {
        QMetaObject::invokeMethod(
            this,
            [this, monoInt16Pcm, policy]() {
                sendTxAudio(monoInt16Pcm, policy);
            },
            Qt::QueuedConnection);
        return;
    }

    if (!socket_ || socket_->state() != QAbstractSocket::ConnectedState)
        return;

    if (monoInt16Pcm.isEmpty())
        return;

    if (monoInt16Pcm.size() % qsizetype(sizeof(qint16))) {
        qWarning() << "Ignoring unaligned TCI TX PCM block:"
                   << monoInt16Pcm.size();
        return;
    }

    int const monoInputSamples =
        monoInt16Pcm.size() / int(sizeof(qint16));

    QByteArray payload;
    quint32 headerSampleCount = 0;

    // Internal modulator is 48-kHz mono int16; never relabel its rate.
    if (policy.sampleRate != 48000 ||
        (policy.channels != 1 && policy.channels != 2)) {
        qWarning() << "Unsupported TCI TX rate/channels:"
                   << policy.sampleRate << policy.channels;
        return;
    }

    // Production TX conversion uses the same PCM module exercised by CTest.
    // The header count is the total number of scalar values across channels.
    payload = TciAudioPcm::encodeFromMonoInt16(
        monoInt16Pcm,
        quint32(policy.sampleType),
        quint32(policy.channels),
        &headerSampleCount);

    if (payload.isEmpty()) {
        qWarning() << "Unsupported or invalid TCI TX audio format:"
                   << policy.sampleType << policy.channels;
        return;
    }

    if (headerSampleCount != quint32(monoInputSamples * policy.channels)) {
        qWarning() << "Unexpected TCI TX sample count:" << headerSampleCount;
        return;
    }

    QByteArray const frame =
        TCIStream::makeTxAudioFrameWithSampleCount(
            payload,
            headerSampleCount,
            quint32(receiver_.load()),
            quint32(policy.sampleRate),
            quint32(policy.sampleType),
            quint32(policy.channels));

    if (frame.size() <= 64) {
        qWarning() << "Refusing to send empty TCI TX audio frame:"
                   << "payloadBytes=" << payload.size()
                   << "frameBytes=" << frame.size();
        return;
    }

    if (!canSend())
        return;

    // Log the format once per TX instead of once per 512-sample frame.
    if (!tx_frame_logged_) {
        tx_frame_logged_ = true;
        qCInfo(tcinetworking_js8).noquote()
            << "TCI TX first audio frame:"
            << "stream=" << tciStreamTypeName(TCIStream::TX_AUDIO_STREAM)
            << "receiver=" << receiver_.load()
            << "rate=" << policy.sampleRate
            << "type=" << tciSampleTypeName(policy.sampleType)
            << "sampleCount=" << headerSampleCount
            << "channels=" << policy.channels
            << "payloadBytes=" << payload.size()
            << "messageBytes=" << frame.size()
            << "sampleCountMeaning="
            << tciSampleCountMeaningName(policy.sampleCountMeaning);
    }

    socket_->sendBinaryMessage(frame);
}

void TCIClient::sendTxAudioMonoInt16(QByteArray const &pcm)
{
    // Derive push-mode format on the client's own thread, where the
    // protocol handler and observed capabilities are updated.  The
    // modulator supplies int16 PCM regardless of the wire format.
    if (QThread::currentThread() != thread()) {
        QMetaObject::invokeMethod(
            this,
            [this, pcm]() { sendTxAudioMonoInt16(pcm); },
            Qt::QueuedConnection);
        return;
    }

    if (!connected_ || !ready_ || pcm.isEmpty())
        return;

    ensureProtocolHandler();
    TciTxAudioPolicy policy =
        protocol_handler_->deriveTxAudioPolicy(server_info_, capabilities_);

    // The client-paced fallback must not accidentally adopt the format
    // from a TX_CHRONO frame. Only this function's push path is changed.
    if (policy.timing != TciTxAudioPolicy::Timing::ClientPaced)
        return;

    // Push pacing is fixed at 48 kHz / 512 mono input samples. Keep
    // the handler's version-specific wire sample type, but constrain
    // the remaining parameters to those this implementation produces.
    policy.sampleRate = 48000;
    policy.channels = 1;

    policy.samplesPerFrame = 512;

    if (!push_policy_logged_) {
        push_policy_logged_ = true;
        qCInfo(tcinetworking_js8).noquote()
            << "TCI TX push fallback:"
            << "server=" << server_info_.programName
            << "protocol=" << server_info_.protocolVersion
            << "generation=" << tciGenerationName(protocol_generation_)
            << "sampleType=" << tciSampleTypeName(policy.sampleType)
            << "sampleRate=" << policy.sampleRate
            << "channels=" << policy.channels
            << "samplesPerFrame=" << policy.samplesPerFrame
            << "sampleCountMeaning="
            << tciSampleCountMeaningName(policy.sampleCountMeaning);
        if (protocol_generation_ == TciProtocolGeneration::Unknown)
            qCWarning(tcinetworking_js8)
                << "Unknown TCI protocol; using conservative int16 push fallback";
    }

    sendTxAudio(pcm, policy);
}

void TCIClient::onConnected()
{
    connect_timer_->stop();
    connected_ = true;
    connecting_ = false;

    qCInfo(tcinetworking_js8) << "Connected to TCI server";

    Q_EMIT connected();
}

void TCIClient::onDisconnected()
{
    // A refused connection can arrive here first, before (or without) the
    // socket's error signal. Report it as the failure it is.
    if (connecting_) {
        connecting_ = false;
        QString const message = socket_ && !socket_->errorString().isEmpty()
                                    ? socket_->errorString()
                                    : tr("TCI server did not answer.");
        destroySocket();
        qCWarning(tcinetworking_js8) << "TCI connection failed:" << message;
        Q_EMIT error(message, url_);
        return;
    }

    connected_ = false;
    connecting_ = false;
    ready_ = false;

    qCInfo(tcinetworking_js8) << "Disconnected from TCI server";

    destroySocket();

    Q_EMIT disconnected(url_);
}

void TCIClient::onTextMessageReceived(const QString &message)
{
    // One WebSocket message may carry several commands: "a:1;b:2;".
    const auto commands = message.split(QLatin1Char(';'), Qt::SkipEmptyParts);

    for (const QString &command : commands)
        if (!command.trimmed().isEmpty())
            handleCommand(command);
}

void TCIClient::handleCommand(const QString &message)
{
    const QString name = commandName(message);
    const QStringList args = commandArgs(message);

    // Routine CAT polling is high-volume; retain it at debug level.
    if (name == "vfo" || name == "dds" ||
        name == "modulation" || name == "split_enable" ||
        name == "trx" || name == "ptt")
        qCDebug(tcinetworking_js8).noquote() << "TCI RX text:" << message;
    else
        qCInfo(tcinetworking_js8).noquote() << "TCI RX text:" << message;

    ensureProtocolHandler();

    protocol_handler_->handleTextCommand(name,
                                         args,
                                         server_info_,
                                         capabilities_);

    if (name == "protocol")
        selectProtocolHandler();

    // After the protocol state, so that a ready() handler sees it complete.
    parseCommand(name, args);

    // Capture a complete server identity after the initial announcements.
    // Capture one negotiation snapshot rather than every polling reply.
    if (name == "ready") {
        if (!server_info_logged_) {
            logServerInfo();
            server_info_logged_ = true;
        }
        logCapabilities();
        logTxPolicy();
    }
}

void TCIClient::onBinaryMessageReceived(QByteArray const &message)
{
    Q_ASSERT(QThread::currentThread() == thread());
    ++rx_statistics_.binaryMessages;
    TCIStream::StreamFrame const frame = TCIStream::parseFrame(
        message,
        TCIStream::protocolHasChannelsField(server_info_.protocolVersion));

    if (!frame.valid) {
        ++rx_statistics_.invalidMessages;
        qWarning() << "Invalid TCI binary frame:" << message.size();
        return;
    }

    if ((frame.streamType == TCIStream::RX_AUDIO_STREAM ||
         frame.streamType == TCIStream::TX_CHRONO) &&
        frame.receiver != quint32(receiver_.load()))
        return;

    // TX_CHRONO is a repetitive pacing request, not a one-time event.
    if (frame.streamType != TCIStream::RX_AUDIO_STREAM &&
        frame.streamType != TCIStream::TX_CHRONO)
        logBinaryFrame(QStringLiteral("RX"), frame, message.size());

    ensureProtocolHandler();

    if (protocol_handler_)
        protocol_handler_->handleBinaryFrame(frame, capabilities_);

    if (frame.streamType == TCIStream::TX_CHRONO) {
        if (!chrono_format_logged_) {
            chrono_format_logged_ = true;
            logBinaryFrame(QStringLiteral("RX"), frame, message.size());
            logCapabilities();
            // READY may have logged a push policy before CHRONO was known.
            policy_logged_ = false;
            logTxPolicy();
        }

        if (protocol_handler_) {
            TciTxAudioPolicy const policy =
                protocol_handler_->deriveTxAudioPolicy(server_info_, capabilities_);

            Q_EMIT txChronoRequested(policy);
        }

        return;
    }

    if (frame.streamType != TCIStream::RX_AUDIO_STREAM) {
        qCInfo(tcinetworking_js8) << "Ignoring non-RX TCI stream type:"
                << tciStreamTypeName(frame.streamType);
        return;
    }

    ++rx_statistics_.audioFrames;
    if (!rx_format_logged_) {
        rx_format_logged_ = true;
        logBinaryFrame(QStringLiteral("RX"), frame, message.size());
        logCapabilities();
    }

    if (frame.sampleRate != 48000) {
        qWarning() << "Unsupported TCI RX sample rate:" << frame.sampleRate;
        return;
    }

    QByteArray const monoInt16 =
    TciAudioPcm::decodeToMonoInt16(frame, rx_gain_);

    if (monoInt16.isEmpty())
        return;

    ++rx_statistics_.decodedFrames;
    rx_statistics_.decodedBytes += quint64(monoInt16.size());
    Q_EMIT rxAudioFrame(monoInt16,
                        static_cast<int>(frame.sampleRate));
}

void TCIClient::onErrorOccurred(QAbstractSocket::SocketError socketError)
{
    QString const message =
        socket_ ? socket_->errorString()
                : tr("Unknown TCI socket error.");

    if (socketError == QAbstractSocket::RemoteHostClosedError) {
        qCInfo(tcinetworking_js8) << "TCI socket closed by remote host:"
                << message;

        Q_EMIT error(tr("TCI disconnected"), url_);

        return;
    }

    qCWarning(tcinetworking_js8) << "TCI socket error:" << message;
    // A failed initial connect may not emit disconnected(). Without
    // clearing this flag subsequent retries return as 'already connecting'.
    if (!connected_) {
        connecting_ = false;
        destroySocket();
    }
    Q_EMIT error(message, url_);
}

TCIClient::RxStatistics TCIClient::rxStatistics() const
{
    Q_ASSERT(QThread::currentThread() == thread());
    return rx_statistics_;
}

bool TCIClient::isRxIdle() const
{
    Q_ASSERT(QThread::currentThread() == thread());
    return ptt_state_seen_ && !ptt_state_;
}

void TCIClient::resetProtocolState()
{
    rx_statistics_ = {};
    server_info_ = {};
    capabilities_ = {};
    protocol_handler_.reset();
    protocol_generation_ = TciProtocolGeneration::Unknown;

    server_info_logged_ = false;
    policy_logged_ = false;
    push_policy_logged_ = false;
    rx_format_logged_ = false;
    chrono_format_logged_ = false;
    tx_frame_logged_ = false;
    ptt_state_seen_ = false;
    ptt_state_ = false;
}

void TCIClient::ensureProtocolHandler()
{
    if (protocol_handler_)
        return;

    protocol_handler_ = std::make_unique<TciProtocolUnknownHandler>();
    protocol_generation_ = TciProtocolGeneration::Unknown;
}

void TCIClient::selectProtocolHandler()
{
    QVersionNumber const version =
        QVersionNumber::fromString(server_info_.protocolVersion);

    TciProtocolGeneration next_generation =
        TciProtocolGeneration::Unknown;

    if (!version.isNull()) {
        QVersionNumber const modern_boundary(1, 10);

        if (version < modern_boundary)
            next_generation = TciProtocolGeneration::LegacyV1;
        else if (version.majorVersion() <= 2)
            next_generation = TciProtocolGeneration::V2;
        else
            next_generation = TciProtocolGeneration::Unknown;
    }

    if (protocol_handler_ && protocol_generation_ == next_generation)
        return;

    switch (next_generation) {
    case TciProtocolGeneration::LegacyV1:
        protocol_handler_ = std::make_unique<TciProtocolLegacyV1Handler>();
        break;

    case TciProtocolGeneration::V2:
        protocol_handler_ = std::make_unique<TciProtocolV2Handler>();
        break;

    case TciProtocolGeneration::Unknown:
        protocol_handler_ = std::make_unique<TciProtocolUnknownHandler>();
        break;
    }

    protocol_generation_ = next_generation;
    policy_logged_ = false;

    qCInfo(tcinetworking_js8).noquote()
        << "TCI protocol handler selected:"
        << tciGenerationName(protocol_generation_)
        << "program=" << server_info_.programName
        << "version=" << server_info_.protocolVersion;
}

void TCIClient::emitReadyIfReady()
{
    if (QThread::currentThread() != thread()) {
        QMetaObject::invokeMethod(
            this,
            [this]() {
                emitReadyIfReady();
            },
            Qt::QueuedConnection);
        return;
    }

    if (ready_)
        Q_EMIT ready(url_);
}

void TCIClient::logServerInfo() const
{
    qCInfo(tcinetworking_js8).noquote()
        << "TCI server info:"
        << "program=" << server_info_.programName
        << "protocol=" << server_info_.protocolVersion
        << "device=" << server_info_.device;
}

void TCIClient::logCapabilities() const
{
    qCInfo(tcinetworking_js8).noquote()
        << "TCI capabilities:"
        << "ready=" << capabilities_.readySeen
        << "start=" << capabilities_.startSeen
        << "receiveOnlySeen=" << capabilities_.receiveOnlySeen
        << "receiveOnly=" << capabilities_.receiveOnly
        << "txEnableSeen=" << capabilities_.txEnableSeen
        << "txEnabled=" << capabilities_.txEnabled
        << "txChronoSeen=" << capabilities_.txChronoSeen
        << "textAudioType="
        << (capabilities_.textAudio.sampleTypeSeen
                ? tciSampleTypeName(capabilities_.textAudio.sampleType)
                : QStringLiteral("unknown"))
        << "textAudioChannels="
        << (capabilities_.textAudio.channelsSeen
                ? QString::number(capabilities_.textAudio.channels)
                : QStringLiteral("unknown"))
        << "textAudioSamples="
        << (capabilities_.textAudio.samplesSeen
                ? QString::number(capabilities_.textAudio.samplesPerFrame)
                : QStringLiteral("unknown"))
        << "textAudioRate="
        << (capabilities_.textAudio.sampleRateSeen
                ? QString::number(capabilities_.textAudio.sampleRate)
                : QStringLiteral("unknown"))
        << "rxAudioType="
        << (capabilities_.rxAudio.sampleTypeSeen
                ? tciSampleTypeName(capabilities_.rxAudio.sampleType)
                : QStringLiteral("unknown"))
        << "rxAudioChannels="
        << (capabilities_.rxAudio.channelsSeen
                ? QString::number(capabilities_.rxAudio.channels)
                : QStringLiteral("unknown"))
        << "rxAudioSamples="
        << (capabilities_.rxAudio.samplesSeen
                ? QString::number(capabilities_.rxAudio.samplesPerFrame)
                : QStringLiteral("unknown"))
        << "rxAudioRate="
        << (capabilities_.rxAudio.sampleRateSeen
                ? QString::number(capabilities_.rxAudio.sampleRate)
                : QStringLiteral("unknown"))
        << "txChronoType="
        << (capabilities_.txChronoAudio.sampleTypeSeen
                ? tciSampleTypeName(capabilities_.txChronoAudio.sampleType)
                : QStringLiteral("unknown"))
        << "txChronoChannels="
        << (capabilities_.txChronoAudio.channelsSeen
                ? QString::number(capabilities_.txChronoAudio.channels)
                : QStringLiteral("unknown"))
        << "txChronoSamples="
        << (capabilities_.txChronoAudio.samplesSeen
                ? QString::number(capabilities_.txChronoAudio.samplesPerFrame)
                : QStringLiteral("unknown"))
        << "txChronoRate="
        << (capabilities_.txChronoAudio.sampleRateSeen
                ? QString::number(capabilities_.txChronoAudio.sampleRate)
                : QStringLiteral("unknown"));
}

void TCIClient::logTxPolicy()
{
    if (!protocol_handler_)
        return;

    TciTxAudioPolicy const policy =
        protocol_handler_->deriveTxAudioPolicy(server_info_, capabilities_);

    /*
     * Log repeatedly until something meaningful has been observed. After that,
     * only log when the policy is first derived after handler selection.
     */
    if (policy_logged_)
        return;

    qCInfo(tcinetworking_js8).noquote()
        << "TCI derived TX policy:"
        << "handler=" << tciGenerationName(protocol_generation_)
        << "timing=" << tciTxTimingName(policy.timing)
        << "sampleType=" << tciSampleTypeName(policy.sampleType)
        << "channels=" << policy.channels
        << "samplesPerFrame=" << policy.samplesPerFrame
        << "sampleRate=" << policy.sampleRate
        << "sampleCountMeaning="
        << tciSampleCountMeaningName(policy.sampleCountMeaning);

    policy_logged_ = true;
}

void TCIClient::logBinaryFrame(QString const &direction,
                               TCIStream::StreamFrame const &frame,
                               qsizetype messageBytes) const
{
    qCInfo(tcinetworking_js8).noquote()
        << "TCI" << direction << "binary:"
        << "stream=" << tciStreamTypeName(frame.streamType)
        << "receiver=" << frame.receiver
        << "rate=" << frame.sampleRate
        << "type=" << tciSampleTypeName(frame.sampleType)
        << "sampleCount=" << frame.sampleCount
        << "channels=" << frame.channels
        << "payloadBytes=" << frame.payload.size()
        << "messageBytes=" << messageBytes;
}

void TCIClient::sendText(QString const &message)
{
    if (QThread::currentThread() != thread()) {
        QMetaObject::invokeMethod(
            this,
            [this, message]() {
                sendText(message);
            },
            Qt::QueuedConnection);
        return;
    }

    if (!canSend())
        return;

    socket_->sendTextMessage(message);
}

bool TCIClient::canSend() const
{
    return socket_
        && socket_->state() == QAbstractSocket::ConnectedState;
}

bool TCIClient::isForReceiver(const QStringList &args) const
{
    bool ok = false;
    return !args.isEmpty() && args.at(0).toInt(&ok) == receiver_ && ok;
}

void TCIClient::parseCommand(const QString &name, const QStringList &args)
{
    if (name == "ready") {
        if (!ready_) {
            ready_ = true;
            Q_EMIT ready(url_);
        }

        return;
    }

    if (name == "start" || name == "stop") {
        Q_EMIT radioRunningChanged(name == "start");
        return;
    }

    if (name == "rx_enable") {
        bool ok = false;
        const int receiver = args.value(0).toInt(&ok);

        if (ok && args.size() >= 2)
            Q_EMIT receiverEnabledChanged(
                receiver, args.at(1).compare("true", Qt::CaseInsensitive) == 0);

        return;
    }

    if (name == "vfo") {
        if (args.size() == 3 && isForReceiver(args)) {
            bool channelOk = false;
            const int channel = args.at(1).toInt(&channelOk);

            bool freqOk = false;
            const qint64 hz = args.at(2).toLongLong(&freqOk);

            if (channelOk && freqOk && hz > 0) {
                if (channel == 0)
                    emit frequencyChanged(hz);
                else if (channel == 1)
                    emit txFrequencyChanged(hz);
            }
        }

        return;
    }

    if (name == "dds")
    {
        // Receiver center frequency, not the tuned VFO frequency.
        // Subspace does not currently consume this information.
        return;
    }

    if (name == "split_enable") {
        if (args.size() >= 2 && isForReceiver(args)) {
            const QString value = args.at(1).trimmed().toLower();

            emit splitChanged(
                value == "true" ||
                value == "1" ||
                value == "on" ||
                value == "tx"
            );
        }

        return;
    }

    if (name == "modulation") {
        // Some servers put a channel number before the mode.
        if (args.size() >= 2 && isForReceiver(args)) {
            const QString mode = args.last().trimmed().toUpper();

            if (!mode.isEmpty())
                emit modeChanged(mode);
        }

        return;
    }

    if (name == "tx_sensors") {
        // receiver, microphone dBm, RMS watts, peak watts, SWR
        QStringList values = args;

        // Thetis writes the numbers in the format of its Windows language:
        // with decimal commas each one arrives as two arguments.
        if (values.size() == 9) {
            values = {args.at(0)};
            for (int i = 1; i < 9; i += 2)
                values << args.at(i) + '.' + args.at(i + 1);
        }

        if (values.size() == 5 && isForReceiver(values)) {
            bool wattsOk = false;
            const float watts = values.at(2).toFloat(&wattsOk);
            bool swrOk = false;
            const float swr = values.at(4).toFloat(&swrOk);

            if (wattsOk && swrOk && std::isfinite(watts) && std::isfinite(swr))
                Q_EMIT txMetersChanged(watts, swr);
        }

        return;
    }

    if (name == "trx" || name == "ptt") {
        if (args.size() >= 2 && isForReceiver(args)) {
            const QString value = args.at(1).trimmed().toLower();

            const bool transmitting =
                value == "true" ||
                value == "1" ||
                value == "on" ||
                value == "tx";

            if (!ptt_state_seen_ || ptt_state_ != transmitting) {
                qCInfo(tcinetworking_js8)
                    << "TCI PTT state:" << (transmitting ? "TX" : "RX");
                ptt_state_seen_ = true;
                ptt_state_ = transmitting;
            }

            // A completed transmission permits one format log on next TX.
            if (!transmitting)
                tx_frame_logged_ = false;

            emit pttChanged(transmitting);
        }

        return;
    }
}

QString TCIClient::commandName(const QString &message)
{
    QString s = message.trimmed();

    if (s.endsWith(';'))
        s.chop(1);

    const int colon = s.indexOf(':');

    if (colon < 0)
        return s.trimmed().toLower();

    return s.left(colon).trimmed().toLower();
}

QStringList TCIClient::commandArgs(const QString &message)
{
    QString s = message.trimmed();

    if (s.endsWith(';'))
        s.chop(1);

    const int colon = s.indexOf(':');

    if (colon < 0)
        return {};

    const QString argString = s.mid(colon + 1).trimmed();

    if (argString.isEmpty())
        return {};

    QStringList out;

    const auto parts = argString.split(',', Qt::KeepEmptyParts);

    for (const QString &part : parts)
        out << part.trimmed();

    return out;
}

Q_LOGGING_CATEGORY(tcinetworking_js8, "tcinetworking.js8", QtInfoMsg)
