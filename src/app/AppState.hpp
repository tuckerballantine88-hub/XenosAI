#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

struct ImFont;

namespace XenosAI {

namespace App { struct AppContext; struct AppConfig; struct AppState; class ThemeEngine; }
namespace Storage { class Database; }
namespace Engine { class CandleAggregator; class ChartAnalytics; class QuantEngine; class SmartScanner; class OrderGuard; }
namespace Net { class KalshiClient; class CryptoWsClient; }
namespace Security { class DpapiVault; }

namespace App {

constexpr double kProtectedFloorDefaultUSD = 5.00;
constexpr int kFeedCount = 3;
constexpr int kTimeframeUiCount = 7;

inline int64_t nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

inline int64_t nowSteadyMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

inline double clampd(double v, double lo, double hi) {
    return (v < lo) ? lo : (v > hi ? hi : v);
}

enum class Timeframe : int {
    M1 = 0,
    M5 = 1,
    M15 = 2,
    H1 = 3,
    H4 = 4,
    D1 = 5,
    W7 = 6,
    S1 = 7,
    Count = 8
};

inline int64_t timeframeSeconds(Timeframe tf) {
    switch (tf) {
        case Timeframe::S1: return 1;
        case Timeframe::M1: return 60;
        case Timeframe::M5: return 300;
        case Timeframe::M15: return 900;
        case Timeframe::H1: return 3600;
        case Timeframe::H4: return 14400;
        case Timeframe::D1: return 86400;
        case Timeframe::W7: return 604800;
        default: return 60;
    }
}

inline const char* timeframeLabel(Timeframe tf) {
    switch (tf) {
        case Timeframe::S1: return "1s";
        case Timeframe::M1: return "1m";
        case Timeframe::M5: return "5m";
        case Timeframe::M15: return "15m";
        case Timeframe::H1: return "1h";
        case Timeframe::H4: return "4h";
        case Timeframe::D1: return "1d";
        case Timeframe::W7: return "7D";
        default: return "1m";
    }
}

inline int64_t timeframeBucket(int64_t tsSeconds, Timeframe tf) {
    const int64_t step = timeframeSeconds(tf);
    if (step <= 0) return tsSeconds;
    return (tsSeconds / step) * step;
}

inline size_t timeframeMaxBars(Timeframe tf) {
    switch (tf) {
        case Timeframe::S1: return 600;
        case Timeframe::M1: return 10080;
        case Timeframe::M5: return 2016;
        case Timeframe::M15: return 672;
        case Timeframe::H1: return 168;
        case Timeframe::H4: return 42;
        case Timeframe::D1: return 10;
        case Timeframe::W7: return 6;
        default: return 10080;
    }
}

struct Candle {
    int64_t t = 0;      // bucket start, Unix seconds
    double o = 0.0;
    double h = 0.0;
    double l = 0.0;
    double c = 0.0;
    double v = 0.0;
    int trades = 0;
};

struct SpotTick {
    int64_t tsMs = 0;       // exchange timestamp (or receive time if unavailable)
    int64_t recvMs = 0;     // local receive wall-clock time
    double price = 0.0;
    double qty = 0.0;
    uint8_t feed = 0;
};

template <typename T, size_t Capacity>
class SpscQueue {
    static_assert(Capacity > 0 && ((Capacity & (Capacity - 1)) == 0), "Capacity must be a power of two");

public:
    SpscQueue() = default;

    bool push(const T& value) {
        const size_t tail = tail_.load(std::memory_order_relaxed);
        const size_t head = head_.load(std::memory_order_acquire);
        if (tail - head >= Capacity) return false;
        buffer_[tail & (Capacity - 1)] = value;
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    bool pop(T& out) {
        const size_t head = head_.load(std::memory_order_relaxed);
        const size_t tail = tail_.load(std::memory_order_acquire);
        if (head == tail) return false;
        out = buffer_[head & (Capacity - 1)];
        head_.store(head + 1, std::memory_order_release);
        return true;
    }

    size_t sizeApprox() const {
        const size_t tail = tail_.load(std::memory_order_acquire);
        const size_t head = head_.load(std::memory_order_acquire);
        return (tail >= head) ? (tail - head) : 0;
    }

    bool empty() const { return sizeApprox() == 0; }

private:
    alignas(64) std::atomic<size_t> head_{0};
    alignas(64) std::atomic<size_t> tail_{0};
    alignas(64) std::array<T, Capacity> buffer_{};
};

struct MarketQuote {
    std::string ticker;
    std::string eventTicker;
    std::string seriesTicker;
    std::string title;
    std::string category;
    std::string status;
    std::string result;
    std::string strikeType;
    int64_t closeTimeMs = 0;
    int64_t openTimeMs = 0;
    int64_t updatedMs = 0;
    double strike = 0.0;
    double yesBid = 0.0;      // cents
    double yesAsk = 0.0;      // cents
    double noBid = 0.0;       // cents
    double noAsk = 0.0;       // cents
    double lastPrice = 0.0;   // cents
    double volume = 0.0;
    double volume24h = 0.0;
    double openInterest = 0.0;
    double liquidity = 0.0;
    double feeMultiplier = 1.0;
    bool hasStrike = false;
    bool hasQuote = false;
};

struct OrderBook {
    double yesBid = 0.0;
    double yesAsk = 0.0;
    double noBid = 0.0;
    double noAsk = 0.0;
    double yesBidSize = 0.0;
    double yesAskSize = 0.0;
    double noBidSize = 0.0;
    double noAskSize = 0.0;
    int64_t fetchedAtMs = 0;
    bool valid = false;
};

struct BalanceSnapshot {
    double availableCashUSD = 0.0;
    double totalBalanceUSD = 0.0;
    double portfolioValueUSD = 0.0;
    double openOrderCostUSD = 0.0;
    int64_t updatedMs = 0;
    bool valid = false;
};

struct Position {
    std::string ticker;
    std::string side;        // "yes" or "no"
    double contracts = 0.0;
    double avgPriceUSD = 0.0;
    double marketExposureUSD = 0.0;
    double realizedPnlUSD = 0.0;
    double feesPaidUSD = 0.0;
    int restingOrders = 0;
    int64_t lastUpdatedMs = 0;
};

struct Fill {
    std::string tradeId;
    std::string orderId;
    std::string ticker;
    std::string side;       // "yes" or "no"
    std::string action;     // "buy" or "sell"
    double priceUSD = 0.0;
    double count = 0.0;
    double feeUSD = 0.0;
    bool isTaker = false;
    int64_t createdMs = 0;
    std::string strategy;
};

struct OrderRequest {
    std::string ticker;
    std::string side;       // "yes" or "no"
    std::string action;     // "buy" or "sell"
    std::string type = "limit";
    std::string strategy;
    std::string clientOrderId;
    double priceCents = 0.0;
    int count = 1;
    bool isAuto = false;
};

struct OrderRecord {
    std::string orderId;
    std::string clientOrderId;
    std::string ticker;
    std::string side;
    std::string action;
    std::string status;
    std::string type;
    std::string strategy;
    double priceCents = 0.0;
    double count = 0.0;
    double remainingCount = 0.0;
    double takerFillCostUSD = 0.0;
    double makerFillCostUSD = 0.0;
    int64_t createdMs = 0;
    bool isAuto = false;
};

struct OrderResult {
    bool ok = false;
    std::string orderId;
    std::string clientOrderId;
    std::string status;
    std::string error;
};

struct Settlement {
    std::string ticker;
    std::string marketResult;   // "yes", "no", "void", ...
    double revenueUSD = 0.0;
    double feeCostUSD = 0.0;
    double yesCount = 0.0;
    double noCount = 0.0;
    int64_t settledMs = 0;
};

struct TradeCallout {
    uint64_t id = 0;
    int64_t tsMs = 0;
    int64_t expiryMs = 0;
    std::string ticker;
    std::string strategy;       // "A", "B", "SMART", "EXIT"
    std::string side;           // "yes", "no", "exit"
    std::string action;         // "BUY_YES", "BUY_NO", "EXIT", "BAILOUT"
    std::string result;         // "OPEN", "WIN", "LOSS"
    bool smartMode = false;
    double priceUSD = 0.0;
    double fairValueUSD = 0.0;
    double edgeCents = 0.0;
    double pnlUSD = 0.0;
    double contracts = 1.0;
};

struct EquityPoint {
    int64_t tsMs = 0;
    double equityUSD = 0.0;
    double realizedPnlUSD = 0.0;
    double unrealizedPnlUSD = 0.0;
    double cashUSD = 0.0;
};

struct LogEntry {
    int64_t tsMs = 0;
    std::string level;
    std::string message;
};

struct SrZone {
    double low = 0.0;
    double high = 0.0;
    double mid = 0.0;
    int touches = 0;
    std::string source;    // "15m", "1h", "4h"
};

struct ScanPick {
    std::string ticker;
    std::string title;
    std::string category;
    std::string side;       // "yes" or "no"
    double priceCents = 0.0;
    double fairValue = 0.0;
    double grossEdgeCents = 0.0;
    double netEdgeCents = 0.0;
    double roundTripFeeCents = 0.0;
    double spreadCents = 0.0;
    double depth = 0.0;
    double secondsToExpiry = 0.0;
    double score = 0.0;
    double strike = 0.0;
    int64_t closeTimeMs = 0;
    int64_t updatedMs = 0;
};

struct WalkForwardReport {
    bool valid = false;
    bool mutedA = false;
    bool mutedB = false;
    double trainWinA = 0.0;
    double testWinA = 0.0;
    double trainEvA = 0.0;
    double testEvA = 0.0;
    double trainWinB = 0.0;
    double testWinB = 0.0;
    double trainEvB = 0.0;
    double testEvB = 0.0;
    int tradesA = 0;
    int tradesB = 0;
    int64_t trainedAtMs = 0;
    std::string noteA;
    std::string noteB;
};

enum class SignalAction : int {
    Wait = 0,
    BuyYes,
    BuyNo,
    ExitProfit,
    BailoutSell,
    HoldLock
};

enum class StrategyKind : int {
    None = 0,
    StrategyA,
    StrategyB,
    ProfitLock,
    Exit
};

inline const char* signalActionLabel(SignalAction a) {
    switch (a) {
        case SignalAction::BuyYes: return "BUY YES";
        case SignalAction::BuyNo: return "BUY NO";
        case SignalAction::ExitProfit: return "PROFIT-LOCK EXIT";
        case SignalAction::BailoutSell: return "BAILOUT SELL";
        case SignalAction::HoldLock: return "LOCK-IN HOLD";
        default: return "WAIT";
    }
}

inline const char* strategyLabel(StrategyKind s) {
    switch (s) {
        case StrategyKind::StrategyA: return "STRATEGY A";
        case StrategyKind::StrategyB: return "STRATEGY B";
        case StrategyKind::ProfitLock: return "PROFIT-LOCK";
        case StrategyKind::Exit: return "EXIT";
        default: return "COACH";
    }
}

struct Signal {
    SignalAction action = SignalAction::Wait;
    StrategyKind strategy = StrategyKind::None;
    int64_t tsMs = 0;
    int64_t expiryMs = 0;
    std::string ticker;
    std::string title;
    std::string side;                 // "yes", "no", "exit", ""
    std::string headline;
    std::array<std::string, 3> bullets{};
    std::string entryReason;
    double strike = 0.0;
    double spot = 0.0;
    double rolling60Avg = 0.0;
    double fairYes = 0.0;
    double fairNo = 0.0;
    double entryPriceCents = 0.0;
    double grossEdgeCents = 0.0;
    double netEdgeCents = 0.0;
    double roundTripFeeCents = 0.0;
    double spreadCents = 0.0;
    double depth = 0.0;
    double secondsRemaining = 0.0;
    double cushionPerSecond = 0.0;
    double sigmaAnnual = 0.0;
    double atrRatio = 0.0;
    double confidence = 0.0;
    double thresholdBufferCents = 0.0;
    double positionContracts = 0.0;
    double positionAvgEntryCents = 0.0;
    double positionGainCents = 0.0;
    double analogUpProb = 0.5;
    double analogExpectedMovePct = 0.0;
    bool hasPosition = false;
    bool analogValid = false;
    bool volShock = false;
    bool strategyMuted = false;
    bool smartRanked = false;
    bool connected = false;
    int positionSideSign = 0;       // +1 yes, -1 no, 0 none
};

struct FeeCache {
    double accountTakerMultiplier = 1.0;
    double accountMakerMultiplier = 0.0;
    std::string accountTier = "standard";
    std::unordered_map<std::string, double> seriesTakerMultiplier;
    std::unordered_map<std::string, double> seriesMakerMultiplier;
    int64_t updatedMs = 0;
    bool valid = false;

    double takerMultiplier(const std::string& series) const {
        auto it = seriesTakerMultiplier.find(series);
        return (it != seriesTakerMultiplier.end()) ? it->second : accountTakerMultiplier;
    }
    double makerMultiplier(const std::string& series) const {
        auto it = seriesMakerMultiplier.find(series);
        return (it != seriesMakerMultiplier.end()) ? it->second : accountMakerMultiplier;
    }
};

namespace FeeMath {

inline double takerFeeUSD(int contracts, double priceDollars, double multiplier = 1.0) {
    if (contracts <= 0) return 0.0;
    const double p = clampd(priceDollars, 0.0, 1.0);
    const double raw = multiplier * 0.07 * static_cast<double>(contracts) * p * (1.0 - p);
    if (raw <= 0.0) return 0.0;
    return std::ceil(raw * 100.0 - 1e-9) / 100.0;
}

inline double makerFeeUSD(int contracts, double priceDollars, double multiplier = 0.0) {
    if (contracts <= 0 || multiplier <= 0.0) return 0.0;
    return takerFeeUSD(contracts, priceDollars, multiplier);
}

inline double roundTripTakerFeeUSD(int contracts, double entryPriceDollars, double exitPriceDollars, double multiplier = 1.0) {
    return takerFeeUSD(contracts, entryPriceDollars, multiplier) + takerFeeUSD(contracts, exitPriceDollars, multiplier);
}

// Standard taker fee benchmark used to measure maker-execution savings.
inline double benchmarkTakerFeeUSD(int contracts, double priceDollars) {
    return takerFeeUSD(contracts, priceDollars, 1.0);
}

// Conservative worst-case fee used by the hard cash-floor gate:
// entry taker fee plus an exit taker fee at the fee-curve maximum (P = 0.50).
inline double worstCaseBuyFeeUSD(int contracts, double entryPriceDollars, double multiplier = 1.0) {
    return takerFeeUSD(contracts, entryPriceDollars, multiplier) + takerFeeUSD(contracts, 0.50, multiplier);
}

} // namespace FeeMath

struct WsStatus {
    std::string name;
    std::string url;
    bool connected = false;
    bool reconnecting = false;
    int64_t lastMessageMs = 0;
    int64_t lastTradeMs = 0;
    int64_t nextRetryMs = 0;
    double latencyMs = 0.0;
    uint64_t messageCount = 0;
    std::string lastError;
};

struct AppConfig {
    std::string apiKeyId;
    std::string privateKeyPem;
    std::string baseUrl = "https://external-api.kalshi.com/trade-api/v2";
    double protectedFloorUsd = kProtectedFloorDefaultUSD;
    bool smartMode = true;
    bool darkMode = true;
    bool onboardingComplete = false;
};

struct AppContext {
    AppState* state = nullptr;
    AppConfig config;
    Storage::Database* db = nullptr;
    Engine::CandleAggregator* aggregator = nullptr;
    Engine::ChartAnalytics* analytics = nullptr;
    Engine::QuantEngine* quant = nullptr;
    Engine::SmartScanner* scanner = nullptr;
    Engine::OrderGuard* guard = nullptr;
    Net::KalshiClient* kalshi = nullptr;
    Net::CryptoWsClient* cryptoWs = nullptr;
    Security::DpapiVault* vault = nullptr;
    ThemeEngine* theme = nullptr;

    ImFont* uiFont = nullptr;
    ImFont* monoFont = nullptr;
    ImFont* boldFont = nullptr;
    ImFont* monoBoldFont = nullptr;

    void* logoTextureSrv = nullptr; // ID3D11ShaderResourceView*
    bool animationsEnabled = true;
};

struct AppState {
    // ---- Live spot telemetry (lock-free) ----
    alignas(64) std::atomic<double> spot{0.0};
    std::atomic<double> rolling60Avg{0.0};
    std::atomic<double> latencyMs{0.0};
    std::atomic<int64_t> lastUpdateMs{0};
    std::atomic<int64_t> lastSpotRecvMs{0};
    std::atomic<int64_t> lastExchangeTsMs{0};
    std::atomic<uint64_t> tickCount{0};
    std::atomic<uint64_t> chartRevision{0};
    std::atomic<uint64_t> dataRevision{0};
    std::atomic<uint64_t> calloutSeq{0};
    std::atomic<int64_t> lastLossMs{0};
    std::atomic<bool> hasSpot{false};
    std::atomic<bool> hasRolling60{false};

    // ---- Switches ----
    std::atomic<bool> configured{false};
    std::atomic<bool> connected{false};
    std::atomic<bool> autoTradeEnabled{false};       // ALWAYS initialized OFF
    std::atomic<bool> smartModeEnabled{true};
    std::atomic<bool> darkMode{true};
    std::atomic<bool> emergencyStopActive{false};
    std::atomic<bool> userRequestedQuit{false};
    std::atomic<double> protectedFloorUsd{kProtectedFloorDefaultUSD};

    // ---- Per-feed SPSC queues: one producer thread per feed, one aggregator consumer ----
    SpscQueue<SpotTick, 4096> feedTicks[kFeedCount];

    // ---- Selection (UI -> background threads) ----
    mutable std::mutex selectionMutex;
    std::string selectedTicker;
    MarketQuote selectedMarket;
    bool hasSelectedMarket = false;

    // ---- Shared live snapshots ----
    mutable std::mutex dataMutex;
    BalanceSnapshot balance;
    FeeCache fees;
    std::vector<MarketQuote> markets;
    std::vector<Position> positions;
    std::vector<Fill> fills;
    std::vector<OrderRecord> orders;
    std::vector<Settlement> settlements;
    std::vector<TradeCallout> callouts;
    std::vector<EquityPoint> equity;
    std::vector<ScanPick> scanPicks;
    std::vector<SrZone> srZones;
    Signal currentSignal;
    WalkForwardReport walkForward;
    std::array<WsStatus, kFeedCount> wsStatus{};
    double priorDayHigh = 0.0;
    double priorDayLow = 0.0;
    bool hasPriorDay = false;
    bool hasKalshiFeed = false;
    int64_t spotRequestedTickerMs = 0;
    std::string spotRequestedTicker;

    // ---- Log + toast ----
    mutable std::mutex logMutex;
    std::vector<LogEntry> logs;
    std::string notice;
    int64_t noticeUntilMs = 0;
    std::string noticeLevel = "INFO";

    // ---- Lock-free telemetry updates ----
    void publishSpot(double price, double qty, int64_t exchangeMs, int64_t recvMs, int feed) {
        if (!(price > 0.0) || !std::isfinite(price)) return;
        if (feed >= 0 && feed < kFeedCount) {
            SpotTick tick;
            tick.tsMs = (exchangeMs > 0) ? exchangeMs : recvMs;
            tick.recvMs = recvMs;
            tick.price = price;
            tick.qty = (qty > 0.0 && std::isfinite(qty)) ? qty : 1.0;
            tick.feed = static_cast<uint8_t>(feed);
            feedTicks[feed].push(tick);
        }

        int64_t cur = lastSpotRecvMs.load(std::memory_order_acquire);
        while (recvMs >= cur) {
            if (lastSpotRecvMs.compare_exchange_weak(cur, recvMs, std::memory_order_acq_rel)) {
                spot.store(price, std::memory_order_release);
                lastExchangeTsMs.store(exchangeMs, std::memory_order_release);
                lastUpdateMs.store(recvMs, std::memory_order_release);
                hasSpot.store(true, std::memory_order_release);
                tickCount.fetch_add(1, std::memory_order_relaxed);
                break;
            }
        }
    }

    bool spotFresh(int64_t maxAgeMs = 2500) const {
        if (!hasSpot.load(std::memory_order_acquire)) return false;
        const int64_t lu = lastUpdateMs.load(std::memory_order_acquire);
        return lu > 0 && (nowMs() - lu) <= maxAgeMs;
    }

    double spotStalenessMs() const {
        const int64_t lu = lastUpdateMs.load(std::memory_order_acquire);
        return (lu > 0) ? static_cast<double>(nowMs() - lu) : 1.0e9;
    }

    void bumpData() { dataRevision.fetch_add(1, std::memory_order_release); }
    void bumpChart() { chartRevision.fetch_add(1, std::memory_order_release); }

    // ---- Selection helpers ----
    void selectMarket(const MarketQuote& m) {
        std::lock_guard<std::mutex> lk(selectionMutex);
        selectedTicker = m.ticker;
        selectedMarket = m;
        hasSelectedMarket = !m.ticker.empty();
        bumpData();
    }

    void clearSelection() {
        std::lock_guard<std::mutex> lk(selectionMutex);
        selectedTicker.clear();
        selectedMarket = MarketQuote{};
        hasSelectedMarket = false;
        bumpData();
    }

    bool getSelectedMarket(MarketQuote& out) const {
        std::lock_guard<std::mutex> lk(selectionMutex);
        if (!hasSelectedMarket) return false;
        out = selectedMarket;
        return true;
    }

    std::string getSelectedTicker() const {
        std::lock_guard<std::mutex> lk(selectionMutex);
        return selectedTicker;
    }

    void updateSelectedFromMarketsLocked() {
        // Caller holds dataMutex; selectionMutex is acquired after dataMutex elsewhere.
        std::lock_guard<std::mutex> slk(selectionMutex);
        if (selectedTicker.empty()) return;
        for (const auto& m : markets) {
            if (m.ticker == selectedTicker) {
                selectedMarket = m;
                hasSelectedMarket = true;
                return;
            }
        }
    }

    // ---- Logging / toast ----
    void addLog(const std::string& level, const std::string& msg) {
        LogEntry e;
        e.tsMs = nowMs();
        e.level = level;
        e.message = msg;
        {
            std::lock_guard<std::mutex> lk(logMutex);
            logs.push_back(e);
            if (logs.size() > 600) logs.erase(logs.begin(), logs.begin() + 100);
        }
        OutputDebugStringA(("[XenosAI][" + level + "] " + msg + "\n").c_str());
    }

    void setNotice(const std::string& msg, const std::string& level = "INFO", int64_t durationMs = 5000) {
        std::lock_guard<std::mutex> lk(logMutex);
        notice = msg;
        noticeLevel = level;
        noticeUntilMs = nowMs() + durationMs;
    }

    bool getNotice(std::string& outMsg, std::string& outLevel) const {
        std::lock_guard<std::mutex> lk(logMutex);
        if (notice.empty() || nowMs() > noticeUntilMs) return false;
        outMsg = notice;
        outLevel = noticeLevel;
        return true;
    }

    // ---- Callout resolution on settlement ----
    int resolveCallouts(const std::string& ticker, const std::string& marketResult, int64_t tsMs) {
        std::string res = marketResult;
        std::transform(res.begin(), res.end(), res.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (res != "yes" && res != "no") return 0;

        int resolved = 0;
        bool sawLoss = false;
        {
            std::lock_guard<std::mutex> lk(dataMutex);
            for (auto& c : callouts) {
                if (c.ticker != ticker || c.result != "OPEN") continue;
                if (c.side != "yes" && c.side != "no") continue;
                const bool win = (c.side == res);
                c.result = win ? "WIN" : "LOSS";
                c.pnlUSD = (win ? 1.0 : 0.0) - c.priceUSD - FeeMath::takerFeeUSD(1, c.priceUSD, 1.0);
                if (!win) sawLoss = true;
                ++resolved;
            }
            if (sawLoss) lastLossMs.store(tsMs, std::memory_order_release);
        }
        if (resolved > 0) bumpData();
        return resolved;
    }

    void setWsStatus(int idx, const WsStatus& s) {
        if (idx < 0 || idx >= kFeedCount) return;
        std::lock_guard<std::mutex> lk(dataMutex);
        wsStatus[idx] = s;
    }
};

} // namespace App
} // namespace XenosAI
