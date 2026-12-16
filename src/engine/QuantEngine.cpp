#include "engine/QuantEngine.hpp"

#include "engine/CandleAggregator.hpp"
#include "net/KalshiClient.hpp"
#include "storage/Database.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace XenosAI::Engine {

using App::AppContext;
using App::AppState;
using App::Candle;
using App::FeeCache;
namespace FeeMath = App::FeeMath;
using App::MarketQuote;
using App::OrderBook;
using App::Position;
using App::Signal;
using App::SignalAction;
using App::StrategyKind;
using App::Timeframe;
using App::TradeCallout;
using App::WalkForwardReport;

namespace {

std::string fmt(const char* f, ...) {
    char buf[768];
    va_list args;
    va_start(args, f);
    const int n = std::vsnprintf(buf, sizeof(buf), f, args);
    va_end(args);
    if (n <= 0) return {};
    if (static_cast<size_t>(n) < sizeof(buf)) return std::string(buf, static_cast<size_t>(n));
    return std::string(buf, sizeof(buf) - 1);
}

std::string fmtDuration(double seconds) {
    if (!(seconds > 0.0)) return "0s";
    const long long s = static_cast<long long>(std::floor(seconds));
    if (s >= 3600) return fmt("%lldh %lldm", s / 3600, (s % 3600) / 60);
    if (s >= 60) return fmt("%lldm %llds", s / 60, s % 60);
    return fmt("%llds", s);
}

struct SideMetrics {
    std::string side;
    double entry = 0.0;
    double fair = 0.5;
    double exitBid = 0.0;
    double askDepth = 0.0;
    double bidDepth = 0.0;
    double gross = 0.0;
    double roundTripFee = 0.0;
    double net = 0.0;
};

} // namespace

QuantEngine::QuantEngine(AppContext* ctx) : ctx_(ctx) {
    if (ctx_ && ctx_->state) {
        analog_ = AnalogResult{};
    }
    for (size_t i = 0; i < static_cast<size_t>(Timeframe::Count); ++i) {
        const Timeframe tf = static_cast<Timeframe>(i);
        bars_[i].reserve(App::timeframeMaxBars(tf) + 8);
        snaps_[i].zones.reserve(16);
        snaps_[i].trendlines.reserve(8);
    }
}

QuantEngine::~QuantEngine() {
    stop();
}

void QuantEngine::start() {
    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) return;
    thread_ = std::thread(&QuantEngine::workerLoop, this);
}

void QuantEngine::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        if (thread_.joinable()) thread_.join();
        return;
    }
    if (thread_.joinable()) thread_.join();
}

double QuantEngine::normCdf(double x) {
    return 0.5 * std::erfc(-x / std::sqrt(2.0));
}

double QuantEngine::digitalFairValueYes(double spot, double strike, double secondsToExpiry, double sigmaAnnual) {
    if (!(spot > 0.0) || !(strike > 0.0)) return 0.5;
    if (secondsToExpiry <= 0.0) return (spot > strike) ? 1.0 : (spot < strike ? 0.0 : 0.5);
    if (!(sigmaAnnual > 0.0) || !std::isfinite(sigmaAnnual)) return (spot > strike) ? 1.0 : 0.0;
    const double T = secondsToExpiry / (365.25 * 86400.0);
    if (T <= 1e-12) return (spot > strike) ? 1.0 : 0.0;
    const double vol = std::max(0.001, sigmaAnnual);
    const double denom = vol * std::sqrt(T);
    if (denom <= 1e-12) return (spot > strike) ? 1.0 : 0.0;
    const double d2 = (std::log(spot / strike) - 0.5 * vol * vol * T) / denom;
    return std::clamp(normCdf(d2), 0.0, 1.0);
}

App::WalkForwardReport QuantEngine::walkForwardCopy() const {
    std::lock_guard<std::mutex> lk(wfMutex_);
    return wf_;
}

QuantEngine::AnalogResult QuantEngine::analogCopy() const {
    std::lock_guard<std::mutex> lk(analogMutex_);
    return analog_;
}

bool QuantEngine::findMarket(const std::string& ticker, MarketQuote& out) const {
    if (!ctx_ || !ctx_->state) return false;
    MarketQuote sel;
    if (ctx_->state->getSelectedMarket(sel) && sel.ticker == ticker) {
        out = std::move(sel);
        return true;
    }
    std::lock_guard<std::mutex> lk(ctx_->state->dataMutex);
    for (const auto& m : ctx_->state->markets) {
        if (m.ticker == ticker) {
            out = m;
            return true;
        }
    }
    return false;
}

void QuantEngine::publishSignal(const Signal& s, bool updateStateSignal) {
    if (!ctx_ || !ctx_->state) return;
    if (!updateStateSignal) return;
    {
        std::lock_guard<std::mutex> lk(ctx_->state->dataMutex);
        ctx_->state->currentSignal = s;
    }
    ctx_->state->bumpData();
}

void QuantEngine::publishNoSelectionSignal() {
    if (!ctx_ || !ctx_->state) return;
    const auto& st = *ctx_->state;
    Signal s;
    s.tsMs = App::nowMs();
    s.connected = st.connected.load(std::memory_order_acquire);
    if (!st.configured.load(std::memory_order_acquire)) {
        s.headline = "Not Connected — Complete Setup";
        s.bullets[0] = "Open Setup to enter your Kalshi API Key ID and private-key PEM (Ed25519 or RSA).";
        s.bullets[1] = "Live-only mode: there is no demo balance, mock order, or simulated P&L anywhere in XenosAI.";
        s.bullets[2] = "The spot chart, Smart Mode, and guarded order controls become active after the live connection test passes.";
    } else if (!st.connected.load(std::memory_order_acquire)) {
        s.headline = "Kalshi Live Connection Offline";
        s.bullets[0] = "Use Setup to re-test your encrypted Kalshi credentials and live balance.";
        s.bullets[1] = "No orders are sent and no balances are fabricated while disconnected.";
        s.bullets[2] = "Public spot feeds continue reconnecting independently.";
    } else {
        s.headline = "Select a Live Market";
        s.bullets[0] = "Pick a market from the Smart Mode Top Picks drawer or the live market selector.";
        s.bullets[1] = "The coach needs a strike and expiry to compute digital fair value P(YES) = N(d2).";
        s.bullets[2] = "All balances, positions, fills, and prices shown are live Kalshi data.";
    }
    publishSignal(s, true);
}

bool QuantEngine::evaluateSelected(Signal& out, bool logCallout) {
    if (!ctx_ || !ctx_->state) return false;
    const std::string ticker = ctx_->state->getSelectedTicker();
    if (ticker.empty()) {
        publishNoSelectionSignal();
        std::lock_guard<std::mutex> lk(ctx_->state->dataMutex);
        out = ctx_->state->currentSignal;
        return false;
    }
    return evaluateTicker(ticker, out, logCallout);
}

bool QuantEngine::evaluateTicker(const std::string& ticker, Signal& out, bool logCallout) {
    out = Signal{};
    if (!ctx_ || !ctx_->state || ticker.empty()) return false;
    AppState& st = *ctx_->state;
    const bool isSelected = (st.getSelectedTicker() == ticker);
    const int64_t now = App::nowMs();

    auto failWait = [&](const std::string& headline, const std::string& b0, const std::string& b1, const std::string& b2) {
        Signal w;
        w.tsMs = now;
        w.ticker = ticker;
        w.connected = st.connected.load(std::memory_order_acquire);
        w.headline = headline;
        w.bullets[0] = b0;
        w.bullets[1] = b1;
        w.bullets[2] = b2;
        if (isSelected) publishSignal(w, true);
        out = std::move(w);
        return false;
    };

    if (!st.configured.load(std::memory_order_acquire) || !ctx_->kalshi || !ctx_->kalshi->isConfigured()) {
        return failWait("Not Connected — Complete Setup",
                        "Open the Setup tab and enter your Kalshi API Key ID plus private-key PEM.",
                        "No mock, practice, or preset balances exist in XenosAI — every value shown is live.",
                        "The encrypted DPAPI vault stores your key locally; nothing is written to disk in plaintext.");
    }
    if (!st.connected.load(std::memory_order_acquire)) {
        return failWait("Kalshi Live Connection Offline",
                        "The Kalshi live API is not currently verified. Open Setup and run the connection test.",
                        "No orders can be sent and no cash or P&L numbers are simulated while offline.",
                        "Public Coinbase, Kraken, and Bitstamp spot feeds continue to run independently.");
    }

    MarketQuote m;
    if (!findMarket(ticker, m)) {
        return failWait("Market Not In Live List",
                        "The selected market is not present in the current open Kalshi market snapshot.",
                        "Refresh the market list or pick a market from Smart Mode Top Picks.",
                        "Strike, expiry, and fair value are never fabricated for a missing market.");
    }

    OrderBook book;
    std::string bookErr;
    if (!ctx_->kalshi->getOrderbook(ticker, 2500, book, true, &bookErr)) {
        return failWait("Orderbook Unavailable",
                        "Could not retrieve a live orderbook for " + ticker + ".",
                        bookErr.empty() ? "The Kalshi REST client will retry with rate-limit backoff." : bookErr,
                        "No limit order is offered without a fresh two-sided book.");
    }

    std::vector<Position> positions;
    FeeCache fees;
    {
        std::lock_guard<std::mutex> lk(st.dataMutex);
        positions = st.positions;
        fees = st.fees;
    }
    AnalogResult analog;
    {
        std::lock_guard<std::mutex> lk(analogMutex_);
        analog = analog_;
    }
    WalkForwardReport wf;
    {
        std::lock_guard<std::mutex> lk(wfMutex_);
        wf = wf_;
    }

    Signal built;
    {
        std::lock_guard<std::mutex> lk(analyticsMutex_);
        buildSignal(m, book, positions, fees, analog, wf, built);
    }
    built.ticker = ticker;
    built.title = m.title;
    built.tsMs = now;
    built.connected = st.connected.load(std::memory_order_acquire);
    if (built.strategy == StrategyKind::StrategyA || built.strategy == StrategyKind::StrategyB) {
        built.smartRanked = st.smartModeEnabled.load(std::memory_order_acquire);
    }
    out = built;
    if (isSelected) publishSignal(out, true);
    if (logCallout && (out.action == SignalAction::BuyYes || out.action == SignalAction::BuyNo)) {
        logCalloutForSignal(out);
    }
    return true;
}

bool QuantEngine::buildSignal(const MarketQuote& m,
                              const OrderBook& book,
                              const std::vector<Position>& positions,
                              const FeeCache& fees,
                              const AnalogResult& analog,
                              const WalkForwardReport& wf,
                              Signal& out) const {
    const AppState& st = *ctx_->state;
    const int64_t now = App::nowMs();
    out = Signal{};
    out.tsMs = now;
    out.ticker = m.ticker;
    out.title = m.title;
    out.expiryMs = m.closeTimeMs;
    out.strike = m.strike;
    out.connected = st.connected.load(std::memory_order_acquire);
    out.spot = st.spot.load(std::memory_order_acquire);
    out.rolling60Avg = st.rolling60Avg.load(std::memory_order_acquire);
    out.analogUpProb = analog.upProb;
    out.analogExpectedMovePct = analog.expectedMovePct;
    out.analogValid = analog.valid;

    auto earlyWait = [&](const std::string& headline, const std::string& b0, const std::string& b1, const std::string& b2) {
        out.action = SignalAction::Wait;
        out.strategy = StrategyKind::None;
        out.side.clear();
        out.headline = headline;
        out.bullets[0] = b0;
        out.bullets[1] = b1;
        out.bullets[2] = b2;
        return true;
    };

    if (!st.configured.load(std::memory_order_acquire) || !ctx_->kalshi || !ctx_->kalshi->isConfigured()) {
        return earlyWait("Not Connected — Complete Setup",
                         "Open Setup to save your Kalshi API Key ID and private-key PEM in the DPAPI vault.",
                         "There is no practice mode, demo mode, or simulated balance in XenosAI.",
                         "The live connection test must pass before any signal or order control becomes active.");
    }
    if (!st.connected.load(std::memory_order_acquire)) {
        return earlyWait("Kalshi Live Connection Offline",
                         "The live API connection is not verified. Re-run the Test Live Connection step in Setup.",
                         "No balances, positions, or orders are fabricated while offline.",
                         "Public spot feeds keep reconnecting in the background.");
    }
    if (!m.hasStrike || !(m.strike > 0.0)) {
        return earlyWait("No Strike For This Market",
                         "Kalshi did not provide a floor_strike/cap_strike and none could be parsed from the ticker.",
                         "Digital fair value P(YES) = N(d2) requires a valid strike.",
                         "Choose another live market from Smart Mode Top Picks.");
    }
    if (m.closeTimeMs <= 0) {
        return earlyWait("Market Expiry Unavailable",
                         "The selected market has no parseable close_time/expiration timestamp.",
                         "Strategy B needs the exact time-to-expiry for its $1.00/sec cushion calculation.",
                         "No signal is issued for a market without a known deadline.");
    }

    const double spot = out.spot;
    const double strike = m.strike;
    const double staleMs = st.spotStalenessMs();
    if (!st.hasSpot.load(std::memory_order_acquire) || !st.spotFresh(2500)) {
        return earlyWait("Waiting For Fresh Spot Price",
                         fmt("Spot is missing or stale by %.0f ms; the freshness ceiling is 2,500 ms.", staleMs),
                         "Coinbase, Kraken, and Bitstamp WebSocket feeds reconnect automatically with jittered backoff.",
                         "No order will be sent while the spot reference is stale.");
    }

    const int64_t quoteAge = (book.fetchedAtMs > 0) ? (now - book.fetchedAtMs) : 1000000;
    if (!book.valid || quoteAge > 3000) {
        return earlyWait("Orderbook Stale Or One-Sided",
                         fmt("Orderbook age is %lld ms; a fresh two-sided book inside 3,000 ms is required.", static_cast<long long>(quoteAge)),
                         "Kalshi's reciprocal book needs both YES and NO bids to derive executable asks.",
                         "Waiting for a two-sided quote avoids phantom spread and depth readings.");
    }

    const double secondsRemaining = static_cast<double>(m.closeTimeMs - now) / 1000.0;
    out.secondsRemaining = secondsRemaining;
    if (secondsRemaining <= 0.0) {
        return earlyWait("Market Expired — Awaiting Settlement",
                         fmt("Close time passed %.0f seconds ago.", -secondsRemaining),
                         "New entries are disabled; open positions remain managed by exits and settlement.",
                         "The next market refresh will replace this expired contract.");
    }

    const auto& b1m = bars_[idx(Timeframe::M1)];
    const auto& snap1m = snaps_[idx(Timeframe::M1)];
    if (b1m.size() < 12 || !snap1m.valid) {
        return earlyWait("Building Live Candle History",
                         fmt("Only %zu one-minute bars are loaded; at least 12 are needed for volatility.", b1m.size()),
                         "The aggregator is backfilling 7 days of 1-minute bars into SQLite WAL mode.",
                         "Signals resume automatically as soon as live history and analytics are ready.");
    }

    const double v15 = ChartAnalytics::realizedVolAnnualized(b1m, 15);
    const double v30 = ChartAnalytics::realizedVolAnnualized(b1m, 30);
    const double v60 = ChartAnalytics::realizedVolAnnualized(b1m, 60);
    double sigma = 0.0;
    if (v15 > 0.005) sigma = v15;
    else if (v30 > 0.005) sigma = v30;
    else if (v60 > 0.005) sigma = v60;
    if (!(sigma > 0.0)) {
        return earlyWait("Insufficient Live Volatility History",
                         "15m, 30m, and 60m realized volatility are all unavailable from the loaded 1-minute bars.",
                         "Fair value uses P(YES) = N(d2) with realized volatility; it is never hard-coded.",
                         "Waiting for live history and backfill to complete.");
    }
    sigma = std::clamp(sigma, 0.05, 5.0);

    const double fairYes = digitalFairValueYes(spot, strike, secondsRemaining, sigma);
    const double fairNo = 1.0 - fairYes;
    const double spread = std::max(0.0, book.yesAsk - book.yesBid);

    out.fairYes = fairYes;
    out.fairNo = fairNo;
    out.sigmaAnnual = sigma;
    out.spreadCents = spread;
    out.atrRatio = snap1m.atrRatio;
    out.volShock = snap1m.volShock;

    double multiplier = fees.takerMultiplier(m.seriesTicker);
    if (!(multiplier > 0.0) || !std::isfinite(multiplier)) multiplier = 1.0;

    auto sideMetrics = [&](const std::string& side) {
        SideMetrics r;
        r.side = side;
        if (side == "yes") {
            r.entry = book.yesAsk;
            r.fair = fairYes;
            r.exitBid = book.yesBid;
            r.askDepth = book.yesAskSize;
            r.bidDepth = book.yesBidSize;
        } else {
            r.entry = book.noAsk;
            r.fair = fairNo;
            r.exitBid = book.noBid;
            r.askDepth = book.noAskSize;
            r.bidDepth = book.noBidSize;
        }
        r.gross = r.fair * 100.0 - r.entry;
        r.roundTripFee = FeeMath::roundTripTakerFeeUSD(1, std::clamp(r.entry / 100.0, 0.0, 1.0),
                                                       std::clamp(r.fair, 0.0, 1.0), multiplier) * 100.0;
        r.net = r.gross - r.roundTripFee;
        return r;
    };

    SideMetrics ym = sideMetrics("yes");
    SideMetrics nm = sideMetrics("no");
    if (!(ym.entry > 0.0) || !(nm.entry > 0.0) || ym.entry >= 100.0 || nm.entry >= 100.0) {
        return earlyWait("Executable Quotes Unavailable",
                         fmt("Derived asks are YES %.1fc and NO %.1fc from the reciprocal book.", ym.entry, nm.entry),
                         "A one-sided or locked book cannot produce a valid entry price.",
                         "Waiting for fresh two-sided bids from Kalshi.");
    }
    SideMetrics best = (ym.net >= nm.net) ? ym : nm;

    out.entryPriceCents = best.entry;
    out.grossEdgeCents = best.gross;
    out.netEdgeCents = best.net;
    out.roundTripFeeCents = best.roundTripFee;
    out.depth = best.askDepth;
    out.cushionPerSecond = (spot >= strike ? (spot - strike) : (strike - spot)) / std::max(1.0, secondsRemaining);

    // Position and exit state
    const Position* pos = nullptr;
    for (const auto& p : positions) {
        if (p.ticker == m.ticker && p.contracts > 0.0) { pos = &p; break; }
    }
    double posCushion = 0.0;
    double posBidCents = 0.0;
    double posFairCents = 0.0;
    bool posAvgConfirms = false;
    if (pos) {
        out.hasPosition = true;
        out.positionContracts = pos->contracts;
        out.positionSideSign = (pos->side == "yes") ? 1 : -1;
        out.positionAvgEntryCents = pos->avgPriceUSD * 100.0;
        out.side = "exit";
        posBidCents = (pos->side == "yes") ? book.yesBid : book.noBid;
        posFairCents = (pos->side == "yes") ? fairYes * 100.0 : fairNo * 100.0;
        out.positionGainCents = posBidCents - out.positionAvgEntryCents;
        posCushion = ((pos->side == "yes") ? (spot - strike) : (strike - spot)) / std::max(1.0, secondsRemaining);
    }

    const double avg60 = out.rolling60Avg;
    const bool hasAvg60 = st.hasRolling60.load(std::memory_order_acquire) && avg60 > 0.0;
    const std::string favored = (spot >= strike) ? "yes" : "no";
    const double favCushion = ((favored == "yes") ? (spot - strike) : (strike - spot)) / std::max(1.0, secondsRemaining);
    const bool avgConfirmsFav = hasAvg60 && (favored == "yes" ? avg60 > strike : avg60 < strike);
    if (pos) posAvgConfirms = hasAvg60 && (pos->side == "yes" ? avg60 > strike : avg60 < strike);
    const bool inBWindow = (secondsRemaining <= 120.0 && secondsRemaining >= 20.0);

    const int64_t lastLoss = st.lastLossMs.load(std::memory_order_acquire);
    const bool cooldownActive = lastLoss > 0 && (now - lastLoss) < 3LL * 15LL * 60LL * 1000LL;
    const bool volShock = snap1m.hasAtr && snap1m.volShock;
    const double atrRatio = snap1m.atrRatio;

    // Nearby 1h / 4h S/R walls
    bool nearWall = false;
    std::string wallSource;
    double wallMid = 0.0;
    const double wallClearance = std::max(25.0, spot * 0.00025);
    for (Timeframe tf : { Timeframe::H1, Timeframe::H4 }) {
        for (const auto& z : snaps_[idx(tf)].zones) {
            if (spot >= z.low - wallClearance && spot <= z.high + wallClearance) {
                nearWall = true;
                wallSource = z.source;
                wallMid = z.mid;
                break;
            }
        }
        if (nearWall) break;
    }

    // 5-minute momentum
    bool hasMove5 = false;
    double move5Pct = 0.0;
    if (b1m.size() >= 6) {
        const double oldClose = b1m[b1m.size() - 6].c;
        if (oldClose > 0.0) {
            move5Pct = (spot / oldClose - 1.0) * 100.0;
            hasMove5 = true;
        }
    }

    SideMetrics favM = sideMetrics(favored);
    out.cushionPerSecond = favCushion;

    // Strategy A gate
    const double dirPast = (best.side == "yes") ? (spot - strike) : (strike - spot);
    const bool aPast = dirPast >= 22.0;
    const bool aMove = hasMove5 && (best.side == "yes" ? move5Pct >= 0.02 : move5Pct <= -0.02);
    const bool aPrice = (best.entry >= 32.0 && best.entry <= 80.0);
    const bool aSpread = spread <= 3.0 + 1e-6;
    const bool aDepth = best.askDepth >= 10.0;
    const bool aEdge = best.net >= 0.5;
    const bool aWindow = secondsRemaining > 120.0;
    const bool aOk = !wf.mutedA && !cooldownActive && !volShock && aWindow && aPast && aMove && aPrice &&
                     aSpread && aDepth && !nearWall && aEdge;

    // Strategy B gate
    const bool bCushion = favCushion >= 1.0;
    const bool bSpread = spread <= 3.0 + 1e-6;
    const bool bDepth = favM.askDepth >= 10.0;
    const bool bEdge = favM.net >= 0.5;
    const bool bPrice = favM.entry > 0.0 && favM.entry <= 97.0;
    const bool bOk = !wf.mutedB && !volShock && inBWindow && bCushion && bSpread && bDepth &&
                     avgConfirmsFav && bEdge && bPrice;

    // Early profit-lock (before the final minute)
    bool profitLock = false;
    if (pos && out.positionAvgEntryCents > 0.0 && secondsRemaining > 60.0) {
        const double gain = out.positionGainCents;
        profitLock = (gain >= 15.0) || (gain > 0.0 && posFairCents > 0.0 && posBidCents >= 0.90 * posFairCents);
    }

    auto fillBullets = [&](const std::string& a, const std::string& b, const std::string& c) {
        out.bullets[0] = a;
        out.bullets[1] = b;
        out.bullets[2] = c;
    };

    auto confidenceFor = [&](const SideMetrics& sm) {
        double c = 0.32 + sm.net / 16.0 + (spread <= 2.0 ? 0.08 : 0.0) + (sm.askDepth >= 25.0 ? 0.05 : 0.0);
        if (analog.valid) {
            const bool agrees = (sm.side == "yes" && analog.upProb >= 0.5) || (sm.side == "no" && analog.upProb < 0.5);
            c += agrees ? 0.07 : -0.05;
        }
        return std::clamp(c, 0.0, 0.99);
    };

    auto applyBuy = [&](const SideMetrics& sm, StrategyKind strat, bool fromB) {
        out.action = (sm.side == "yes") ? SignalAction::BuyYes : SignalAction::BuyNo;
        out.strategy = strat;
        out.side = sm.side;
        out.entryPriceCents = sm.entry;
        out.grossEdgeCents = sm.gross;
        out.netEdgeCents = sm.net;
        out.roundTripFeeCents = sm.roundTripFee;
        out.depth = sm.askDepth;
        out.confidence = confidenceFor(sm);
        out.strategyMuted = fromB ? wf.mutedB : wf.mutedA;
        out.headline = fromB ? (sm.side == "yes" ? "BUY YES — Strategy B Lock-In" : "BUY NO — Strategy B Lock-In")
                             : (sm.side == "yes" ? "BUY YES — Strategy A Momentum" : "BUY NO — Strategy A Momentum");
        const std::string fairStr = fmt("%.1fc", sm.fair * 100.0);
        const std::string entryStr = fmt("%.1fc", sm.entry);
        const std::string sideWord = sm.side == "yes" ? "YES" : "NO";
        if (fromB) {
            fillBullets(
                fmt("Late-window lock-in: cushion $%.2f/sec (>= $1.00) and 60s average $%.2f %s strike $%.2f.",
                    favCushion, avg60, favored == "yes" ? "above" : "below", strike),
                fmt("%s fair value %s vs ask %s = %+.1fc net after %.1fc round-trip fees; spread %.1fc, ask depth %.0f.",
                    sideWord.c_str(), fairStr.c_str(), entryStr.c_str(), sm.net, sm.roundTripFee, spread, sm.askDepth),
                fmt("Expires in %s; bailout sell triggers immediately if cushion drops below $1.00/sec before 20s left.",
                    fmtDuration(secondsRemaining).c_str()));
        } else {
            const std::string analogStr = analog.valid
                ? fmt("Analog %d-sample 7d k-NN P(up) %.0f%%.", analog.samples, analog.upProb * 100.0)
                : std::string("Analog matcher warming up.");
            fillBullets(
                fmt("%s fair value %s vs ask %s = %+.1fc net after %.1fc round-trip fees (multiplier %.2fx).",
                    sideWord.c_str(), fairStr.c_str(), entryStr.c_str(), sm.net, sm.roundTripFee, multiplier),
                fmt("Tape: spot $%.2f is $%.2f past strike $%.2f; 5m move %+.3f%%; spread %.1fc; top depth %.0f; %s.",
                    spot, std::fabs(spot - strike), strike, move5Pct, spread, sm.askDepth, analogStr.c_str()),
                fmt("Expires in %s. Maker limit inside the spread; profit-lock at +15c..+20c or >=90%% of fair value before the last minute.",
                    fmtDuration(secondsRemaining).c_str()));
        }
        return true;
    };

    auto finalizeWait = [&](const std::string& headline, std::vector<std::string> reasons) {
        out.action = SignalAction::Wait;
        out.strategy = StrategyKind::None;
        out.side.clear();
        out.headline = headline;
        const std::string ctx0 = fmt("Live tape: spot $%.2f, 60s avg $%.2f, strike $%.2f, cushion $%.2f/sec.",
                                     spot, avg60, strike, favCushion);
        const std::string ctx1 = fmt("Options: fair YES %.1fc / NO %.1fc; net edge YES %+.1fc / NO %+.1fc after fees.",
                                     fairYes * 100.0, fairNo * 100.0, ym.net, nm.net);
        const std::string ctx2 = fmt("Expires in %s; spread %.1fc; ask depth %.0f; vol %.0f%% annualized; 1m ATR %.2fx.",
                                     fmtDuration(secondsRemaining).c_str(), spread, best.askDepth, sigma * 100.0, atrRatio);
        if (reasons.size() < 1) reasons.push_back(ctx0);
        if (reasons.size() < 2) reasons.push_back(ctx1);
        if (reasons.size() < 3) reasons.push_back(ctx2);
        fillBullets(reasons[0], reasons[1], reasons[2]);
        return true;
    };

    // 1) Bailout takes absolute priority inside Strategy B's final window.
    if (pos && inBWindow && posCushion < 1.0) {
        out.action = SignalAction::BailoutSell;
        out.strategy = StrategyKind::StrategyB;
        out.side = "exit";
        out.cushionPerSecond = posCushion;
        out.positionGainCents = posBidCents - out.positionAvgEntryCents;
        out.confidence = 0.99;
        out.headline = "BAILOUT SELL — Cushion Below $1.00/sec";
        fillBullets(
            fmt("Bailout: %s position of %.0f contracts has cushion $%.2f/sec, below the $1.00/sec lock-in floor with %s left.",
                pos->side == "yes" ? "YES" : "NO", pos->contracts, posCushion, fmtDuration(secondsRemaining).c_str()),
            fmt("60s rolling average $%.2f vs strike $%.2f (%s); top bid %.1fc vs fair %.1fc.",
                avg60, strike, posAvgConfirms ? "confirms" : "does not confirm", posBidCents, posFairCents),
            "Urgent exit: protect capital now. The $5.00 cash floor never blocks sells, profit-locks, or bailouts.");
        return true;
    }

    // 2) Early profit-lock before final minute.
    if (pos && profitLock) {
        out.action = SignalAction::ExitProfit;
        out.strategy = StrategyKind::ProfitLock;
        out.side = "exit";
        out.positionGainCents = posBidCents - out.positionAvgEntryCents;
        const double fairCapture = (posFairCents > 0.0) ? (posBidCents / posFairCents * 100.0) : 0.0;
        out.confidence = 0.92;
        out.headline = "PROFIT-LOCK EXIT — Protect Open Gains";
        fillBullets(
            fmt("Open %s position of %.0f contracts is %+.1fc versus entry %.1fc (top bid %.1fc).",
                pos->side == "yes" ? "YES" : "NO", pos->contracts, out.positionGainCents, out.positionAvgEntryCents, posBidCents),
            fmt("Top bid captures %.0f%% of fair value %.1fc before the final minute.", fairCapture, posFairCents),
            fmt("Exit now to lock the gain; %s remains before expiry and sells are never blocked by the cash floor.",
                fmtDuration(secondsRemaining).c_str()));
        return true;
    }

    // 3) Strategy B hold/lock-in for a favored open position.
    if (pos && inBWindow && posCushion >= 1.0 && pos->side == favored && posAvgConfirms) {
        out.action = SignalAction::HoldLock;
        out.strategy = StrategyKind::StrategyB;
        out.side = pos->side;
        out.cushionPerSecond = posCushion;
        out.positionGainCents = posBidCents - out.positionAvgEntryCents;
        out.confidence = 0.84;
        out.headline = "LOCK-IN HOLD — $1/sec Cushion Confirmed";
        fillBullets(
            fmt("Lock-in: cushion is $%.2f/sec (>= $1.00) and the 60s rolling average $%.2f confirms %s above/below $%.2f.",
                posCushion, avg60, pos->side == "yes" ? "YES" : "NO", strike),
            fmt("Open position %.0f contracts, entry %.1fc, top bid %.1fc (%+.1fc).",
                pos->contracts, out.positionAvgEntryCents, posBidCents, out.positionGainCents),
            fmt("Stay locked until profit-lock (+15c..+20c or 90%% fair) or immediate bailout if cushion falls below $1.00/sec. %s left.",
                fmtDuration(secondsRemaining).c_str()));
        return true;
    }

    // 4) Open position without an exit trigger: remain flat on new risk.
    if (pos) {
        std::vector<std::string> reasons;
        if (inBWindow) reasons.push_back(fmt("Open position is being managed; cushion %.2f/sec, waiting for lock-in or bailout.", posCushion));
        else if (secondsRemaining > 60.0) reasons.push_back("Open position is waiting for the +15c..+20c or 90%-of-fair profit-lock trigger.");
        else reasons.push_back("Open position is inside the final 60 seconds; Strategy B activates from 120s to 20s.");
        if (profitLock == false && out.positionGainCents < 15.0) reasons.push_back(fmt("Position gain is %+.1fc; profit-lock needs +15c or 90%% of fair.", out.positionGainCents));
        if (volShock) reasons.push_back(fmt("Volatility shock shield: 1m ATR is %.2fx its baseline (>3.5x).", atrRatio));
        reasons.push_back("No duplicate entry is added while a position is already open on this market.");
        return finalizeWait("MANAGE OPEN POSITION", reasons);
    }

    // 5) Strategy B new entry inside the late window.
    if (inBWindow) {
        if (bOk) {
            return applyBuy(favM, StrategyKind::StrategyB, true);
        }
        std::vector<std::string> reasons;
        if (wf.mutedB) reasons.push_back("Strategy B is auto-muted: walk-forward Days 5-7 post-fee EV is negative.");
        if (volShock) reasons.push_back(fmt("Volatility shock shield: 1m ATR is %.2fx baseline (>3.5x); entries paused.", atrRatio));
        if (!bCushion) reasons.push_back(fmt("Late-window cushion is $%.2f/sec; Strategy B requires at least $1.00/sec.", favCushion));
        if (!avgConfirmsFav) reasons.push_back(fmt("60s rolling average $%.2f does not confirm the %s side of strike $%.2f.", avg60, favored == "yes" ? "YES" : "NO", strike));
        if (!bSpread) reasons.push_back(fmt("Spread %.1fc exceeds the 3c ceiling.", spread));
        if (!bDepth) reasons.push_back(fmt("Top-of-book depth %.0f contracts is below the 10-contract minimum.", favM.askDepth));
        if (!bPrice) reasons.push_back(fmt("Contract price %.1fc is above the 97c late-window ceiling.", favM.entry));
        if (!bEdge) reasons.push_back(fmt("Net post-fee edge %+.1fc is below the +0.5c minimum.", favM.net));
        return finalizeWait("WAIT — LATE WINDOW NOT LOCKED", reasons);
    }

    // 6) Strategy A new entry.
    if (aOk) {
        return applyBuy(best, StrategyKind::StrategyA, false);
    }
    std::vector<std::string> reasons;
    if (wf.mutedA) reasons.push_back("Strategy A is auto-muted: walk-forward Days 5-7 net EV is negative after fees.");
    if (cooldownActive) {
        const int64_t remainMs = 3LL * 15LL * 60LL * 1000LL - (now - lastLoss);
        reasons.push_back(fmt("Strategy A is in its 3-window (45m) cooldown after a loss; %s remaining.", fmtDuration(remainMs / 1000.0).c_str()));
    }
    if (volShock) reasons.push_back(fmt("Volatility shock shield: 1m ATR is %.2fx baseline (>3.5x); no new entries.", atrRatio));
    if (!aWindow) reasons.push_back("Strategy A entries pause during the final 120 seconds; Strategy B takes over.");
    if (!aPast) reasons.push_back(fmt("Spot is only $%.2f past strike $%.2f in the %s direction; Strategy A needs $22.", std::fabs(spot - strike), strike, best.side == "yes" ? "YES" : "NO"));
    if (!aMove) reasons.push_back(fmt("5-minute move is %+.3f%%; needs at least 0.02%% in the trade direction.", move5Pct));
    if (!aPrice) reasons.push_back(fmt("Contract ask %.1fc is outside Strategy A's 32c-80c band.", best.entry));
    if (!aSpread) reasons.push_back(fmt("Spread %.1fc exceeds the 3c ceiling.", spread));
    if (!aDepth) reasons.push_back(fmt("Top-of-book ask depth %.0f contracts is below the 10-contract minimum.", best.askDepth));
    if (nearWall) reasons.push_back(fmt("Price is inside a nearby %s S/R wall around $%.2f; waiting for clearance.", wallSource.c_str(), wallMid));
    if (!aEdge) reasons.push_back(fmt("Best net post-fee edge is %+.1fc; needs at least +0.5c.", best.net));
    if (reasons.empty()) reasons.push_back("Strategy A conditions are not aligned; standing aside.");
    return finalizeWait("WAIT — NO CONFIRMED EDGE", reasons);
}

void QuantEngine::logCalloutForSignal(const Signal& s) {
    if (!ctx_ || !ctx_->state) return;
    if (s.action != SignalAction::BuyYes && s.action != SignalAction::BuyNo) return;
    if (!s.connected || s.strategyMuted || s.netEdgeCents <= 0.0) return;
    if (s.ticker.empty()) return;

    const std::string strat = (s.strategy == StrategyKind::StrategyA) ? "A" :
                              (s.strategy == StrategyKind::StrategyB ? "B" : "SMART");
    const std::string key = s.ticker + "|" + strat + "|" + s.side;
    const int64_t now = App::nowMs();
    {
        std::lock_guard<std::mutex> lk(calloutMutex_);
        auto it = lastCalloutMs_.find(key);
        if (it != lastCalloutMs_.end() && now - it->second < 20000) return;
    }

    AppState& st = *ctx_->state;
    TradeCallout c;
    {
        std::lock_guard<std::mutex> lk(st.dataMutex);
        for (const auto& existing : st.callouts) {
            if (existing.result == "OPEN" && existing.ticker == s.ticker &&
                existing.strategy == strat && existing.side == s.side) {
                return;
            }
        }
        c.id = st.calloutSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
        c.tsMs = now;
        c.expiryMs = s.expiryMs;
        c.ticker = s.ticker;
        c.strategy = strat;
        c.side = s.side;
        c.action = (s.action == SignalAction::BuyYes) ? "BUY_YES" : "BUY_NO";
        c.result = "OPEN";
        c.smartMode = st.smartModeEnabled.load(std::memory_order_acquire);
        c.priceUSD = s.entryPriceCents / 100.0;
        c.fairValueUSD = (s.side == "yes") ? s.fairYes : s.fairNo;
        c.edgeCents = s.netEdgeCents;
        c.pnlUSD = 0.0;
        c.contracts = 1.0;
        st.callouts.push_back(c);
        if (st.callouts.size() > 5000) st.callouts.erase(st.callouts.begin(), st.callouts.begin() + 500);
    }
    {
        std::lock_guard<std::mutex> lk(calloutMutex_);
        lastCalloutMs_[key] = now;
    }
    if (ctx_->db) ctx_->db->enqueueCallout(c);
    st.bumpData();
}

void QuantEngine::refreshAnalytics() {
    if (!ctx_ || !ctx_->state || !ctx_->aggregator || !ctx_->analytics) return;
    std::vector<App::SrZone> combined;
    combined.reserve(24);
    {
        std::lock_guard<std::mutex> lk(analyticsMutex_);
        for (int i = 0; i <= static_cast<int>(Timeframe::W7); ++i) {
            const Timeframe tf = static_cast<Timeframe>(i);
            ctx_->aggregator->copyCandles(tf, bars_[static_cast<size_t>(i)], true);
            const bool zones = (tf == Timeframe::M15 || tf == Timeframe::H1 || tf == Timeframe::H4);
            ctx_->analytics->compute(bars_[static_cast<size_t>(i)], tf, snaps_[static_cast<size_t>(i)], zones, false);
        }
        for (Timeframe tf : { Timeframe::M15, Timeframe::H1, Timeframe::H4 }) {
            const auto& z = snaps_[idx(tf)].zones;
            for (const auto& item : z) {
                if (combined.size() >= 16) break;
                combined.push_back(item);
            }
        }
    }
    {
        std::lock_guard<std::mutex> lk(ctx_->state->dataMutex);
        ctx_->state->srZones = std::move(combined);
    }
    lastAnalyticsMs_ = App::nowMs();
    lastRevisionSeen_ = ctx_->state->chartRevision.load(std::memory_order_acquire);
    ctx_->state->bumpData();
}

void QuantEngine::refreshAnalyticsNow() {
    refreshAnalytics();
}

void QuantEngine::refreshAnalog() {
    if (!ctx_ || !ctx_->state) return;
    std::vector<Candle> bars;
    {
        std::lock_guard<std::mutex> lk(analyticsMutex_);
        bars = bars_[idx(Timeframe::M1)];
    }
    AnalogResult res;
    const int n = static_cast<int>(bars.size());
    if (n < 200) {
        std::lock_guard<std::mutex> lk(analogMutex_);
        analog_ = res;
        return;
    }

    const int windowSteps = 6;
    const int stepBars = 5;
    const int windowBars = windowSteps * stepBars; // 30 bars
    const int horizon = 15;                         // next 15 minutes
    const int currentEnd = n - 1;
    const int currentStart = currentEnd - windowBars;
    if (currentStart < 0) return;

    auto features = [&](int startIdx, double* outFeat) -> bool {
        if (startIdx < 0 || startIdx + windowBars > n) return false;
        const double base = bars[static_cast<size_t>(startIdx)].c;
        if (!(base > 0.0)) return false;
        for (int k = 0; k < windowSteps; ++k) {
            const int idx = startIdx + stepBars * (k + 1);
            if (idx >= n || !(bars[static_cast<size_t>(idx)].c > 0.0)) return false;
            outFeat[k] = std::log(bars[static_cast<size_t>(idx)].c / base);
        }
        return true;
    };

    double curFeat[windowSteps] = {};
    if (!features(currentStart, curFeat)) {
        std::lock_guard<std::mutex> lk(analogMutex_);
        analog_ = res;
        return;
    }

    struct Candidate { double dist; double fwd; };
    std::vector<Candidate> cands;
    cands.reserve(static_cast<size_t>(n / stepBars + 1));

    for (int end = windowBars + 30; end + horizon < n; end += stepBars) {
        const int cStart = end - windowBars;
        double feat[windowSteps] = {};
        if (!features(cStart, feat)) continue;
        double dist = 0.0;
        for (int k = 0; k < windowSteps; ++k) {
            const double d = feat[k] - curFeat[k];
            dist += d * d;
        }
        if (!std::isfinite(dist)) continue;
        const double base = bars[static_cast<size_t>(end)].c;
        const double fwd = bars[static_cast<size_t>(end + horizon)].c;
        if (!(base > 0.0) || !(fwd > 0.0)) continue;
        cands.push_back(Candidate{ dist, fwd / base - 1.0 });
    }

    if (cands.size() < 10) {
        std::lock_guard<std::mutex> lk(analogMutex_);
        analog_ = res;
        return;
    }

    const size_t k = std::min<size_t>(25, cands.size());
    if (k < cands.size()) {
        std::nth_element(cands.begin(), cands.begin() + static_cast<std::ptrdiff_t>(k), cands.end(),
                         [](const Candidate& a, const Candidate& b) { return a.dist < b.dist; });
    } else {
        std::sort(cands.begin(), cands.end(), [](const Candidate& a, const Candidate& b) { return a.dist < b.dist; });
    }
    double sumW = 0.0, upW = 0.0, expMove = 0.0, distSum = 0.0;
    for (size_t i = 0; i < k; ++i) {
        const double w = 1.0 / (cands[i].dist + 1e-8);
        sumW += w;
        if (cands[i].fwd > 0.0) upW += w;
        expMove += w * cands[i].fwd;
        distSum += cands[i].dist;
    }
    if (sumW > 0.0) {
        res.valid = true;
        res.samples = static_cast<int>(k);
        res.upProb = std::clamp(upW / sumW, 0.0, 1.0);
        res.expectedMovePct = (expMove / sumW) * 100.0;
        res.avgDistance = distSum / static_cast<double>(k);
    }
    {
        std::lock_guard<std::mutex> lk(analogMutex_);
        analog_ = res;
    }
}

void QuantEngine::runWalkForward() {
    if (!ctx_ || !ctx_->state) return;
    std::vector<Candle> bars;
    {
        std::lock_guard<std::mutex> lk(analyticsMutex_);
        bars = bars_[idx(Timeframe::M1)];
    }

    const int64_t now = App::nowMs();
    WalkForwardReport rep;
    rep.trainedAtMs = now;

    auto storeReport = [&]() {
        {
            std::lock_guard<std::mutex> lk(wfMutex_);
            wf_ = rep;
        }
        mutedA_.store(rep.mutedA, std::memory_order_release);
        mutedB_.store(rep.mutedB, std::memory_order_release);
        if (ctx_ && ctx_->state) {
            {
                std::lock_guard<std::mutex> lk(ctx_->state->dataMutex);
                ctx_->state->walkForward = rep;
            }
            ctx_->state->bumpData();
        }
    };

    if (bars.size() < 4500) {
        rep.valid = false;
        rep.mutedA = false;
        rep.mutedB = false;
        rep.noteA = "Insufficient 1m history for 7-day walk-forward (Days 1-4 train / Days 5-7 test).";
        rep.noteB = rep.noteA;
        storeReport();
        return;
    }

    const int n = static_cast<int>(bars.size());
    const int64_t endT = bars.back().t;
    const int64_t startT = endT - 7LL * 86400LL;
    const int64_t splitT = startT + 4LL * 86400LL;

    auto lowerIdx = [&](int64_t t) -> int {
        auto it = std::lower_bound(bars.begin(), bars.end(), t, [](const Candle& c, int64_t v) { return c.t < v; });
        return static_cast<int>(it - bars.begin());
    };
    const int iStart = std::max(60, lowerIdx(startT));
    const int iSplit = lowerIdx(splitT);
    const int iEnd = n;

    if (iSplit - iStart < 200 || iEnd - iSplit < 200) {
        rep.valid = false;
        rep.mutedA = false;
        rep.mutedB = false;
        rep.noteA = "Not enough train/test bars in the trailing 7-day window.";
        rep.noteB = rep.noteA;
        storeReport();
        return;
    }

    std::vector<double> prefix(static_cast<size_t>(n) + 1, 0.0);
    for (int i = 0; i < n; ++i) prefix[static_cast<size_t>(i) + 1] = prefix[static_cast<size_t>(i)] + bars[static_cast<size_t>(i)].c;

    struct Sim {
        int trades = 0;
        int wins = 0;
        double pnlUSD = 0.0;
    };

    auto simSegment = [&](int segA, int segB, bool strategyB) -> Sim {
        Sim r;
        const int horizon = strategyB ? 1 : 15;
        const double entry = strategyB ? 0.60 : 0.55;
        const double fee = FeeMath::roundTripTakerFeeUSD(1, entry, 0.50, 1.0);
        for (int i = std::max(segA, 60); i + horizon < segB; ++i) {
            const double c = bars[static_cast<size_t>(i)].c;
            if (!(c > 0.0)) continue;
            bool up = false;
            bool down = false;
            if (strategyB) {
                const double meanPrev60 = (prefix[static_cast<size_t>(i)] - prefix[static_cast<size_t>(i - 60)]) / 60.0;
                if (!(meanPrev60 > 0.0)) continue;
                const double diff = c - meanPrev60;
                const double cushion = std::fabs(diff) / 60.0;
                if (cushion < 1.0) continue;
                up = diff > 0.0;
                down = diff < 0.0;
            } else {
                const double c5 = bars[static_cast<size_t>(i - 5)].c;
                if (!(c5 > 0.0)) continue;
                const double m5 = (c / c5 - 1.0) * 100.0;
                const double diff = c - c5;
                up = (m5 >= 0.02 && diff >= 22.0);
                down = (m5 <= -0.02 && diff <= -22.0);
            }
            if (!up && !down) continue;
            const double future = bars[static_cast<size_t>(i + horizon)].c;
            const bool win = up ? (future > c) : (future < c);
            const double pnl = (win ? 1.0 : 0.0) - entry - fee;
            ++r.trades;
            if (win) ++r.wins;
            r.pnlUSD += pnl;
        }
        return r;
    };

    const Sim aTrain = simSegment(iStart, iSplit, false);
    const Sim aTest = simSegment(iSplit, iEnd, false);
    const Sim bTrain = simSegment(iStart, iSplit, true);
    const Sim bTest = simSegment(iSplit, iEnd, true);

    auto winRate = [](const Sim& s) { return s.trades > 0 ? static_cast<double>(s.wins) / static_cast<double>(s.trades) : 0.0; };
    auto evCents = [](const Sim& s) { return s.trades > 0 ? (s.pnlUSD / static_cast<double>(s.trades)) * 100.0 : 0.0; };

    rep.valid = true;
    rep.trainWinA = winRate(aTrain);
    rep.testWinA = winRate(aTest);
    rep.trainEvA = evCents(aTrain);
    rep.testEvA = evCents(aTest);
    rep.trainWinB = winRate(bTrain);
    rep.testWinB = winRate(bTest);
    rep.trainEvB = evCents(bTrain);
    rep.testEvB = evCents(bTest);
    rep.tradesA = aTest.trades;
    rep.tradesB = bTest.trades;
    rep.mutedA = (aTest.trades >= 3 && aTest.pnlUSD <= 0.0);
    rep.mutedB = (bTest.trades >= 3 && bTest.pnlUSD <= 0.0);
    rep.noteA = fmt("Days 1-4 train %d trades (%.0f%% win), Days 5-7 test %d trades (%.0f%% win, %+.1fc/contract after fees). %s",
                    aTrain.trades, rep.trainWinA * 100.0, aTest.trades, rep.testWinA * 100.0, rep.testEvA,
                    rep.mutedA ? "AUTO-MUTED: negative post-fee test EV." :
                                 (aTest.trades < 3 ? "ACTIVE: too few test trades to auto-mute." : "ACTIVE: positive post-fee test EV."));
    rep.noteB = fmt("Days 1-4 train %d trades (%.0f%% win), Days 5-7 test %d trades (%.0f%% win, %+.1fc/contract after fees). %s",
                    bTrain.trades, rep.trainWinB * 100.0, bTest.trades, rep.testWinB * 100.0, rep.testEvB,
                    rep.mutedB ? "AUTO-MUTED: negative post-fee test EV." :
                                 (bTest.trades < 3 ? "ACTIVE: too few test trades to auto-mute." : "ACTIVE: positive post-fee test EV."));

    storeReport();
    if (ctx_->state) {
        ctx_->state->addLog("INFO", "Walk-forward validation updated. Strategy A " + rep.noteA + " Strategy B " + rep.noteB);
    }
}

void QuantEngine::runWalkForwardNow() {
    runWalkForward();
}

void QuantEngine::workerLoop() {
    if (!ctx_ || !ctx_->state) return;
    AppState& st = *ctx_->state;
    bool wfInitialized = false;
    lastAnalyticsMs_ = 0;
    lastAnalogMs_ = 0;
    lastWfMs_ = 0;

    while (running_.load(std::memory_order_acquire)) {
        const int64_t now = App::nowMs();
        const uint64_t rev = st.chartRevision.load(std::memory_order_acquire);
        if ((rev != lastRevisionSeen_ && now - lastAnalyticsMs_ >= 400) || (lastAnalyticsMs_ == 0)) {
            refreshAnalytics();
        }

        const bool backfillDone = ctx_->aggregator && ctx_->aggregator->backfillCompleted();
        if ((!wfInitialized && backfillDone) || (lastWfMs_ > 0 && now - lastWfMs_ >= 30LL * 60LL * 1000LL)) {
            runWalkForward();
            wfInitialized = true;
            lastWfMs_ = now;
        }

        if (now - lastAnalogMs_ >= 4000) {
            refreshAnalog();
            lastAnalogMs_ = now;
        }

        const std::string ticker = st.getSelectedTicker();
        if (ticker.empty()) {
            publishNoSelectionSignal();
        } else {
            Signal s;
            evaluateTicker(ticker, s, true);
        }

        for (int i = 0; i < 12 && running_.load(std::memory_order_acquire); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
}

} // namespace XenosAI::Engine
