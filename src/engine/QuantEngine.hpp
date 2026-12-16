#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "app/AppState.hpp"
#include "engine/ChartAnalytics.hpp"

namespace XenosAI::Engine {

class QuantEngine {
public:
    struct AnalogResult {
        bool valid = false;
        double upProb = 0.5;
        double expectedMovePct = 0.0;
        double avgDistance = 0.0;
        int samples = 0;
    };

    explicit QuantEngine(App::AppContext* ctx);
    ~QuantEngine();

    QuantEngine(const QuantEngine&) = delete;
    QuantEngine& operator=(const QuantEngine&) = delete;

    void start();
    void stop();
    bool isRunning() const { return running_.load(std::memory_order_acquire); }

    // Evaluates a live market. When logCallout is true, actionable BUY signals are recorded once.
    bool evaluateTicker(const std::string& ticker, App::Signal& out, bool logCallout);
    bool evaluateSelected(App::Signal& out, bool logCallout);
    App::WalkForwardReport walkForwardCopy() const;
    AnalogResult analogCopy() const;

    void refreshAnalyticsNow();
    void runWalkForwardNow();

    static double normCdf(double x);
    static double digitalFairValueYes(double spot, double strike, double secondsToExpiry, double sigmaAnnual);

private:
    void workerLoop();
    void refreshAnalytics();
    void refreshAnalog();
    void runWalkForward();
    bool findMarket(const std::string& ticker, App::MarketQuote& out) const;
    bool buildSignal(const App::MarketQuote& m,
                     const App::OrderBook& book,
                     const std::vector<App::Position>& positions,
                     const App::FeeCache& fees,
                     const AnalogResult& analog,
                     const App::WalkForwardReport& wf,
                     App::Signal& out) const;
    void publishSignal(const App::Signal& s, bool updateStateSignal);
    void publishNoSelectionSignal();
    void logCalloutForSignal(const App::Signal& s);
    static size_t idx(App::Timeframe tf) { return static_cast<size_t>(tf); }

    App::AppContext* ctx_ = nullptr;
    std::atomic<bool> running_{false};
    std::thread thread_;

    mutable std::mutex analyticsMutex_;
    std::array<std::vector<App::Candle>, static_cast<size_t>(App::Timeframe::Count)> bars_;
    std::array<ChartAnalyticsSnapshot, static_cast<size_t>(App::Timeframe::Count)> snaps_;
    uint64_t lastRevisionSeen_ = 0;
    int64_t lastAnalyticsMs_ = 0;

    mutable std::mutex analogMutex_;
    AnalogResult analog_;
    int64_t lastAnalogMs_ = 0;

    mutable std::mutex wfMutex_;
    App::WalkForwardReport wf_;
    std::atomic<bool> mutedA_{false};
    std::atomic<bool> mutedB_{false};
    int64_t lastWfMs_ = 0;

    std::mutex calloutMutex_;
    std::unordered_map<std::string, int64_t> lastCalloutMs_;
};

} // namespace XenosAI::Engine
