#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "app/AppState.hpp"

namespace XenosAI::Engine {

class OrderGuard {
public:
    explicit OrderGuard(App::AppContext* ctx);
    ~OrderGuard();

    OrderGuard(const OrderGuard&) = delete;
    OrderGuard& operator=(const OrderGuard&) = delete;

    void start();
    void stop();
    bool isRunning() const { return running_.load(std::memory_order_acquire); }

    // Auto-Trade is ALWAYS initialized OFF. Enabling re-checks live cash against the $5.00 floor.
    bool setAutoTrade(bool on, std::string* error = nullptr);
    bool autoTradeEnabled() const;

    // Non-blocking kill switch: flips Auto-Trade OFF immediately, worker cancels every resting order.
    void triggerEmergencyStop();

    bool placeManualLimit(const App::Signal& signal, int count, App::OrderResult* result = nullptr);
    bool placeBailoutSell(const std::string& ticker, App::OrderResult* result = nullptr);
    bool placeProfitLockSell(const std::string& ticker, App::OrderResult* result = nullptr);

    double protectedFloorUsd() const;
    double tradeableCashUsd() const;
    bool validateBuyCash(int count, double priceCents, const std::string& seriesTicker, std::string* reason) const;

    static std::string uuidV4();
    static int optimizeMakerPriceCents(const std::string& side,
                                       const App::OrderBook& book,
                                       double fairSideProbability,
                                       bool forEntry);

private:
    struct TrackedOrder {
        std::string orderId;
        std::string clientOrderId;
        std::string ticker;
        std::string side;
        std::string strategy;
        double priceCents = 0.0;
        double fairSide = 0.5;
        int count = 1;
        int64_t placedMs = 0;
        int64_t timeoutMs = 7000;
        bool isExit = false;
    };

    void workerLoop();
    void executeEmergencyStop();
    void monitorRestingOrders(int64_t now);
    void monitorOpenPositions(int64_t now);
    void maybeAutoTrade(int64_t now);
    void pollAccount(int64_t now);
    void recordEquitySnapshot(int64_t now);

    bool placeBuyOrder(const std::string& ticker,
                        const std::string& side,
                        int count,
                        double priceCents,
                        const std::string& strategy,
                        bool isAuto,
                        bool requireAuto,
                        const std::string& seriesTicker,
                        App::OrderResult* result,
                        std::string* error);
    bool placeSellOrder(const std::string& ticker,
                        const std::string& side,
                        int count,
                        double priceCents,
                        const std::string& strategy,
                        bool isAuto,
                        App::OrderResult* result);

    bool hasOpenPositionFor(const std::string& ticker) const;
    bool hasTrackedBuyFor(const std::string& ticker) const;
    std::string seriesForTicker(const std::string& ticker) const;

    App::AppContext* ctx_ = nullptr;
    std::atomic<bool> running_{false};
    std::atomic<bool> emergencyRequested_{false};
    std::thread thread_;

    std::mutex actionMutex_;   // serializes order POST/DELETE from UI + worker
    mutable std::mutex trackedMutex_;
    std::vector<TrackedOrder> tracked_;

    int64_t lastAutoEntryMs_ = 0;
    int64_t lastAutoAttemptMs_ = 0;
    std::string lastAutoEntryKey_;
    int64_t lastExitMs_ = 0;
    std::string lastExitKey_;

    int64_t lastBalanceMs_ = 0;
    int64_t lastPositionsMs_ = 0;
    int64_t lastFillsMs_ = 0;
    int64_t lastOpenOrdersMs_ = 0;
    int64_t lastMarketsMs_ = 0;
    int64_t lastEquityMs_ = 0;
    int64_t lastFeeTierMs_ = 0;
};

} // namespace Engine
} // namespace XenosAI
