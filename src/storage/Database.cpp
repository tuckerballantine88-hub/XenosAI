#include "storage/Database.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <shlobj.h>
#include <knownfolders.h>

#include <sqlite3.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <iterator>

namespace XenosAI::Storage {

using App::Candle;
using App::EquityPoint;
using App::Fill;
using App::TradeCallout;

namespace {

std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

} // namespace

Database::~Database() {
    close();
}

std::wstring Database::defaultDbPath() {
    PWSTR localAppData = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localAppData)) && localAppData) {
        dir = std::wstring(localAppData) + L"\\XenosAI";
        CoTaskMemFree(localAppData);
    } else {
        wchar_t buf[MAX_PATH * 2] = {};
        const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, static_cast<DWORD>(std::size(buf)));
        dir = (n > 0) ? (std::wstring(buf, buf + n) + L"\\XenosAI") : L".\\XenosAI";
    }
    return dir + L"\\xenosai.db";
}

bool Database::open(const std::wstring& path) {
    close();
    const std::filesystem::path p(path);
    std::error_code ec;
    if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);

    sqlite3* handle = nullptr;
    const std::string utf8Path = wideToUtf8(path);
    const int rc = sqlite3_open_v2(utf8Path.c_str(), &handle,
                                   SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr);
    if (rc != SQLITE_OK || !handle) {
        OutputDebugStringA(("[XenosAI][DB] open failed: " + std::string(handle ? sqlite3_errmsg(handle) : "unknown") + "\n").c_str());
        if (handle) sqlite3_close_v2(handle);
        return false;
    }
    db_ = handle;
    sqlite3_busy_timeout(db_, 5000);

    const bool ok = execLocked("PRAGMA journal_mode=WAL;") &&
                    execLocked("PRAGMA synchronous=NORMAL;") &&
                    execLocked("PRAGMA temp_store=MEMORY;") &&
                    execLocked("PRAGMA wal_autocheckpoint=1000;") &&
                    ensureSchemaLocked();
    if (!ok) {
        sqlite3_close_v2(db_);
        db_ = nullptr;
        return false;
    }

    running_.store(true, std::memory_order_release);
    writer_ = std::thread(&Database::writerLoop, this);
    return true;
}

void Database::close() {
    const bool wasRunning = running_.exchange(false, std::memory_order_acq_rel);
    qCv_.notify_all();
    if (writer_.joinable()) writer_.join();
    if (wasRunning || db_) {
        flush();
    }
    std::lock_guard<std::mutex> lk(dbMutex_);
    if (db_) {
        sqlite3_close_v2(db_);
        db_ = nullptr;
    }
}

bool Database::isOpen() const {
    std::lock_guard<std::mutex> lk(dbMutex_);
    return db_ != nullptr;
}

bool Database::execLocked(const char* sql) {
    if (!db_) return false;
    char* err = nullptr;
    const int rc = sqlite3_exec(db_, sql, nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        std::string msg = err ? err : sqlite3_errmsg(db_);
        if (err) sqlite3_free(err);
        OutputDebugStringA(("[XenosAI][DB] exec error: " + msg + "\n").c_str());
        return false;
    }
    return true;
}

bool Database::ensureSchemaLocked() {
    static const char* kSchema = R"SQL(
CREATE TABLE IF NOT EXISTS candles_1m (
    t INTEGER PRIMARY KEY,
    open REAL NOT NULL,
    high REAL NOT NULL,
    low REAL NOT NULL,
    close REAL NOT NULL,
    volume REAL NOT NULL,
    trades INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_candles_1m_t ON candles_1m(t);

CREATE TABLE IF NOT EXISTS callouts (
    id INTEGER PRIMARY KEY,
    ts_ms INTEGER NOT NULL,
    expiry_ms INTEGER,
    ticker TEXT NOT NULL,
    strategy TEXT,
    side TEXT,
    action TEXT,
    result TEXT,
    smart_mode INTEGER,
    price_usd REAL,
    fair_value_usd REAL,
    edge_cents REAL,
    pnl_usd REAL,
    contracts REAL
);
CREATE INDEX IF NOT EXISTS idx_callouts_ticker ON callouts(ticker);
CREATE INDEX IF NOT EXISTS idx_callouts_ts ON callouts(ts_ms);

CREATE TABLE IF NOT EXISTS fills (
    trade_id TEXT PRIMARY KEY,
    order_id TEXT,
    ticker TEXT,
    side TEXT,
    action TEXT,
    price_usd REAL,
    count REAL,
    fee_usd REAL,
    is_taker INTEGER,
    created_ms INTEGER,
    strategy TEXT
);
CREATE INDEX IF NOT EXISTS idx_fills_created ON fills(created_ms);

CREATE TABLE IF NOT EXISTS equity (
    ts_ms INTEGER PRIMARY KEY,
    equity_usd REAL,
    realized_pnl_usd REAL,
    unrealized_pnl_usd REAL,
    cash_usd REAL
);

CREATE TABLE IF NOT EXISTS meta (
    key TEXT PRIMARY KEY,
    value TEXT
);
)SQL";
    return execLocked(kSchema);
}

bool Database::loadCandles1m(std::vector<Candle>& out, int limit) {
    out.clear();
    std::lock_guard<std::mutex> lk(dbMutex_);
    if (!db_) return false;
    const char* sql = "SELECT t, open, high, low, close, volume, trades FROM ("
                      "SELECT t, open, high, low, close, volume, trades FROM candles_1m ORDER BY t DESC LIMIT ?"
                      ") ORDER BY t ASC;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_int(stmt, 1, limit > 0 ? limit : 10080);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        Candle c;
        c.t = sqlite3_column_int64(stmt, 0);
        c.o = sqlite3_column_double(stmt, 1);
        c.h = sqlite3_column_double(stmt, 2);
        c.l = sqlite3_column_double(stmt, 3);
        c.c = sqlite3_column_double(stmt, 4);
        c.v = sqlite3_column_double(stmt, 5);
        c.trades = sqlite3_column_int(stmt, 6);
        out.push_back(c);
    }
    sqlite3_finalize(stmt);
    return true;
}

bool Database::loadCallouts(std::vector<TradeCallout>& out, int limit) {
    out.clear();
    std::lock_guard<std::mutex> lk(dbMutex_);
    if (!db_) return false;
    const char* sql = "SELECT id, ts_ms, expiry_ms, ticker, strategy, side, action, result, smart_mode, "
                      "price_usd, fair_value_usd, edge_cents, pnl_usd, contracts FROM ("
                      "SELECT * FROM callouts ORDER BY ts_ms DESC LIMIT ?) ORDER BY ts_ms ASC;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_int(stmt, 1, limit > 0 ? limit : 2000);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        TradeCallout c;
        c.id = static_cast<uint64_t>(sqlite3_column_int64(stmt, 0));
        c.tsMs = sqlite3_column_int64(stmt, 1);
        c.expiryMs = sqlite3_column_int64(stmt, 2);
        if (const unsigned char* s = sqlite3_column_text(stmt, 3)) c.ticker = reinterpret_cast<const char*>(s);
        if (const unsigned char* s = sqlite3_column_text(stmt, 4)) c.strategy = reinterpret_cast<const char*>(s);
        if (const unsigned char* s = sqlite3_column_text(stmt, 5)) c.side = reinterpret_cast<const char*>(s);
        if (const unsigned char* s = sqlite3_column_text(stmt, 6)) c.action = reinterpret_cast<const char*>(s);
        if (const unsigned char* s = sqlite3_column_text(stmt, 7)) c.result = reinterpret_cast<const char*>(s);
        c.smartMode = sqlite3_column_int(stmt, 8) != 0;
        c.priceUSD = sqlite3_column_double(stmt, 9);
        c.fairValueUSD = sqlite3_column_double(stmt, 10);
        c.edgeCents = sqlite3_column_double(stmt, 11);
        c.pnlUSD = sqlite3_column_double(stmt, 12);
        c.contracts = sqlite3_column_double(stmt, 13);
        out.push_back(std::move(c));
    }
    sqlite3_finalize(stmt);
    return true;
}

bool Database::loadFills(std::vector<Fill>& out, int limit) {
    out.clear();
    std::lock_guard<std::mutex> lk(dbMutex_);
    if (!db_) return false;
    const char* sql = "SELECT trade_id, order_id, ticker, side, action, price_usd, count, fee_usd, is_taker, "
                      "created_ms, strategy FROM fills ORDER BY created_ms DESC LIMIT ?;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_int(stmt, 1, limit > 0 ? limit : 2000);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        Fill f;
        if (const unsigned char* s = sqlite3_column_text(stmt, 0)) f.tradeId = reinterpret_cast<const char*>(s);
        if (const unsigned char* s = sqlite3_column_text(stmt, 1)) f.orderId = reinterpret_cast<const char*>(s);
        if (const unsigned char* s = sqlite3_column_text(stmt, 2)) f.ticker = reinterpret_cast<const char*>(s);
        if (const unsigned char* s = sqlite3_column_text(stmt, 3)) f.side = reinterpret_cast<const char*>(s);
        if (const unsigned char* s = sqlite3_column_text(stmt, 4)) f.action = reinterpret_cast<const char*>(s);
        f.priceUSD = sqlite3_column_double(stmt, 5);
        f.count = sqlite3_column_double(stmt, 6);
        f.feeUSD = sqlite3_column_double(stmt, 7);
        f.isTaker = sqlite3_column_int(stmt, 8) != 0;
        f.createdMs = sqlite3_column_int64(stmt, 9);
        if (const unsigned char* s = sqlite3_column_text(stmt, 10)) f.strategy = reinterpret_cast<const char*>(s);
        out.push_back(std::move(f));
    }
    sqlite3_finalize(stmt);
    return true;
}

bool Database::loadEquity(std::vector<EquityPoint>& out, int limit) {
    out.clear();
    std::lock_guard<std::mutex> lk(dbMutex_);
    if (!db_) return false;
    const char* sql = "SELECT ts_ms, equity_usd, realized_pnl_usd, unrealized_pnl_usd, cash_usd FROM ("
                      "SELECT ts_ms, equity_usd, realized_pnl_usd, unrealized_pnl_usd, cash_usd FROM equity "
                      "ORDER BY ts_ms DESC LIMIT ?) ORDER BY ts_ms ASC;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_int(stmt, 1, limit > 0 ? limit : 5000);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        EquityPoint e;
        e.tsMs = sqlite3_column_int64(stmt, 0);
        e.equityUSD = sqlite3_column_double(stmt, 1);
        e.realizedPnlUSD = sqlite3_column_double(stmt, 2);
        e.unrealizedPnlUSD = sqlite3_column_double(stmt, 3);
        e.cashUSD = sqlite3_column_double(stmt, 4);
        out.push_back(e);
    }
    sqlite3_finalize(stmt);
    return true;
}

bool Database::writeBatchLocked(const Batch& b) {
    if (!db_) return false;
    if (b.empty()) return true;
    if (!execLocked("BEGIN IMMEDIATE;")) return false;

    auto fail = [&]() -> bool {
        execLocked("ROLLBACK;");
        return false;
    };

    if (!b.candles.empty()) {
        sqlite3_stmt* stmt = nullptr;
        const char* sql = "INSERT OR REPLACE INTO candles_1m(t, open, high, low, close, volume, trades) VALUES(?,?,?,?,?,?,?);";
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return fail();
        for (const auto& c : b.candles) {
            sqlite3_reset(stmt);
            sqlite3_clear_bindings(stmt);
            sqlite3_bind_int64(stmt, 1, c.t);
            sqlite3_bind_double(stmt, 2, c.o);
            sqlite3_bind_double(stmt, 3, c.h);
            sqlite3_bind_double(stmt, 4, c.l);
            sqlite3_bind_double(stmt, 5, c.c);
            sqlite3_bind_double(stmt, 6, c.v);
            sqlite3_bind_int(stmt, 7, c.trades);
            if (sqlite3_step(stmt) != SQLITE_DONE) { sqlite3_finalize(stmt); return fail(); }
        }
        sqlite3_finalize(stmt);
    }

    if (!b.callouts.empty()) {
        sqlite3_stmt* stmt = nullptr;
        const char* sql = "INSERT OR REPLACE INTO callouts(id, ts_ms, expiry_ms, ticker, strategy, side, action, result, "
                          "smart_mode, price_usd, fair_value_usd, edge_cents, pnl_usd, contracts) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?);";
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return fail();
        for (const auto& c : b.callouts) {
            sqlite3_reset(stmt);
            sqlite3_clear_bindings(stmt);
            sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(c.id));
            sqlite3_bind_int64(stmt, 2, c.tsMs);
            sqlite3_bind_int64(stmt, 3, c.expiryMs);
            sqlite3_bind_text(stmt, 4, c.ticker.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 5, c.strategy.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 6, c.side.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 7, c.action.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 8, c.result.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(stmt, 9, c.smartMode ? 1 : 0);
            sqlite3_bind_double(stmt, 10, c.priceUSD);
            sqlite3_bind_double(stmt, 11, c.fairValueUSD);
            sqlite3_bind_double(stmt, 12, c.edgeCents);
            sqlite3_bind_double(stmt, 13, c.pnlUSD);
            sqlite3_bind_double(stmt, 14, c.contracts);
            if (sqlite3_step(stmt) != SQLITE_DONE) { sqlite3_finalize(stmt); return fail(); }
        }
        sqlite3_finalize(stmt);
    }

    if (!b.fills.empty()) {
        sqlite3_stmt* stmt = nullptr;
        const char* sql = "INSERT OR REPLACE INTO fills(trade_id, order_id, ticker, side, action, price_usd, count, fee_usd, "
                          "is_taker, created_ms, strategy) VALUES(?,?,?,?,?,?,?,?,?,?,?);";
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return fail();
        for (const auto& f : b.fills) {
            sqlite3_reset(stmt);
            sqlite3_clear_bindings(stmt);
            sqlite3_bind_text(stmt, 1, f.tradeId.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, f.orderId.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 3, f.ticker.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 4, f.side.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 5, f.action.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_double(stmt, 6, f.priceUSD);
            sqlite3_bind_double(stmt, 7, f.count);
            sqlite3_bind_double(stmt, 8, f.feeUSD);
            sqlite3_bind_int(stmt, 9, f.isTaker ? 1 : 0);
            sqlite3_bind_int64(stmt, 10, f.createdMs);
            sqlite3_bind_text(stmt, 11, f.strategy.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(stmt) != SQLITE_DONE) { sqlite3_finalize(stmt); return fail(); }
        }
        sqlite3_finalize(stmt);
    }

    if (!b.equity.empty()) {
        sqlite3_stmt* stmt = nullptr;
        const char* sql = "INSERT OR REPLACE INTO equity(ts_ms, equity_usd, realized_pnl_usd, unrealized_pnl_usd, cash_usd) "
                          "VALUES(?,?,?,?,?);";
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return fail();
        for (const auto& e : b.equity) {
            sqlite3_reset(stmt);
            sqlite3_clear_bindings(stmt);
            sqlite3_bind_int64(stmt, 1, e.tsMs);
            sqlite3_bind_double(stmt, 2, e.equityUSD);
            sqlite3_bind_double(stmt, 3, e.realizedPnlUSD);
            sqlite3_bind_double(stmt, 4, e.unrealizedPnlUSD);
            sqlite3_bind_double(stmt, 5, e.cashUSD);
            if (sqlite3_step(stmt) != SQLITE_DONE) { sqlite3_finalize(stmt); return fail(); }
        }
        sqlite3_finalize(stmt);
    }

    if (!execLocked("COMMIT;")) {
        execLocked("ROLLBACK;");
        return false;
    }
    return true;
}

bool Database::saveCandlesBulk(const std::vector<Candle>& candles) {
    if (candles.empty()) return true;
    Batch b;
    b.candles = candles;
    std::lock_guard<std::mutex> lk(dbMutex_);
    return writeBatchLocked(b);
}

void Database::enqueueCandle(const Candle& c) {
    {
        std::lock_guard<std::mutex> lk(qMutex_);
        candleQ_.push_back(c);
        if (candleQ_.size() > 20000) candleQ_.pop_front();
    }
    qCv_.notify_one();
}

void Database::enqueueCallout(const TradeCallout& c) {
    {
        std::lock_guard<std::mutex> lk(qMutex_);
        calloutQ_.push_back(c);
        if (calloutQ_.size() > 5000) calloutQ_.pop_front();
    }
    qCv_.notify_one();
}

void Database::enqueueFill(const Fill& f) {
    {
        std::lock_guard<std::mutex> lk(qMutex_);
        fillQ_.push_back(f);
        if (fillQ_.size() > 5000) fillQ_.pop_front();
    }
    qCv_.notify_one();
}

void Database::enqueueEquity(const EquityPoint& e) {
    {
        std::lock_guard<std::mutex> lk(qMutex_);
        equityQ_.push_back(e);
        if (equityQ_.size() > 5000) equityQ_.pop_front();
    }
    qCv_.notify_one();
}

Database::Batch Database::takeQueues() {
    Batch b;
    std::lock_guard<std::mutex> lk(qMutex_);
    b.candles.assign(candleQ_.begin(), candleQ_.end());
    candleQ_.clear();
    b.callouts.assign(calloutQ_.begin(), calloutQ_.end());
    calloutQ_.clear();
    b.fills.assign(fillQ_.begin(), fillQ_.end());
    fillQ_.clear();
    b.equity.assign(equityQ_.begin(), equityQ_.end());
    equityQ_.clear();
    return b;
}

bool Database::queuesEmpty() {
    std::lock_guard<std::mutex> lk(qMutex_);
    return candleQ_.empty() && calloutQ_.empty() && fillQ_.empty() && equityQ_.empty();
}

bool Database::flush() {
    Batch b = takeQueues();
    if (b.empty()) return true;
    std::lock_guard<std::mutex> lk(dbMutex_);
    return writeBatchLocked(b);
}

void Database::writerLoop() {
    while (running_.load(std::memory_order_acquire)) {
        {
            std::unique_lock<std::mutex> lk(qMutex_);
            if (candleQ_.empty() && calloutQ_.empty() && fillQ_.empty() && equityQ_.empty()) {
                qCv_.wait_for(lk, std::chrono::milliseconds(250), [&] {
                    return !running_.load(std::memory_order_acquire) ||
                           !candleQ_.empty() || !calloutQ_.empty() || !fillQ_.empty() || !equityQ_.empty();
                });
            }
        }
        if (queuesEmpty()) {
            if (!running_.load(std::memory_order_acquire)) break;
            continue;
        }
        Batch b = takeQueues();
        {
            std::lock_guard<std::mutex> lk(dbMutex_);
            writeBatchLocked(b);
        }
    }
    // Final drain after stop.
    Batch rest = takeQueues();
    if (!rest.empty()) {
        std::lock_guard<std::mutex> lk(dbMutex_);
        writeBatchLocked(rest);
    }
}

} // namespace XenosAI::Storage
