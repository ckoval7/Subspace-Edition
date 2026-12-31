#ifndef TCI_TRANSCEIVER_HPP__
#define TCI_TRANSCEIVER_HPP__

#include "PollingTransceiver.h"
#include "TransceiverFactory.h"

#include <QList>
#include <QMetaObject>
#include <QString>
#include <QUrl>

#include <functional>
#include <memory>

class TCIClient;
class TCISession;

/**
 * @brief Rig control of an SDR program (Thetis, ExpertSDR, ...) over TCI.
 *
 * The WebSocket belongs to the shared TCISession and lives on that session's
 * thread. This object lives on the rig thread. Reports from the server land
 * in a small locked state block; a command here is sent and then waited for
 * until the server reports that it took effect, as the other rig interfaces
 * do. No nested event loop is run.
 *
 * Structure from JS8Call-improved. The rule that nothing is keyed until the
 * server has confirmed the frequencies and split is from WSJT-X 3.3.
 */
class TCITransceiver final : public PollingTransceiver {
    Q_OBJECT

  public:
    static void register_transceivers(TransceiverFactory::Transceivers *,
                                      int id1, int id2);

    /**
     * @param wrapped keys the rig when PTT is not done over TCI, or null
     * @param receiver 0 = RX1, 1 = RX2
     */
    TCITransceiver(std::unique_ptr<TransceiverBase> wrapped,
                   TCISession *session, int receiver, QString const &server,
                   bool use_for_ptt, int poll_interval,
                   QObject *parent = nullptr);
    ~TCITransceiver() override;

  private:
    struct RigState; // what the server last reported, shared between threads

    int do_start() override;
    void do_stop() override;
    void do_frequency(Frequency, MODE, bool no_ignore) override;
    void do_tx_frequency(Frequency, MODE, bool no_ignore) override;
    void do_mode(MODE) override;
    void do_ptt(bool) override;
    void poll() override;

    using Check = std::function<bool(RigState const &)>;
    using Send = std::function<void()>;

    /// Wait until check holds. Repeats resend while waiting, because a server
    /// may drop a report (Thetis rate-limits them). False on timeout; throws
    /// when the connection is lost.
    bool wait_for(Check const &check, int timeout_ms, Send const &resend = {});

    bool set_rx_frequency(Frequency);
    bool set_tx_frequency(Frequency);
    bool set_split(bool);
    void set_mode(MODE);
    void confirm_before_keying();
    void watch_meters(bool);
    void watch_client();
    void unwatch_client();
    void connection_lost(QString const &reason);

    std::unique_ptr<TransceiverBase> wrapped_;
    TCISession *session_;
    TCIClient *client_;
    int receiver_;
    QUrl url_;
    QString server_;
    bool use_for_ptt_;

    std::shared_ptr<RigState> rig_;
    QList<QMetaObject::Connection> connections_;

    bool open_{false};         // do_start() has begun, do_stop() not run
    bool started_{false};      // do_start() completed
    bool meters_on_{false};    // the server is sending transmit meters
    bool enabled_rx2_{false};  // RX2 was off and we turned it on
    Frequency rx_target_{0};   // where VFO A must be to key
    Frequency tx_target_{0};   // where VFO B must be to key, 0 = no split
};

#endif
