#include "net/KalshiClient.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <winhttp.h>

#include "storage/Database.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <functional>
#include <random>
#include <sstream>
#include <thread>
#include <vector>

namespace XenosAI::Net {

using App::AppState;
using App::BalanceSnapshot;
using App::Fill;
using App::MarketQuote;
using App::OrderBook;
using App::OrderRecord;
using App::OrderRequest;
using App::Position;
using App::Settlement;

namespace {

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string wideToUtf8(const std::wstring& s) {
    if (s.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::string winErrorText(DWORD err) {
    wchar_t* buf = nullptr;
    const DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                                   nullptr, err, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), reinterpret_cast<LPWSTR>(&buf), 0, nullptr);
    std::string text;
    if (n > 0 && buf) {
        text = wideToUtf8(std::wstring(buf, buf + n));
        LocalFree(buf);
        while (!text.empty() && (text.back() == '\r' || text.back() == '\n' || text.back() == ' ')) text.pop_back();
    }
    if (text.empty()) text = "Win32 error " + std::to_string(err);
    return text;
}

std::string urlEncode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(hex[(c >> 4) & 0x0F]);
            out.push_back(hex[c & 0x0F]);
        }
    }
    return out;
}

std::string snippet(const std::string& s, size_t maxLen = 280) {
    std::string out;
    out.reserve(std::min(maxLen, s.size()));
    for (char c : s) {
        if (out.size() >= maxLen) break;
        out.push_back((c == '\n' || c == '\r' || c == '\t') ? ' ' : c);
    }
    return out;
}

std::string jsonString(const nlohmann::json& j, const char* key, const std::string& fallback = {}) {    if (!j.is_object() || key == nullptr) return fallback;
    auto it = j.find(key);
    if (it == j.end() || it->is_null()) return fallback;
    if (it->is_string()) return it->get<std::string>();
    if (it->is_boolean()) return it->get<bool>() ? "true" : "false";
    if (it->is_number_integer()) return std::to_string(it->get<long long>());
    if (it->is_number_unsigned()) return std::to_string(it->get<unsigned long long>());
    if (it->is_number_float()) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.8f", it->get<double>());
        return buf;
    }
    return fallback;
}

bool jsonBool(const nlohmann::json& j, const char* key, bool fallback = false) {
    if (!j.is_object() || key == nullptr) return fallback;
    auto it = j.find(key);
    if (it == j.end() || it->is_null()) return fallback;
    if (it->is_boolean()) return it->get<bool>();
    if (it->is_number_integer()) return it->get<long long>() != 0;
    if (it->is_string()) {
        std::string s = it->get<std::string>();
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return (s == "true" || s == "1" || s == "yes");
    }
    return fallback;
}

bool parseFlexibleDouble(const nlohmann::json& v, double& out) {
    if (v.is_number()) {
        out = v.get<double>();
        return std::isfinite(out);
    }
    if (v.is_string()) {
        std::string s = v.get<std::string>();
        // Trim whitespace
        const size_t a = s.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) return false;
        const size_t b = s.find_last_not_of(" \t\r\n");
        s = s.substr(a, b - a + 1);
        if (!s.empty() && s[0] == '$') s.erase(s.begin());
        // Remove thousands separators.
        s.erase(std::remove(s.begin(), s.end(), ','), s.end());
        if (s.empty()) return false;
        char* end = nullptr;
        const double d = std::strtod(s.c_str(), &end);
        if (end == s.c_str()) return false;
        out = d;
        return std::isfinite(out);
    }
    return false;
}

// Reads a dollar amount. The Kalshi v2 dual-format convention is:
//   base + "_dollars" / base + "_fp" : fixed-point dollar string
//   base                            : legacy integer cents
// Decimal strings in a legacy field are treated as dollars, integer values as cents.
bool moneyDollars(const nlohmann::json& j, const std::string& base, double& out) {
    if (!j.is_object()) return false;
    const std::string kDollars = base + "_dollars";
    const std::string kFp = base + "_fp";
    if (auto it = j.find(kDollars); it != j.end() && !it->is_null()) {
        double d = 0.0;
        if (parseFlexibleDouble(*it, d)) { out = d; return true; }
    }
    if (auto it = j.find(kFp); it != j.end() && !it->is_null()) {
        double d = 0.0;
        if (parseFlexibleDouble(*it, d)) { out = d; return true; }
    }
    if (auto it = j.find(base); it != j.end() && !it->is_null()) {
        double d = 0.0;
        if (!parseFlexibleDouble(*it, d)) return false;
        const bool looksDecimal = it->is_string() && (it->get<std::string>().find('.') != std::string::npos ||
                                                     it->get<std::string>().find('$') != std::string::npos);
        out = looksDecimal ? d : (d / 100.0);
        return true;
    }
    return false;
}

bool countValue(const nlohmann::json& j, const std::string& base, double& out) {
    if (!j.is_object()) return false;
    const std::string kFp = base + "_fp";
    if (auto it = j.find(kFp); it != j.end() && !it->is_null()) {
        return parseFlexibleDouble(*it, out);
    }
    if (auto it = j.find(base); it != j.end() && !it->is_null()) {
        return parseFlexibleDouble(*it, out);
    }
    return false;
}

bool priceCents(const nlohmann::json& j, const std::string& base, double& outCents) {
    double dollars = 0.0;
    if (!moneyDollars(j, base, dollars)) return false;
    outCents = dollars * 100.0;
    return true;
}

int64_t parseIso8601ToMs(const std::string& s) {
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, sec = 0;
    if (std::sscanf(s.c_str(), "%4d-%2d-%2dT%2d:%2d:%2d", &y, &mo, &d, &h, &mi, &sec) != 6) {
        // Also accept a space separator.
        if (std::sscanf(s.c_str(), "%4d-%2d-%2d %2d:%2d:%2d", &y, &mo, &d, &h, &mi, &sec) != 6) return 0;
    }
    if (y < 1970 || mo < 1 || mo > 12 || d < 1 || d > 31) return 0;

    int millis = 0;
    const size_t dot = s.find('.');
    if (dot != std::string::npos) {
        int digits = 0;
        size_t i = dot + 1;
        while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])) && digits < 3) {
            millis = millis * 10 + (s[i] - '0');
            ++i;
            ++digits;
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
    int64_t ms = static_cast<int64_t>(t) * 1000 + millis;

    // Optional numeric UTC offset after the time portion.
    for (size_t i = 19; i < s.size(); ++i) {
        if (s[i] == '+' || s[i] == '-') {
            int oh = 0, om = 0;
            if (std::sscanf(s.c_str() + i + 1, "%2d:%2d", &oh, &om) == 2) {
                const int sign = (s[i] == '+') ? 1 : -1;
                ms -= static_cast<int64_t>(sign) * (oh * 60 + om) * 60000;
            }
            break;
        }
        if (s[i] == 'Z' || s[i] == 'z') break;
    }
    return ms;
}

int64_t timestampFieldMs(const nlohmann::json& j, std::initializer_list<const char*> keys) {
    if (!j.is_object()) return 0;
    for (const char* key : keys) {
        auto it = j.find(key);
        if (it == j.end() || it->is_null()) continue;
        if (it->is_number()) {
            const double d = it->get<double>();
            if (!std::isfinite(d) || d <= 0.0) continue;
            return (d < 1.0e11) ? static_cast<int64_t>(d * 1000.0) : static_cast<int64_t>(d);
        }
        if (it->is_string()) {
            const std::string s = it->get<std::string>();
            if (s.empty()) continue;
            const int64_t iso = parseIso8601ToMs(s);
            if (iso > 0) return iso;
            double d = 0.0;
            if (parseFlexibleDouble(*it, d) && d > 0.0) {
                return (d < 1.0e11) ? static_cast<int64_t>(d * 1000.0) : static_cast<int64_t>(d);
            }
        }
    }
    return 0;
}

double parseStrikeFromTicker(const std::string& ticker) {
    const size_t dash = ticker.find_last_of('-');
    if (dash == std::string::npos || dash + 1 >= ticker.size()) return 0.0;
    std::string tail = ticker.substr(dash + 1);
    // Examples: B100000, T97500.25, 100000
    size_t start = 0;
    while (start < tail.size() && !std::isdigit(static_cast<unsigned char>(tail[start])) && tail[start] != '.') ++start;
    if (start >= tail.size()) return 0.0;
    char* end = nullptr;
    const double v = std::strtod(tail.c_str() + start, &end);
    if (end == tail.c_str() + start) return 0.0;
    return (std::isfinite(v) && v > 0.0) ? v : 0.0;
}

std::string uuidV4() {
    GUID g{};
    CoCreateGuid(&g);
    g.Data3 = static_cast<unsigned short>((g.Data3 & 0x0FFF) | 0x4000);
    g.Data4[0] = static_cast<unsigned char>((g.Data4[0] & 0x3F) | 0x80);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                  static_cast<unsigned long>(g.Data1), static_cast<unsigned int>(g.Data2),
                  static_cast<unsigned int>(g.Data3), g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3],
                  g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
    std::string s(buf);
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string randomJitterHex(int maxInclusive) {    thread_local std::mt19937 rng(static_cast<unsigned int>(
        std::chrono::high_resolution_clock::now().time_since_epoch().count() ^
        static_cast<unsigned int>(GetCurrentThreadId())));
    std::uniform_int_distribution<int> dist(0, std::max(0, maxInclusive));
    return std::to_string(dist(rng));
}

std::string extractApiError(const std::string& body, DWORD status) {
    std::string msg = "HTTP " + std::to_string(status);
    if (!body.empty()) {
        const auto j = nlohmann::json::parse(body, nullptr, false);
        if (!j.is_discarded() && j.is_object()) {
            std::string detail = jsonString(j, "error");
            if (detail.empty()) detail = jsonString(j, "message");
            if (detail.empty()) detail = jsonString(j, "details");
            if (!detail.empty()) return msg + ": " + detail;
        }
        msg += ": " + snippet(body);
    }
    return msg;
}

} // namespace

struct KalshiClient::RateState {
    std::mutex m;
    std::condition_variable cv;
    double tokens = 16.0;
    double ratePerSecond = 8.0;
    double capacity = 16.0;
    std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();

    void reset(double rate = 8.0, double cap = 16.0) {
        std::lock_guard<std::mutex> lk(m);
        ratePerSecond = rate;
        capacity = cap;
        tokens = cap;
        last = std::chrono::steady_clock::now();
        cv.notify_all();
    }

    void acquire() {
        std::unique_lock<std::mutex> lk(m);
        for (;;) {
            const auto now = std::chrono::steady_clock::now();
            const double dt = std::chrono::duration<double>(now - last).count();
            last = now;
            tokens = std::min(capacity, tokens + std::max(0.0, dt) * ratePerSecond);
            if (tokens >= 1.0) {
                tokens -= 1.0;
                return;
            }
            const double waitSec = std::max(0.01, (1.0 - tokens) / std::max(0.1, ratePerSecond));
            cv.wait_for(lk, std::chrono::duration<double>(std::min(waitSec, 0.25)));
        }
    }
};

KalshiClient::KalshiClient(AppState* state, Storage::Database* db) : state_(state), db_(db) {
    rate_ = new RateState();
    session_ = WinHttpOpen(L"XenosAI/1.0 (Windows 11; WinHTTP)", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                           WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session_) {
        session_ = WinHttpOpen(L"XenosAI/1.0 (Windows 11; WinHTTP)", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                               WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    }
    if (!session_) {
        if (state_) state_->addLog("WARN", "WinHTTP session initialization failed: " + winErrorText(GetLastError()));
    }
    Endpoint fb;
    if (parseEndpoint("https://api.elections.kalshi.com/trade-api/v2", fb)) fallback_ = fb;
}

KalshiClient::~KalshiClient() {
    shutdown();
    delete rate_;
    rate_ = nullptr;
}

bool KalshiClient::parseEndpoint(const std::string& url, Endpoint& out) const {
    std::string u = url;
    while (!u.empty() && (u.back() == '/' || u.back() == ' ')) u.pop_back();
    if (u.rfind("https://", 0) != 0) return false;
    std::string rest = u.substr(8);
    const size_t slash = rest.find('/');
    std::string hostPort = (slash == std::string::npos) ? rest : rest.substr(0, slash);
    std::string path = (slash == std::string::npos) ? std::string{} : rest.substr(slash);
    while (!path.empty() && path.back() == '/') path.pop_back();

    Endpoint ep;
    const size_t colon = hostPort.rfind(':');
    if (colon != std::string::npos) {
        ep.host = hostPort.substr(0, colon);
        const int p = std::atoi(hostPort.substr(colon + 1).c_str());
        ep.port = (p > 0 && p < 65536) ? static_cast<INTERNET_PORT>(p) : INTERNET_PORT(443);
    } else {
        ep.host = hostPort;
        ep.port = INTERNET_PORT(443);
    }
    if (ep.host.empty()) return false;
    ep.hostW = utf8ToWide(ep.host);
    ep.prefix = path;
    ep.key = ep.hostW + L":" + std::to_wstring(ep.port);
    out = std::move(ep);
    return true;
}

bool KalshiClient::configure(const std::string& apiKeyId,
                             const std::string& privateKeyPem,
                             const std::string& baseUrl,
                             std::string* error) {
    Endpoint primary;
    const std::string chosen = baseUrl.empty() ? std::string("https://external-api.kalshi.com/trade-api/v2") : baseUrl;
    if (!parseEndpoint(chosen, primary)) {
        if (error) *error = "Invalid Kalshi base URL: " + chosen;
        return false;
    }

    configured_.store(false, std::memory_order_release);
    connected_.store(false, std::memory_order_release);
    if (state_) {
        state_->configured.store(false, std::memory_order_release);
        state_->connected.store(false, std::memory_order_release);
    }

    std::string signErr;
    if (!signer_.load(apiKeyId, privateKeyPem, &signErr)) {
        if (error) *error = signErr;
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(configMutex_);
        primary_ = primary;
        baseUrl_ = chosen;
    }
    configured_.store(true, std::memory_order_release);
    connected_.store(false, std::memory_order_release);
    if (rate_) rate_->reset();
    invalidateOrderbookCache();
    if (state_) {
        state_->configured.store(true, std::memory_order_release);
        state_->connected.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(state_->dataMutex);
            state_->hasKalshiFeed = false;
        }
    }
    return true;
}

void KalshiClient::shutdown() {
    configured_.store(false, std::memory_order_release);
    connected_.store(false, std::memory_order_release);
    if (state_) {
        state_->connected.store(false, std::memory_order_release);
    }
    {
        std::lock_guard<std::mutex> lk(connMutex_);
        for (auto& kv : connections_) {
            if (kv.second) WinHttpCloseHandle(static_cast<HINTERNET>(kv.second));
        }
        connections_.clear();
        if (session_) {
            WinHttpCloseHandle(static_cast<HINTERNET>(session_));
            session_ = nullptr;
        }
    }
    signer_.clear();
}

std::string KalshiClient::currentBaseUrl() const {
    std::lock_guard<std::mutex> lk(configMutex_);
    return baseUrl_;
}

void* KalshiClient::getConnection(const Endpoint& ep, std::string* error) {
    std::lock_guard<std::mutex> lk(connMutex_);
    if (!session_) {
        if (error) *error = "WinHTTP session is not initialized.";
        return nullptr;
    }
    auto it = connections_.find(ep.key);
    if (it != connections_.end() && it->second) return it->second;

    HINTERNET conn = WinHttpConnect(static_cast<HINTERNET>(session_), ep.hostW.c_str(), ep.port, 0);
    if (!conn) {
        if (error) *error = "WinHttpConnect failed for " + ep.host + ": " + winErrorText(GetLastError());
        return nullptr;
    }
    connections_[ep.key] = conn;
    return conn;
}

void KalshiClient::dropConnection(const Endpoint& ep) {
    std::lock_guard<std::mutex> lk(connMutex_);
    auto it = connections_.find(ep.key);
    if (it != connections_.end()) {
        if (it->second) WinHttpCloseHandle(static_cast<HINTERNET>(it->second));
        connections_.erase(it);
    }
}

bool KalshiClient::rawHttp(const Endpoint& ep,
                           const std::string& method,
                           const std::string& pathAndQuery,
                           const std::string& body,
                           const std::string& extraHeaders,
                           DWORD& statusCode,
                           std::string& responseBody,
                           std::string* error) {
    statusCode = 0;
    responseBody.clear();

    void* connVoid = getConnection(ep, error);
    if (!connVoid) return false;
    HINTERNET conn = static_cast<HINTERNET>(connVoid);

    const std::wstring methodW = utf8ToWide(method);
    const std::wstring pathW = utf8ToWide(pathAndQuery);
    HINTERNET req = WinHttpOpenRequest(conn, methodW.c_str(), pathW.c_str(), nullptr,
                                       WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                       ep.port == 443 ? WINHTTP_FLAG_SECURE : 0);
    if (!req) {
        if (error) *error = "WinHttpOpenRequest failed: " + winErrorText(GetLastError());
        dropConnection(ep);
        return false;
    }

    WinHttpSetTimeouts(req, 7000, 7000, 12000, 20000);

    std::string headers = "Accept: application/json\r\nContent-Type: application/json\r\nUser-Agent: XenosAI/1.0\r\n";
    headers += extraHeaders;
    if (!headers.empty() && headers.size() >= 2 && headers.substr(headers.size() - 2) != "\r\n") headers += "\r\n";
    const std::wstring headersW = utf8ToWide(headers);

    LPVOID bodyPtr = body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(body.data());
    const DWORD bodyLen = static_cast<DWORD>(body.size());

    if (!WinHttpSendRequest(req, headersW.c_str(), static_cast<DWORD>(headersW.size()),
                            bodyPtr, bodyLen, bodyLen, 0)) {
        const DWORD err = GetLastError();
        if (error) *error = "WinHttpSendRequest failed: " + winErrorText(err);
        WinHttpCloseHandle(req);
        dropConnection(ep);
        return false;
    }

    if (!WinHttpReceiveResponse(req, nullptr)) {
        const DWORD err = GetLastError();
        if (error) *error = "WinHttpReceiveResponse failed: " + winErrorText(err);
        WinHttpCloseHandle(req);
        dropConnection(ep);
        return false;
    }

    DWORD status = 0;
    DWORD statusLen = sizeof(status);
    if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusLen, WINHTTP_NO_HEADER_INDEX)) {
        if (error) *error = "WinHttpQueryHeaders failed: " + winErrorText(GetLastError());
        WinHttpCloseHandle(req);
        return false;
    }
    statusCode = status;

    for (;;) {
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(req, &available)) {
            if (error) *error = "WinHttpQueryDataAvailable failed: " + winErrorText(GetLastError());
            WinHttpCloseHandle(req);
            return false;
        }
        if (available == 0) break;
        std::string chunk(available, '\0');
        DWORD bytesRead = 0;
        if (!WinHttpReadData(req, chunk.data(), available, &bytesRead)) {
            if (error) *error = "WinHttpReadData failed: " + winErrorText(GetLastError());
            WinHttpCloseHandle(req);
            return false;
        }
        if (bytesRead == 0) break;
        responseBody.append(chunk.data(), bytesRead);
        if (responseBody.size() > 32u * 1024u * 1024u) break;
    }

    WinHttpCloseHandle(req);
    return true;
}

bool KalshiClient::requestJson(const std::string& method,
                               const std::string& endpoint,
                               const std::string& query,
                               const std::string& body,
                               nlohmann::json& out,
                               std::string* error) {
    if (!configured_.load(std::memory_order_acquire)) {
        if (error) *error = "Not Connected - Complete Setup";
        return false;
    }
    if (!session_) {
        if (error) *error = "WinHTTP session is not initialized.";
        return false;
    }

    Endpoint primary, fallback;
    {
        std::lock_guard<std::mutex> lk(configMutex_);
        primary = primary_;
        fallback = fallback_;
    }

    const std::string fullEndpoint = endpoint.empty() || endpoint[0] == '/' ? endpoint : ("/" + endpoint);
    const std::string fullQuery = query.empty() ? std::string{} : ("?" + query);
    std::string lastError = "Kalshi request failed.";

    for (int attempt = 0; attempt < 5; ++attempt) {
        if (rate_) rate_->acquire();
        bool saw429 = false;
        bool sawNetwork = false;
        bool sawRetryable5xx = false;

        std::vector<Endpoint> endpoints;
        endpoints.push_back(primary);
        if (!fallback.host.empty() && fallback.key != primary.key) endpoints.push_back(fallback);

        for (const Endpoint& ep : endpoints) {
            Security::KalshiSigner::Headers hdrs;
            std::string signErr;
            const std::string signPath = ep.prefix + fullEndpoint;
            if (!signer_.signRequest(method, signPath, hdrs, 0, &signErr)) {
                if (error) *error = signErr;
                return false;
            }

            std::string extra = "KALSHI-ACCESS-KEY: " + hdrs.keyId + "\r\n" +
                                "KALSHI-ACCESS-TIMESTAMP: " + hdrs.timestamp + "\r\n" +
                                "KALSHI-ACCESS-SIGNATURE: " + hdrs.signature + "\r\n";

            DWORD status = 0;
            std::string respBody;
            std::string httpErr;
            const std::string pathAndQuery = signPath + fullQuery;
            const bool httpOk = rawHttp(ep, method, pathAndQuery, body, extra, status, respBody, &httpErr);
            if (!httpOk) {
                sawNetwork = true;
                lastError = httpErr.empty() ? "Network error contacting Kalshi." : httpErr;
                continue;
            }
            if (status == 429) {
                saw429 = true;
                lastError = "HTTP 429 rate limited by Kalshi.";
                break;
            }
            if (status >= 200 && status < 300) {
                if (respBody.empty()) {
                    out = nlohmann::json::object();
                    return true;
                }
                out = nlohmann::json::parse(respBody, nullptr, false);
                if (out.is_discarded()) {
                    if (error) *error = "Kalshi returned invalid JSON for " + endpoint;
                    return false;
                }
                return true;
            }
            if (status >= 500) {
                sawRetryable5xx = true;
                lastError = extractApiError(respBody, status);
                continue;
            }
            if (error) *error = extractApiError(respBody, status);
            return false;
        }

        // Never assume a Retry-After header: exponential backoff + jitter.
        if (attempt < 4 && (saw429 || sawNetwork || sawRetryable5xx)) {
            int baseMs = saw429 ? 300 : 180;
            int delayMs = baseMs * (1 << attempt);
            delayMs = std::min(delayMs, 4500);
            const int jitter = std::atoi(randomJitterHex(saw429 ? 300 : 160).c_str());
            std::this_thread::sleep_for(std::chrono::milliseconds(delayMs + jitter));
            continue;
        }
        break;
    }

    if (error) *error = lastError;
    return false;
}

bool KalshiClient::parseMarket(const nlohmann::json& j, MarketQuote& out) const {
    if (!j.is_object()) return false;
    MarketQuote m;
    m.ticker = jsonString(j, "ticker");
    if (m.ticker.empty()) return false;
    m.eventTicker = jsonString(j, "event_ticker");
    m.seriesTicker = jsonString(j, "series_ticker");
    if (m.seriesTicker.empty() && !m.eventTicker.empty()) {
        const size_t dash = m.eventTicker.find('-');
        m.seriesTicker = (dash == std::string::npos) ? m.eventTicker : m.eventTicker.substr(0, dash);
    }
    if (m.seriesTicker.empty()) {
        const size_t dash = m.ticker.find('-');
        m.seriesTicker = (dash == std::string::npos) ? m.ticker : m.ticker.substr(0, dash);
    }
    m.title = jsonString(j, "title");
    if (m.title.empty()) m.title = jsonString(j, "yes_sub_title");
    if (m.title.empty()) m.title = m.ticker;
    m.category = jsonString(j, "category");
    if (m.category.empty()) m.category = "All Categories";
    m.status = jsonString(j, "status");
    m.result = jsonString(j, "result");
    m.strikeType = jsonString(j, "strike_type");

    m.closeTimeMs = timestampFieldMs(j, { "close_time", "expected_expiration_time", "latest_expiration_time",
                                          "expiration_time", "close_ts", "expiration_ts" });
    m.openTimeMs = timestampFieldMs(j, { "open_time", "open_ts" });
    m.updatedMs = App::nowMs();

    // Strike: explicit floor/cap/strike fields, then a ticker suffix fallback.
    double strike = 0.0;
    bool hasStrike = false;
    for (const char* key : { "floor_strike", "cap_strike", "strike", "custom_strike" }) {
        auto it = j.find(key);
        if (it == j.end() || it->is_null()) continue;
        double v = 0.0;
        if (parseFlexibleDouble(*it, v) && v > 0.0) {
            strike = v;
            hasStrike = true;
            break;
        }
    }
    if (!hasStrike) {
        const double v = parseStrikeFromTicker(m.ticker);
        if (v > 0.0) {
            strike = v;
            hasStrike = true;
        }
    }
    m.strike = strike;
    m.hasStrike = hasStrike;

    // Dual-format quotes: legacy cents + *_dollars / *_fp.
    double yb = 0.0, ya = 0.0, nb = 0.0, na = 0.0, lp = 0.0;
    bool hasYb = priceCents(j, "yes_bid", yb);
    bool hasYa = priceCents(j, "yes_ask", ya);
    bool hasNb = priceCents(j, "no_bid", nb);
    bool hasNa = priceCents(j, "no_ask", na);
    bool hasLp = priceCents(j, "last_price", lp);

    if (!hasYb && hasYa && hasNb) { yb = 100.0 - nb; hasYb = true; }
    if (!hasYb && hasYa && hasNa) { yb = 100.0 - na; hasYb = true; }
    if (!hasYa && hasYb && hasNb) { ya = 100.0 - nb; hasYa = true; }
    if (!hasYa && hasYb && hasNa) { ya = 100.0 - na; hasYa = true; }
    if (!hasNb && hasYb) { nb = 100.0 - ya; if (nb > 0.0) hasNb = true; }
    if (!hasNa && hasYa) { na = 100.0 - yb; if (na > 0.0) hasNa = true; }
    if (!hasNb && hasNa) { nb = 100.0 - na; if (nb > 0.0) hasNb = true; }
    if (!hasNa && hasNb) { na = 100.0 - nb; if (na > 0.0) hasNa = true; }

    m.yesBid = std::clamp(yb, 0.0, 100.0);
    m.yesAsk = std::clamp(ya, 0.0, 100.0);
    m.noBid = std::clamp(nb, 0.0, 100.0);
    m.noAsk = std::clamp(na, 0.0, 100.0);
    m.lastPrice = std::clamp(lp, 0.0, 100.0);
    m.hasQuote = (m.yesBid > 0.0 && m.yesAsk > 0.0 && m.yesAsk > m.yesBid && m.yesAsk <= 100.0);

    countValue(j, "volume", m.volume);
    countValue(j, "volume_24h", m.volume24h);
    countValue(j, "open_interest", m.openInterest);
    double liqDollars = 0.0;
    if (moneyDollars(j, "liquidity", liqDollars)) m.liquidity = liqDollars;
    else countValue(j, "liquidity", m.liquidity);

    double feeMult = 1.0;
    if (auto it = j.find("fee_multiplier"); it != j.end() && !it->is_null() && parseFlexibleDouble(*it, feeMult) && feeMult > 0.0) {
        m.feeMultiplier = feeMult;
    }

    out = std::move(m);
    return true;
}

bool KalshiClient::parseOrder(const nlohmann::json& j, OrderRecord& out) const {
    if (!j.is_object()) return false;
    OrderRecord o;
    o.orderId = jsonString(j, "order_id");
    o.clientOrderId = jsonString(j, "client_order_id");
    o.ticker = jsonString(j, "ticker");
    o.side = jsonString(j, "side");
    o.action = jsonString(j, "action");
    o.status = jsonString(j, "status");
    o.type = jsonString(j, "type");
    if (o.side.empty()) o.side = "yes";

    double p = 0.0;
    if (o.side == "yes") {
        if (!priceCents(j, "yes_price", p)) priceCents(j, "price", p);
    } else {
        if (!priceCents(j, "no_price", p)) priceCents(j, "price", p);
    }
    o.priceCents = std::clamp(p, 0.0, 100.0);

    countValue(j, "count", o.count);
    if (!countValue(j, "remaining_count", o.remainingCount)) o.remainingCount = o.count;
    double d = 0.0;
    if (moneyDollars(j, "taker_fill_cost", d)) o.takerFillCostUSD = d;
    if (moneyDollars(j, "maker_fill_cost", d)) o.makerFillCostUSD = d;
    o.createdMs = timestampFieldMs(j, { "created_time", "created_ts", "ts" });
    if (o.createdMs == 0) o.createdMs = App::nowMs();
    out = std::move(o);
    return !(out.orderId.empty() && out.clientOrderId.empty());
}

nlohmann::json KalshiClient::buildOrderJson(const OrderRequest& req) {
    nlohmann::json j;
    j["ticker"] = req.ticker;
    j["client_order_id"] = req.clientOrderId;
    j["side"] = req.side;
    j["action"] = req.action;
    j["count"] = std::max(1, req.count);
    j["type"] = req.type.empty() ? "limit" : req.type;
    const int price = static_cast<int>(std::lround(std::clamp(req.priceCents, 1.0, 99.0)));
    if (req.side == "yes") j["yes_price"] = price;
    else j["no_price"] = price;
    return j;
}

bool KalshiClient::testConnection(BalanceSnapshot& outBalance, std::string* error) {
    std::string err;
    BalanceSnapshot snap;
    if (!refreshBalance(snap, &err)) {
        connected_.store(false, std::memory_order_release);
        if (state_) state_->connected.store(false, std::memory_order_release);
        if (error) *error = err;
        return false;
    }
    std::string feeErr;
    refreshFeeTiers(&feeErr); // Non-fatal: defaults remain 1.0 taker / 0.0 maker.
    connected_.store(true, std::memory_order_release);
    if (state_) {
        state_->connected.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(state_->dataMutex);
            state_->hasKalshiFeed = true;
        }
        state_->addLog("INFO", "Kalshi live connection verified. Cash: $" + std::to_string(snap.availableCashUSD));
        state_->setNotice("Connected to Kalshi live API.", "INFO");
    }
    outBalance = snap;
    return true;
}

bool KalshiClient::refreshBalance(BalanceSnapshot& out, std::string* error) {
    nlohmann::json root;
    if (!requestJson("GET", "/portfolio/balance", "", "", root, error)) return false;

    BalanceSnapshot b;
    double dollars = 0.0;
    bool ok = false;
    if (moneyDollars(root, "balance", dollars)) { b.availableCashUSD = dollars; ok = true; }
    if (moneyDollars(root, "available_cash", dollars)) { b.availableCashUSD = dollars; ok = true; }
    if (moneyDollars(root, "total_balance", dollars)) { b.totalBalanceUSD = dollars; }
    if (moneyDollars(root, "portfolio_value", dollars)) { b.portfolioValueUSD = dollars; }
    if (moneyDollars(root, "open_order_cost", dollars)) { b.openOrderCostUSD = dollars; }

    const int64_t ts = timestampFieldMs(root, { "updated_ts", "updated_time", "ts" });
    b.updatedMs = ts > 0 ? ts : App::nowMs();
    b.valid = ok;
    if (!ok) {
        if (error) *error = "Kalshi balance response did not contain balance or balance_dollars.";
        return false;
    }
    if (b.totalBalanceUSD <= 0.0) b.totalBalanceUSD = b.availableCashUSD;

    if (state_) {
        {
            std::lock_guard<std::mutex> lk(state_->dataMutex);
            state_->balance = b;
        }
        state_->bumpData();
    }
    out = b;
    return true;
}

bool KalshiClient::refreshFeeTiers(std::string* error) {
    nlohmann::json root;
    std::string err;
    if (!requestJson("GET", "/account/limits", "", "", root, &err)) {
        if (error) *error = err;
        return false;
    }

    double taker = 1.0;
    double maker = 0.0;
    bool foundTaker = false;
    std::string tier = "standard";

    std::function<void(const nlohmann::json&)> walk = [&](const nlohmann::json& node) {
        if (node.is_object()) {
            for (auto it = node.begin(); it != node.end(); ++it) {
                const std::string& key = it.key();
                if (key == "fee_multiplier" || key == "taker_fee_multiplier" || key == "taker_multiplier") {
                    double v = 0.0;
                    if (parseFlexibleDouble(it.value(), v) && v > 0.0) { taker = v; foundTaker = true; }
                } else if (key == "maker_fee_multiplier" || key == "maker_multiplier") {
                    double v = 0.0;
                    if (parseFlexibleDouble(it.value(), v) && v >= 0.0) maker = v;
                } else if (key == "usage_tier" || key == "tier" || key == "fee_tier") {
                    if (it.value().is_string()) tier = it.value().get<std::string>();
                    else if (it.value().is_number_integer()) tier = std::to_string(it.value().get<long long>());
                } else if (key == "limits" && it.value().is_object()) {
                    walk(it.value());
                }
            }
        }
    };
    walk(root);

    if (state_) {
        {
            std::lock_guard<std::mutex> lk(state_->dataMutex);
            state_->fees.accountTakerMultiplier = foundTaker ? taker : state_->fees.accountTakerMultiplier;
            state_->fees.accountMakerMultiplier = maker;
            state_->fees.accountTier = tier;
            state_->fees.valid = true;
            state_->fees.updatedMs = App::nowMs();
        }
        state_->bumpData();
    }
    return true;
}

bool KalshiClient::refreshSeriesFee(const std::string& seriesTicker, std::string* error) {
    if (seriesTicker.empty()) return false;
    nlohmann::json root;
    if (!requestJson("GET", "/series/" + urlEncode(seriesTicker), "", "", root, error)) return false;

    const nlohmann::json* series = &root;
    if (root.is_object() && root.contains("series") && root["series"].is_object()) series = &root["series"];

    double taker = 1.0;
    double maker = 0.0;
    bool hasTaker = false;
    bool hasMaker = false;
    if (series->is_object()) {
        for (const char* key : { "fee_multiplier", "taker_fee_multiplier", "taker_multiplier" }) {
            if (auto it = series->find(key); it != series->end()) {
                double v = 0.0;
                if (parseFlexibleDouble(*it, v) && v > 0.0) { taker = v; hasTaker = true; }
            }
        }
        for (const char* key : { "maker_fee_multiplier", "maker_multiplier" }) {
            if (auto it = series->find(key); it != series->end()) {
                double v = 0.0;
                if (parseFlexibleDouble(*it, v) && v >= 0.0) { maker = v; hasMaker = true; }
            }
        }
    }

    if (state_ && (hasTaker || hasMaker)) {
        {
            std::lock_guard<std::mutex> lk(state_->dataMutex);
            if (hasTaker) state_->fees.seriesTakerMultiplier[seriesTicker] = taker;
            if (hasMaker) state_->fees.seriesMakerMultiplier[seriesTicker] = maker;
            state_->fees.updatedMs = App::nowMs();
        }
        state_->bumpData();
    }
    return true;
}

bool KalshiClient::refreshPositions(std::string* error) {
    nlohmann::json root;
    if (!requestJson("GET", "/portfolio/positions", "limit=200", "", root, error)) return false;

    std::vector<Position> out;
    if (root.is_object() && root.contains("market_positions") && root["market_positions"].is_array()) {
        for (const auto& item : root["market_positions"]) {
            if (!item.is_object()) continue;
            Position p;
            p.ticker = jsonString(item, "ticker");
            if (p.ticker.empty()) continue;
            double signedPos = 0.0;
            if (!countValue(item, "position", signedPos)) continue;
            if (std::fabs(signedPos) < 1e-9) continue;
            p.side = (signedPos >= 0.0) ? "yes" : "no";
            p.contracts = std::fabs(signedPos);

            double avgDollars = 0.0;
            bool hasAvg = moneyDollars(item, "average_price", avgDollars) ||
                          moneyDollars(item, "avg_price", avgDollars) ||
                          moneyDollars(item, "entry_price", avgDollars);
            p.avgPriceUSD = hasAvg ? avgDollars : 0.0;

            double exposure = 0.0;
            if (moneyDollars(item, "market_exposure", exposure)) {
                p.marketExposureUSD = exposure;
                if (!hasAvg && p.contracts > 0.0 && exposure > 0.0) {
                    p.avgPriceUSD = std::clamp(exposure / p.contracts, 0.0, 1.0);
                }
            }
            moneyDollars(item, "realized_pnl", p.realizedPnlUSD);
            moneyDollars(item, "fees_paid", p.feesPaidUSD);
            double resting = 0.0;
            if (countValue(item, "resting_orders_count", resting)) p.restingOrders = static_cast<int>(resting);
            p.lastUpdatedMs = timestampFieldMs(item, { "last_updated_ts", "last_updated_time", "updated_ts" });
            out.push_back(std::move(p));
        }
    }

    if (state_) {
        {
            std::lock_guard<std::mutex> lk(state_->dataMutex);
            state_->positions = std::move(out);
        }
        state_->bumpData();
    }
    return true;
}

bool KalshiClient::refreshFills(std::string* error) {
    nlohmann::json root;
    if (!requestJson("GET", "/portfolio/fills", "limit=200", "", root, error)) return false;

    std::vector<Fill> out;
    if (root.is_object() && root.contains("fills") && root["fills"].is_array()) {
        for (const auto& item : root["fills"]) {
            if (!item.is_object()) continue;
            Fill f;
            f.tradeId = jsonString(item, "trade_id");
            if (f.tradeId.empty()) f.tradeId = jsonString(item, "fill_id");
            f.orderId = jsonString(item, "order_id");
            f.ticker = jsonString(item, "ticker");
            f.side = jsonString(item, "side");
            if (f.side.empty()) f.side = "yes";
            f.action = jsonString(item, "action");
            if (f.action.empty()) f.action = "buy";
            if (f.tradeId.empty()) f.tradeId = f.orderId + ":" + std::to_string(timestampFieldMs(item, { "created_time", "created_ts", "ts" }));

            double cents = 0.0;
            bool hasPrice = false;
            if (f.side == "yes") hasPrice = priceCents(item, "yes_price", cents);
            else hasPrice = priceCents(item, "no_price", cents);
            if (!hasPrice) hasPrice = priceCents(item, "price", cents);
            f.priceUSD = hasPrice ? std::clamp(cents / 100.0, 0.0, 1.0) : 0.0;

            countValue(item, "count", f.count);
            double feeDollars = 0.0;
            if (moneyDollars(item, "fee_cost", feeDollars) ||
                moneyDollars(item, "fee_paid", feeDollars) ||
                moneyDollars(item, "fees_paid", feeDollars)) {
                f.feeUSD = feeDollars;
            }
            f.isTaker = jsonBool(item, "is_taker", false);
            f.createdMs = timestampFieldMs(item, { "created_time", "created_ts", "ts" });
            if (f.createdMs == 0) f.createdMs = App::nowMs();
            out.push_back(std::move(f));
        }
    }

    if (db_) {
        for (const auto& f : out) db_->enqueueFill(f);
    }
    if (state_) {
        {
            std::lock_guard<std::mutex> lk(state_->dataMutex);
            state_->fills = out;
            if (state_->fills.size() > 1000) {
                state_->fills.erase(state_->fills.begin(), state_->fills.end() - 1000);
            }
        }
        state_->bumpData();
    }
    return true;
}

bool KalshiClient::refreshSettlements(std::string* error) {
    nlohmann::json root;
    if (!requestJson("GET", "/portfolio/settlements", "limit=200", "", root, error)) return false;

    std::vector<Settlement> out;
    if (root.is_object() && root.contains("settlements") && root["settlements"].is_array()) {
        for (const auto& item : root["settlements"]) {
            if (!item.is_object()) continue;
            Settlement s;
            s.ticker = jsonString(item, "ticker");
            s.marketResult = jsonString(item, "market_result");
            double d = 0.0;
            if (moneyDollars(item, "revenue", d)) s.revenueUSD = d;
            if (moneyDollars(item, "fee_cost", d) || moneyDollars(item, "fees_paid", d)) s.feeCostUSD = d;
            countValue(item, "yes_count", s.yesCount);
            countValue(item, "no_count", s.noCount);
            s.settledMs = timestampFieldMs(item, { "settled_time", "settled_ts", "ts" });
            if (s.settledMs == 0) s.settledMs = App::nowMs();
            out.push_back(std::move(s));
        }
    }

    if (state_) {
        int resolvedTotal = 0;
        {
            std::lock_guard<std::mutex> lk(state_->dataMutex);
            state_->settlements = out;
            if (state_->settlements.size() > 500) {
                state_->settlements.erase(state_->settlements.begin(), state_->settlements.end() - 500);
            }
        }
        for (const auto& s : out) {
            const int n = state_->resolveCallouts(s.ticker, s.marketResult, s.settledMs);
            resolvedTotal += n;
        }
        if (resolvedTotal > 0 && db_) {
            std::vector<App::TradeCallout> changed;
            {
                std::lock_guard<std::mutex> lk(state_->dataMutex);
                for (const auto& c : state_->callouts) {
                    if (c.result != "OPEN") changed.push_back(c);
                }
            }
            for (const auto& c : changed) db_->enqueueCallout(c);
        }
        state_->bumpData();
    }
    return true;
}

bool KalshiClient::refreshOpenOrders(std::string* error) {
    nlohmann::json root;
    if (!requestJson("GET", "/portfolio/orders", "status=resting&limit=200", "", root, error)) return false;

    std::vector<OrderRecord> out;
    if (root.is_object() && root.contains("orders") && root["orders"].is_array()) {
        for (const auto& item : root["orders"]) {
            OrderRecord o;
            if (parseOrder(item, o)) out.push_back(std::move(o));
        }
    }
    if (state_) {
        {
            std::lock_guard<std::mutex> lk(state_->dataMutex);
            state_->orders = out;
        }
        state_->bumpData();
    }
    return true;
}

bool KalshiClient::refreshMarketsOpen(int maxPages, std::string* error) {
    std::vector<MarketQuote> all;
    std::unordered_map<std::string, double> seriesFees;
    std::string cursor;

    const int pageLimit = std::clamp(maxPages, 1, 50);
    for (int page = 0; page < pageLimit; ++page) {
        std::string query = "status=open&limit=1000";
        if (!cursor.empty()) query += "&cursor=" + urlEncode(cursor);
        nlohmann::json root;
        std::string err;
        if (!requestJson("GET", "/markets", query, "", root, &err)) {
            if (error) *error = err;
            if (!all.empty()) break;
            return false;
        }
        if (root.is_object() && root.contains("markets") && root["markets"].is_array()) {
            for (const auto& item : root["markets"]) {
                MarketQuote m;
                if (!parseMarket(item, m)) continue;
                if (m.feeMultiplier > 0.0 && std::fabs(m.feeMultiplier - 1.0) > 1e-9 && !m.seriesTicker.empty()) {
                    seriesFees[m.seriesTicker] = m.feeMultiplier;
                }
                all.push_back(std::move(m));
            }
        }
        cursor = jsonString(root, "cursor");
        if (cursor.empty()) break;
    }

    if (state_) {
        {
            std::lock_guard<std::mutex> lk(state_->dataMutex);
            state_->markets = std::move(all);
            for (const auto& kv : seriesFees) {
                state_->fees.seriesTakerMultiplier[kv.first] = kv.second;
            }
            state_->updateSelectedFromMarketsLocked();
            state_->hasKalshiFeed = !state_->markets.empty();
        }
        state_->bumpData();
    }
    return true;
}

bool KalshiClient::fetchOrderbook(const std::string& ticker, OrderBook& out, std::string* error) {
    if (ticker.empty()) return false;
    nlohmann::json root;
    if (!requestJson("GET", "/markets/" + urlEncode(ticker) + "/orderbook", "", "", root, error)) return false;

    OrderBook book;
    double bestYesBid = 0.0, bestYesBidSize = 0.0;
    double bestNoBid = 0.0, bestNoBidSize = 0.0;
    bool parsedAny = false;

    auto parseLevels = [&](const nlohmann::json& levels, bool pricesInDollars, double& bestPrice, double& bestSize) {
        if (!levels.is_array()) return;
        parsedAny = true;
        for (const auto& lvl : levels) {
            if (!lvl.is_array() || lvl.size() < 2) continue;
            double price = 0.0, size = 0.0;
            if (!parseFlexibleDouble(lvl[0], price) || !parseFlexibleDouble(lvl[1], size)) continue;
            if (size <= 0.0) continue;
            const double priceCentsVal = pricesInDollars ? price * 100.0 : price;
            if (priceCentsVal > bestPrice + 1e-6) {
                bestPrice = priceCentsVal;
                bestSize = size;
            } else if (std::fabs(priceCentsVal - bestPrice) <= 1e-6) {
                bestSize += size;
            }
        }
    };

    auto findBook = [&](const nlohmann::json& node) -> bool {
        if (!node.is_object()) return false;
        if (node.contains("yes_dollars") || node.contains("no_dollars")) {
            parseLevels(node.value("yes_dollars", nlohmann::json::array()), true, bestYesBid, bestYesBidSize);
            parseLevels(node.value("no_dollars", nlohmann::json::array()), true, bestNoBid, bestNoBidSize);
            return true;
        }
        if (node.contains("yes") || node.contains("no")) {
            parseLevels(node.value("yes", nlohmann::json::array()), false, bestYesBid, bestYesBidSize);
            parseLevels(node.value("no", nlohmann::json::array()), false, bestNoBid, bestNoBidSize);
            return true;
        }
        return false;
    };

    bool found = false;
    if (root.is_object()) {
        if (root.contains("orderbook_fp")) found = findBook(root["orderbook_fp"]);
        if (!found && root.contains("orderbook")) found = findBook(root["orderbook"]);
        if (!found) found = findBook(root);
    }
    if (!found) {
        if (error) *error = "Orderbook response did not contain orderbook or orderbook_fp.";
        return false;
    }

    book.yesBid = std::clamp(bestYesBid, 0.0, 100.0);
    book.noBid = std::clamp(bestNoBid, 0.0, 100.0);
    book.yesBidSize = bestYesBidSize;
    book.noBidSize = bestNoBidSize;

    // Kalshi's reciprocal book is bid-only:
    //   yes_ask = 1.00 - highest NO bid
    //   no_ask  = 1.00 - highest YES bid
    book.yesAsk = (book.noBid > 0.0) ? (100.0 - book.noBid) : 0.0;
    book.noAsk = (book.yesBid > 0.0) ? (100.0 - book.yesBid) : 0.0;
    book.yesAskSize = book.noBidSize;
    book.noAskSize = book.yesBidSize;
    book.fetchedAtMs = App::nowMs();
    book.valid = (book.yesBid > 0.0 && book.noBid > 0.0 && book.yesAsk > book.yesBid + 1e-6 &&
                  book.yesAsk <= 100.0 && book.noAsk <= 100.0);

    {
        std::lock_guard<std::mutex> lk(bookMutex_);
        CachedBook cb;
        cb.book = book;
        cb.fetchedAtMs = book.fetchedAtMs;
        bookCache_[ticker] = cb;
    }
    out = book;
    return true;
}

bool KalshiClient::getCachedOrderbook(const std::string& ticker, int64_t maxAgeMs, OrderBook& out) const {
    std::lock_guard<std::mutex> lk(bookMutex_);
    auto it = bookCache_.find(ticker);
    if (it == bookCache_.end()) return false;
    const int64_t age = App::nowMs() - it->second.fetchedAtMs;
    if (age > maxAgeMs) return false;
    out = it->second.book;
    return true;
}

bool KalshiClient::getOrderbook(const std::string& ticker,
                                int64_t maxAgeMs,
                                OrderBook& out,
                                bool allowFetch,
                                std::string* error) {
    if (getCachedOrderbook(ticker, maxAgeMs, out)) return true;
    if (!allowFetch) {
        if (error) *error = "No fresh cached orderbook.";
        return false;
    }
    std::lock_guard<std::mutex> fetchLock(bookFetchMutex_);
    if (getCachedOrderbook(ticker, maxAgeMs, out)) return true;
    return fetchOrderbook(ticker, out, error);
}

void KalshiClient::invalidateOrderbookCache() {
    std::lock_guard<std::mutex> lk(bookMutex_);
    bookCache_.clear();
}

bool KalshiClient::createOrder(const OrderRequest& req, OrderRecord& out, std::string* error) {
    OrderRequest r = req;
    if (r.clientOrderId.empty()) r.clientOrderId = uuidV4(); // every POST carries a fresh UUIDv4
    const nlohmann::json body = buildOrderJson(r);
    nlohmann::json root;
    if (!requestJson("POST", "/portfolio/orders", "", body.dump(), root, error)) return false;

    const nlohmann::json* obj = &root;
    if (root.is_object() && root.contains("order") && root["order"].is_object()) obj = &root["order"];
    OrderRecord rec;
    if (!parseOrder(*obj, rec)) {
        if (error) *error = "Kalshi create-order response did not contain an order.";
        return false;
    }
    if (rec.orderId.empty()) rec.orderId = jsonString(*obj, "order_id");
    if (rec.clientOrderId.empty()) rec.clientOrderId = r.clientOrderId;
    rec.ticker = r.ticker;
    rec.side = r.side;
    rec.action = r.action;
    rec.priceCents = r.priceCents;
    rec.count = static_cast<double>(std::max(1, r.count));
    rec.strategy = r.strategy;
    rec.isAuto = r.isAuto;
    if (rec.createdMs == 0) rec.createdMs = App::nowMs();

    if (state_) {
        {
            std::lock_guard<std::mutex> lk(state_->dataMutex);
            bool replaced = false;
            for (auto& existing : state_->orders) {
                if ((!rec.orderId.empty() && existing.orderId == rec.orderId) ||
                    (!rec.clientOrderId.empty() && existing.clientOrderId == rec.clientOrderId)) {
                    existing = rec;
                    replaced = true;
                    break;
                }
            }
            if (!replaced) state_->orders.push_back(rec);
        }
        state_->bumpData();
    }
    out = rec;
    return true;
}

bool KalshiClient::cancelOrder(const std::string& orderId, std::string* error) {
    if (orderId.empty()) {
        if (error) *error = "Order ID is empty.";
        return false;
    }
    nlohmann::json root;
    if (!requestJson("DELETE", "/portfolio/orders/" + urlEncode(orderId), "", "", root, error)) return false;

    if (state_) {
        {
            std::lock_guard<std::mutex> lk(state_->dataMutex);
            state_->orders.erase(std::remove_if(state_->orders.begin(), state_->orders.end(),
                                                [&](const OrderRecord& o) { return o.orderId == orderId; }),
                                 state_->orders.end());
        }
        state_->bumpData();
    }
    return true;
}

} // namespace XenosAI::Net
