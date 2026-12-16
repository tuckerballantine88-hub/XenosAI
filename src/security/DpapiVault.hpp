#pragma once

#include <string>

#include "app/AppState.hpp"

namespace XenosAI::Security {

class DpapiVault {
public:
    DpapiVault() = default;

    static std::wstring defaultVaultPath();
    static std::wstring defaultDataDir();

    bool exists() const;
    bool save(const App::AppConfig& config, std::string* error = nullptr) const;
    bool load(App::AppConfig& out, std::string* error = nullptr) const;
    bool clear(std::string* error = nullptr) const;

private:
    static bool protect(const std::string& plain, std::string& outBase64, std::string* error);
    static bool unprotect(const std::string& base64, std::string& outPlain, std::string* error);
};

} // namespace XenosAI::Security
