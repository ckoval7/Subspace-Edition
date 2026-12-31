/**
 * @file TCITransceiver.cpp
 * @brief Rig control over TCI. See header.
 */

#include "TCITransceiver.h"

#include "JS8_Network/TCISession.h"

#include <QDeadlineTimer>
#include <QLoggingCategory>
#include <QMutex>
#include <QMutexLocker>
#include <QThread>
#include <QWaitCondition>

#include <algorithm>

#include "moc_TCITransceiver.cpp"

Q_LOGGING_CATEGORY(tcitransceiver_js8, "tcitransceiver.js8", QtWarningMsg)

namespace {
char const *const rx1_name = "TCI Client RX1";
char const *const rx2_name = "TCI Client RX2";

int constexpr connect_timeout_ms{5000};
// The confirmation times WSJT-X 3.3 allows.
int constexpr rx_frequency_timeout_ms{2000};
int constexpr tx_frequency_timeout_ms{1000};
int constexpr split_timeout_ms{500};
int constexpr mode_timeout_ms{1000};
int constexpr ptt_timeout_ms{1000};
int constexpr rx2_timeout_ms{1000};
int constexpr resend_ms{200};

Transceiver::MODE to_mode(QString const &tci) {
    QString const m = tci.toLower();
    if (m == "usb") return Transceiver::USB;
    if (m == "lsb") return Transceiver::LSB;
    if (m == "digu") return Transceiver::DIG_U;
    if (m == "digl") return Transceiver::DIG_L;
    if (m == "am" || m == "sam") return Transceiver::AM;
    if (m == "fm" || m == "nfm" || m == "wfm") return Transceiver::FM;
    if (m == "cw" || m == "cwu") return Transceiver::CW;
    if (m == "cwl") return Transceiver::CW_R;
    return Transceiver::UNK;
}

// Empty where TCI has no such mode: the rig's mode is then left alone.
QString to_tci(Transceiver::MODE mode) {
    switch (mode) {
    case Transceiver::USB: return QStringLiteral("usb");
    case Transceiver::LSB: return QStringLiteral("lsb");
    case Transceiver::DIG_U: return QStringLiteral("digu");
    case Transceiver::DIG_L: return QStringLiteral("digl");
    case Transceiver::AM: return QStringLiteral("am");
    case Transceiver::FM:
    case Transceiver::DIG_FM: return QStringLiteral("nfm");
    case Transceiver::CW: return QStringLiteral("cw");
    case Transceiver::CW_R: return QStringLiteral("cwl");
    default: return {};
    }
}
} // namespace

struct TCITransceiver::RigState {
    QMutex mutex;
    QWaitCondition changed;

    bool ready{false};
    bool lost{false};
    QString lost_reason;

    enum class Radio { unknown, on, off } radio{Radio::unknown};
    bool rx2_known{false};
    bool rx2{false};
    Frequency vfo_a{0};
    Frequency vfo_b{0};
    bool split_known{false};
    bool split{false};
    QString mode;
    bool ptt_known{false};
    bool ptt{false};
    float watts{-1.f}; // of this transmission, -1 = no report yet
    float swr{-1.f};
};

void TCITransceiver::register_transceivers(
    TransceiverFactory::Transceivers *registry, int id1, int id2) {
    (*registry)[rx1_name] = TransceiverFactory::Capabilities{
        id1, TransceiverFactory::Capabilities::network, true};
    (*registry)[rx2_name] = TransceiverFactory::Capabilities{
        id2, TransceiverFactory::Capabilities::network, true};
}

TCITransceiver::TCITransceiver(std::unique_ptr<TransceiverBase> wrapped,
                               TCISession *session, int receiver,
                               QString const &server, bool use_for_ptt,
                               int poll_interval, QObject *parent)
    : PollingTransceiver{poll_interval, parent}, wrapped_{std::move(wrapped)},
      session_{session}, client_{session ? session->client() : nullptr},
      receiver_{receiver}, url_{TCISession::serverUrl(server)},
      server_{server}, use_for_ptt_{use_for_ptt},
      rig_{std::make_shared<RigState>()} {}

TCITransceiver::~TCITransceiver() { unwatch_client(); }

// The handlers below run on the session's thread. They hold the state block
// by shared pointer and never touch this object, so one that is still running
// while this object goes away is harmless.
void TCITransceiver::watch_client() {
    rig_ = std::make_shared<RigState>();

    auto const store = [rig = rig_](auto &&change) {
        QMutexLocker lock{&rig->mutex};
        change(*rig);
        rig->changed.wakeAll();
    };
    auto const lose = [store, url = url_](QString const &reason,
                                          QUrl const &where) {
        if (where != url) return;
        store([&](RigState &s) {
            if (s.lost) return; // keep the first reason
            s.lost = true;
            s.lost_reason = reason;
        });
    };
    auto const direct = Qt::DirectConnection;

    connections_
        << connect(client_, &TCIClient::ready, client_,
                   [store, url = url_](QUrl const &where) {
                       if (where == url)
                           store([](RigState &s) { s.ready = true; });
                   }, direct)
        << connect(client_, &TCIClient::error, client_,
                   [lose](QString const &reason, QUrl const &where) {
                       lose(reason, where);
                   }, direct)
        << connect(client_, &TCIClient::disconnected, client_,
                   [lose](QUrl const &where) {
                       lose(tr("the server closed the connection"), where);
                   }, direct)
        << connect(client_, &TCIClient::radioRunningChanged, client_,
                   [store](bool on) {
                       store([on](RigState &s) {
                           s.radio = on ? RigState::Radio::on
                                        : RigState::Radio::off;
                           if (!on) s.ptt = false;
                       });
                   }, direct)
        << connect(client_, &TCIClient::receiverEnabledChanged, client_,
                   [store](int receiver, bool on) {
                       if (receiver == 1)
                           store([on](RigState &s) {
                               s.rx2 = on;
                               s.rx2_known = true;
                           });
                   }, direct)
        << connect(client_, &TCIClient::frequencyChanged, client_,
                   [store](qint64 hz) {
                       store([hz](RigState &s) { s.vfo_a = Frequency(hz); });
                   }, direct)
        << connect(client_, &TCIClient::txFrequencyChanged, client_,
                   [store](qint64 hz) {
                       store([hz](RigState &s) { s.vfo_b = Frequency(hz); });
                   }, direct)
        << connect(client_, &TCIClient::splitChanged, client_,
                   [store](bool on) {
                       store([on](RigState &s) {
                           s.split = on;
                           s.split_known = true;
                       });
                   }, direct)
        << connect(client_, &TCIClient::modeChanged, client_,
                   [store](QString const &mode) {
                       store([&mode](RigState &s) { s.mode = mode; });
                   }, direct)
        << connect(client_, &TCIClient::pttChanged, client_,
                   [store](bool on) {
                       store([on](RigState &s) {
                           s.ptt = on;
                           s.ptt_known = true;
                       });
                   }, direct)
        << connect(client_, &TCIClient::txMetersChanged, client_,
                   [store](float watts, float swr) {
                       store([=](RigState &s) {
                           s.watts = watts;
                           s.swr = swr;
                       });
                   }, direct)
        // A loss is acted on at once, not at the next poll. Registered after
        // the handlers above, so the reason is already stored.
        << connect(client_, &TCIClient::error, this,
                   [this](QString const &reason, QUrl const &where) {
                       if (where == url_) connection_lost(reason);
                   }, Qt::QueuedConnection)
        << connect(client_, &TCIClient::disconnected, this,
                   [this](QUrl const &where) {
                       if (where == url_)
                           connection_lost(
                               tr("the server closed the connection"));
                   }, Qt::QueuedConnection);
}

void TCITransceiver::unwatch_client() {
    for (auto const &connection : connections_)
        disconnect(connection);
    connections_.clear();
}

void TCITransceiver::connection_lost(QString const &reason) {
    // while starting, do_start() reports the failure itself
    if (started_)
        offline(tr("TCI connection to %1 lost: %2")
                    .arg(url_.toString(), reason));
}

bool TCITransceiver::wait_for(Check const &check, int timeout_ms,
                              Send const &resend) {
    QDeadlineTimer const deadline{timeout_ms};
    QMutexLocker lock{&rig_->mutex};
    for (;;) {
        if (rig_->lost) {
            QString const reason = rig_->lost_reason;
            throw error{tr("TCI connection to %1 failed: %2")
                            .arg(url_.toString(), reason)};
        }
        if (check(*rig_)) return true;
        qint64 const left = deadline.remainingTime();
        if (left <= 0) return false;
        if (!rig_->changed.wait(
                &rig_->mutex,
                QDeadlineTimer{std::min<qint64>(left, resend_ms)}) &&
            resend) {
            lock.unlock();
            resend();
            lock.relock();
        }
    }
}

int TCITransceiver::do_start() {
    TRACE_CAT("TCITransceiver", "starting" << url_);

    if (!client_) throw error{tr("TCI is not available")};
    if (url_.isEmpty())
        throw error{tr("Invalid TCI server address: %1").arg(server_)};

    if (wrapped_) wrapped_->start(0);

    unwatch_client();
    watch_client();
    open_ = true;
    meters_on_ = false;
    rx_target_ = tx_target_ = 0;

    client_->setReceiver(receiver_);
    session_->connectToServer(url_);
    if (!wait_for([](RigState const &s) { return s.ready; },
                  connect_timeout_ms))
        throw error{tr("No answer from the TCI server at %1")
                        .arg(url_.toString())};

    // The connection dropped while we were transmitting: the radio may still
    // be keyed by us, and only we know it.
    if (session_->keyed()) {
        auto const unkey = [this] {
            client_->setPtt(false, false);
            client_->queryPtt();
        };
        unkey();
        if (!wait_for([](RigState const &s) { return s.ptt_known && !s.ptt; },
                      ptt_timeout_ms, unkey))
            throw error{tr("The radio did not stop transmitting")};
        session_->setKeyed(false);
    }

    if (receiver_ == 1) {
        auto const query = [this] { client_->queryReceiverEnabled(1); };
        query();
        wait_for([](RigState const &s) { return s.rx2_known; },
                 rx2_timeout_ms, query);
        bool const was_on = [this] {
            QMutexLocker lock{&rig_->mutex};
            return rig_->rx2;
        }();
        if (!was_on) {
            client_->setReceiverEnabled(1, true);
            if (!wait_for([](RigState const &s) { return s.rx2; },
                          rx2_timeout_ms, query))
                throw error{tr("RX2 could not be switched on")};
            enabled_rx2_ = true;
        }
    }

    auto const query = [this] {
        client_->queryFrequency();
        client_->queryMode();
        client_->querySplit();
    };
    query();
    bool const known = wait_for(
        [](RigState const &s) {
            return s.radio == RigState::Radio::off ||
                   (s.vfo_a && s.split_known && !s.mode.isEmpty());
        },
        rx_frequency_timeout_ms, query);

    RigState::Radio radio;
    Frequency vfo_a;
    bool split;
    {
        QMutexLocker lock{&rig_->mutex};
        radio = rig_->radio;
        vfo_a = rig_->vfo_a;
        split = rig_->split;
    }
    if (radio == RigState::Radio::off)
        throw error{tr("The radio is switched off in the TCI server program")};
    if (!vfo_a) throw error{tr("The TCI server reported no frequency")};
    if (!known)
        qCWarning(tcitransceiver_js8)
            << "TCI server did not report its split state or mode";

    // Start from simplex: Subspace turns split on itself when it wants it.
    if (split && !set_split(false))
        throw error{tr("Split could not be switched off")};

    started_ = true;
    poll();
    return 0;
}

void TCITransceiver::do_stop() {
    TRACE_CAT("TCITransceiver", "stopping");

    started_ = false;
    if (open_) {
        open_ = false;
        unwatch_client();
        if (enabled_rx2_) client_->setReceiverEnabled(1, false);
        enabled_rx2_ = false;

        // Done before returning, so that a new instance never sees the end
        // of this connection as the end of its own.
        session_->disconnectAndWait();
    }
    if (wrapped_) wrapped_->stop();
}

bool TCITransceiver::set_rx_frequency(Frequency f) {
    auto const there = [f](RigState const &s) { return s.vfo_a == f; };
    if (wait_for(there, 0)) return true;
    client_->setFrequency(qint64(f));
    auto const query = [this] { client_->queryFrequency(); };
    query();
    return wait_for(there, rx_frequency_timeout_ms, query);
}

bool TCITransceiver::set_tx_frequency(Frequency f) {
    auto const there = [f](RigState const &s) { return s.vfo_b == f; };
    if (wait_for(there, 0)) return true;
    client_->setTxFrequency(qint64(f));
    auto const query = [this] { client_->queryTxFrequency(); };
    query();
    return wait_for(there, tx_frequency_timeout_ms, query);
}

bool TCITransceiver::set_split(bool on) {
    auto const there = [on](RigState const &s) {
        return s.split_known && s.split == on;
    };
    if (wait_for(there, 0)) return true;
    client_->setSplit(on);
    auto const query = [this] { client_->querySplit(); };
    query();
    return wait_for(there, split_timeout_ms, query);
}

void TCITransceiver::set_mode(MODE mode) {
    QString const name = to_tci(mode);
    if (name.isEmpty()) return;

    auto const there = [mode](RigState const &s) {
        return to_mode(s.mode) == to_mode(to_tci(mode));
    };
    if (!wait_for(there, 0)) {
        client_->setMode(name);
        auto const query = [this] { client_->queryMode(); };
        query();
        if (!wait_for(there, mode_timeout_ms, query)) {
            qCWarning(tcitransceiver_js8) << "mode" << name << "not confirmed";
            return;
        }
    }
    update_mode(mode);
}

void TCITransceiver::do_frequency(Frequency f, MODE mode, bool) {
    TRACE_CAT("TCITransceiver", f << mode);

    rx_target_ = f;
    if (set_rx_frequency(f)) {
        update_rx_frequency(f);
    } else {
        // An operator turning the dial can cause this while receiving. The
        // dial shown stays the radio's own, and keying checks again.
        if (state().ptt()) throw error{tr("The TCI server did not set the frequency")};
        qCWarning(tcitransceiver_js8) << "frequency" << f << "not confirmed";
        QMutexLocker lock{&rig_->mutex};
        update_rx_frequency(rig_->vfo_a);
    }
    set_mode(mode);
}

void TCITransceiver::do_tx_frequency(Frequency tx, MODE mode, bool no_ignore) {
    TRACE_CAT("TCITransceiver", tx << mode);

    tx_target_ = tx;
    // Split first: a server may load VFO B when split comes on.
    bool const done = set_split(tx != 0) && (!tx || set_tx_frequency(tx));
    if (!done) {
        if (no_ignore || state().ptt())
            throw error{tr("The TCI server did not set the split frequency")};
        qCWarning(tcitransceiver_js8) << "split" << tx << "not confirmed";
    }
    {
        QMutexLocker lock{&rig_->mutex};
        update_split(rig_->split);
        update_other_frequency(rig_->split ? rig_->vfo_b : 0);
    }
    if (tx) set_mode(mode);
}

void TCITransceiver::do_mode(MODE mode) {
    TRACE_CAT("TCITransceiver", mode);
    set_mode(mode);
}

// Never transmit on a frequency the server has not confirmed. The radio may
// have been retuned, or have dropped split by itself, since it was set.
void TCITransceiver::confirm_before_keying() {
    if (tx_target_) {
        if (!set_split(true))
            throw error{tr("Not transmitting: the TCI server did not switch split on")};
        if (!set_tx_frequency(tx_target_))
            throw error{tr("Not transmitting: the TCI server did not set the transmit frequency")};
    } else {
        if (!set_split(false))
            throw error{tr("Not transmitting: the TCI server did not switch split off")};
        if (rx_target_ && !set_rx_frequency(rx_target_))
            throw error{tr("Not transmitting: the TCI server did not set the frequency")};
    }
}

// The server sends the meters by itself, so unlike CAT they cost no reads
// while keyed and can follow the whole transmission.
void TCITransceiver::watch_meters(bool on) {
    if (on) {
        QMutexLocker lock{&rig_->mutex};
        rig_->watts = rig_->swr = -1.f;
    }
    if (on != meters_on_) client_->setTxMeters(on);
    meters_on_ = on;
}

void TCITransceiver::do_ptt(bool on) {
    TRACE_CAT("TCITransceiver", on);

    if (!use_for_ptt_) {
        if (on) {
            confirm_before_keying();
            watch_meters(meters_wanted());
        }
        if (wrapped_) {
            TransceiverState next{wrapped_->state()};
            next.ptt(on);
            wrapped_->set(next, 0);
        }
        if (!on) watch_meters(false);
        update_PTT(on);
        return;
    }

    if (on) {
        confirm_before_keying();
        watch_meters(meters_wanted());
        // Set before the command goes out: if the connection drops now the
        // radio may be keyed.
        session_->setKeyed(true);
        client_->setPtt(true, session_->txAudio());
        if (!wait_for([](RigState const &s) { return s.ptt; }, ptt_timeout_ms,
                      [this] { client_->queryPtt(); })) {
            client_->setPtt(false, false);
            throw error{tr("The radio did not start transmitting")};
        }
    } else if (session_->keyed()) {
        // Only what we keyed: another program may share this radio.
        auto const unkey = [this] {
            client_->setPtt(false, false);
            client_->queryPtt();
        };
        unkey();
        if (!wait_for([](RigState const &s) { return !s.ptt; }, ptt_timeout_ms,
                      unkey))
            throw error{tr("The radio did not stop transmitting")};
        session_->setKeyed(false);
        watch_meters(false);
    }
    update_PTT(on);
}

void TCITransceiver::poll() {
    {
        QMutexLocker lock{&rig_->mutex};
        if (rig_->lost)
            throw error{tr("TCI connection to %1 lost: %2")
                            .arg(url_.toString(), rig_->lost_reason)};
        if (rig_->radio == RigState::Radio::off)
            throw error{
                tr("The radio was switched off in the TCI server program")};

        update_rx_frequency(rig_->vfo_a);
        if (!state().ptt()) rx_target_ = rig_->vfo_a; // follow the dial
        update_split(rig_->split);
        update_other_frequency(rig_->split ? rig_->vfo_b : 0);
        update_mode(to_mode(rig_->mode));
        if (use_for_ptt_) update_PTT(rig_->ptt);
        if (meters_on_ && state().ptt()) update_meters(rig_->watts, rig_->swr);
    }

    // Changes are pushed to us, but a server may drop a report (Thetis
    // rate-limits them), so ask as well. Answers count at the next poll.
    client_->queryFrequency();
    if (tx_target_) client_->queryTxFrequency();
}
