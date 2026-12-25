/**
 * @file tests/unit/test_app_shortcuts.cpp
 * @brief Test application keyboard shortcuts from apps.json to the paired app list.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <sstream>
#include <string>
#include <vector>

// lib includes
#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/xml_parser.hpp>

// local includes
#include <src/app_list.h>

namespace {
  namespace pt = boost::property_tree;

  /**
   * @brief Parse one application using the same JSON reader as the process registry.
   * @param json Application JSON.
   * @return The advertised shortcuts.
   */
  auto read_shortcuts(const std::string &json) {
    std::istringstream input {json};
    pt::ptree app;
    pt::read_json(input, app);
    return proc::parse_shortcuts(app);
  }

  TEST(AppShortcutsTest, KeepsLabelsLiteralAndEscapesThemForXml) {
    const auto shortcuts = read_shortcuts(R"json({"shortcuts":[
      {"name":"  Save <1> & $(HOME)  ","key":116,"modifiers":2},
      {"name":"終了","key":115,"modifiers":4}
    ]})json");
    std::vector<proc::ctx_t> applications(2);
    applications.front().shortcuts = shortcuts;
    const auto tree = nvhttp::make_app_list(applications, true, true);
    std::ostringstream xml;
    pt::write_xml(xml, tree);
    EXPECT_NE(xml.str().find("Save &lt;1&gt; &amp; $(HOME)"), std::string::npos);

    std::istringstream response {xml.str()};
    pt::ptree decoded;
    pt::read_xml(response, decoded);
    const auto &root = decoded.get_child("root");
    ASSERT_EQ(root.count("App"), 2U);
    EXPECT_EQ(root.back().second.count("Shortcut"), 0U);
    const auto &app = root.get_child("App");
    EXPECT_EQ(app.get<int>("IsHdrSupported"), 1);
    ASSERT_EQ(app.count("Shortcut"), 2U);
    const auto &first = app.get_child("Shortcut");
    EXPECT_EQ(first.data(), "Save <1> & $(HOME)");
    EXPECT_EQ(first.get<int>("<xmlattr>.key"), 116);
    EXPECT_EQ(first.get<int>("<xmlattr>.modifiers"), 2);
    const auto &last = app.back().second;
    EXPECT_EQ(last.data(), "終了");
    EXPECT_EQ(last.get<int>("<xmlattr>.key"), 115);
    EXPECT_EQ(last.get<int>("<xmlattr>.modifiers"), 4);
  }

  TEST(AppShortcutsTest, LeavesOrdinaryApplicationsUnchanged) {
    for (const auto *json : {R"({})", R"({"shortcuts":null})", R"({"shortcuts":[]})", R"({"shortcuts":{"one":{"name":"A","key":65,"modifiers":0}}})"}) {
      EXPECT_TRUE(read_shortcuts(json).empty());
    }
  }

  TEST(AppShortcutsTest, OmitsShortcutsUnlessTheClientOptsIn) {
    std::vector<proc::ctx_t> applications(1);
    auto &app = applications.front();
    app.id = "123";
    app.name = "Emulator";
    app.cmd = "private launch arguments";
    app.shortcuts.emplace_back("Save", 116, 2);
    std::ostringstream xml;
    pt::write_xml(xml, nvhttp::make_app_list(applications, false, false));
    EXPECT_TRUE(xml.str().ends_with(R"(<root status_code="200"><App><IsHdrSupported>0</IsHdrSupported><AppTitle>Emulator</AppTitle><ID>123</ID></App></root>)"));
  }

  TEST(AppShortcutsTest, SkipsBadChordsWithoutDroppingLaterEntries) {
    const auto shortcuts = read_shortcuts(R"({"shortcuts":[
      {"name":"   ","key":65,"modifiers":2},
      {"name":"bad\u0000label","key":65,"modifiers":0},
      {"name":"bad\ufffe","key":65,"modifiers":0},
      {"name":"bad\uffff","key":65,"modifiers":0},
      {"name":"No key","modifiers":2},
      {"name":"Missing mask","key":65},
      {"name":"Bad mask","key":66,"modifiers":"oops"},
      {"name":"Extra flags","key":66,"modifiers":8},
      {"name":"Modifier alone","key":16,"modifiers":0},
      {"name":"Good","key":32,"modifiers":0}
    ]})");
    ASSERT_EQ(shortcuts.size(), 1U);
    EXPECT_EQ(shortcuts.front().name, "Good");
    EXPECT_EQ(shortcuts.front().modifiers, 0);
    EXPECT_FALSE(proc::is_shortcut_label("\xFF"));
    EXPECT_FALSE(proc::is_shortcut_label(std::string(65, 'A')));
    EXPECT_TRUE(proc::is_shortcut_label(std::string(64, 'A')));
  }

  TEST(AppShortcutsTest, AcceptsOnlySupportedMainKeys) {
    for (const auto key : {9, 13, 27, 32, 48, 57, 65, 90, 112, 135}) {
      EXPECT_TRUE(proc::is_shortcut_key(key)) << key;
    }
    for (const auto key : {-1, 0, 16, 17, 18, 47, 58, 64, 91, 111, 136, 256}) {
      EXPECT_FALSE(proc::is_shortcut_key(key)) << key;
    }
  }

  TEST(AppShortcutsTest, BoundsTheListPerApplication) {
    pt::ptree app;
    auto &entries = app.add_child("shortcuts", {});
    for (int i = 0; i < 17; ++i) {
      pt::ptree entry;
      entry.put("name", std::to_string(i));
      entry.put("key", 65 + i);
      entry.put("modifiers", 7);
      entries.push_back({"", entry});
    }
    const auto shortcuts = proc::parse_shortcuts(app);
    ASSERT_EQ(shortcuts.size(), 16U);
    EXPECT_EQ(shortcuts.back().key, 80);
    EXPECT_EQ(shortcuts.back().modifiers, 7);
  }
}  // namespace
