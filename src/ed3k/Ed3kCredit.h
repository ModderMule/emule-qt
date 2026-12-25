#pragma once

/// @file Ed3kCredit.h
/// @brief ed3k credits (credit.md) in the daemon: the credit key file, the ledger
/// configuration from the prefs, bids, priority slots sold, and what the GUI shows.
///
/// - The credit key (§2) is Config/ed3k/credit.key: 32 bytes from the CSPRNG that
///   ed3k_credit_address takes, owner-only (Ed3kStore), never logged, wiped after use.
///   It is made on the first enable or by newKey(); import/export go over local IPC only.
/// - Both sides are on unless useCredits is false (YAML only: no CREDIT capability, nothing
///   earned, sold, signed, bid or read); the prefs default to the public ledger:
///   creditConfigure only with chain ID + contract. Without ledger endpoints receipts are still signed and
///   kept (§7.3 "A node that reaches no RPC endpoint ..."); nothing is sold then.
/// - creditConfigure drops the held receipts, so it is called again only when the key, the
///   chain, the contract or the endpoints change.
/// - Receipts taken and not settled yet are kept in Config/ed3k/credit-receipts-<address>.dat with
///   the settlement's waiting time: saved every 15 s when changed, at a stop and before a new
///   configure, given back after it. A crash loses what came since; the anonymous node's are
///   not kept. One key's file is not another's: an imported old key finds its own again.
/// - The first credits: while the balance is 0, what is pending is settled 1 to 3 h (random, the
///   time is kept over a restart) after it is there, not after the 24 to 48 h of the core
///   (§6.2; §9: a random time hides single transfers). Without coin the core asks a peer (§4.3).
///   The core settles sooner by itself with gas to spare (6-12 h) or 500 credits pending (1-3 h).
/// - Settle to spend: a highspeed download (per file or the autostart) that the balance can't
///   start but balance + pending can settles the receipts at least 30 min old, 2-10 min later
///   (random), at most once per hour (§6.2: not right after a transfer).
/// - A ledger that moved (Ed3kCreditPrefs::ledgerMoves, credit.md §6.10): from switchAt on the new
///   contract is used. What the old one still owes is settled there first, for an hour at
///   most and only until settleUntil; then ledgerMoved() for the prefs.
/// - Counters (balance, pending earned and spent, next settlement) go out within 1 s of a receipt
///   as countersChanged (PushEd3kCredits); the core reads the balance every visibleReadS while a
///   GUI shows it (setWatched).
/// - Priority slots (always sold, with endpoints): the engine's queue policy (queueAuto, on from start) grants a
///   CreditSlotHint itself (ffi.md "The queue policy"); this class only counts them.
/// - Bids: bidMaxPrice for every root of an ed3k download (FileStatus seen), 0 = none.
/// - Autostart highspeed download (AutoBid): from autoThreshold credits on, every download
///   bids the credit factor until ~20 credits would be left; then back to bidMaxPrice until
///   the threshold again. Never overdrawn (§6.4): packmule keeps open payments at 80 % of
///   the balance read, this stops on a local estimate between ledger reads.
/// - Highspeed download per file (setFileMode, Transfers menu): that file bids the credit factor or
///   its own, kept in Config/ed3k/credit-files.json. It bids nothing while the balance is too low.
/// - Stake (§6.7): burns and claims for the user (main node only, never the anonymous key,
///   §9.1); the claims of own burns are kept in Config/ed3k/stake-claims.json (not a secret)
///   and read again (creditStakeClaim) at each configure and on refreshClaims(), with the
///   burn's and the claim's tx hashes (batch 12 #10). A claim sent before a restart is read
///   again and claimed again while unpaid; a paid one reads `to` = 0.
/// - A typed id (not an own burn, batch 12 #9, §9.1): readClaim (stakeClaims) → stakeLookup()
///   → claimStake; then it is kept like an own one. A `to` that is the anonymous address is
///   refused (here, and by the core while it hides).
/// - The anonymous credit key (§9.1) is Config/ed3k/credit-anon.key, a secret like credit.key,
///   made when credits are configured; credit-anon.node names the anonymous node ID it belongs
///   to (bound at the first applyAnonKey; a new anonymous key gets a new one, not more often).
///   Set on the core (creditAnonKey) by applyAnonKey() while the node hides. Its address is in
///   the status (anonAddress); no burn names it as `to`, no claim is sent for it (§9.1 "No burn").

#include "Ed3kFfi.h"

#include "prefs/Preferences.h"

#include <QObject>
#include <QString>
#include <QTimer>

#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace eMule::ed3k {

class Ed3kSession;

class Ed3kCredit : public QObject {
    Q_OBJECT

public:
    /// Where a claim is: waiting for readyAt (or ready), claimStake sent, paid.
    enum class ClaimState : int { Waiting = 0, Claiming = 1, Paid = 2 };
    /// A stake claim of an own burn (§6.7), kept for claimStake.
    struct StakeClaim {
        std::uint64_t id = 0;
        ::ed3k::event::CreditAddress to{};
        ::ed3k::Key32 amount{};   ///< uint256 BE, 10^-18 ED3K
        std::uint64_t readyAt = 0;
        ClaimState state = ClaimState::Waiting;
        QString burnTx;    ///< hash hex of the burn; empty: unknown (a typed id)
        QString claimTx;   ///< hash hex of the last claimStake sent; empty: none yet
        /// sent before a restart: claimed again once read unpaid (and ready)
        bool reclaim = false;
    };
    /// Highspeed download of one file: off, the credit factor of the prefs, or its own.
    enum class FileMode : int { Off = 0, On = 1, Manual = 2 };
    struct FileBid {
        FileMode mode = FileMode::Off;
        std::uint32_t factor = 0;   ///< Manual: credits per MiB in tenths
        bool paying = false;        ///< the balance allows it: the bid is out
    };
    enum class FileModeResult : int { Ok = 0, NotInUse = 1, Overdrawn = 2, NotEnough = 3, AutoRunning = 4 };
    /// What the GUI shows (GetEd3kStatus "credit").
    struct Status {
        bool configured = false;   ///< creditConfigure took it on the running node
        int endpoints = 0;         ///< ledger endpoint classes configured
        QString address;           ///< 0x + 40 hex of credit.key; empty: no key yet
        QString anonAddress;       ///< 0x + 40 hex of credit-anon.key (§9.1); empty: none yet
        bool anonSet = false;      ///< the core has it (the node hides)
        QString problem;           ///< why it is not configured (English, for the log/tooltip)
        std::optional<std::uint64_t> balance;   ///< µ, as last read
        bool mature = false;
        bool overdrawn = false;
        bool ledgerDown = false;   ///< no ledger node answers (§7.3): transfers go on, nothing is bought or settled
        bool autoActive = false;   ///< autostart highspeed download bids now
        std::uint32_t lastTxWhat = 0;    ///< ED3K_CREDIT_TX_*
        std::uint32_t lastTxState = 0;   ///< ED3K_CREDIT_STATE_*
        std::uint32_t lastTxRevert = 0;  ///< ED3K_CREDIT_REVERT_*
        QString lastTx;                  ///< hash hex
        std::uint64_t receiptsSigned = 0;   ///< downloader: receipts out
        std::uint64_t kibSigned = 0;
        std::uint64_t receiptsTaken = 0;    ///< uploader: valid receipts in
        std::uint64_t kibTaken = 0;
        std::uint32_t pendingReceipts = 0;  ///< taken, not settled yet
        std::uint64_t pendingMicro = 0;     ///< µ they would bring (estimate)
        std::uint64_t pendingSpent = 0;     ///< µ signed to uploaders, not settled yet (the balance loses it)
        std::uint64_t nextSettle = 0;       ///< unix s of the next settlement; 0: none due
        bool settling = false;              ///< a settlement is out
        bool viaRelay = false;              ///< settled through a peer (no gas, §4.3)
        std::uint32_t cappedPeers = 0;      ///< downloaders at the weekly limit (§6.3): uploads to them earn nothing
        std::uint64_t weekEnd = 0;          ///< unix s the limit starts anew
        std::uint64_t earnRate = 0;         ///< µ per hour over the last 15 min
        std::optional<bool> coin;           ///< gas for a settlement of its own; empty: not read yet
        std::uint64_t slotHints = 0;        ///< priority turns the lane gave
        std::uint64_t lateBids = 0;         ///< turns lost to late payment
        std::vector<std::uint32_t> wrongChain;   ///< endpoint classes on another chain
        std::optional<::ed3k::Key32> stakeRate;  ///< stake units per credit (uint256 BE)
        std::uint64_t stakeDelay = 0;            ///< s
        std::vector<StakeClaim> claims;
    };

    /// Autostart highspeed download: the decision alone, no engine (testable).
    struct AutoBid {
        static constexpr std::uint64_t kMicro = 1'000'000;
        static constexpr std::uint64_t kStopAt = 20 * kMicro;     ///< µ left when it stops
        static constexpr std::int64_t kRateWindowMs = 10'000;     ///< spend rate of the past 10 s
        static constexpr std::uint64_t kLookaheadS = 10;          ///< spend still coming after a stop
        static constexpr std::uint64_t kTrancheMib = 4;           ///< one tranche paid ahead (§3.2)
        static constexpr std::uint64_t kOpenPct = 80;             ///< open payments at most (§5.4)
        static constexpr std::uint64_t kFileMin = 30 * kMicro;    ///< µ at least for one file's highspeed download

        bool active = false;
        std::optional<std::uint64_t> balance;   ///< µ, last ledger read
        /// (holder, day) → cumulative µ signed. Today's and yesterday's are the open payments
        /// (§5.4): maybe not settled yet, so not in the balance read
        std::map<std::pair<::ed3k::event::CreditAddress, std::uint32_t>, std::uint64_t> spent;
        std::uint32_t today = 0;   ///< newest receipt day seen
        std::deque<std::pair<std::int64_t, std::uint64_t>> samples;   ///< (ms, µ)

        /// A receipt went out: `spent` is cumulative per holder and day.
        void signedReceipt(const ::ed3k::event::CreditAddress& holder, std::uint32_t day, std::uint64_t spentMicro,
                           std::int64_t nowMs);
        /// A ledger read.
        void ledgerBalance(std::uint64_t micro);
        /// µ signed today and yesterday, over all holders.
        [[nodiscard]] std::uint64_t open() const;
        /// The balance read less the open payments: low on purpose (settled ones count twice).
        [[nodiscard]] std::uint64_t estimated() const;
        /// µ per second over the past window.
        [[nodiscard]] std::uint64_t rate(std::int64_t nowMs) const;
        /// Whether paying up to @p price µ per MiB is safe now (never overdrawn, §6.4).
        [[nodiscard]] bool canPay(std::uint64_t price, std::int64_t nowMs) const;
        /// µ a highspeed download of one file at @p price needs to start.
        [[nodiscard]] static std::uint64_t fileNeeds(std::uint64_t price);
        /// Whether one file bids @p price now; @p was: it did until now.
        [[nodiscard]] bool filePays(std::uint64_t price, bool was, bool running, bool overdrawn, std::int64_t nowMs) const;
        /// Starts or stops; true when it flipped. @p running: ed3k on and credits configured.
        bool update(const Ed3kCreditPrefs& prefs, bool running, bool overdrawn, std::int64_t nowMs);
        /// The bid now, µ per MiB.
        [[nodiscard]] std::uint64_t price(const Ed3kCreditPrefs& prefs) const;
    };

    Ed3kCredit(Ed3kSession& session, const QString& configDir, QObject* parent = nullptr);
    ~Ed3kCredit() override;

    /// The prefs and the number of ledger endpoints (ed3k.creditRpc); applied at once
    /// while the node runs, else at its start.
    void setConfig(const Ed3kCreditPrefs& prefs, int endpoints);
    [[nodiscard]] const Ed3kCreditPrefs& config() const { return m_prefs; }

    [[nodiscard]] Status status() const;
    /// The peers connected now that stated a credit address; read from the engine, never kept (§9).
    [[nodiscard]] std::vector<::ed3k::Engine::CreditPeer> peers() const;
    /// @p root's bid is another's (a hoster proxy buy, proxy.md): never bid on here while @p on.
    void setOwnBid(const ::ed3k::Root& root, bool on);

    /// Highspeed download of one file, by the user (Transfers menu). @p factor: Manual only,
    /// held to the prefs' range. Off is refused while the autostart runs (it bids on every file).
    FileModeResult setFileMode(const ::ed3k::Root& root, FileMode mode, std::uint32_t factor = 0);
    /// Whether setFileMode(On / Manual) would take it now (the same for every file).
    [[nodiscard]] FileModeResult canEnableFile(FileMode mode, std::uint32_t factor) const;
    [[nodiscard]] FileBid fileMode(const ::ed3k::Root& root) const;
    /// µ per MiB of a mode now.
    [[nodiscard]] std::uint64_t filePrice(FileMode mode, std::uint32_t factor) const;

    /// A new credit key replaces credit.key (a new address: no balance, immature, §2).
    /// The new address, or nullopt with @p error.
    std::optional<QString> newKey(QString* error = nullptr);
    /// Replaces credit.key with @p key (32 bytes, a secret; the caller wipes it).
    std::optional<QString> importKey(const QByteArray& key, QString* error = nullptr);
    /// The 32 bytes of credit.key (a secret: the caller wipes it); empty when there is none.
    [[nodiscard]] QByteArray exportKey() const;

    /// "0x" + 40 lowercase hex.
    [[nodiscard]] static QString addressText(const ::ed3k::event::CreditAddress& addr);
    /// "0x" + 40 hex (either case) → the address; nullopt otherwise.
    [[nodiscard]] static std::optional<::ed3k::event::CreditAddress> parseAddress(const QString& text);
    /// The key file's name in Config/ed3k.
    [[nodiscard]] static QString keyFileName();
    /// The stake claims' file in Config/ed3k.
    [[nodiscard]] static QString claimsFileName();
    /// The receipts' file of an address ("0x…") in Config/ed3k.
    /// Of the address at one ledger (chain, contract).
    [[nodiscard]] static QString receiptsFileName(const QString& address, std::uint64_t chainId, const QString& contract);
    /// The highspeed files' file in Config/ed3k (setFileMode).
    [[nodiscard]] static QString filesFileName();
    /// The anonymous credit key's file in Config/ed3k (§9.1).
    [[nodiscard]] static QString anonKeyFileName();

    /// §9.1: hands credit-anon.key to the core while the node hides (call after each anonStart;
    /// made when missing, replaced when the anonymous key changed). State: not hiding, credits
    /// off or not configured.
    // was: ToDo: eMuleQt does not hide yet (no anonStart caller); whoever starts it calls this
    // after (done: Ed3kHide::started, batch 15)
    ::ed3k::Result<> applyAnonKey();
    /// The anonymous credit address; nullopt: no key yet.
    [[nodiscard]] std::optional<::ed3k::event::CreditAddress> anonAddress() const { return m_anonRaw; }

    // -- stake token (§6.7) -------------------------------------------------

    /// burnForStake(@p micro µ, @p to) from the main credit key (never the anonymous one,
    /// §9.1). Public and for good (§9): the GUI asks first. CreditStakeBurned adds the claim.
    ::ed3k::Result<> burnForStake(std::uint64_t micro, const ::ed3k::event::CreditAddress& to);
    /// claimStake(@p id) of a kept claim, or of one read by readClaim (then kept): Claiming
    /// until mined (Paid) or failed (Waiting). NotFound: neither (or it reads paid/never made).
    ::ed3k::Result<> claimStake(std::uint64_t id);
    /// Reads stakeClaims(@p id) of any id (one the user typed): stakeLookup() follows.
    ::ed3k::Result<> readClaim(std::uint64_t id);
    /// Reads every claim not paid again (creditStakeClaim); answers update the list.
    void refreshClaims();
    /// A GUI shows the balance: the core reads it every visibleReadS (else every 10 min).
    void setWatched(bool on);
    /// A GUI shows the balance now (WatchEd3kCredits, sent every 30 s): watched for 75 s more.
    void watchBeat();

    /// Tests: how far the settling at the old ledger of a move is spread, s.
    void setMoveSpread(int s) { m_moveSpreadS = s; }

    /// Settle to spend: µ the highspeed downloads wanted now need at least; 0: none waits.
    [[nodiscard]] std::uint64_t spendWanted() const;
    [[nodiscard]] std::vector<StakeClaim> claims() const { return m_status.claims; }

signals:
    /// The ledger moved: @p contract is used now; the prefs keep it.
    void ledgerMoved(const QString& contract);
    /// creditConfigure comes: the core drops its credit state (save it) / took it (give it back).
    void aboutToConfigure();
    void configured();
    /// Status changed (keys, configuration, balance read, transactions).
    void statusChanged();
    /// Counters moved (receipts, pending): at most once a second.
    void countersChanged();
    /// The stake claims changed (added, read again, claimed, paid).
    void stakeChanged();
    /// A stake transaction moved: @p what ED3K_CREDIT_TX_BURN_FOR_STAKE / _CLAIM_STAKE,
    /// @p state ED3K_CREDIT_STATE_*, @p revert ED3K_CREDIT_REVERT_*, @p tx hash hex.
    void stakeTx(int what, int state, int revert, const QString& tx);
    /// readClaim answered: @p found false: never made or paid (`to` = 0; @p paid: it was made);
    /// @p failed: the read failed. @p to "0x…", @p amount uint256 hex, @p kept: one of the kept claims.
    void stakeLookup(quint64 id, bool found, bool failed, const QString& to, const QString& amount, quint64 readyAt,
                     bool kept, bool paid);

private:
    void onEventPolled(const ::ed3k::Event& event, bool* handled);
    void onSessionStatus();
    /// Configures the running node when what it was configured with changed.
    void apply();
    /// Goes over to the new contract of a due move; false: the old one is settled first.
    bool followMove();
    void applyMarket();
    void bid(const ::ed3k::Root& root);
    /// AutoBid::update; a flip re-bids every download.
    void updateAuto();
    /// filePays of every file; a flip re-bids it.
    void updateFiles();
    void loadFiles();
    void saveFiles() const;
    void unconfigure(const QString& why);
    /// Reads credit.key, making it when @p create; nullopt when missing or not a key.
    [[nodiscard]] std::optional<::ed3k::Key32> loadKey(bool create, QString* error) const;
    void readAddress();
    /// Makes credit-anon.key when missing (credits configured) and reads its address.
    void readAnonAddress(bool create);
    /// Whether @p to is the anonymous credit address (§9.1: never a burn's or claim's `to`).
    [[nodiscard]] bool isAnon(const ::ed3k::event::CreditAddress& to) const;
    /// Writes a fresh credit key over @p name (credit.key, credit-anon.key).
    bool renewKey(const QString& name, QString* error);
    void changed(bool now = false);
    /// Every 15 s: the receipts to disk, the pending credits read, the first settlement.
    void onTick();
    void saveReceipts();
    void loadReceipts();
    /// Pending credits and coin into m_status; true: something moved.
    bool readPending();
    /// The first credits (balance 0) after 1 to 3 h.
    void settleFirst();
    /// Settle to spend: starts m_spendSettle when a wanted highspeed download waits for pending credits.
    void checkSpendSettle();
    void onSpendSettle();
    void applyWatch();
    /// A receipt taken: what it brings, for the earning rate.
    void noteEarned(const ::ed3k::event::CreditAddress& issuer, std::uint32_t day, std::uint64_t kibMint, std::uint64_t spent);
    void onStakeEvent(const ::ed3k::Event& event);
    void loadClaims();
    void saveClaims() const;
    [[nodiscard]] StakeClaim* claim(std::uint64_t id);
    void onClaimTx(const ::ed3k::event::CreditTx& t);

    Ed3kSession& m_session;
    QString m_dir;
    Ed3kCreditPrefs m_prefs;
    int m_endpoints = 0;
    bool m_configured = false;
    /// what the node was configured with: chain, contract, endpoints, quorum, address
    QString m_configuredAs;
    QString m_problem;
    QString m_address;
    std::optional<::ed3k::event::CreditAddress> m_anonRaw;   ///< of credit-anon.key
    bool m_anonSet = false;   ///< creditAnonKey taken by the hiding node
    Status m_status;
    std::set<::ed3k::Root> m_ownBids;   ///< setOwnBid
    std::set<::ed3k::Root> m_roots;   ///< ed3k downloads seen (bidMaxPrice)
    AutoBid m_auto;
    std::map<::ed3k::Root, FileBid> m_files;   ///< setFileMode, the ones not off
    std::set<std::uint64_t> m_lookups;              ///< readClaim asked, not answered yet
    std::map<std::uint64_t, StakeClaim> m_looked;   ///< read unpaid by readClaim (fresh view)
    /// kept ids the core may claim this run: an own burn of it, or read (stakeClaims) since
    std::set<std::uint64_t> m_fresh;
    std::deque<std::uint64_t> m_claimSent;          ///< claimStake sent, its tx hash not seen yet
    QString m_burnTx;                               ///< the last burn's hash (for its StakeBurned)
    QTimer m_changed;
    QTimer m_tick;
    QString m_receiptsPath;          ///< of the configured address; empty: not configured
    bool m_receiptsLoaded = false;   ///< given to this configuration (or none kept): may be saved over
    QByteArray m_receiptsSaved;      ///< as last written
    QTimer m_saveSoon;               ///< a receipt was taken or signed
    qint64 m_settleAt = 0;           ///< unix s of the next settleFirst(); 0: none
    QTimer m_spendSettle;            ///< settle to spend, after a random 2-10 min
    qint64 m_spendSettledAt = 0;     ///< unix s of the last one
    qint64 m_moveSince = 0;          ///< unix s: the old ledger of a move is being settled; 0: no
    qint64 m_moveAsk = 0;            ///< unix s: settle there again
    int m_moveSpreadS = 600;         ///< the first try after 0 to this
    bool m_watched = false;          ///< a GUI shows the balance
    QTimer m_watchExpiry;            ///< no watchBeat for 75 s: not watched
    std::uint8_t m_sharePct = 50;    ///< the uploader's share as read (§6.2)
    /// (issuer, day) → cumulative µ spent taken; (ms, µ) earned per receipt over 15 min
    std::map<std::pair<::ed3k::event::CreditAddress, std::uint32_t>, std::uint64_t> m_spentTaken;
    std::deque<std::pair<std::int64_t, std::uint64_t>> m_earned;
    /// (holder, day) → cumulative KiB signed (a receipt's kib is of the whole day)
    std::map<std::pair<::ed3k::event::CreditAddress, std::uint32_t>, std::uint64_t> m_kibSigned;
};

} // namespace eMule::ed3k
