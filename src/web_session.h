/**
 * @file src/web_session.h
 * @brief Short-lived, revocable Web UI sessions.
 */
#pragma once

// standard includes
#include <array>
#include <chrono>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace confighttp {
  /**
   * @brief Manage signed JWTs for Sunshine's single Web UI account.
   *
   * Only tokens issued by this process can be used. Keep the exact unsigned
   * claims for active sessions so logout takes effect immediately and no
   * client-provided JSON, algorithm or expiry needs to be interpreted.
   */
  class web_sessions_t {
  public:
    using clock = std::chrono::system_clock;  ///< JWT NumericDate clock.
    static constexpr auto lifetime = std::chrono::hours(8);  ///< Absolute session lifetime.

    /**
     * @brief Start a session after credential verification.
     * @param now Issuance time.
     * @return Compact HS256 JWT, or no token on cryptographic failure.
     */
    std::optional<std::string> issue(clock::time_point now = clock::now());

    /**
     * @brief Check the signature, expiration and revocation state of a token.
     * @param token Compact JWT from the session cookie.
     * @param now Time at which to validate the session.
     * @return True only for an active session.
     */
    bool valid(std::string_view token, clock::time_point now = clock::now());

    /**
     * @brief Revoke one authenticated session.
     * @param token JWT presented at logout.
     */
    void revoke(std::string_view token);

    /** @brief Invalidate every session after a credential change. */
    void clear();

  private:
    struct session_t {
      std::string input;  ///< Encoded JWT header and claims, without the signature.
      clock::time_point expires;  ///< Same second as the signed exp claim.
    };

    std::mutex mutex;  ///< Protects active sessions and the signing key.
    std::array<unsigned char, 32> key {};  ///< Random HS256 key, never persisted.
    std::deque<session_t> active;  ///< Bounded in order of issuance.
  };

  /**
   * @brief Extract the exact session cookie without accepting ambiguous duplicates.
   * @param cookies Cookie request header.
   * @return Compact token, or an empty view if missing or ambiguous.
   */
  std::string_view session_cookie(std::string_view cookies);

  constexpr std::string_view session_cookie_name = "__Host-Sunshine";  ///< HTTPS-only host cookie.
}  // namespace confighttp
