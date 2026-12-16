#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

#include "app/AppState.hpp"

namespace XenosAI::Net {

class CryptoWsClient {
public:
    explicit CryptoWsClient(App::AppState* state);
    ~CryptoWsClient();

    CryptoWsClient(const CryptoWsClient&) = delete;
    CryptoWsClient& operator=(const CryptoWsClient&) = delete;

    void start();
    void stop();
    bool isRunning() const { return running_.load(std::memory_order_acquire); }

    App::WsStatus status(int idx) const;

    static const char* feedName(int idx);
    static const char* feedUrl(int idx);

private:
    void workerLoop(int idx);
    void handleMessage(int idx, const std::string& payload, int64_t recvMs);
    void publishStatus(int idx);
    static std::string subscriptionMessage(int idx);

    App::AppState* state_ = nullptr;
    std::atomic<bool> running_{false};
    std::array<std::thread, App::kFeedCount> threads_;

    std::array<std::atomic<uint64_t>, App::kFeedCount> messageCount_{};
    std::array<std::atomic<int64_t>, App::kFeedCount> lastMessageMs_{};
    std::array<std::atomic<int64_t>, App::kFeedCount> lastTradeMs_{};
    std::array<std::atomic<int64_t>, App::kFeedCount> nextRetryMs_{};
    std::array<std::atomic<double>, App::kFeedCount> latencyMs_{};
    std::array<std::atomic<int>, App::kFeedCount> failures_{};
    std::array<std::atomic<bool>, App::kFeedCount> connected_{};
    std::array<std::atomic<bool>, App::kFeedCount> reconnecting_{};

    mutable std::mutex statusMutex_;
    std::array<std::string, App::kFeedCount> lastError_;

    std::mutex waitMutex_;
    std::condition_variable waitCv_;
};

} // namespace XenosAI::Net
