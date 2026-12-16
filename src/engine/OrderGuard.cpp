#include "engine/OrderGuard.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>

#include "engine/QuantEngine.hpp"
#include "net/KalshiClient.hpp"
#include "storage/Database.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

namespace XenosAI::Engine {

using App::AppContext;
using App::AppState;
using App::BalanceSnapshot;
using App::EquityPoint;
namespace FeeMath = App::FeeMath;
using App::MarketQuote;
using App::OrderBook;
using App::OrderRecord;
using App::OrderRequest;
using App::OrderResult;
using App::Position;
using App::Signal;
using App::SignalAction;
using App::StrategyKind;

namespace {

std::string lowerCopy(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool isRestingStatus(const std::string& status) {
    const std::string s = lowerCopy(status);
    return s.empty() || s == "resting" || s == "open" || s == "live" || s == "active" ||
           s == "pending" || s == "accepted" || s == "queued";
}

std::string strategyName(StrategyKind k) {
    switch (k) {
        case StrategyKind::StrategyA: return "A";
        case StrategyKind::StrategyB: return "B";
        case StrategyKind::ProfitLock: return "PROFIT-LOCK";
        case StrategyKind::Exit: return "EXIT";
        default: return "COACH";
    }
}

std::string fmt2(const char* f, ...) {
    char buf[512];
    va_list args;
    va_start(args, f);
    const int n = std::vsnprintf(buf, sizeof(buf), f, args);
    va_end(args);
    if (n <= 0) return {};
    if (static_cast<size_t>(n) < sizeof(buf)) return std::string(buf, static_cast<size_t>(n));
    return std::string(buf, sizeof(buf) - 1);
}

} // namespace

OrderGuard::OrderGuard(AppContext* ctx) : ctx_(ctx) {}

OrderGuard::~OrderGuard() {
    stop();
}

void OrderGuard::start() {
    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) return;
    if (ctx_ && ctx_->state) {
        ctx_->state->autoTradeEnabled.store(false, std::memory_order_release); // ALWAYS OFF on startup
    }
    thread_ = std::thread(&OrderGuard::workerLoop, this);
}

void OrderGuard::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        if (thread_.joinable()) thread_.join();
        return;
    }
    if (thread_.joinable()) thread_.join();
}

bool OrderGuard::autoTradeEnabled() const {
    return ctx_ && ctx_->state && ctx_->state->autoTradeEnabled.load(std::memory_order_acquire);
}

double OrderGuard::protectedFloorUsd() const {
    if (!ctx_ || !ctx_->state) return App::kProtectedFloorDefaultUSD;
    return std::max(App::kProtectedFloorDefaultUSD, ctx_->state->protectedFloorUsd.load(std::memory_order_acquire));
}

std::string OrderGuard::uuidV4() {
    GUID g{};
    if (FAILED(CoCreateGuid(&g))) {
        // Extremely unlikely fallback; still RFC-4122-shaped and unique enough for client_order_id.
        const unsigned long long t = static_cast<unsigned long long>(App::nowMs());
        g.Data1 = static_cast<unsigned long>(t & 0xFFFFFFFFu);
        g.Data2 = static_cast<unsigned short>((t >> 32) & 0xFFFFu);
        g.Data3 = static_cast<unsigned short>((GetCurrentThreadId() ^ static_cast<DWORD>(t)) & 0xFFFFu);
        for (int i = 0; i < 8; ++i) g.Data4[i] = static_cast<unsigned char>(rand() & 0xFF);
    }
    // Version 4 and variant bits.
    g.Data3 = static_cast<unsigned short>((g.Data3 & 0x0FFF) | 0x4000);
    g.Data4[0] = static_cast<unsigned char>((g.Data4[0] & 0x3F) | 0x80);
    char buf[64];
    std::snprintf(buf, sizeof(buf),
                  "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                  static_cast<unsigned long>(g.Data1), static_cast<unsigned int>(g.Data2),
                  static_cast<unsigned int>(g.Data3), g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3],
                  g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
    std::string s(buf);
    s = lowerCopy(s);
    return s;
}

int OrderGuard::optimizeMakerPriceCents(const std::string& side,
                                        const OrderBook& book,
                                        double fairSideProbability,
                                        bool forEntry) {
    const double bid = (side == "yes") ? book.yesBid : book.noBid;
    const double ask = (side == "yes") ? book.yesAsk : book.noAsk;
    const double fairCents = std::clamp(fairSideProbability * 100.0, 0.0, 100.0);
    if (!(bid > 0.0) || !(ask > 0.0) || ask <= bid) {
        return static_cast<int>(std::clamp(std::lround(fairCents), 1L, 99L));
    }
    const int bidC = static_cast<int>(std::lround(bid));
    const int askC = static_cast<int>(std::lround(ask));
    if (!forEntry) return std::clamp(bidC, 1, 99);

    const int spread = std::max(0, askC - bidC);
    const int step = (spread >= 4) ? 2 : 1; // +2c penny jump in wider books, +1c when tight
    int price = std::min(bidC + step, askC - 1);
    const int fairInt = static_cast<int>(std::floor(fairCents + 1e-6));
    const int maxEdgePrice = std::max(1, fairInt - 1); // preserve at least ~1c model edge before fees
    if (price > maxEdgePrice) price = maxEdgePrice;
    return std::clamp(price, 1, 99);
}

double OrderGuard::tradeableCashUsd() const {
    if (!ctx_ || !ctx_->state) return 0.0;
    AppState& st = *ctx_->state;
    std::lock_guard<std::mutex> lk(st.dataMutex);
    if (!st.balance.valid) return 0.0;
    const double floor = std::max(App::kProtectedFloorDefaultUSD, st.protectedFloorUsd.load(std::memory_order_acquire));
    double openCost = 0.0;
    for (const auto& o : st.orders) {
        if (!isRestingStatus(o.status)) continue;
        if (o.action != "buy") continue;
        const double cnt = (o.remainingCount > 0.0) ? o.remainingCount : o.count;
        openCost += (o.priceCents / 100.0) * std::max(0.0, cnt);
    }
    return std::max(0.0, st.balance.availableCashUSD - floor - openCost);
}

bool OrderGuard::validateBuyCash(int count, double priceCents, const std::string& seriesTicker, std::string* reason) const {
    auto fail = [&](const std::string& msg) {
        if (reason) *reason = msg;
        return false;
    };
    if (!ctx_ || !ctx_->state) return fail("Application state unavailable.");
    if (count <= 0) return fail("Order count must be at least 1 contract.");
    AppState& st = *ctx_->state;

    BalanceSnapshot bal;
    std::vector<OrderRecord> orders;
    App::FeeCache fees;
    {
        std::lock_guard<std::mutex> lk(st.dataMutex);
        bal = st.balance;
        orders = st.orders;
        fees = st.fees;
    }
    const double floor = protectedFloorUsd();
    if (!bal.valid) return fail("Live cash balance is unavailable, so the $5.00 floor cannot be verified.");
    const double liveCash = bal.availableCashUSD;
    if (liveCash <= floor + 1e-9) {
        return fail(fmt2("Buy blocked: live available cash $%.2f is at or below the $%.2f protected floor.", liveCash, floor));
    }

    double openCost = 0.0;
    for (const auto& o : orders) {
        if (!isRestingStatus(o.status)) continue;
        if (o.action != "buy") continue;
        const double cnt = (o.remainingCount > 0.0) ? o.remainingCount : o.count;
        openCost += (o.priceCents / 100.0) * std::max(0.0, cnt);
    }
    const double tradeable = std::max(0.0, liveCash - floor - openCost);
    const double priceDollars = std::clamp(priceCents / 100.0, 0.0, 1.0);
    const double orderCost = priceDollars * static_cast<double>(count);
    double mult = fees.takerMultiplier(seriesTicker);
    if (!(mult > 0.0) || !std::isfinite(mult)) mult = 1.0;
    const double worstFees = FeeMath::worstCaseBuyFeeUSD(count, priceDollars, mult);

    if (orderCost + worstFees > tradeable + 1e-9) {
        return fail(fmt2("Buy blocked: order cost $%.2f + worst-case fees $%.2f exceeds tradeable cash $%.2f "
                         "(keeps $%.2f floor; $%.2f is reserved by resting buys).",
                         orderCost, worstFees, tradeable, floor, openCost));
    }
    if (liveCash - orderCost - worstFees < floor - 1e-9) {
        return fail(fmt2("Buy blocked: cash after cost and fees ($%.2f) would fall below the $%.2f floor.",
                         liveCash - orderCost - worstFees, floor));
    }
    return true;
}

bool OrderGuard::setAutoTrade(bool on, std::string* error) {
    auto fail = [&](const std::string& msg) {
        if (error) *error = msg;
        if (ctx_ && ctx_->state) {
            ctx_->state->autoTradeEnabled.store(false, std::memory_order_release);
            ctx_->state->addLog("WARN", msg);
            ctx_->state->setNotice(msg, "WARN", 6000);
        }
        return false;
    };
    if (!ctx_ || !ctx_->state) return fail("Application state unavailable.");
    AppState& st = *ctx_->state;

    if (!on) {
        st.autoTradeEnabled.store(false, std::memory_order_release);
        st.addLog("INFO", "Auto-Trade switched OFF.");
        st.setNotice("Auto-Trade is OFF.", "INFO", 3000);
        return true;
    }
    if (st.emergencyStopActive.load(std::memory_order_acquire)) {
        return fail("Auto-Trade cannot enable while an Emergency Stop is completing.");
    }
    if (!st.configured.load(std::memory_order_acquire) || !st.connected.load(std::memory_order_acquire) ||
        !ctx_->kalshi || !ctx_->kalshi->isConnected()) {
        return fail("Auto-Trade locked OFF: Kalshi live API is not connected.");
    }

    BalanceSnapshot bal;
    {
        std::lock_guard<std::mutex> lk(st.dataMutex);
        bal = st.balance;
    }
    if (!bal.valid || App::nowMs() - bal.updatedMs > 5000) {
        std::string err;
        if (!ctx_->kalshi->refreshBalance(bal, &err)) {
            return fail("Auto-Trade locked OFF: could not verify live cash. " + err);
        }
    }
    const double floor = protectedFloorUsd();
    if (bal.availableCashUSD <= floor + 1e-9) {
        return fail(fmt2("Auto-Trade locked OFF: live available cash $%.2f is at or below the $%.2f protected floor.",
                         bal.availableCashUSD, floor));
    }

    st.autoTradeEnabled.store(true, std::memory_order_release);
    st.addLog("INFO", fmt2("Auto-Trade armed. Live cash $%.2f, protected floor $%.2f, tradeable $%.2f.",
                           bal.availableCashUSD, floor, tradeableCashUsd()));
    st.setNotice("Auto-Trade ON — every buy is checked against the protected cash floor.", "WARN", 5000);
    return true;
}

void OrderGuard::triggerEmergencyStop() {
    if (!ctx_ || !ctx_->state) return;
    AppState& st = *ctx_->state;
    st.autoTradeEnabled.store(false, std::memory_order_release);
    st.emergencyStopActive.store(true, std::memory_order_release);
    emergencyRequested_.store(true, std::memory_order_release);
    st.addLog("WARN", "EMERGENCY STOP pressed: Auto-Trade forced OFF; cancelling every resting order.");
    st.setNotice("EMERGENCY STOP — Auto-Trade OFF. Cancelling all resting orders...", "ERROR", 6000);
    st.bumpData();
}

void OrderGuard::executeEmergencyStop() {
    if (!ctx_ || !ctx_->state) return;
    AppState& st = *ctx_->state;
    st.autoTradeEnabled.store(false, std::memory_order_release);
    st.emergencyStopActive.store(true, std::memory_order_release);

    if (!ctx_->kalshi || !ctx_->kalshi->isConnected()) {
        st.emergencyStopActive.store(false, std::memory_order_release);
        st.addLog("WARN", "Emergency stop: not connected to Kalshi; Auto-Trade remains OFF.");
        st.setNotice("EMERGENCY STOP complete — Auto-Trade OFF (not connected; no orders to cancel).", "WARN", 6000);
        return;
    }

    std::string refreshErr;
    ctx_->kalshi->refreshOpenOrders(&refreshErr);

    std::vector<std::string> ids;
    {
        std::lock_guard<std::mutex> lk(st.dataMutex);
        for (const auto& o : st.orders) {
            if (!o.orderId.empty() && isRestingStatus(o.status)) ids.push_back(o.orderId);
        }
    }
    {
        std::lock_guard<std::mutex> lk(trackedMutex_);
        for (const auto& t : tracked_) {
            if (!t.orderId.empty()) ids.push_back(t.orderId);
        }
        tracked_.clear();
    }
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());

    int cancelled = 0;
    int failed = 0;
    for (const auto& id : ids) {
        std::string err;
        if (ctx_->kalshi->cancelOrder(id, &err)) ++cancelled;
        else ++failed;
    }
    ctx_->kalshi->refreshOpenOrders(nullptr);
    st.emergencyStopActive.store(false, std::memory_order_release);
    st.bumpData();
    st.addLog("INFO", fmt2("Emergency stop complete: %d cancelled, %d failed; Auto-Trade OFF.", cancelled, failed));
    st.setNotice(fmt2("EMERGENCY STOP complete: %d cancelled, %d failed. Auto-Trade OFF.", cancelled, failed),
                 failed > 0 ? "WARN" : "INFO", 8000);
}

std::string OrderGuard::seriesForTicker(const std::string& ticker) const {
    if (!ctx_ || !ctx_->state) return {};
    std::lock_guard<std::mutex> lk(ctx_->state->dataMutex);
    for (const auto& m : ctx_->state->markets) {
        if (m.ticker == ticker) return m.seriesTicker;
    }
    const size_t dash = ticker.find('-');
    return (dash == std::string::npos) ? std::string{} : ticker.substr(0, dash);
}

bool OrderGuard::hasOpenPositionFor(const std::string& ticker) const {
    if (!ctx_ || !ctx_->state) return false;
    std::lock_guard<std::mutex> lk(ctx_->state->dataMutex);
    for (const auto& p : ctx_->state->positions) {
        if (p.ticker == ticker && p.contracts > 1e-9) return true;
    }
    return false;
}

bool OrderGuard::hasTrackedBuyFor(const std::string& ticker) const {
    std::lock_guard<std::mutex> lk(trackedMutex_);
    for (const auto& t : tracked_) {
        if (t.ticker == ticker && !t.isExit) return true;
    }
    return false;
}

bool OrderGuard::placeBuyOrder(const std::string& ticker,
                               const std::string& side,
                               int count,
                               double priceCents,
                               const std::string& strategy,
                               bool isAuto,
                               bool requireAuto,
                               const std::string& seriesTicker,
                               OrderResult* result,
                               std::string* error) {
    auto fail = [&](const std::string& msg) {
        if (result) {
            result->ok = false;
            result->error = msg;
        }
        if (error) *error = msg;
        return false;
    };
    if (result) {
        result->ok = false;
        result->error.clear();
        result->orderId.clear();
        result->status.clear();
    }
    if (error) error->clear();
    if (!ctx_ || !ctx_->state || !ctx_->kalshi) return fail("Application services unavailable.");
    AppState& st = *ctx_->state;

    std::string series = seriesTicker.empty() ? seriesForTicker(ticker) : seriesTicker;
    std::lock_guard<std::mutex> actionLock(actionMutex_);

    if (requireAuto) {
        if (st.emergencyStopActive.load(std::memory_order_acquire)) return fail("Buy blocked: Emergency Stop is active.");
        if (!st.autoTradeEnabled.load(std::memory_order_acquire)) return fail("Buy blocked: Auto-Trade is OFF.");
    }
    if (!st.configured.load(std::memory_order_acquire) || !st.connected.load(std::memory_order_acquire) ||
        !ctx_->kalshi->isConnected()) {
        return fail("Buy blocked: Kalshi live API is not connected.");
    }
    if (ticker.empty() || (side != "yes" && side != "no")) return fail("Buy blocked: invalid market or side.");
    if (count <= 0) count = 1;
    priceCents = std::clamp(std::round(priceCents), 1.0, 99.0);

    std::string cashReason;
    if (!validateBuyCash(count, priceCents, series, &cashReason)) {
        st.addLog("WARN", cashReason);
        st.setNotice(cashReason, "WARN", 5500);
        return fail(cashReason);
    }

    OrderRequest req;
    req.ticker = ticker;
    req.side = side;
    req.action = "buy";
    req.type = "limit";
    req.strategy = strategy;
    req.clientOrderId = uuidV4();
    req.priceCents = priceCents;
    req.count = count;
    req.isAuto = isAuto;

    // Last-moment check after the UUID is fresh and immediately before POST.
    if (requireAuto && (!st.autoTradeEnabled.load(std::memory_order_acquire) ||
                        st.emergencyStopActive.load(std::memory_order_acquire))) {
        return fail("Buy cancelled: Auto-Trade or Emergency Stop changed before submission.");
    }

    OrderRecord rec;
    std::string apiErr;
    if (!ctx_->kalshi->createOrder(req, rec, &apiErr)) {
        st.addLog("ERROR", "Order POST failed: " + apiErr);
        st.setNotice("Order failed: " + apiErr, "ERROR", 6500);
        return fail(apiErr.empty() ? "Order POST failed." : apiErr);
    }
    if (result) {
        result->ok = true;
        result->orderId = rec.orderId;
        result->clientOrderId = req.clientOrderId;
        result->status = rec.status;
    }

    if (requireAuto && (!st.autoTradeEnabled.load(std::memory_order_acquire) ||
                        st.emergencyStopActive.load(std::memory_order_acquire))) {
        std::string cancelErr;
        ctx_->kalshi->cancelOrder(rec.orderId, &cancelErr);
        return fail("Order cancelled immediately: Auto-Trade was disabled or Emergency Stop fired during submission.");
    }

    if (isRestingStatus(rec.status)) {
        TrackedOrder t;
        t.orderId = rec.orderId;
        t.clientOrderId = req.clientOrderId;
        t.ticker = ticker;
        t.side = side;
        t.strategy = strategy;
        t.priceCents = priceCents;
        t.fairSide = (side == "yes") ? 0.5 : 0.5;
        t.count = count;
        t.placedMs = App::nowMs();
        t.timeoutMs = isAuto ? 7000 : 12000;
        t.isExit = false;
        std::lock_guard<std::mutex> lk(trackedMutex_);
        tracked_.push_back(std::move(t));
    }

    st.addLog("INFO", fmt2("%s BUY %s %d @ %.1fc placed on %s (strategy %s, client_order_id %s).",
                           isAuto ? "AUTO" : "MANUAL", side.c_str(), count, priceCents,
                           ticker.c_str(), strategy.c_str(), req.clientOrderId.c_str()));
    st.setNotice(fmt2("%s limit order placed: %s %s %d @ %.1fc.",
                      isAuto ? "Auto-Trade" : "Manual", side.c_str(), ticker.c_str(), count, priceCents),
                 "INFO", 4500);
    return true;
}

bool OrderGuard::placeSellOrder(const std::string& ticker,
                                const std::string& side,
                                int count,
                                double priceCents,
                                const std::string& strategy,
                                bool isAuto,
                                OrderResult* result) {
    auto fail = [&](const std::string& msg) {
        if (result) {
            result->ok = false;
            result->error = msg;
        }
        if (ctx_ && ctx_->state) {
            ctx_->state->addLog("WARN", msg);
            ctx_->state->setNotice(msg, "WARN", 5500);
        }
        return false;
    };
    if (result) {
        result->ok = false;
        result->error.clear();
        result->orderId.clear();
        result->status.clear();
    }
    if (!ctx_ || !ctx_->state || !ctx_->kalshi) return fail("Application services unavailable.");
    AppState& st = *ctx_->state;
    if (!st.configured.load(std::memory_order_acquire) || !st.connected.load(std::memory_order_acquire) ||
        !ctx_->kalshi->isConnected()) {
        return fail("Sell blocked: Kalshi live API is not connected.");
    }
    if (ticker.empty() || (side != "yes" && side != "no")) return fail("Sell blocked: invalid market or side.");
    count = std::max(1, count);
    priceCents = std::clamp(std::round(priceCents), 1.0, 99.0);

    std::lock_guard<std::mutex> actionLock(actionMutex_);
    OrderRequest req;
    req.ticker = ticker;
    req.side = side;
    req.action = "sell";
    req.type = "limit";
    req.strategy = strategy;
    req.clientOrderId = uuidV4();
    req.priceCents = priceCents;
    req.count = count;
    req.isAuto = isAuto;

    OrderRecord rec;
    std::string apiErr;
    if (!ctx_->kalshi->createOrder(req, rec, &apiErr)) {
        st.addLog("ERROR", "Sell POST failed: " + apiErr);
        st.setNotice("Sell failed: " + apiErr, "ERROR", 6500);
        if (result) { result->ok = false; result->error = apiErr; }
        return false;
    }
    if (result) {
        result->ok = true;
        result->orderId = rec.orderId;
        result->clientOrderId = req.clientOrderId;
        result->status = rec.status;
    }
    st.addLog("INFO", fmt2("%s SELL %s %d @ %.1fc on %s (%s). Sells are never blocked by the cash floor.",
                           isAuto ? "AUTO" : "MANUAL", side.c_str(), count, priceCents, ticker.c_str(), strategy.c_str()));
    st.setNotice(fmt2("%s exit order placed: SELL %s %s %d @ %.1fc.",
                      isAuto ? "Auto-Trade" : "Manual", side.c_str(), ticker.c_str(), count, priceCents),
                 "INFO", 4500);
    return true;
}

bool OrderGuard::placeManualLimit(const Signal& signal, int count, OrderResult* result) {
    auto fail = [&](const std::string& msg) {
        if (result) {
            result->ok = false;
            result->error = msg;
        }
        if (ctx_ && ctx_->state) {
            ctx_->state->addLog("WARN", msg);
            ctx_->state->setNotice(msg, "WARN", 5500);
        }
        return false;
    };
    if (result) {
        result->ok = false;
        result->error.clear();
        result->orderId.clear();
        result->status.clear();
    }
    if (!ctx_ || !ctx_->state || !ctx_->kalshi) return fail("Application services unavailable.");
    AppState& st = *ctx_->state;
    if (signal.action != SignalAction::BuyYes && signal.action != SignalAction::BuyNo) {
        return fail("Copy Limit unavailable: there is no active BUY signal to copy.");
    }
    if (signal.tsMs <= 0 || App::nowMs() - signal.tsMs > 6000) {
        return fail("Copy Limit blocked: the live signal is older than 6 seconds.");
    }
    if (!st.configured.load(std::memory_order_acquire) || !st.connected.load(std::memory_order_acquire) ||
        !ctx_->kalshi->isConnected()) {
        return fail("Copy Limit blocked: Kalshi live API is not connected.");
    }

    const std::string side = (signal.action == SignalAction::BuyYes) ? "yes" : "no";
    if (signal.ticker.empty()) return fail("Copy Limit blocked: signal has no ticker.");
    count = std::clamp(count, 1, 10000);

    OrderBook book;
    std::string bookErr;
    if (!ctx_->kalshi->getOrderbook(signal.ticker, 2500, book, true, &bookErr) || !book.valid) {
        return fail("Copy Limit blocked: fresh two-sided orderbook unavailable. " + bookErr);
    }
    const double spread = std::max(0.0, book.yesAsk - book.yesBid);
    if (spread > 3.0 + 1e-6) {
        return fail(fmt2("Copy Limit blocked: live spread %.1fc is wider than the 3c ceiling.", spread));
    }
    const double sideDepth = (side == "yes") ? book.yesAskSize : book.noAskSize;
    if (sideDepth < 10.0) {
        return fail(fmt2("Copy Limit blocked: top-of-book depth %.0f contracts is below 10.", sideDepth));
    }
    const double fair = (side == "yes") ? signal.fairYes : signal.fairNo;
    if (!(fair > 0.0) || fair >= 1.0) return fail("Copy Limit blocked: fair value is unavailable.");
    const double price = optimizeMakerPriceCents(side, book, fair, true);
    if (signal.strategy == StrategyKind::StrategyA && (price < 32.0 || price > 80.0)) {
        return fail(fmt2("Copy Limit blocked: optimized price %.0fc is outside Strategy A's 32c-80c band.", price));
    }

    std::string error;
    return placeBuyOrder(signal.ticker, side, count, price, strategyName(signal.strategy), false, false,
                         seriesForTicker(signal.ticker), result, &error);
}

bool OrderGuard::placeBailoutSell(const std::string& ticker, OrderResult* result) {
    if (result) { result->ok = false; result->error.clear(); result->orderId.clear(); result->status.clear(); }
    if (!ctx_ || !ctx_->state || !ctx_->kalshi || ticker.empty()) {
        if (result) result->error = "Bailout blocked: application services unavailable.";
        return false;
    }
    Position pos;
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(ctx_->state->dataMutex);
        for (const auto& p : ctx_->state->positions) {
            if (p.ticker == ticker && p.contracts > 1e-9) { pos = p; found = true; break; }
        }
    }
    if (!found) {
        if (result) result->error = "Bailout blocked: no open position on " + ticker + ".";
        if (ctx_->state) ctx_->state->setNotice("Bailout unavailable: no open position on this market.", "WARN", 4500);
        return false;
    }
    OrderBook book;
    std::string err;
    if (!ctx_->kalshi->getOrderbook(ticker, 2500, book, true, &err) || !book.valid) {
        if (result) result->error = "Bailout blocked: no fresh orderbook. " + err;
        return false;
    }
    const double bid = (pos.side == "yes") ? book.yesBid : book.noBid;
    if (!(bid > 0.0)) {
        if (result) result->error = "Bailout blocked: no executable bid for the position side.";
        return false;
    }
    const int count = std::max(1, static_cast<int>(std::floor(pos.contracts + 1e-6)));
    return placeSellOrder(ticker, pos.side, count, bid, "BAILOUT", false, result);
}

bool OrderGuard::placeProfitLockSell(const std::string& ticker, OrderResult* result) {
    if (result) { result->ok = false; result->error.clear(); result->orderId.clear(); result->status.clear(); }
    if (!ctx_ || !ctx_->state || !ctx_->kalshi || ticker.empty()) {
        if (result) result->error = "Profit-lock blocked: application services unavailable.";
        return false;
    }
    Position pos;
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(ctx_->state->dataMutex);
        for (const auto& p : ctx_->state->positions) {
            if (p.ticker == ticker && p.contracts > 1e-9) { pos = p; found = true; break; }
        }
    }
    if (!found) {
        if (result) result->error = "Profit-lock blocked: no open position on " + ticker + ".";
        if (ctx_->state) ctx_->state->setNotice("Profit-lock unavailable: no open position on this market.", "WARN", 4500);
        return false;
    }
    OrderBook book;
    std::string err;
    if (!ctx_->kalshi->getOrderbook(ticker, 2500, book, true, &err) || !book.valid) {
        if (result) result->error = "Profit-lock blocked: no fresh orderbook. " + err;
        return false;
    }
    const double bid = (pos.side == "yes") ? book.yesBid : book.noBid;
    if (!(bid > 0.0)) {
        if (result) result->error = "Profit-lock blocked: no executable bid for the position side.";
        return false;
    }
    const int count = std::max(1, static_cast<int>(std::floor(pos.contracts + 1e-6)));
    return placeSellOrder(ticker, pos.side, count, bid, "PROFIT-LOCK", false, result);
}

void OrderGuard::monitorRestingOrders(int64_t now) {
    if (!ctx_ || !ctx_->state || !ctx_->kalshi || !ctx_->kalshi->isConnected()) return;
    std::vector<TrackedOrder> snapshot;
    {
        std::lock_guard<std::mutex> lk(trackedMutex_);
        snapshot = tracked_;
    }
    if (snapshot.empty()) return;

    std::vector<std::string> removeIds;
    for (const auto& t : snapshot) {
        if (t.orderId.empty() || t.isExit) {
            removeIds.push_back(t.orderId);
            continue;
        }
        std::string reason;
        const int64_t age = now - t.placedMs;
        if (age > t.timeoutMs) {
            reason = fmt2("entry timeout after %.1fs", age / 1000.0);
        } else {
            OrderBook book;
            if (!ctx_->kalshi->getOrderbook(t.ticker, 3000, book, true, nullptr)) {
                reason = "stale quote";
            } else if (!book.valid) {
                reason = "one-sided book";
            } else {
                const double spread = std::max(0.0, book.yesAsk - book.yesBid);
                const double bid = (t.side == "yes") ? book.yesBid : book.noBid;
                const double depth = (t.side == "yes") ? book.yesBidSize : book.noBidSize;
                if (spread > 3.5 + 1e-6) reason = fmt2("spread widened to %.1fc", spread);
                else if (depth < 5.0) reason = fmt2("thin book (bid depth %.0f)", depth);
                else if (t.priceCents < 1.0 || t.priceCents > 99.0) reason = "price outside 1c-99c";
                else if (t.strategy == "A" && (t.priceCents < 32.0 || t.priceCents > 80.0)) reason = "price outside Strategy A 32c-80c band";
                else if (bid > t.priceCents + 6.0) reason = fmt2("price ran away (bid %.1fc vs %.1fc)", bid, t.priceCents);
            }
        }
        if (reason.empty()) continue;

        std::string err;
        const bool cancelled = ctx_->kalshi->cancelOrder(t.orderId, &err);
        removeIds.push_back(t.orderId);
        if (cancelled) {
            ctx_->state->addLog("INFO", fmt2("Auto-cancelled unfilled entry %s on %s: %s.",
                                             t.orderId.c_str(), t.ticker.c_str(), reason.c_str()));
        } else {
            ctx_->state->addLog("INFO", fmt2("Entry %s on %s no longer resting (%s); removed from tracker.",
                                             t.orderId.c_str(), t.ticker.c_str(), reason.c_str()));
        }
    }
    if (!removeIds.empty()) {
        std::lock_guard<std::mutex> lk(trackedMutex_);
        tracked_.erase(std::remove_if(tracked_.begin(), tracked_.end(), [&](const TrackedOrder& t) {
            return std::find(removeIds.begin(), removeIds.end(), t.orderId) != removeIds.end();
        }), tracked_.end());
    }
}

void OrderGuard::monitorOpenPositions(int64_t now) {
    if (!ctx_ || !ctx_->state || !ctx_->kalshi || !ctx_->quant) return;
    AppState& st = *ctx_->state;
    if (!st.autoTradeEnabled.load(std::memory_order_acquire) ||
        st.emergencyStopActive.load(std::memory_order_acquire)) return;
    if (!st.connected.load(std::memory_order_acquire) || !ctx_->kalshi->isConnected()) return;

    std::vector<Position> positions;
    {
        std::lock_guard<std::mutex> lk(st.dataMutex);
        positions = st.positions;
    }
    if (positions.empty()) return;

    for (const auto& pos : positions) {
        if (pos.contracts < 1e-9) continue;
        const std::string key = pos.ticker + "|" + pos.side;
        if (key == lastExitKey_ && now - lastExitMs_ < 6000) continue;

        Signal sig;
        if (!ctx_->quant->evaluateTicker(pos.ticker, sig, false)) continue;
        if (sig.action != SignalAction::BailoutSell && sig.action != SignalAction::ExitProfit) continue;

        OrderBook book;
        if (!ctx_->kalshi->getOrderbook(pos.ticker, 2500, book, true, nullptr) || !book.valid) continue;
        const double bid = (pos.side == "yes") ? book.yesBid : book.noBid;
        if (!(bid > 0.0)) continue;

        double reservedSell = 0.0;
        {
            std::lock_guard<std::mutex> lk(st.dataMutex);
            for (const auto& o : st.orders) {
                if (o.ticker == pos.ticker && o.side == pos.side && o.action == "sell" && isRestingStatus(o.status)) {
                    reservedSell += (o.remainingCount > 0.0) ? o.remainingCount : o.count;
                }
            }
        }
        const double available = pos.contracts - reservedSell;
        if (available < 1.0 - 1e-6) continue;
        const int count = std::max(1, static_cast<int>(std::floor(available + 1e-6)));

        OrderResult res;
        const bool isBailout = (sig.action == SignalAction::BailoutSell);
        const bool ok = placeSellOrder(pos.ticker, pos.side, count, bid,
                                       isBailout ? "AUTO-BAILOUT" : "AUTO-PROFIT-LOCK", true, &res);
        lastExitKey_ = key;
        lastExitMs_ = now;
        if (ok) {
            st.addLog("INFO", fmt2("Auto-Trade exit: %s %s %d @ %.1fc on %s.",
                                   isBailout ? "BAILOUT" : "PROFIT-LOCK", pos.side.c_str(), count, bid, pos.ticker.c_str()));
            st.setNotice(fmt2("%s SELL sent for %s (%d @ %.1fc).",
                              isBailout ? "Bailout" : "Profit-lock", pos.ticker.c_str(), count, bid),
                         isBailout ? "WARN" : "INFO", 5000);
        }
    }
}

void OrderGuard::maybeAutoTrade(int64_t now) {
    if (!ctx_ || !ctx_->state || !ctx_->kalshi || !ctx_->quant) return;
    AppState& st = *ctx_->state;
    if (!st.autoTradeEnabled.load(std::memory_order_acquire) ||
        st.emergencyStopActive.load(std::memory_order_acquire)) return;
    if (!st.connected.load(std::memory_order_acquire) || !ctx_->kalshi->isConnected()) return;
    if (now - lastAutoAttemptMs_ < 1200) return;
    lastAutoAttemptMs_ = now;

    std::vector<std::string> candidates;
    if (st.smartModeEnabled.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lk(st.dataMutex);
        const size_t take = std::min<size_t>(5, st.scanPicks.size());
        for (size_t i = 0; i < take; ++i) {
            if (!st.scanPicks[i].ticker.empty()) candidates.push_back(st.scanPicks[i].ticker);
        }
    } else {
        const std::string sel = st.getSelectedTicker();
        if (!sel.empty()) candidates.push_back(sel);
    }
    if (candidates.empty()) return;

    for (const auto& ticker : candidates) {
        if (!st.autoTradeEnabled.load(std::memory_order_acquire) ||
            st.emergencyStopActive.load(std::memory_order_acquire)) return;
        if (hasOpenPositionFor(ticker) || hasTrackedBuyFor(ticker)) continue;

        Signal sig;
        if (!ctx_->quant->evaluateTicker(ticker, sig, true)) continue;
        if (sig.action != SignalAction::BuyYes && sig.action != SignalAction::BuyNo) continue;
        if (sig.strategyMuted || sig.netEdgeCents <= 0.0) continue;
        if (sig.secondsRemaining <= 20.0) continue;

        const std::string side = (sig.action == SignalAction::BuyYes) ? "yes" : "no";
        const std::string strat = strategyName(sig.strategy);
        const std::string key = ticker + "|" + strat + "|" + side;
        if (key == lastAutoEntryKey_ && now - lastAutoEntryMs_ < 8000) continue;

        OrderBook book;
        if (!ctx_->kalshi->getOrderbook(ticker, 4000, book, false, nullptr) || !book.valid) continue;
        const double spread = std::max(0.0, book.yesAsk - book.yesBid);
        if (spread > 3.0 + 1e-6) continue;
        const double depth = (side == "yes") ? book.yesAskSize : book.noAskSize;
        if (depth < 10.0) continue;

        const double fair = (side == "yes") ? sig.fairYes : sig.fairNo;
        double price = optimizeMakerPriceCents(side, book, fair, true);
        if (sig.strategy == StrategyKind::StrategyA && (price < 32.0 || price > 80.0)) continue;
        if (price < 1.0 || price > 99.0) continue;

        OrderResult res;
        std::string err;
        const bool ok = placeBuyOrder(ticker, side, 1, price, strat, true, true,
                                      seriesForTicker(ticker), &res, &err);
        lastAutoEntryKey_ = key;
        lastAutoEntryMs_ = now;
        if (ok) {
            st.setNotice(fmt2("Auto-Trade BUY sent: %s %s 1 @ %.1fc.", side.c_str(), ticker.c_str(), price), "INFO", 5000);
            return; // one entry per cycle
        }
        // If the cash floor blocked this attempt, stop scanning this cycle.
        if (err.find("floor") != std::string::npos || err.find("exceeds tradeable") != std::string::npos) return;
    }
}

void OrderGuard::pollAccount(int64_t now) {
    if (!ctx_ || !ctx_->state || !ctx_->kalshi || !ctx_->kalshi->isConnected()) return;
    AppState& st = *ctx_->state;

    if (lastBalanceMs_ == 0 || now - lastBalanceMs_ >= 3000) {
        BalanceSnapshot b;
        std::string err;
        if (ctx_->kalshi->refreshBalance(b, &err)) lastBalanceMs_ = now;
        else lastBalanceMs_ = now - 1800; // retry sooner after a failure, still rate-limited by client
    }
    if (lastPositionsMs_ == 0 || now - lastPositionsMs_ >= 4000) {
        ctx_->kalshi->refreshPositions(nullptr);
        ctx_->kalshi->refreshOpenOrders(nullptr);
        lastPositionsMs_ = now;
        lastOpenOrdersMs_ = now;
    }
    if (lastFillsMs_ == 0 || now - lastFillsMs_ >= 6000) {
        ctx_->kalshi->refreshFills(nullptr);
        ctx_->kalshi->refreshSettlements(nullptr);
        lastFillsMs_ = now;
    }
    if (lastFeeTierMs_ == 0 || now - lastFeeTierMs_ >= 10LL * 60LL * 1000LL) {
        ctx_->kalshi->refreshFeeTiers(nullptr);
        lastFeeTierMs_ = now;
    }

    bool marketsEmpty = false;
    {
        std::lock_guard<std::mutex> lk(st.dataMutex);
        marketsEmpty = st.markets.empty();
    }
    const bool smart = st.smartModeEnabled.load(std::memory_order_acquire);
    if ((!smart || marketsEmpty) && (lastMarketsMs_ == 0 || now - lastMarketsMs_ >= 20000)) {
        ctx_->kalshi->refreshMarketsOpen(20, nullptr);
        lastMarketsMs_ = now;
    }
}

void OrderGuard::recordEquitySnapshot(int64_t now) {
    if (!ctx_ || !ctx_->state) return;
    AppState& st = *ctx_->state;
    EquityPoint ep;
    ep.tsMs = now;
    bool ok = false;
    {
        std::lock_guard<std::mutex> lk(st.dataMutex);
        if (!st.balance.valid) return;
        ep.cashUSD = st.balance.availableCashUSD;
        double posValue = 0.0;
        double realized = 0.0;
        double unrealized = 0.0;
        for (const auto& p : st.positions) {
            if (p.contracts <= 0.0) continue;
            realized += p.realizedPnlUSD;
            double markCents = 0.0;
            for (const auto& m : st.markets) {
                if (m.ticker != p.ticker) continue;
                if (p.side == "yes") markCents = m.hasQuote ? m.yesBid : m.lastPrice;
                else markCents = m.hasQuote ? m.noBid : (m.lastPrice > 0.0 ? 100.0 - m.lastPrice : 0.0);
                break;
            }
            if (markCents > 0.0) {
                const double mark = markCents / 100.0;
                posValue += mark * p.contracts;
                if (p.avgPriceUSD > 0.0) unrealized += (mark - p.avgPriceUSD) * p.contracts;
            } else {
                posValue += p.marketExposureUSD;
            }
        }
        ep.realizedPnlUSD = realized;
        ep.unrealizedPnlUSD = unrealized;
        ep.equityUSD = ep.cashUSD + posValue;
        st.equity.push_back(ep);
        if (st.equity.size() > 5000) st.equity.erase(st.equity.begin(), st.equity.begin() + 500);
        ok = true;
    }
    if (ok) {
        if (ctx_->db) ctx_->db->enqueueEquity(ep);
        st.bumpData();
    }
}

void OrderGuard::workerLoop() {
    while (running_.load(std::memory_order_acquire)) {
        const int64_t now = App::nowMs();
        if (emergencyRequested_.exchange(false, std::memory_order_acq_rel)) {
            executeEmergencyStop();
        }
        if (ctx_ && ctx_->state && ctx_->kalshi && ctx_->kalshi->isConnected()) {
            const bool wasConnected = ctx_->state->connected.load(std::memory_order_acquire);
            if (!wasConnected) {
                ctx_->state->connected.store(true, std::memory_order_release);
            }
            pollAccount(now);
            monitorRestingOrders(now);
            monitorOpenPositions(now);
            maybeAutoTrade(now);
            if (lastEquityMs_ == 0 || now - lastEquityMs_ >= 5000) {
                recordEquitySnapshot(now);
                lastEquityMs_ = now;
            }
        } else if (ctx_ && ctx_->state && !ctx_->state->connected.load(std::memory_order_acquire)) {
            // Keep Auto-Trade visually and operationally OFF while the live connection is gone.
            if (ctx_->state->autoTradeEnabled.load(std::memory_order_acquire)) {
                ctx_->state->autoTradeEnabled.store(false, std::memory_order_release);
                ctx_->state->addLog("WARN", "Auto-Trade forced OFF: Kalshi live connection lost.");
                ctx_->state->setNotice("Auto-Trade OFF: Kalshi live connection lost.", "WARN", 5000);
            }
        }

        for (int i = 0; i < 8 && running_.load(std::memory_order_acquire); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
    }
}

} // namespace XenosAI::Engine
