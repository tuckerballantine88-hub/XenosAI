#include "security/DpapiVault.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincrypt.h>
#include <objbase.h>
#include <shlobj.h>
#include <knownfolders.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <vector>

namespace XenosAI::Security {

using App::AppConfig;

namespace {

const unsigned char kEntropy[] = {
    'X','e','n','o','s','A','I','.','v','a','u','l','t','.','v','1'
};

std::string base64Encode(const std::string& bytes) {
    static const char* table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((bytes.size() + 2) / 3) * 4);
    size_t i = 0;
    while (i + 2 < bytes.size()) {
        const unsigned int v = (static_cast<unsigned char>(bytes[i]) << 16) |
                               (static_cast<unsigned char>(bytes[i + 1]) << 8) |
                               static_cast<unsigned char>(bytes[i + 2]);
        out.push_back(table[(v >> 18) & 63]);
        out.push_back(table[(v >> 12) & 63]);
        out.push_back(table[(v >> 6) & 63]);
        out.push_back(table[v & 63]);
        i += 3;
    }
    if (i < bytes.size()) {
        const unsigned int b0 = static_cast<unsigned char>(bytes[i]);
        const bool two = (i + 1 < bytes.size());
        const unsigned int b1 = two ? static_cast<unsigned char>(bytes[i + 1]) : 0u;
        const unsigned int v = (b0 << 16) | (b1 << 8);
        out.push_back(table[(v >> 18) & 63]);
        out.push_back(table[(v >> 12) & 63]);
        out.push_back(two ? table[(v >> 6) & 63] : '=');
        out.push_back('=');
    }
    return out;
}

int b64Value(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

bool base64Decode(const std::string& text, std::string& out) {
    out.clear();
    int val = 0;
    int valb = -8;
    for (char c : text) {
        if (c == '=') break;
        if (std::isspace(static_cast<unsigned char>(c))) continue;
        const int d = b64Value(c);
        if (d < 0) return false;
        val = (val << 6) + d;
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<char>((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return true;
}

std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, out.data(), n, nullptr, nullptr);
    return out;
}

} // namespace

std::wstring DpapiVault::defaultDataDir() {
    PWSTR localAppData = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localAppData)) && localAppData) {
        std::wstring dir(localAppData);
        CoTaskMemFree(localAppData);
        dir += L"\\XenosAI";
        return dir;
    }
    wchar_t fallback[MAX_PATH * 2] = {};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", fallback, static_cast<DWORD>(std::size(fallback)));
    if (n > 0) return std::wstring(fallback, fallback + n) + L"\\XenosAI";
    return L".\\XenosAI";
}

std::wstring DpapiVault::defaultVaultPath() {
    return defaultDataDir() + L"\\config.vault";
}

bool DpapiVault::exists() const {
    std::error_code ec;
    return std::filesystem::exists(std::filesystem::path(defaultVaultPath()), ec);
}

bool DpapiVault::protect(const std::string& plain, std::string& outBase64, std::string* error) {
    DATA_BLOB inBlob{};
    inBlob.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(plain.data()));
    inBlob.cbData = static_cast<DWORD>(plain.size());

    DATA_BLOB entropyBlob{};
    entropyBlob.pbData = const_cast<BYTE*>(kEntropy);
    entropyBlob.cbData = static_cast<DWORD>(sizeof(kEntropy));

    DATA_BLOB outBlob{};
    if (!CryptProtectData(&inBlob, L"XenosAI encrypted configuration", &entropyBlob, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &outBlob)) {
        if (error) {
            char buf[96];
            std::snprintf(buf, sizeof(buf), "CryptProtectData failed (Win32 error %lu).", GetLastError());
            *error = buf;
        }
        return false;
    }
    std::string cipher(reinterpret_cast<const char*>(outBlob.pbData), outBlob.cbData);
    LocalFree(outBlob.pbData);
    outBase64 = base64Encode(cipher);
    return true;
}

bool DpapiVault::unprotect(const std::string& base64, std::string& outPlain, std::string* error) {
    std::string cipher;
    if (!base64Decode(base64, cipher)) {
        if (error) *error = "Vault data is not valid Base64.";
        return false;
    }
    if (cipher.empty()) {
        if (error) *error = "Vault is empty.";
        return false;
    }

    DATA_BLOB inBlob{};
    inBlob.pbData = reinterpret_cast<BYTE*>(cipher.data());
    inBlob.cbData = static_cast<DWORD>(cipher.size());

    DATA_BLOB entropyBlob{};
    entropyBlob.pbData = const_cast<BYTE*>(kEntropy);
    entropyBlob.cbData = static_cast<DWORD>(sizeof(kEntropy));

    DATA_BLOB outBlob{};
    if (!CryptUnprotectData(&inBlob, nullptr, &entropyBlob, nullptr, nullptr,
                            CRYPTPROTECT_UI_FORBIDDEN, &outBlob)) {
        if (error) {
            char buf[128];
            std::snprintf(buf, sizeof(buf), "CryptUnprotectData failed (Win32 error %lu).", GetLastError());
            *error = buf;
        }
        return false;
    }
    outPlain.assign(reinterpret_cast<const char*>(outBlob.pbData), outBlob.cbData);
    SecureZeroMemory(outBlob.pbData, outBlob.cbData);
    LocalFree(outBlob.pbData);
    return true;
}

bool DpapiVault::save(const AppConfig& config, std::string* error) const {
    try {
        nlohmann::json j;
        j["api_key_id"] = config.apiKeyId;
        j["private_key_pem"] = config.privateKeyPem;
        j["base_url"] = config.baseUrl;
        j["protected_floor_usd"] = std::max(App::kProtectedFloorDefaultUSD, config.protectedFloorUsd);
        j["smart_mode"] = config.smartMode;
        j["dark_mode"] = config.darkMode;
        j["onboarding_complete"] = config.onboardingComplete;

        const std::string plain = j.dump();
        std::string cipherB64;
        if (!protect(plain, cipherB64, error)) return false;

        const std::wstring vaultPath = defaultVaultPath();
        const std::filesystem::path p(vaultPath);
        std::error_code ec;
        if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);

        const std::wstring tmpPath = vaultPath + L".tmp";
        {
            std::ofstream out(std::filesystem::path(tmpPath), std::ios::binary | std::ios::trunc);
            if (!out) {
                if (error) *error = "Could not open the vault file for writing.";
                return false;
            }
            out.write(cipherB64.data(), static_cast<std::streamsize>(cipherB64.size()));
            if (!out.good()) {
                if (error) *error = "Failed while writing the encrypted vault file.";
                return false;
            }
        }
        if (!MoveFileExW(tmpPath.c_str(), vaultPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            DeleteFileW(tmpPath.c_str());
            if (error) {
                char buf[96];
                std::snprintf(buf, sizeof(buf), "MoveFileExW failed (Win32 error %lu).", GetLastError());
                *error = buf;
            }
            return false;
        }
        return true;
    } catch (const std::exception& e) {
        if (error) *error = std::string("Vault save exception: ") + e.what();
        return false;
    }
}

bool DpapiVault::load(AppConfig& out, std::string* error) const {
    try {
        const std::wstring vaultPath = defaultVaultPath();
        std::ifstream in(std::filesystem::path(vaultPath), std::ios::binary);
        if (!in) {
            if (error) *error = "No saved encrypted configuration was found.";
            return false;
        }
        std::ostringstream ss;
        ss << in.rdbuf();
        const std::string cipherB64 = ss.str();
        if (cipherB64.empty()) {
            if (error) *error = "The encrypted vault file is empty.";
            return false;
        }

        std::string plain;
        if (!unprotect(cipherB64, plain, error)) return false;

        const auto j = nlohmann::json::parse(plain);
        AppConfig cfg;
        cfg.apiKeyId = j.value("api_key_id", std::string{});
        cfg.privateKeyPem = j.value("private_key_pem", std::string{});
        cfg.baseUrl = j.value("base_url", std::string("https://external-api.kalshi.com/trade-api/v2"));
        cfg.protectedFloorUsd = std::max(App::kProtectedFloorDefaultUSD, j.value("protected_floor_usd", App::kProtectedFloorDefaultUSD));
        cfg.smartMode = j.value("smart_mode", true);
        cfg.darkMode = j.value("dark_mode", true);
        cfg.onboardingComplete = j.value("onboarding_complete", false);
        out = std::move(cfg);
        SecureZeroMemory(plain.data(), plain.size());
        return true;
    } catch (const std::exception& e) {
        if (error) *error = std::string("Vault load exception: ") + e.what();
        return false;
    }
}

bool DpapiVault::clear(std::string* error) const {
    const std::wstring vaultPath = defaultVaultPath();
    if (!DeleteFileW(vaultPath.c_str())) {
        const DWORD err = GetLastError();
        if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) {
            if (error) {
                char buf[96];
                std::snprintf(buf, sizeof(buf), "DeleteFileW failed (Win32 error %lu).", err);
                *error = buf;
            }
            return false;
        }
    }
    return true;
}

} // namespace XenosAI::Security
