#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "app/AppState.hpp"

struct sqlite3;

namespace XenosAI::Storage {

class Database {
public:
    Database() = default;
    ~Database();

    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;

    bool open(const std::wstring& path);
    void close();
    bool isOpen() const;

    bool loadCandles1m(std::vector<App::Candle>& out, int limit = 10080);
    bool loadCallouts(std::vector<App::TradeCallout>& out, int limit = 2000);
    bool loadFills(std::vector<App::Fill>& out, int limit = 2000);
    bool loadEquity(std::vector<App::EquityPoint>& out, int limit = 5000);
    bool saveCandlesBulk(const std::vector<App::Candle>& candles);

    void enqueueCandle(const App::Candle& c);
    void enqueueCallout(const App::TradeCallout& c);
    void enqueueFill(const App::Fill& f);
    void enqueueEquity(const App::EquityPoint& e);

    bool flush();

    static std::wstring defaultDbPath();

private:
    struct Batch {
        std::vector<App::Candle> candles;
        std::vector<App::TradeCallout> callouts;
        std::vector<App::Fill> fills;
        std::vector<App::EquityPoint> equity;
        bool empty() const { return candles.empty() && callouts.empty() && fills.empty() && equity.empty(); }
    };

    bool execLocked(const char* sql);
    bool ensureSchemaLocked();
    bool writeBatchLocked(const Batch& b);
    Batch takeQueues();
    bool queuesEmpty() const;
    void writerLoop();

    sqlite3* db_ = nullptr;
    mutable std::mutex dbMutex_;

    std::atomic<bool> running_{false};
    std::thread writer_;
    std::mutex qMutex_;
    std::condition_variable qCv_;
    std::deque<App::Candle> candleQ_;
    std::deque<App::TradeCallout> calloutQ_;
    std::deque<App::Fill> fillQ_;
    std::deque<App::EquityPoint> equityQ_;
};

} // namespace XenosAI::Storage
