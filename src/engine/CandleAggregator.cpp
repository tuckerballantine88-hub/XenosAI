#include "engine/CandleAggregator.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>

#include <nlohmann/json.hpp>

#include "storage/Database.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <map>
#include <string>
#include <thread>

namespace XenosAI::Engine {

using App::AppState;
using App::Candle;
using App::SpotTick;
using App::Timeframe;

namespace {

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

bool jsonNumber(const nlohmann::json& v, double& out) {
    if (v.is_number()) { out = v.get<double>(); return std::isfinite(out); }
    if (v.is_string()) {
        const std::string s = v.get<std::string>();
        if (s.empty()) return false;
        char* end = nullptr;
        const double d = std::strtod(s.c_str(), &end);
        if (end == s.c_str()) return false;
        out = d;
        return std::isfinite(out);
    }
    return false;
}

bool httpGetText(const wchar_t* host, const std::wstring& pathAndQuery, std::string& out) {
    out.clear();
    HINTERNET session = WinHttpOpen(L"XenosAI/1.0 (Windows 11; WinHTTP backfill)", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        session = WinHttpOpen(L"XenosAI/1.0 (Windows 11; WinHTTP backfill)", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    }
    if (!session) return false;

    HINTERNET conn = WinHttpConnect(session, host, INTERNET_PORT(443), 0);
    if (!conn) { WinHttpCloseHandle(session); return false; }

    HINTERNET req = WinHttpOpenRequest(conn, L"GET", pathAndQuery.c_str(), nullptr,
                                       WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!req) {
        WinHttpCloseHandle(conn);
        WinHttpCloseHandle(session);
        return false;
    }
    WinHttpSetTimeouts(req, 4000, 4000, 5000, 6000);

    bool ok = false;
    if (WinHttpSendRequest(req, L"Accept: application/json\r\nUser-Agent: XenosAI/1.0\r\n", static_cast<DWORD>(-1L),
                           WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(req, nullptr)) {
        DWORD status = 0;
        DWORD statusLen = sizeof(status);
        if (WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusLen, WINHTTP_NO_HEADER_INDEX) &&
            status == 200) {
            for (;;) {
                DWORD avail = 0;
                if (!WinHttpQueryDataAvailable(req, &avail) || avail == 0) break;
                std::string chunk(avail, '\0');
                DWORD read = 0;
                if (!WinHttpReadData(req, chunk.data(), avail, &read) || read == 0) break;
                out.append(chunk.data(), read);
                if (out.size() > 16u * 1024u * 1024u) break;
            }
            ok = !out.empty();
        }
    }

    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
    WinHttpCloseHandle(session);
    return ok;
}

bool fetchBitstampChunk(int64_t startSec, int64_t endSec, std::vector<Candle>& out) {
    wchar_t path[512];
    std::swprintf(path, std::size(path), L"/api/v2/ohlc/btcusd/?step=60&limit=1000&start=%lld&end=%lld",
                  static_cast<long long>(startSec), static_cast<long long>(endSec));
    std::string body;
    if (!httpGetText(L"www.bitstamp.net", path, body)) return false;
    const auto j = nlohmann::json::parse(body, nullptr, false);
    if (j.is_discarded() || !j.is_object()) return false;
    auto dataIt = j.find("data");
    if (dataIt == j.end() || !dataIt->is_object()) return false;
    auto ohlcIt = dataIt->find("ohlc");
    if (ohlcIt == dataIt->end() || !ohlcIt->is_array()) return false;

    bool any = false;
    for (const auto& item : *ohlcIt) {
        if (!item.is_object()) continue;
        double ts = 0.0, o = 0.0, h = 0.0, l = 0.0, c = 0.0, v = 0.0;
        if (!jsonNumber(item.value("timestamp", nlohmann::json()), ts)) continue;
        if (!jsonNumber(item.value("open", nlohmann::json()), o)) continue;
        if (!jsonNumber(item.value("high", nlohmann::json()), h)) continue;
        if (!jsonNumber(item.value("low", nlohmann::json()), l)) continue;
        if (!jsonNumber(item.value("close", nlohmann::json()), c)) continue;
        jsonNumber(item.value("volume", nlohmann::json()), v);
        const int64_t t = static_cast<int64_t>(ts);
        if (t <= 0 || !(c > 0.0)) continue;
        Candle cand;
        cand.t = t;
        cand.o = o;
        cand.h = std::max(h, std::max(o, c));
        cand.l = std::min(l, std::min(o, c));
        cand.c = c;
        cand.v = std::max(0.0, v);
        cand.trades = 1;
        out.push_back(cand);
        any = true;
    }
    return any;
}

} // namespace

CandleAggregator::CandleAggregator(AppState* state, Storage::Database* db) : state_(state), db_(db) {
    for (size_t i = 0; i < static_cast<size_t>(Timeframe::Count); ++i) {
        const Timeframe tf = static_cast<Timeframe>(i);
        series_[i].reserve(App::timeframeMaxBars(tf) + 8);
    }
    microBars_.reserve(600);
}

CandleAggregator::~CandleAggregator() {
    stop();
}

void CandleAggregator::seedHistory(const std::vector<Candle>& candles) {
    std::vector<Candle> clean = candles;
    std::sort(clean.begin(), clean.end(), [](const Candle& a, const Candle& b) { return a.t < b.t; });
    clean.erase(std::unique(clean.begin(), clean.end(), [](const Candle& a, const Candle& b) { return a.t == b.t; }), clean.end());
    if (clean.size() > App::timeframeMaxBars(Timeframe::M1)) {
        clean.erase(clean.begin(), clean.end() - static_cast<std::ptrdiff_t>(App::timeframeMaxBars(Timeframe::M1)));
    }
    std::unique_lock<std::shared_mutex> lk(dataMutex_);
    series_[idx(Timeframe::M1)] = clean;
    current1m_ = Candle{};
    hasCurrent1m_ = false;
    rebuildAllLocked();
    if (state_) state_->bumpChart();
}

void CandleAggregator::start() {
    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) return;
    backfillDone_.store(false, std::memory_order_release);
    thread_ = std::thread(&CandleAggregator::runLoop, this);
}

void CandleAggregator::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        if (thread_.joinable()) thread_.join();
        return;
    }
    if (thread_.joinable()) thread_.join();
}

size_t CandleAggregator::historyCount1m() const {
    std::shared_lock<std::shared_mutex> lk(dataMutex_);
    return series_[idx(Timeframe::M1)].size();
}

int64_t CandleAggregator::oldest1mSeconds() const {
    std::shared_lock<std::shared_mutex> lk(dataMutex_);
    const auto& s = series_[idx(Timeframe::M1)];
    return s.empty() ? 0 : s.front().t;
}

void CandleAggregator::markChartDirtyLocked(bool finalized) {
    if (!state_) return;
    const int64_t now = App::nowSteadyMs();
    if (finalized || lastDirtyMs_ == 0 || now - lastDirtyMs_ >= 150) {
        lastDirtyMs_ = now;
        state_->bumpChart();
    }
}

void CandleAggregator::updatePriorDayLocked() {
    hasPriorDay_ = false;
    priorDayHigh_ = 0.0;
    priorDayLow_ = 0.0;
    const auto& d1 = series_[idx(Timeframe::D1)];
    if (d1.empty()) return;
    const int64_t todayBucket = App::timeframeBucket(App::nowMs() / 1000, Timeframe::D1);
    for (auto it = d1.rbegin(); it != d1.rend(); ++it) {
        if (it->t < todayBucket) {
            hasPriorDay_ = true;
            priorDayHigh_ = it->h;
            priorDayLow_ = it->l;
            break;
        }
    }
    if (state_) {
        std::lock_guard<std::mutex> lk(state_->dataMutex);
        state_->hasPriorDay = hasPriorDay_;
        state_->priorDayHigh = priorDayHigh_;
        state_->priorDayLow = priorDayLow_;
    }
}

void CandleAggregator::rebuildAllLocked() {
    const auto& m1 = series_[idx(Timeframe::M1)];
    for (int i = static_cast<int>(Timeframe::M5); i <= static_cast<int>(Timeframe::W7); ++i) {
        const Timeframe tf = static_cast<Timeframe>(i);
        auto& out = series_[static_cast<size_t>(i)];
        out.clear();
        for (const auto& c : m1) {
            const int64_t bucket = App::timeframeBucket(c.t, tf);
            if (out.empty() || out.back().t != bucket) {
                Candle b = c;
                b.t = bucket;
                out.push_back(b);
            } else {
                Candle& b = out.back();
                b.h = std::max(b.h, c.h);
                b.l = std::min(b.l, c.l);
                b.c = c.c;
                b.v += c.v;
                b.trades += c.trades;
            }
        }
        const size_t maxBars = App::timeframeMaxBars(tf);
        if (out.size() > maxBars) out.erase(out.begin(), out.end() - static_cast<std::ptrdiff_t>(maxBars));
    }
    series_[idx(Timeframe::S1)].clear();
    updatePriorDayLocked();
}

void CandleAggregator::aggregateFinalized1mLocked(const Candle& c) {
    for (int i = static_cast<int>(Timeframe::M5); i <= static_cast<int>(Timeframe::W7); ++i) {
        const Timeframe tf = static_cast<Timeframe>(i);
        auto& out = series_[static_cast<size_t>(i)];
        const int64_t bucket = App::timeframeBucket(c.t, tf);
        if (out.empty() || out.back().t < bucket) {
            Candle b = c;
            b.t = bucket;
            out.push_back(b);
        } else if (out.back().t == bucket) {
            Candle& b = out.back();
            b.h = std::max(b.h, c.h);
            b.l = std::min(b.l, c.l);
            b.c = c.c;
            b.v += c.v;
            b.trades += c.trades;
        } else {
            // Out-of-order finalized bar older than the cached aggregated window; ignore.
            continue;
        }
        const size_t maxBars = App::timeframeMaxBars(tf);
        if (out.size() > maxBars) out.erase(out.begin(), out.end() - static_cast<std::ptrdiff_t>(maxBars));
    }
    updatePriorDayLocked();
}

void CandleAggregator::commitCurrent1mLocked() {
    if (!hasCurrent1m_) return;
    const Candle c = current1m_;
    auto& m1 = series_[idx(Timeframe::M1)];
    if (!m1.empty() && m1.back().t == c.t) {
        Candle& b = m1.back();
        b.h = std::max(b.h, c.h);
        b.l = std::min(b.l, c.l);
        b.c = c.c;
        b.v = std::max(b.v, c.v);
        b.trades = std::max(b.trades, c.trades);
    } else {
        m1.push_back(c);
        const size_t maxBars = App::timeframeMaxBars(Timeframe::M1);
        if (m1.size() > maxBars) m1.erase(m1.begin(), m1.end() - static_cast<std::ptrdiff_t>(maxBars));
    }
    aggregateFinalized1mLocked(c);
    if (db_) db_->enqueueCandle(c);
    hasCurrent1m_ = false;
    current1m_ = Candle{};
    markChartDirtyLocked(true);
}

void CandleAggregator::updateRollingAverageLocked(const SpotTick& tick) {
    const int64_t ts = (tick.recvMs > 0) ? tick.recvMs : (tick.tsMs > 0 ? tick.tsMs : App::nowMs());
    SpotTick t = tick;
    t.tsMs = ts;
    if (!rollingWindow_.empty() && ts + 1500 < rollingWindow_.back().tsMs) {
        // Out-of-order tick older than the current tail; keep the rolling window monotonic.
        return;
    }
    rollingWindow_.push_back(t);
    while (!rollingWindow_.empty() && ts - rollingWindow_.front().tsMs > 60000) {
        rollingWindow_.pop_front();
    }
    double sumPV = 0.0, sumV = 0.0;
    for (const auto& x : rollingWindow_) {
        sumPV += x.price * x.qty;
        sumV += x.qty;
    }
    if (sumV > 0.0) {
        const double avg = sumPV / sumV;
        if (state_) {
            state_->rolling60Avg.store(avg, std::memory_order_release);
            state_->hasRolling60.store(true, std::memory_order_release);
        }
    }
}

void CandleAggregator::processTickLocked(const SpotTick& tick) {
    if (!(tick.price > 0.0) || !std::isfinite(tick.price)) return;
    const double qty = (tick.qty > 0.0 && std::isfinite(tick.qty)) ? tick.qty : 1.0;
    int64_t tsMs = tick.tsMs > 0 ? tick.tsMs : (tick.recvMs > 0 ? tick.recvMs : App::nowMs());
    const int64_t tsSec = tsMs / 1000;

    updateRollingAverageLocked(tick);

    // 1-second micro bar
    if (!hasCurrentMicro_ || tsSec > currentMicro_.t) {
        if (hasCurrentMicro_) {
            microBars_.push_back(currentMicro_);
            if (microBars_.size() > 600) microBars_.erase(microBars_.begin(), microBars_.end() - 600);
        }
        currentMicro_ = Candle{};
        currentMicro_.t = tsSec;
        currentMicro_.o = currentMicro_.h = currentMicro_.l = currentMicro_.c = tick.price;
        currentMicro_.v = qty;
        currentMicro_.trades = 1;
        hasCurrentMicro_ = true;
    } else if (tsSec == currentMicro_.t) {
        currentMicro_.h = std::max(currentMicro_.h, tick.price);
        currentMicro_.l = std::min(currentMicro_.l, tick.price);
        currentMicro_.c = tick.price;
        currentMicro_.v += qty;
        currentMicro_.trades += 1;
    }

    // 1-minute candle
    const int64_t minuteBucket = App::timeframeBucket(tsSec, Timeframe::M1);
    if (!hasCurrent1m_ || minuteBucket > current1m_.t) {
        if (hasCurrent1m_) commitCurrent1mLocked();
        current1m_ = Candle{};
        current1m_.t = minuteBucket;
        current1m_.o = current1m_.h = current1m_.l = current1m_.c = tick.price;
        current1m_.v = qty;
        current1m_.trades = 1;
        hasCurrent1m_ = true;
        markChartDirtyLocked(false);
    } else if (minuteBucket == current1m_.t) {
        current1m_.h = std::max(current1m_.h, tick.price);
        current1m_.l = std::min(current1m_.l, tick.price);
        current1m_.c = tick.price;
        current1m_.v += qty;
        current1m_.trades += 1;
        markChartDirtyLocked(false);
    }
}

void CandleAggregator::runLoop() {
    backfillHistory();
    backfillDone_.store(true, std::memory_order_release);

    while (running_.load(std::memory_order_acquire)) {
        bool didWork = false;
        if (state_) {
            for (int f = 0; f < App::kFeedCount; ++f) {
                SpotTick tick;
                int guard = 0;
                while (state_->feedTicks[f].pop(tick) && guard++ < 512) {
                    std::unique_lock<std::shared_mutex> lk(dataMutex_);
                    processTickLocked(tick);
                    didWork = true;
                }
            }
        }
        if (!didWork) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
}

void CandleAggregator::backfillHistory() {
    int64_t nowSec = App::nowMs() / 1000;
    const int64_t currentMinute = (nowSec / 60) * 60;
    const int64_t endForChunk = currentMinute - 60;
    const int64_t sevenDaysSec = 7 * 86400;

    std::vector<Candle> existing;
    {
        std::shared_lock<std::shared_mutex> lk(dataMutex_);
        existing = series_[idx(Timeframe::M1)];
    }

    const bool needBackfill = existing.size() < 10080 ||
                              existing.empty() ||
                              (existing.front().t > endForChunk - sevenDaysSec + 3600);
    if (!needBackfill) {
        if (state_) state_->addLog("INFO", "7-day 1-minute candle history already available in SQLite.");
        backfillDone_.store(true, std::memory_order_release);
        return;
    }

    if (state_) state_->addLog("INFO", "Backfilling 7 days of 1-minute bars (Bitstamp public OHLC) into SQLite WAL...");

    std::vector<Candle> fetched;
    fetched.reserve(11000);
    for (int i = 0; i < 11; ++i) {
        const int64_t chunkEnd = endForChunk - static_cast<int64_t>(i) * 60000;
        const int64_t chunkStart = chunkEnd - 59940;
        std::vector<Candle> chunk;
        if (!fetchBitstampChunk(chunkStart, chunkEnd, chunk)) {
            if (i == 0) break;
            continue;
        }
        if (chunk.empty()) {
            if (i == 0) break;
            continue;
        }
        fetched.insert(fetched.end(), chunk.begin(), chunk.end());
    }

    if (fetched.empty()) {
        if (state_) state_->addLog("WARN", "History backfill unavailable; continuing with live aggregation and cached bars.");
        backfillDone_.store(true, std::memory_order_release);
        return;
    }

    std::map<int64_t, Candle> merged;
    for (const auto& c : existing) merged[c.t] = c;
    for (const auto& c : fetched) {
        if (c.t > endForChunk) continue;
        auto it = merged.find(c.t);
        if (it == merged.end()) merged[c.t] = c;
        else it->second = c; // backfill is preferred for finalized minutes
    }

    std::vector<Candle> result;
    result.reserve(merged.size());
    for (const auto& kv : merged) result.push_back(kv.second);
    if (result.size() > 10080) result.erase(result.begin(), result.end() - 10080);

    if (db_) {
        // Batched WAL transactions of 500 bars each.
        for (size_t off = 0; off < result.size(); off += 500) {
            const size_t end = std::min(result.size(), off + 500);
            std::vector<Candle> chunk(result.begin() + static_cast<std::ptrdiff_t>(off),
                                      result.begin() + static_cast<std::ptrdiff_t>(end));
            db_->saveCandlesBulk(chunk);
        }
    }

    {
        std::unique_lock<std::shared_mutex> lk(dataMutex_);
        series_[idx(Timeframe::M1)] = result;
        current1m_ = Candle{};
        hasCurrent1m_ = false;
        rebuildAllLocked();
        if (state_) state_->bumpChart();
    }
    if (state_) {
        state_->addLog("INFO", "Backfilled " + std::to_string(fetched.size()) + " 1-minute bars. Cached 1m window: " +
                                 std::to_string(result.size()) + " bars.");
    }
}

void CandleAggregator::copyCandles(Timeframe tf, std::vector<Candle>& out, bool includeForming) const {
    out.clear();
    if (tf == Timeframe::S1) {
        copyMicroBars(out);
        return;
    }
    if (static_cast<int>(tf) < 0 || static_cast<int>(tf) >= static_cast<int>(Timeframe::Count)) return;
    std::shared_lock<std::shared_mutex> lk(dataMutex_);
    const auto& src = series_[idx(tf)];
    out.insert(out.end(), src.begin(), src.end());

    if (!includeForming || !hasCurrent1m_) return;

    if (tf == Timeframe::M1) {
        if (out.empty() || out.back().t < current1m_.t) {
            out.push_back(current1m_);
        } else if (out.back().t == current1m_.t) {
            Candle& b = out.back();
            b.h = std::max(b.h, current1m_.h);
            b.l = std::min(b.l, current1m_.l);
            b.c = current1m_.c;
            b.v = std::max(b.v, current1m_.v);
            b.trades = std::max(b.trades, current1m_.trades);
        }
        return;
    }

    Candle forming = current1m_;
    forming.t = App::timeframeBucket(current1m_.t, tf);
    if (!out.empty() && out.back().t == forming.t) {
        Candle& b = out.back();
        b.h = std::max(b.h, forming.h);
        b.l = std::min(b.l, forming.l);
        b.c = forming.c;
        b.v += forming.v;
        b.trades += forming.trades;
    } else if (out.empty() || out.back().t < forming.t) {
        out.push_back(forming);
    }
}

void CandleAggregator::copyMicroBars(std::vector<Candle>& out) const {
    out.clear();
    std::shared_lock<std::shared_mutex> lk(dataMutex_);
    out.insert(out.end(), microBars_.begin(), microBars_.end());
    if (hasCurrentMicro_) {
        if (!out.empty() && out.back().t == currentMicro_.t) {
            Candle& b = out.back();
            b.h = std::max(b.h, currentMicro_.h);
            b.l = std::min(b.l, currentMicro_.l);
            b.c = currentMicro_.c;
            b.v = std::max(b.v, currentMicro_.v);
            b.trades = std::max(b.trades, currentMicro_.trades);
        } else if (out.empty() || out.back().t < currentMicro_.t) {
            out.push_back(currentMicro_);
        }
    }
}

bool CandleAggregator::copyPriorDay(double& high, double& low) const {
    std::shared_lock<std::shared_mutex> lk(dataMutex_);
    if (!hasPriorDay_) return false;
    high = priorDayHigh_;
    low = priorDayLow_;
    return true;
}

} // namespace XenosAI::Engine
