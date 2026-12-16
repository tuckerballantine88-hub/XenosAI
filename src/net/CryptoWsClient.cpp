#include "net/CryptoWsClient.hpp"

#include <ixwebsocket/IXWebSocket.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <random>
#include <string>
#include <thread>

namespace XenosAI::Net {

using App::AppState;

namespace {

std::string jStr(const nlohmann::json& j, const char* key) {
    if (!j.is_object()) return {};
    auto it = j.find(key);
    if (it == j.end() || it->is_null()) return {};
    if (it->is_string()) return it->get<std::string>();
    if (it->is_number()) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.10g", it->get<double>());
        return buf;
    }
    return {};
}

double jNum(const nlohmann::json& j, const char* key) {
    if (!j.is_object()) return 0.0;
    auto it = j.find(key);
    if (it == j.end() || it->is_null()) return 0.0;
    if (it->is_number()) return it->get<double>();
    if (it->is_string()) {
        const std::string s = it->get<std::string>();
        char* end = nullptr;
        const double v = std::strtod(s.c_str(), &end);
        return end == s.c_str() ? 0.0 : v;
    }
    return 0.0;
}

int64_t parseIso8601Ms(const std::string& s) {
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, sec = 0;
    if (std::sscanf(s.c_str(), "%4d-%2d-%2dT%2d:%2d:%2d", &y, &mo, &d, &h, &mi, &sec) != 6) return 0;
    int millis = 0;
    const size_t dot = s.find('.');
    if (dot != std::string::npos) {
        int digits = 0;
        for (size_t i = dot + 1; i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])) && digits < 3; ++i, ++digits) {
            millis = millis * 10 + (s[i] - '0');
        }
        while (digits > 0 && digits < 3) { millis *= 10; ++digits; }
    }
    std::tm tm{};
    tm.tm_year = y - 1900;
    tm.tm_mon = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min = mi;
    tm.tm_sec = sec;
    const __time64_t t = _mkgmtime(&tm);
    if (t == -1) return 0;
    return static_cast<int64_t>(t) * 1000 + millis;
}

int jitterMs(int maxInclusive) {
    thread_local std::mt19937 rng(static_cast<unsigned int>(
        std::chrono::high_resolution_clock::now().time_since_epoch().count() ^
        static_cast<unsigned int>(GetCurrentThreadId())));
    std::uniform_int_distribution<int> dist(0, std::max(0, maxInclusive));
    return dist(rng);
}

} // namespace

const char* CryptoWsClient::feedName(int idx) {
    switch (idx) {
        case 0: return "Coinbase";
        case 1: return "Kraken";
        case 2: return "Bitstamp";
        default: return "Feed";
    }
}

const char* CryptoWsClient::feedUrl(int idx) {
    switch (idx) {
        case 0: return "wss://ws-feed.exchange.coinbase.com";
        case 1: return "wss://ws.kraken.com/v2";
        case 2: return "wss://ws.bitstamp.net";
        default: return "";
    }
}

std::string CryptoWsClient::subscriptionMessage(int idx) {
    switch (idx) {
        case 0:
            return R"({"type":"subscribe","product_ids":["BTC-USD"],"channels":["matches"]})";
        case 1:
            return R"({"method":"subscribe","params":{"channel":"trade","symbol":["BTC/USD"]}})";
        case 2:
            return R"({"event":"bts:subscribe","data":{"channel":"live_trades_btcusd"}})";
        default:
            return "{}";
    }
}

CryptoWsClient::CryptoWsClient(AppState* state) : state_(state) {
    for (int i = 0; i < App::kFeedCount; ++i) {
        messageCount_[i].store(0);
        lastMessageMs_[i].store(0);
        lastTradeMs_[i].store(0);
        nextRetryMs_[i].store(0);
        latencyMs_[i].store(0.0);
        failures_[i].store(0);
        connected_[i].store(false);
        reconnecting_[i].store(false);
        lastError_[i].clear();
    }
}

CryptoWsClient::~CryptoWsClient() {
    stop();
}

void CryptoWsClient::start() {
    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) return;
    for (int i = 0; i < App::kFeedCount; ++i) {
        threads_[static_cast<size_t>(i)] = std::thread(&CryptoWsClient::workerLoop, this, i);
    }
    if (state_) state_->addLog("INFO", "Starting public spot WebSocket feeds (Coinbase, Kraken, Bitstamp).");
}

void CryptoWsClient::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        for (auto& t : threads_) {
            if (t.joinable()) t.join();
        }
        return;
    }
    waitCv_.notify_all();
    for (auto& t : threads_) {
        if (t.joinable()) t.join();
    }
}

App::WsStatus CryptoWsClient::status(int idx) const {
    App::WsStatus s;
    if (idx < 0 || idx >= App::kFeedCount) return s;
    s.name = feedName(idx);
    s.url = feedUrl(idx);
    s.connected = connected_[static_cast<size_t>(idx)].load(std::memory_order_acquire);
    s.reconnecting = reconnecting_[static_cast<size_t>(idx)].load(std::memory_order_acquire);
    s.lastMessageMs = lastMessageMs_[static_cast<size_t>(idx)].load(std::memory_order_acquire);
    s.lastTradeMs = lastTradeMs_[static_cast<size_t>(idx)].load(std::memory_order_acquire);
    s.nextRetryMs = nextRetryMs_[static_cast<size_t>(idx)].load(std::memory_order_acquire);
    s.latencyMs = latencyMs_[static_cast<size_t>(idx)].load(std::memory_order_acquire);
    s.messageCount = messageCount_[static_cast<size_t>(idx)].load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(statusMutex_);
        s.lastError = lastError_[static_cast<size_t>(idx)];
    }
    return s;
}

void CryptoWsClient::publishStatus(int idx) {
    if (!state_ || idx < 0 || idx >= App::kFeedCount) return;
    const App::WsStatus s = status(idx);
    state_->setWsStatus(idx, s);
}

void CryptoWsClient::handleMessage(int idx, const std::string& payload, int64_t recvMs) {
    const auto j = nlohmann::json::parse(payload, nullptr, false);
    if (j.is_discarded() || !j.is_object()) return;

    auto processTrade = [&](double price, double qty, int64_t exchangeMs) {
        if (!(price > 0.0) || !std::isfinite(price)) return;
        if (!(qty > 0.0) || !std::isfinite(qty)) qty = 1.0;
        const int64_t ex = (exchangeMs > 0) ? exchangeMs : recvMs;
        const double lat = std::clamp(static_cast<double>(recvMs - ex), 0.0, 60000.0);
        latencyMs_[static_cast<size_t>(idx)].store(lat, std::memory_order_release);
        lastTradeMs_[static_cast<size_t>(idx)].store(recvMs, std::memory_order_release);
        if (state_) {
            state_->latencyMs.store(lat, std::memory_order_release);
            state_->publishSpot(price, qty, ex, recvMs, idx);
        }
    };

    if (idx == 0) {
        // Coinbase matches channel
        const std::string type = jStr(j, "type");
        if (type != "match" && type != "last_match") return;
        const std::string product = jStr(j, "product_id");
        if (!product.empty() && product != "BTC-USD") return;
        const double price = jNum(j, "price");
        const double size = jNum(j, "size");
        int64_t exMs = 0;
        const std::string t = jStr(j, "time");
        if (!t.empty()) exMs = parseIso8601Ms(t);
        processTrade(price, size, exMs);
    } else if (idx == 1) {
        // Kraken WebSocket v2 trade channel
        const std::string channel = jStr(j, "channel");
        if (channel != "trade") return;
        auto it = j.find("data");
        if (it == j.end() || !it->is_array()) return;
        for (const auto& item : *it) {
            if (!item.is_object()) continue;
            const std::string symbol = jStr(item, "symbol");
            if (!symbol.empty() && symbol != "BTC/USD" && symbol != "XBT/USD") continue;
            const double price = jNum(item, "price");
            const double qty = jNum(item, "qty");
            int64_t exMs = 0;
            const std::string ts = jStr(item, "timestamp");
            if (!ts.empty()) exMs = parseIso8601Ms(ts);
            processTrade(price, qty, exMs);
        }
    } else if (idx == 2) {
        // Bitstamp live_trades_btcusd
        const std::string event = jStr(j, "event");
        if (event != "trade") return;
        auto it = j.find("data");
        if (it == j.end() || !it->is_object()) return;
        const auto& d = *it;
        const double price = jNum(d, "price");
        const double amount = jNum(d, "amount");
        int64_t exMs = 0;
        const std::string micro = jStr(d, "microtimestamp");
        if (!micro.empty()) {
            try { exMs = std::stoll(micro) / 1000; } catch (...) { exMs = 0; }
        }
        processTrade(price, amount, exMs);
    }
}

void CryptoWsClient::workerLoop(int idx) {
    const size_t si = static_cast<size_t>(idx);
    while (running_.load(std::memory_order_acquire)) {
        std::atomic<bool> closed{false};
        ix::WebSocket ws;
        ws.setUrl(feedUrl(idx));
        ws.setPingInterval(15);
        ws.setOnMessageCallback([this, idx, si, &ws, &closed](const ix::WebSocketMessagePtr& msg) {
            if (!msg) return;
            if (msg->type == ix::WebSocketMessageType::Open) {
                connected_[si].store(true, std::memory_order_release);
                reconnecting_[si].store(false, std::memory_order_release);
                failures_[si].store(0, std::memory_order_release);
                nextRetryMs_[si].store(0, std::memory_order_release);
                {
                    std::lock_guard<std::mutex> lk(statusMutex_);
                    lastError_[si].clear();
                }
                const std::string sub = subscriptionMessage(idx);
                ws.send(sub);
                publishStatus(idx);
            } else if (msg->type == ix::WebSocketMessageType::Message) {
                const int64_t recv = App::nowMs();
                lastMessageMs_[si].store(recv, std::memory_order_release);
                messageCount_[si].fetch_add(1, std::memory_order_relaxed);
                handleMessage(idx, msg->str, recv);
                publishStatus(idx);
            } else if (msg->type == ix::WebSocketMessageType::Close) {
                connected_[si].store(false, std::memory_order_release);
                closed.store(true, std::memory_order_release);
                waitCv_.notify_all();
                publishStatus(idx);
            } else if (msg->type == ix::WebSocketMessageType::Error) {
                connected_[si].store(false, std::memory_order_release);
                {
                    std::lock_guard<std::mutex> lk(statusMutex_);
                    const std::string reason = msg->errorInfo.reason.empty() ? std::string("WebSocket error") : msg->errorInfo.reason;
                    lastError_[si] = reason;
                }
                closed.store(true, std::memory_order_release);
                waitCv_.notify_all();
                publishStatus(idx);
            }
        });

        ws.start();

        {
            std::unique_lock<std::mutex> lk(waitMutex_);
            // IXWebSocket ping/pong handles dead sockets; stop() and Close/Error wake this wait.
            waitCv_.wait(lk, [&] {
                return !running_.load(std::memory_order_acquire) || closed.load(std::memory_order_acquire);
            });
        }
        connected_[si].store(false, std::memory_order_release);
        ws.stop();
        publishStatus(idx);
        if (!running_.load(std::memory_order_acquire)) break;

        const int fails = failures_[si].fetch_add(1, std::memory_order_acq_rel) + 1;
        const int backoff = std::min(30000, 500 * (1 << std::min(fails, 6)));
        const int delay = backoff + jitterMs(300);
        nextRetryMs_[si].store(App::nowMs() + delay, std::memory_order_release);
        reconnecting_[si].store(true, std::memory_order_release);
        publishStatus(idx);

        std::unique_lock<std::mutex> lk(waitMutex_);
        waitCv_.wait_for(lk, std::chrono::milliseconds(delay), [&] {
            return !running_.load(std::memory_order_acquire);
        });
    }
    connected_[si].store(false, std::memory_order_release);
    reconnecting_[si].store(false, std::memory_order_release);
    publishStatus(idx);
}

} // namespace XenosAI::Net
