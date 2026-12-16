#include "security/KalshiSigner.hpp"

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/opensslv.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <vector>

namespace XenosAI::Security {

namespace {

std::string opensslError() {
    const unsigned long e = ERR_get_error();
    if (e == 0) return "OpenSSL error";
    char buf[256] = {};
    ERR_error_string_n(e, buf, sizeof(buf));
    return std::string(buf);
}

std::string base64Encode(const std::vector<unsigned char>& data) {
    if (data.empty()) return {};
    std::string out(4 * ((data.size() + 2) / 3), '\0');
    const int n = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()), data.data(), static_cast<int>(data.size()));
    if (n <= 0) return {};
    out.resize(static_cast<size_t>(n));
    return out;
}

} // namespace

KalshiSigner::~KalshiSigner() {
    clear();
}

void KalshiSigner::clear() {
    std::lock_guard<std::mutex> lk(mutex_);
    if (pkey_) {
        EVP_PKEY_free(pkey_);
        pkey_ = nullptr;
    }
    keyId_.clear();
    ed25519_ = false;
    rsa_ = false;
    ERR_clear_error();
}

bool KalshiSigner::load(const std::string& keyId, const std::string& privateKeyPem, std::string* error) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (pkey_) {
        EVP_PKEY_free(pkey_);
        pkey_ = nullptr;
    }
    ed25519_ = false;
    rsa_ = false;
    keyId_ = keyId;
    ERR_clear_error();

    if (keyId.empty()) {
        if (error) *error = "Kalshi API Key ID is empty.";
        return false;
    }
    if (privateKeyPem.empty()) {
        if (error) *error = "Kalshi private key PEM is empty.";
        return false;
    }

    BIO* bio = BIO_new_mem_buf(privateKeyPem.data(), static_cast<int>(privateKeyPem.size()));
    if (!bio) {
        if (error) *error = "BIO_new_mem_buf failed: " + opensslError();
        return false;
    }

    EVP_PKEY* key = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
    const std::string pemErr = (key == nullptr) ? opensslError() : std::string{};
    BIO_free(bio);
    if (!key) {
        if (error) *error = "PEM_read_bio_PrivateKey failed: " + pemErr;
        return false;
    }

#if OPENSSL_VERSION_NUMBER >= 0x30000000L
    const int type = EVP_PKEY_get_base_id(key);
#else
    const int type = EVP_PKEY_base_id(key);
#endif
    if (type == EVP_PKEY_ED25519) {
        ed25519_ = true;
    } else if (type == EVP_PKEY_RSA) {
        rsa_ = true;
    } else {
        EVP_PKEY_free(key);
        if (error) *error = "Unsupported Kalshi private key type. Use an Ed25519 or RSA PEM key.";
        return false;
    }

    pkey_ = key;
    return true;
}

bool KalshiSigner::isLoaded() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return pkey_ != nullptr;
}

std::string KalshiSigner::keyId() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return keyId_;
}

bool KalshiSigner::isEd25519() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return ed25519_;
}

bool KalshiSigner::isRsa() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return rsa_;
}

bool KalshiSigner::signRequest(const std::string& method,
                               const std::string& pathWithoutQuery,
                               Headers& out,
                               int64_t timestampMs,
                               std::string* error) const {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!pkey_) {
        if (error) *error = "Kalshi signer is not configured.";
        return false;
    }

    if (timestampMs <= 0) {
        using namespace std::chrono;
        timestampMs = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    }

    std::string m = method;
    std::transform(m.begin(), m.end(), m.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });

    std::string path = pathWithoutQuery;
    if (path.empty() || path[0] != '/') path.insert(path.begin(), '/');
    // Kalshi signs the path only; callers pass path_without_query already stripped of '?'.
    const size_t q = path.find('?');
    if (q != std::string::npos) path.resize(q);

    const std::string ts = std::to_string(timestampMs);
    const std::string message = ts + m + path;

    ERR_clear_error();
    EVP_MD_CTX* mdctx = EVP_MD_CTX_new();
    if (!mdctx) {
        if (error) *error = "EVP_MD_CTX_new failed: " + opensslError();
        return false;
    }

    bool ok = false;
    std::vector<unsigned char> sig;

    if (ed25519_) {
        size_t sigLen = 0;
        if (EVP_DigestSignInit(mdctx, nullptr, nullptr, nullptr, pkey_) != 1) {
            if (error) *error = "EVP_DigestSignInit(Ed25519) failed: " + opensslError();
        } else if (EVP_DigestSign(mdctx, nullptr, &sigLen, reinterpret_cast<const unsigned char*>(message.data()), message.size()) != 1) {
            if (error) *error = "EVP_DigestSign(Ed25519 length) failed: " + opensslError();
        } else {
            sig.resize(sigLen);
            if (EVP_DigestSign(mdctx, sig.data(), &sigLen, reinterpret_cast<const unsigned char*>(message.data()), message.size()) != 1) {
                if (error) *error = "EVP_DigestSign(Ed25519) failed: " + opensslError();
            } else {
                sig.resize(sigLen);
                ok = true;
            }
        }
    } else if (rsa_) {
        EVP_PKEY_CTX* pctx = nullptr;
        if (EVP_DigestSignInit(mdctx, &pctx, EVP_sha256(), nullptr, pkey_) != 1) {
            if (error) *error = "EVP_DigestSignInit(RSA-PSS) failed: " + opensslError();
        } else if (!pctx) {
            if (error) *error = "EVP_PKEY_CTX missing for RSA-PSS signing.";
        } else if (EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PSS_PADDING) <= 0) {
            if (error) *error = "EVP_PKEY_CTX_set_rsa_padding failed: " + opensslError();
        } else if (EVP_PKEY_CTX_set_rsa_pss_saltlen(pctx, RSA_PSS_SALTLEN_DIGEST) <= 0) {
            if (error) *error = "EVP_PKEY_CTX_set_rsa_pss_saltlen failed: " + opensslError();
        } else if (EVP_DigestSignUpdate(mdctx, message.data(), message.size()) != 1) {
            if (error) *error = "EVP_DigestSignUpdate failed: " + opensslError();
        } else {
            size_t sigLen = 0;
            if (EVP_DigestSignFinal(mdctx, nullptr, &sigLen) != 1) {
                if (error) *error = "EVP_DigestSignFinal(RSA-PSS length) failed: " + opensslError();
            } else {
                sig.resize(sigLen);
                if (EVP_DigestSignFinal(mdctx, sig.data(), &sigLen) != 1) {
                    if (error) *error = "EVP_DigestSignFinal(RSA-PSS) failed: " + opensslError();
                } else {
                    sig.resize(sigLen);
                    ok = true;
                }
            }
        }
    } else {
        if (error) *error = "Kalshi signer has no supported key loaded.";
    }

    EVP_MD_CTX_free(mdctx);
    if (!ok) return false;

    out.keyId = keyId_;
    out.timestamp = ts;
    out.signature = base64Encode(sig);
    if (out.signature.empty()) {
        if (error) *error = "Base64 encoding of the signature failed.";
        return false;
    }
    return true;
}

} // namespace XenosAI::Security
