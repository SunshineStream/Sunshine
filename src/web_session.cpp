/**
 * @file src/web_session.cpp
 * @brief Signing and validation for Web UI session cookies.
 */

// standard includes
#include <algorithm>
#include <format>
#include <span>

// lib includes
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

// local includes
#include "web_session.h"

namespace confighttp {
  namespace {
    constexpr std::size_t max_sessions = 64;  ///< Bound memory even when a client repeatedly logs in.

    /**
     * @brief Encode a fixed-size JWT component using unpadded base64url.
     * @param data Bytes to encode.
     * @return Encoded component.
     */
    std::string base64url(std::span<const unsigned char> data) {
      std::string encoded(4 * ((data.size() + 2) / 3) + 1, '\0');
      const int length = EVP_EncodeBlock(reinterpret_cast<unsigned char *>(encoded.data()), data.data(), static_cast<int>(data.size()));
      encoded.resize(length);
      while (encoded.ends_with('=')) {
        encoded.pop_back();
      }
      std::ranges::replace(encoded, '+', '-');
      std::ranges::replace(encoded, '/', '_');
      return encoded;
    }

    /**
     * @brief Compute the HS256 signature over the exact JWT signing input.
     * @param key Process-local signing key.
     * @param input Encoded header and payload separated by a dot.
     * @return Encoded signature or no value on failure.
     */
    std::optional<std::string> sign(std::span<const unsigned char> key, std::string_view input) {
      std::array<unsigned char, EVP_MAX_MD_SIZE> digest;
      unsigned int length = 0;
      if (!HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()), reinterpret_cast<const unsigned char *>(input.data()), input.size(), digest.data(), &length)) {
        return std::nullopt;
      }
      return base64url({digest.data(), length});
    }
  }  // namespace

  std::optional<std::string> web_sessions_t::issue(clock::time_point now) {
    std::scoped_lock lock(mutex);
    std::erase_if(active, [now](const auto &session) {
      return session.expires <= now;
    });
    std::array<unsigned char, 16> nonce;
    if ((active.empty() && RAND_bytes(key.data(), key.size()) != 1) || RAND_bytes(nonce.data(), nonce.size()) != 1) {
      return std::nullopt;
    }

    const auto expires = std::chrono::floor<std::chrono::seconds>(now + lifetime);
    const auto claims = std::format(R"({{"exp":{},"jti":"{}"}})", expires.time_since_epoch().count(), base64url(nonce));
    // Fixed header {"alg":"HS256","typ":"JWT"}.
    const auto input = "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9." + base64url({reinterpret_cast<const unsigned char *>(claims.data()), claims.size()});
    const auto signature = sign(key, input);
    if (!signature) {
      return std::nullopt;
    }
    if (active.size() == max_sessions) {
      active.pop_front();
    }
    active.push_back({input, expires});
    return input + "." + *signature;
  }

  bool web_sessions_t::valid(std::string_view token, clock::time_point now) {
    const auto separator = token.rfind('.');
    if (separator == std::string_view::npos) {
      return false;
    }
    const auto input = token.substr(0, separator);
    const auto signature = token.substr(separator + 1);
    std::scoped_lock lock(mutex);
    const auto session = std::ranges::find(active, input, &session_t::input);
    if (session == active.end() || session->expires <= now) {
      return false;
    }
    const auto expected = sign(key, input);
    return expected && expected->size() == signature.size() && CRYPTO_memcmp(expected->data(), signature.data(), signature.size()) == 0;
  }

  void web_sessions_t::revoke(std::string_view token) {
    const auto input = token.substr(0, token.rfind('.'));
    std::scoped_lock lock(mutex);
    std::erase_if(active, [input](const auto &session) {
      return session.input == input;
    });
  }

  void web_sessions_t::clear() {
    std::scoped_lock lock(mutex);
    active.clear();
    OPENSSL_cleanse(key.data(), key.size());
  }

  std::string_view session_cookie(std::string_view cookies) {
    std::optional<std::string_view> token;
    while (!cookies.empty()) {
      const auto end = cookies.find(';');
      auto field = cookies.substr(0, end);
      field.remove_prefix(std::min(field.find_first_not_of(" \t"), field.size()));
      const auto equals = field.find('=');
      if (equals != std::string_view::npos && field.substr(0, equals) == session_cookie_name) {
        if (token) {
          return {};
        }
        token = field.substr(equals + 1);
      }
      if (end == std::string_view::npos) {
        break;
      }
      cookies.remove_prefix(end + 1);
    }
    return token.value_or(std::string_view {});
  }
}  // namespace confighttp
