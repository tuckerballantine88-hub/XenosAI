#pragma once

#include <array>
#include <atomic>
#include <deque>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <vector>

#include "app/AppState.hpp"

namespace XenosAI {

namespace Storage { class Database; }

namespace Engine {

class CandleAggregator {
public:
    CandleAggregator(App::AppState* state, Storage::Database* db);
    ~CandleAggregator();

    CandleAggregator(const CandleAggregator&) = delete;
    CandleAggregator& operator=(const CandleAggregator&) = delete;

    void seedHistory(const std::vector<App::Candle>& candles);
    void start();
    void stop();
    bool isRunning() const { return running_.load(std::memory_order_acquire); }
    bool backfillCompleted() const { return backfillDone_.load(std::memory_order_acquire); }

    void copyCandles(App::Timeframe tf, std::vector<App::Candle>& out, bool includeForming = true) const;
    void copyMicroBars(std::vector<App::Candle>& out) const;
    bool copyPriorDay(double& high, double& low) const;
    size_t historyCount1m() const;
    int64_t oldest1mSeconds() const;

private:
    void runLoop();
    void backfillHistory();
    void processTickLocked(const App::SpotTick& tick);
    void commitCurrent1mLocked();
    void aggregateFinalized1mLocked(const App::Candle& c);
    void rebuildAllLocked();
    void updatePriorDayLocked();
    void updateRollingAverageLocked(const App::SpotTick& tick);
    void markChartDirtyLocked(bool finalized);
    static size_t idx(App::Timeframe tf) { return static_cast<size_t>(tf); }

    App::AppState* state_ = nullptr;
    Storage::Database* db_ = nullptr;

    std::atomic<bool> running_{false};
    std::atomic<bool> backfillDone_{false};
    std::thread thread_;

    mutable std::shared_mutex dataMutex_;
    std::array<std::vector<App::Candle>, static_cast<size_t>(App::Timeframe::Count)> series_;
    std::vector<App::Candle> microBars_;

    App::Candle current1m_;
    bool hasCurrent1m_ = false;
    App::Candle currentMicro_;
    bool hasCurrentMicro_ = false;

    std::deque<App::SpotTick> rollingWindow_;
    int64_t lastDirtyMs_ = 0;
    bool hasPriorDay_ = false;
    double priorDayHigh_ = 0.0;
    double priorDayLow_ = 0.0;
};

} // namespace Engine
} // namespace XenosAI
