#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "app/AppState.hpp"

namespace XenosAI::Engine {

class SmartScanner {
public:
    explicit SmartScanner(App::AppContext* ctx);
    ~SmartScanner();

    SmartScanner(const SmartScanner&) = delete;
    SmartScanner& operator=(const SmartScanner&) = delete;

    void start();
    void stop();
    bool isRunning() const { return running_.load(std::memory_order_acquire); }

    bool scanNow();
    int64_t lastScanMs() const { return lastScanMs_.load(std::memory_order_acquire); }

private:
    void workerLoop();
    bool scanOnceLocked();

    App::AppContext* ctx_ = nullptr;
    std::atomic<bool> running_{false};
    std::thread thread_;
    std::mutex scanMutex_;
    std::atomic<int64_t> lastScanMs_{0};
    int64_t lastMarketRefreshMs_ = 0;
    std::vector<App::Candle> bars1m_;
};

} // namespace XenosAI::Engine
