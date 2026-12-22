/**
 * @file tests/unit/test_game_scanner.cpp
 * @brief Verify read-only discovery from Steam and Epic launcher manifests.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>

// lib includes
#include <boost/filesystem/operations.hpp>
#include <lizardbyte/common/env.h>

// local includes
#include <src/game_scanner.h>

namespace {
  namespace fs = std::filesystem;

  /**
   * @brief Isolate each scan in a newly created temporary directory.
   */
  class GameScannerTest: public BaseTest {
  private:
    fs::path library;  ///< Unique library containing only this test's manifests.

  protected:
    /** @brief Return the library reserved for this test. */
    const fs::path &folder() const {
      return library;
    }

    /**
     * @brief Reserve the directory before writing any fixtures.
     */
    void SetUp() override {
      BaseTest::SetUp();
      const auto path = fs::path {SUNSHINE_TEST_BIN_DIR} / boost::filesystem::unique_path("sunshine-scan-%%%%%%%%%%%%%%%%").string();
      ASSERT_TRUE(fs::create_directory(path));
      library = path;
    }

    /**
     * @brief Remove only the directory reserved by this test.
     */
    void TearDown() override {
      if (!library.empty()) {
        fs::remove_all(library);
      }
      BaseTest::TearDown();
    }
  };

  constexpr auto steam = R"("AppState"
{
  "appid" "42"
  "name" "Café \"Deluxe\""
  "StateFlags" "6"
  "InstalledDepots" { "123" { "name" "Ignore me" "appid" "2" } }
})";  ///< Installed game with an update available.

  constexpr auto epic = R"({"CatalogNamespace":"ns","CatalogItemId":"id-1","AppName":"App_1"})";  ///< Per-game Epic metadata.
  constexpr auto epic_uri = "com.epicgames.launcher://apps/ns%3Aid-1%3AApp_1?action=launch&silent=true";  ///< Expected launch URI.

  TEST_F(GameScannerTest, CombinesAvailableLibrariesAndKeepsFirstTitle) {
    const auto first = folder() / "Steam Library" / "steamapps";
    const auto second = folder() / "Manifests";
    fs::create_directories(first);
    fs::create_directory(second);
    std::ofstream(first / "appmanifest_42.acf") << steam;
    std::ofstream(second / "appmanifest_42.acf") << R"("AppState" { "appid" "42" "StateFlags" "4" "name" "Duplicate" })";
    std::ofstream(second / "game.item") << R"({"DisplayName":"Mars","CatalogNamespace":"ns","CatalogItemId":"id-1","AppName":"App_1"})";
    const auto games = game_scanner::scan_libraries({first, folder() / "offline", second, first});
    ASSERT_EQ(games.size(), 2);
    EXPECT_EQ(games.at("steam://rungameid/42"), "Café \"Deluxe\"");
    EXPECT_EQ(games.at(epic_uri), "Mars");
  }

  TEST_F(GameScannerTest, DoesNotRecurseOrFallBackFromInvalidPaths) {
    std::ofstream(folder() / "appmanifest_42.acf") << steam;
    auto invalid = folder();
    invalid += fs::path::value_type {};
    invalid += "suffix";
    EXPECT_TRUE(game_scanner::scan_libraries({{}, ".", invalid, folder() / "missing", folder() / "appmanifest_42.acf"}).empty());
    const auto parent = folder() / "parent";
    fs::create_directories(parent / "nested");
    std::ofstream(parent / "nested" / "appmanifest_42.acf") << steam;
    EXPECT_TRUE(game_scanner::scan_libraries({parent}).empty());
  }

  TEST_F(GameScannerTest, IncludesStandardSteamLibraryForHostAccount) {
#ifdef _WIN32
    const fs::path root = lizardbyte::common::get_env("ProgramFiles(x86)");
    const auto steamapps = root / "Steam/steamapps";
#elif defined(__APPLE__)
    const fs::path root = lizardbyte::common::get_env("HOME");
    const auto steamapps = root / "Library/Application Support/Steam/steamapps";
#else
    const fs::path root = lizardbyte::common::get_env("HOME");
    const auto steamapps = root / ".steam/steam/steamapps";
#endif
    const auto directories = game_scanner::default_directories();
    EXPECT_NE(std::ranges::find(directories, steamapps), directories.end());
  }

  TEST_F(GameScannerTest, ReadsSteamAndEpicAndDeduplicatesLaunchUris) {
    std::ofstream(folder() / "appmanifest_42.acf") << steam;
    for (const auto *filename : {"a.item", "b.item"}) {
      std::ofstream(folder() / filename) << R"({"DisplayName":"Epic Game","CatalogNamespace":"ns","CatalogItemId":"id-1","AppName":"App_1","LaunchExecutable":"ignored.exe","bIsIncompleteInstall":false})";
    }

    const auto games = game_scanner::scan(folder());
    ASSERT_EQ(games.size(), 2);
    EXPECT_EQ(games.at("steam://rungameid/42"), "Café \"Deluxe\"");
    EXPECT_EQ(games.at(epic_uri), "Epic Game");
  }

  TEST_F(GameScannerTest, ReadsPerGameEpicManifestOnlyInsideSelectedEgstore) {
    const auto game = folder() / "My Game";
    const auto metadata = game / ".egstore";
    fs::create_directories(metadata);
    std::ofstream(metadata / "game.mancpn") << epic;
    std::ofstream(game / "ignored.mancpn") << epic;

    EXPECT_TRUE(game_scanner::scan(game).empty());
    EXPECT_EQ(game_scanner::scan(metadata).at(epic_uri), "My Game");
  }

  TEST_F(GameScannerTest, RejectsIncompleteMalformedOrMismatchedSteamManifests) {
    const auto file = folder() / "appmanifest_42.acf";
    std::ofstream(folder() / "appmanifest_1.acf") << steam;
    std::ofstream(folder() / "other.acf") << steam;
    for (const auto *invalid : {
           "not AppState",
           R"("AppState" { "appid" "42" "StateFlags" "2" "name" "Installing" })",
           R"("AppState" { "appid" "42" "StateFlags" "4" "name" "Truncated")",
           R"("AppState" { "appid" "42" "StateFlags" "4" "name" "   " })",
           R"("AppState" { "appid" "42;other" "StateFlags" "4" "name" "Invalid" })",
           R"("AppState" { "appid" "42" "StateFlags" "4" "name" "Unclosed)",
           R"("AppState" { "appid" "42" "StateFlags" "4" "name" "One" "bad)",
         }) {
      std::ofstream(file) << invalid;
      EXPECT_TRUE(game_scanner::scan(folder()).empty()) << invalid;
    }
  }

  TEST_F(GameScannerTest, InvalidUtf8DoesNotHideOtherGames) {
    std::ofstream(folder() / "valid.item") << R"({"DisplayName":"🎮","CatalogNamespace":"ns","CatalogItemId":"id-1","AppName":"App_1"})";
    std::ofstream(folder() / "appmanifest_42.acf") << R"("AppState" { "appid" "42" "StateFlags" "4" "name" ")" << static_cast<char>(0xff) << R"(" })";

    const auto games = game_scanner::scan(folder());
    ASSERT_EQ(games.size(), 1);
    EXPECT_EQ(games.at(epic_uri), "🎮");
  }

  TEST_F(GameScannerTest, InvalidEpicEntriesDoNotHideValidGames) {
    std::ofstream(folder() / "appmanifest_42.acf") << steam;
    std::ofstream(folder() / "broken.item") << "{";
    std::ofstream(folder() / "missing.item") << R"({"DisplayName":"Missing IDs"})";
    std::ofstream(folder() / "type.item") << R"({"CatalogNamespace":123})";
    std::ofstream(folder() / "empty.item") << epic;
    std::ofstream(folder() / "incomplete.item") << R"({"DisplayName":"Pending","CatalogNamespace":"ns","CatalogItemId":"id","AppName":"game","bIsIncompleteInstall":true})";
    std::ofstream(folder() / "unsafe.item") << R"({"DisplayName":"Bad URI","CatalogNamespace":"ns","CatalogItemId":"id","AppName":"name?arg & other"})";
    std::ofstream(folder() / "control.item") << R"({"DisplayName":"Bad\nTitle","CatalogNamespace":"ns","CatalogItemId":"id","AppName":"game"})";

    const auto games = game_scanner::scan(folder());
    ASSERT_EQ(games.size(), 1);
    EXPECT_TRUE(games.contains("steam://rungameid/42"));
  }

  TEST_F(GameScannerTest, SkipsDirectoriesEmptyOversizeAndLinkedFiles) {
    fs::create_directory(folder() / "dir.item");
    std::ofstream(folder() / "empty.item") << "";
    std::ofstream(folder() / "appmanifest_42.acf") << steam << std::string(1024 * 1024, ' ');
#ifndef _WIN32
    std::ofstream(folder() / "other.txt") << R"({"DisplayName":"Linked","CatalogNamespace":"ns","CatalogItemId":"id","AppName":"game"})";
    fs::create_symlink(folder() / "other.txt", folder() / "link.item");
#endif
    EXPECT_TRUE(game_scanner::scan(folder()).empty());
  }
#ifndef _WIN32
  TEST_F(GameScannerTest, SkipsUnreadableManifests) {
    const auto file = folder() / "appmanifest_42.acf";
    std::ofstream(file) << steam;
    fs::permissions(file, fs::perms::none);
    if (std::ifstream(file).good()) {
      GTEST_SKIP() << "This account can read files without read permissions";
    }
    EXPECT_TRUE(game_scanner::scan(folder()).empty());
  }
#endif
}  // namespace
