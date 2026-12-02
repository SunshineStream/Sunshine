/**
 * @file tests/unit/test_httpcommon.cpp
 * @brief Test src/httpcommon.*.
 */
// test includes
#include "../tests_common.h"
#include "../tests_log_checker.h"

// standard includes
#include <format>

// lib includes
#include <curl/curl.h>

// local includes
#include <src/httpcommon.h>

struct UrlEscapeTest: BaseTest, testing::WithParamInterface<std::tuple<std::string, std::string>> {};

TEST_P(UrlEscapeTest, Run) {
  const auto &[input, expected] = GetParam();
  ASSERT_EQ(http::url_escape(input), expected);
}

INSTANTIATE_TEST_SUITE_P(
  UrlEscapeTests,
  UrlEscapeTest,
  testing::Values(
    std::make_tuple("igdb_0123456789", "igdb_0123456789"),
    std::make_tuple("../../../", "..%2F..%2F..%2F"),
    std::make_tuple("..*\\", "..%2A%5C")
  )
);

struct UrlGetHostTest: BaseTest, testing::WithParamInterface<std::tuple<std::string, std::string>> {};

TEST_P(UrlGetHostTest, Run) {
  const auto &[input, expected] = GetParam();
  ASSERT_EQ(http::url_get_host(input), expected);
}

INSTANTIATE_TEST_SUITE_P(
  UrlGetHostTests,
  UrlGetHostTest,
  testing::Values(
    std::make_tuple("https://images.igdb.com/example.txt", "images.igdb.com"),
    std::make_tuple("http://localhost:8080", "localhost"),
    std::make_tuple("nonsense!!}{::", "")
  )
);

struct DownloadFileTest: BaseTest, testing::WithParamInterface<std::tuple<std::string, std::string>> {};

TEST_P(DownloadFileTest, Run) {
  const auto &[url, filename] = GetParam();
  const std::string test_dir = platf::appdata().string() + "/tests/";
  std::string path = test_dir + filename;
  ASSERT_TRUE(http::download_file(url, path, CURL_SSLVERSION_TLSv1_0));
}

#ifdef SUNSHINE_BUILD_FLATPAK
// requires running `npm run serve` prior to running the tests
constexpr const char *URL_1 = "http://0.0.0.0:3000/hello.txt";
constexpr const char *URL_2 = "http://0.0.0.0:3000/hello-redirect.txt";
constexpr const char *URL_NOT_FOUND = "http://0.0.0.0:3000/missing.txt";  // NOSONAR(cpp:S5332): local `npm run serve` test server only serves plain HTTP.
#else
constexpr const char *URL_1 = "https://httpbin.org/base64/aGVsbG8h";
constexpr const char *URL_2 = "https://httpbin.org/redirect-to?url=/base64/aGVsbG8h";
constexpr const char *URL_NOT_FOUND = "https://httpbin.org/status/404";
#endif

INSTANTIATE_TEST_SUITE_P(
  DownloadFileTests,
  DownloadFileTest,
  testing::Values(
    std::make_tuple(URL_1, "hello.txt"),
    std::make_tuple(URL_2, "hello-redirect.txt")
  )
);

TEST(DownloadFileErrorTest, FailsOnHttpErrorStatus) {
  const std::string path = platf::appdata().string() + "/tests/missing.txt";
  EXPECT_FALSE(http::download_file(URL_NOT_FOUND, path, CURL_SSLVERSION_TLSv1_0));
  // libcurl 8.7.x reports an HTTP/2 error status as CURLE_RECV_ERROR (curl/curl#13411, fixed in 8.8.0)
  const curl_version_info_data *curl_info = curl_version_info(CURLVERSION_NOW);
  const bool http2_recv_error = curl_info->version_num >= 0x080700 && curl_info->version_num < 0x080800 && (curl_info->features & CURL_VERSION_HTTP2) != 0;
  const CURLcode expected_code = http2_recv_error ? CURLE_RECV_ERROR : CURLE_HTTP_RETURNED_ERROR;
  const std::string expected = std::format("Couldn't download [{}, code:{}]", URL_NOT_FOUND, static_cast<int>(expected_code));
  EXPECT_TRUE(log_checker::line_contains("test_sunshine.log", expected));
}
