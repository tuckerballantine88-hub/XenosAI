#pragma once

#include <cstdint>
#include <mutex>
#include <string>

#include <openssl/evp.h>

namespace XenosAI::Security {

class KalshiSigner {
public:
    struct Headers {
        std::string keyId;
        std::string timestamp;
        std::string signature;
    };

    KalshiSigner() = default;
    ~KalshiSigner();

    KalshiSigner(const KalshiSigner&) = delete;
    KalshiSigner& operator=(const KalshiSigner&) = delete;

    // Loads an unencrypted PEM private key. Supports Ed25519 and RSA keys.
    bool load(const std::string& keyId, const std::string& privateKeyPem, std::string* error = nullptr);
    void clear();

    bool isLoaded() const;
    std::string keyId() const;
    bool isEd25519() const;
    bool isRsa() const;

    // message = timestamp_ms + UPPER(method) + path_without_query
    bool signRequest(const std::string& method,
                     const std::string& pathWithoutQuery,
                     Headers& out,
                     int64_t timestampMs = 0,
                     std::string* error = nullptr) const;

private:
    mutable std::mutex mutex_;
    EVP_PKEY* pkey_ = nullptr;
    std::string keyId_;
    bool ed25519_ = false;
    bool rsa_ = false;
};

} // namespace XenosAI::Security
