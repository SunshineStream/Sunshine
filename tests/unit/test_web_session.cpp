/**
 * @file tests/unit/test_web_session.cpp
 * @brief Web UI session signing, expiration and revocation tests.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <chrono>
#include <string>

// lib includes
#include <nlohmann/json.hpp>
#include <Simple-Web-Server/crypto.hpp>

// local includes
#include <src/web_session.h>

using namespace std::chrono_literals;

namespace {
  /**
   * @brief Read a JWT component using an independent base64 decoder.
   * @param part Unpadded base64url component.
   * @return Decoded JSON.
   */
  nlohmann::json decode_part(std::string part) {
    std::ranges::replace(part, '-', '+');
    std::ranges::replace(part, '_', '/');
    part.append((4 - part.size() % 4) % 4, '=');
    return nlohmann::json::parse(SimpleWeb::Crypto::Base64::decode(part));
  }
}  // namespace

TEST(WebSession, SignsUniqueTokensWithAnAbsoluteExpiry) {
  confighttp::web_sessions_t sessions;
  const auto now = confighttp::web_sessions_t::clock::time_point {1700000000s};
  const auto token = sessions.issue(now);
  const auto other = sessions.issue(now);
  ASSERT_TRUE(token && other);
  EXPECT_NE(token, other);
  EXPECT_EQ(token->find_first_of("+/="), std::string::npos);
  const auto first = token->find('.');
  const auto last = token->rfind('.');
  ASSERT_NE(first, last);
  const auto header = decode_part(token->substr(0, first));
  EXPECT_EQ(header.at("alg"), "HS256");
  EXPECT_EQ(header.at("typ"), "JWT");
  const auto claims = decode_part(token->substr(first + 1, last - first - 1));
  EXPECT_EQ(claims.at("exp"), 1700028800);
  EXPECT_EQ(claims.at("jti").get<std::string>().size(), 22);
  EXPECT_TRUE(sessions.valid(*token, now + 8h - 1s));
  EXPECT_FALSE(sessions.valid(*token, now + 8h));
  EXPECT_TRUE(sessions.issue(now + 8h));
  EXPECT_FALSE(sessions.valid(*token, now + 1h));
}

TEST(WebSession, RejectsMalformedOrModifiedTokensAndOtherProcesses) {
  confighttp::web_sessions_t sessions;
  const auto token = sessions.issue();
  ASSERT_TRUE(token);
  EXPECT_FALSE(sessions.valid(""));
  EXPECT_FALSE(sessions.valid("x.y.z"));
  EXPECT_FALSE(sessions.valid(*token + ".extra"));
  EXPECT_FALSE(sessions.valid(token->substr(0, token->size() - 1)));
  EXPECT_FALSE(confighttp::web_sessions_t {}.valid(*token));
  for (std::size_t i = 0; i < token->size(); ++i) {
    auto modified = *token;
    modified[i] = modified[i] == 'A' ? 'B' : 'A';
    EXPECT_FALSE(sessions.valid(modified)) << i;
  }
}

TEST(WebSession, LogoutRevokesOnlyTheCurrentSessionAndCredentialChangesRevokeAll) {
  confighttp::web_sessions_t sessions;
  const auto first = sessions.issue();
  const auto second = sessions.issue();
  ASSERT_TRUE(first && second);
  sessions.revoke(*first);
  EXPECT_FALSE(sessions.valid(*first));
  EXPECT_TRUE(sessions.valid(*second));
  sessions.clear();
  EXPECT_FALSE(sessions.valid(*second));
  const auto next = sessions.issue();
  ASSERT_TRUE(next);
  EXPECT_TRUE(sessions.valid(*next));
}

TEST(WebSession, LimitsActiveSessionsByEvictingTheOldest) {
  confighttp::web_sessions_t sessions;
  const auto first = sessions.issue();
  const auto second = sessions.issue();
  ASSERT_TRUE(first && second);
  for (int i = 0; i < 63; ++i) {
    ASSERT_TRUE(sessions.issue());
  }
  EXPECT_FALSE(sessions.valid(*first));
  EXPECT_TRUE(sessions.valid(*second));
}

TEST(WebSession, RequiresAnUnambiguousExactCookieName) {
  using confighttp::session_cookie;
  EXPECT_EQ(session_cookie("__Host-Sunshine=abc"), "abc");
  EXPECT_EQ(session_cookie("a=1;  __Host-Sunshine=a.b.c; b=two"), "a.b.c");
  EXPECT_EQ(session_cookie("a=1;\t__Host-Sunshine=last"), "last");
  EXPECT_EQ(session_cookie("__Host-Sunshine-old=no; __Host-Sunshine=yes=ok"), "yes=ok");
  EXPECT_TRUE(session_cookie("__Host-Sunshine =abc").empty());
  EXPECT_TRUE(session_cookie("").empty());
  EXPECT_TRUE(session_cookie("other=__Host-Sunshine=abc; __Host-Sunshine-x=bad;  ").empty());
  EXPECT_TRUE(session_cookie("__Host-Sunshine").empty());
  EXPECT_TRUE(session_cookie("__Host-Sunshine=; __Host-Sunshine=duplicate").empty());
  EXPECT_TRUE(session_cookie("__Host-Sunshine=one; __Host-Sunshine=two").empty());
}
