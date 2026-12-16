#include "engine/SmartScanner.hpp"

#include "engine/CandleAggregator.hpp"
#include "engine/ChartAnalytics.hpp"
#include "engine/QuantEngine.hpp"
#include "net/KalshiClient.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <string>
#include <thread>
#include <vector>

namespace XenosAI::Engine {

using App::AppContext;
using App::AppState;
using App::FeeCache;
namespace FeeMath = App::FeeMath;
using App::MarketQuote;
using App::OrderBook;
using App::ScanPick;
using App::Timeframe;

namespace {

struct Candidate {
    MarketQuote market;
    double preScore = 0.0;
};

} // namespace

SmartScanner::SmartScanner(AppContext* ctx) : ctx_(ctx) {
    bars1m_.reserve(App::timeframeMaxBars(Timeframe::M1) + 8);
}

SmartScanner::~SmartScanner() {
    stop();
}

void SmartScanner::start() {
    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) return;
    thread_ = std::thread(&SmartScanner::workerLoop, this);
}

void SmartScanner::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        if (thread_.joinable()) thread_.join();
        return;
    }
    if (thread_.joinable()) thread_.join();
}

void SmartScanner::workerLoop() {
    while (running_.load(std::memory_order_acquire)) {
        scanNow();
        for (int i = 0; i < 6 && running_.load(std::memory_order_acquire); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
}

bool SmartScanner::scanNow() {
    std::lock_guard<std::mutex> lk(scanMutex_);
    const bool ok = scanOnceLocked();
    lastScanMs_.store(App::nowMs(), std::memory_order_release);
    return ok;
}

bool SmartScanner::scanOnceLocked() {
    if (!ctx_ || !ctx_->state || !ctx_->kalshi) return false;
    AppState& st = *ctx_->state;

    if (!st.smartModeEnabled.load(std::memory_order_acquire)) {
        bool had = false;
        {
            std::lock_guard<std::mutex> lk(st.dataMutex);
            had = !st.scanPicks.empty();
            st.scanPicks.clear();
        }
        if (had) st.bumpData();
        return false;
    }
    if (!st.configured.load(std::memory_order_acquire) || !st.connected.load(std::memory_order_acquire) ||
        !ctx_->kalshi->isConfigured()) {
        bool had = false;
        {
            std::lock_guard<std::mutex> lk(st.dataMutex);
            had = !st.scanPicks.empty();
            st.scanPicks.clear();
        }
        if (had) st.bumpData();
        return false;
    }

    const int64_t now = App::nowMs();
    if (!st.hasSpot.load(std::memory_order_acquire) || !st.spotFresh(3000)) {
        bool had = false;
        {
            std::lock_guard<std::mutex> lk(st.dataMutex);
            had = !st.scanPicks.empty();
            st.scanPicks.clear();
        }
        if (had) st.bumpData();
        return false;
    }
    const double spot = st.spot.load(std::memory_order_acquire);
    const double avg60 = st.rolling60Avg.load(std::memory_order_acquire);
    const bool hasAvg60 = st.hasRolling60.load(std::memory_order_acquire) && avg60 > 0.0;

    // Market list TTL: 25 seconds.
    std::vector<MarketQuote> markets;
    FeeCache fees;
    {
        std::lock_guard<std::mutex> lk(st.dataMutex);
        markets = st.markets;
        fees = st.fees;
    }
    if (markets.empty() || lastMarketRefreshMs_ == 0 || now - lastMarketRefreshMs_ >= 25000) {
        std::string err;
        lastMarketRefreshMs_ = now;
        if (ctx_->kalshi->refreshMarketsOpen(20, &err)) {
            std::lock_guard<std::mutex> lk(st.dataMutex);
            markets = st.markets;
            fees = st.fees;
        } else {
            st.addLog("WARN", "Smart Mode market refresh failed: " + err);
        }
    }
    if (markets.empty()) return false;

    if (ctx_->aggregator) {
        ctx_->aggregator->copyCandles(Timeframe::M1, bars1m_, true);
    }
    if (bars1m_.size() < 12) return false;
    const double v15 = ChartAnalytics::realizedVolAnnualized(bars1m_, 15);
    const double v30 = ChartAnalytics::realizedVolAnnualized(bars1m_, 30);
    const double v60 = ChartAnalytics::realizedVolAnnualized(bars1m_, 60);
    double sigma = 0.0;
    if (v15 > 0.005) sigma = v15;
    else if (v30 > 0.005) sigma = v30;
    else if (v60 > 0.005) sigma = v60;
    if (!(sigma > 0.0)) return false;
    sigma = std::clamp(sigma, 0.05, 5.0);

    // Pre-rank all open markets across all categories, then fetch orderbooks only for the best candidates.
    std::vector<Candidate> candidates;
    candidates.reserve(markets.size());
    for (const auto& m : markets) {
        if (!m.hasStrike || !(m.strike > 0.0) || m.closeTimeMs <= 0) continue;
        const double secs = static_cast<double>(m.closeTimeMs - now) / 1000.0;
        if (secs < 20.0) continue;
        const double spreadEst = m.hasQuote ? std::max(0.0, m.yesAsk - m.yesBid) : 8.0;
        const double velocity = 1.0 / (1.0 + secs / 7200.0);
        double pre = std::log1p(std::max(0.0, m.volume24h)) * 1.0 +
                     std::log1p(std::max(0.0, m.openInterest)) * 0.55 +
                     std::log1p(std::max(0.0, m.volume)) * 0.25 +
                     velocity * 2.5 -
                     spreadEst * 0.20;
        if (!(m.category.empty())) pre += 0.0; // category-neutral: no category is excluded or boosted
        candidates.push_back(Candidate{ m, pre });
    }
    if (candidates.empty()) return false;
    std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
        return a.preScore > b.preScore;
    });
    const size_t maxCandidates = std::min<size_t>(28, candidates.size());

    std::vector<ScanPick> picks;
    picks.reserve(maxCandidates + 4);
    int fetchFailures = 0;

    for (size_t ci = 0; ci < maxCandidates; ++ci) {
        const MarketQuote& m = candidates[ci].market;
        if (!ctx_->kalshi->isConnected()) break;
        OrderBook book;
        std::string bookErr;
        const bool haveBook = ctx_->kalshi->getOrderbook(m.ticker, 8000, book, true, &bookErr);
        if (!haveBook || !book.valid) {
            if (!haveBook) ++fetchFailures;
            continue;
        }
        if (fetchFailures >= 6 && ci >= 6) break;

        const double secs = static_cast<double>(m.closeTimeMs - now) / 1000.0;
        if (secs < 20.0) continue;
        const double fairYes = QuantEngine::digitalFairValueYes(spot, m.strike, secs, sigma);
        const double fairNo = 1.0 - fairYes;
        const double spread = std::max(0.0, book.yesAsk - book.yesBid);
        if (spread > 8.0) continue;

        double mult = fees.takerMultiplier(m.seriesTicker);
        if (!(mult > 0.0) || !std::isfinite(mult)) mult = 1.0;

        auto evaluateSide = [&](const std::string& side, double fair, double entry, double askDepth) -> double {
            if (!(entry > 0.0) || entry >= 100.0) return -1.0e9;
            if (askDepth < 3.0) return -1.0e9;
            const double gross = fair * 100.0 - entry;
            const double roundTripFee = FeeMath::roundTripTakerFeeUSD(1, std::clamp(entry / 100.0, 0.0, 1.0),
                                                                      std::clamp(fair, 0.0, 1.0), mult) * 100.0;
            const double net = gross - roundTripFee;
            if (net <= 0.0) return -1.0e9;

            // Favorite-longshot bias awareness: longshots tend to be overpriced;
            // deep favorites get a small structural tailwind.
            double flb = 0.0;
            if (fair < 0.10) flb = -4.0;
            else if (fair < 0.20) flb = -2.0;
            else if (fair < 0.35) flb = -0.75;
            else if (fair > 0.90) flb = 0.50;

            double spreadPenalty = 0.0;
            if (spread > 3.0) spreadPenalty = 1.5 + (spread - 3.0) * 1.8;
            const double depthPenalty = (askDepth < 10.0) ? (10.0 - askDepth) * 1.2 : 0.0;

            // Time-to-settlement velocity: reward contracts that can resolve reasonably soon.
            const double velocityBonus = 0.9 / (1.0 + secs / 7200.0);
            const double longDatedPenalty = (secs > 3.0 * 86400.0) ? std::min(2.0, (secs - 3.0 * 86400.0) / (3.0 * 86400.0)) : 0.0;

            double score = net + flb + velocityBonus - spreadPenalty - depthPenalty - longDatedPenalty;
            if (hasAvg60) {
                // Small tailwind when the 60s average confirms the side.
                const bool avgUp = avg60 > m.strike;
                if ((side == "yes" && avgUp) || (side == "no" && !avgUp)) score += 0.15;
            }
            return score;
        };

        const double yesScore = evaluateSide("yes", fairYes, book.yesAsk, book.yesAskSize);
        const double noScore = evaluateSide("no", fairNo, book.noAsk, book.noAskSize);
        const bool useYes = yesScore >= noScore;
        const double bestScore = useYes ? yesScore : noScore;
        if (bestScore <= -1.0e8) continue;

        const std::string side = useYes ? "yes" : "no";
        const double entry = useYes ? book.yesAsk : book.noAsk;
        const double fair = useYes ? fairYes : fairNo;
        const double depth = useYes ? book.yesAskSize : book.noAskSize;
        const double gross = fair * 100.0 - entry;
        const double roundTripFee = FeeMath::roundTripTakerFeeUSD(1, std::clamp(entry / 100.0, 0.0, 1.0),
                                                                  std::clamp(fair, 0.0, 1.0), mult) * 100.0;
        const double net = gross - roundTripFee;

        ScanPick p;
        p.ticker = m.ticker;
        p.title = m.title;
        p.category = m.category.empty() ? "All Categories" : m.category;
        p.side = side;
        p.priceCents = entry;
        p.fairValue = fair;
        p.grossEdgeCents = gross;
        p.netEdgeCents = net;
        p.roundTripFeeCents = roundTripFee;
        p.spreadCents = spread;
        p.depth = depth;
        p.secondsToExpiry = secs;
        p.score = bestScore;
        p.strike = m.strike;
        p.closeTimeMs = m.closeTimeMs;
        p.updatedMs = now;
        picks.push_back(std::move(p));
    }

    std::sort(picks.begin(), picks.end(), [](const ScanPick& a, const ScanPick& b) {
        return a.score > b.score;
    });
    if (picks.size() > 25) picks.resize(25);

    std::string firstTicker;
    if (!picks.empty()) firstTicker = picks.front().ticker;

    {
        std::lock_guard<std::mutex> lk(st.dataMutex);
        st.scanPicks = picks;
    }
    st.bumpData();

    // On a cold start, automatically focus the #1 Smart Mode pick so the coach has live data.
    if (!firstTicker.empty() && st.getSelectedTicker().empty()) {
        std::lock_guard<std::mutex> lk(st.dataMutex);
        for (const auto& m : st.markets) {
            if (m.ticker == firstTicker) {
                st.selectionMutex.lock();
                st.selectedTicker = m.ticker;
                st.selectedMarket = m;
                st.hasSelectedMarket = true;
                st.selectionMutex.unlock();
                break;
            }
        }
        st.bumpData();
        st.addLog("INFO", "Smart Mode focused top live opportunity: " + firstTicker);
    }
    return true;
}

} // namespace XenosAI::Engine
