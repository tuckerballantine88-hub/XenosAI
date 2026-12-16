#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

#include <nlohmann/json.hpp>

#include "app/AppState.hpp"
#include "security/KalshiSigner.hpp"

namespace XenosAI {

namespace Storage { class Database; }

namespace Net {

class KalshiClient {
public:
    KalshiClient(App::AppState* state, Storage::Database* db);
    ~KalshiClient();

    KalshiClient(const KalshiClient&) = delete;
    KalshiClient& operator=(const KalshiClient&) = delete;

    bool configure(const std::string& apiKeyId,
                   const std::string& privateKeyPem,
                   const std::string& baseUrl,
                   std::string* error = nullptr);
    void shutdown();

    bool isConfigured() const { return configured_.load(std::memory_order_acquire); }
    bool isConnected() const { return connected_.load(std::memory_order_acquire); }
    std::string currentBaseUrl() const;

    bool testConnection(App::BalanceSnapshot& outBalance, std::string* error = nullptr);

    bool refreshBalance(App::BalanceSnapshot& out, std::string* error = nullptr);
    bool refreshFeeTiers(std::string* error = nullptr);
    bool refreshSeriesFee(const std::string& seriesTicker, std::string* error = nullptr);
    bool refreshPositions(std::string* error = nullptr);
    bool refreshFills(std::string* error = nullptr);
    bool refreshSettlements(std::string* error = nullptr);
    bool refreshOpenOrders(std::string* error = nullptr);
    bool refreshMarketsOpen(int maxPages = 20, std::string* error = nullptr);

    bool fetchOrderbook(const std::string& ticker, App::OrderBook& out, std::string* error = nullptr);
    bool getCachedOrderbook(const std::string& ticker, int64_t maxAgeMs, App::OrderBook& out) const;
    bool getOrderbook(const std::string& ticker,
                      int64_t maxAgeMs,
                      App::OrderBook& out,
                      bool allowFetch,
                      std::string* error = nullptr);

    bool createOrder(const App::OrderRequest& req, App::OrderRecord& out, std::string* error = nullptr);
    bool cancelOrder(const std::string& orderId, std::string* error = nullptr);

    void invalidateOrderbookCache();

private:
    struct Endpoint {
        std::string host;
        std::wstring hostW;
        uint16_t port = 443;
        std::string prefix;       // e.g. /trade-api/v2
        std::wstring key;
    };

    struct CachedBook {
        App::OrderBook book;
        int64_t fetchedAtMs = 0;
    };

    bool parseEndpoint(const std::string& url, Endpoint& out) const;
    void* getConnection(const Endpoint& ep, std::string* error);
    void dropConnection(const Endpoint& ep);
    bool rawHttp(const Endpoint& ep,
                 const std::string& method,
                 const std::string& pathAndQuery,
                 const std::string& body,
                 const std::string& extraHeaders,
                 DWORD& statusCode,
                 std::string& responseBody,
                 std::string* error);

    bool requestJson(const std::string& method,
                     const std::string& endpoint,
                     const std::string& query,
                     const std::string& body,
                     nlohmann::json& out,
                     std::string* error);

    bool parseMarket(const nlohmann::json& j, App::MarketQuote& out) const;
    bool parseOrder(const nlohmann::json& j, App::OrderRecord& out) const;
    static nlohmann::json buildOrderJson(const App::OrderRequest& req);

    App::AppState* state_ = nullptr;
    Storage::Database* db_ = nullptr;

    Security::KalshiSigner signer_;
    std::atomic<bool> configured_{false};
    std::atomic<bool> connected_{false};

    mutable std::mutex configMutex_;
    Endpoint primary_;
    Endpoint fallback_;
    std::string baseUrl_;

    std::mutex connMutex_;
    void* session_ = nullptr;
    std::unordered_map<std::wstring, void*> connections_;

    mutable std::mutex bookMutex_;
    std::mutex bookFetchMutex_;
    std::unordered_map<std::string, CachedBook> bookCache_;

    // Token bucket and 429 backoff live in the .cpp implementation.
    struct RateState;
    RateState* rate_ = nullptr;
};

} // namespace Net
} // namespace XenosAI
