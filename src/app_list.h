/**
 * @file src/app_list.h
 * @brief Read application keyboard shortcuts and advertise them to paired clients.
 */
#pragma once

// standard includes
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// lib includes
#include <boost/algorithm/string/trim.hpp>
#include <boost/locale/utf.hpp>
#include <boost/property_tree/ptree.hpp>

// local includes
#include "process.h"

namespace proc {
  /**
   * @brief Check for a main key offered in the application editor.
   * @param key Virtual-key code from apps.json.
   * @return True for letters, digits, F1 through F24, Tab, Enter, Escape and Space.
   */
  inline bool is_shortcut_key(int key) {
    return (key >= 'A' && key <= 'Z') || (key >= '0' && key <= '9') ||
           (key >= 0x70 && key <= 0x87) || key == 0x09 || key == 0x0D || key == 0x1B || key == 0x20;
  }

  /**
   * @brief Reject invalid UTF-8 and characters that would break the app list XML.
   * @param name Trimmed label from apps.json.
   * @return True for a nonempty, single-line label of up to 64 characters.
   */
  inline bool is_shortcut_label(const std::string_view name) {
    auto current = name.begin();
    int length = 0;
    while (current != name.end()) {
      const auto code = boost::locale::utf::utf_traits<char>::decode(current, name.end());
      ++length;
      if (code < 0x20 || (code >= 0x7F && code <= 0x9F) || code == 0xFFFE || code == 0xFFFF || code > 0x10FFFF || length > 64) {
        return false;
      }
    }
    return length > 0;
  }

  /**
   * @brief Read up to 16 shortcuts, ignoring malformed entries without hiding the application.
   * @param app One application in apps.json.
   * @return Valid chords in the configured order.
   */
  inline std::vector<shortcut_t> parse_shortcuts(const boost::property_tree::ptree &app) {
    std::vector<shortcut_t> shortcuts;
    if (const auto entries = app.get_child_optional("shortcuts")) {
      for (const auto &[member, entry] : *entries) {
        // Property Tree represents JSON array elements with empty member names.
        if (!member.empty() || shortcuts.size() == 16) {
          break;
        }
        auto name = entry.get<std::string>("name", "");
        boost::trim(name);
        const auto key = entry.get("key", 0);
        const auto modifiers = entry.get("modifiers", -1);
        if (!is_shortcut_label(name) || !is_shortcut_key(key) || modifiers < 0 || modifiers > 7) {
          continue;
        }
        shortcuts.emplace_back(std::move(name), key, modifiers);
      }
    }
    return shortcuts;
  }
}  // namespace proc

namespace nvhttp {
  /**
   * @brief Build the GameStream app list, keeping the original XML for clients that do not opt in.
   * @param applications Configured applications in display order.
   * @param hdr_supported Whether the host advertises HDR support.
   * @param include_shortcuts Whether the client requested keyboard shortcuts.
   * @return App list ready for XML serialization.
   */
  inline boost::property_tree::ptree make_app_list(const std::vector<proc::ctx_t> &applications, bool hdr_supported, bool include_shortcuts) {
    boost::property_tree::ptree tree;
    auto &apps = tree.add_child("root", {});
    apps.put("<xmlattr>.status_code", 200);
    for (const auto &application : applications) {
      auto &app = apps.add_child("App", {});
      app.put("IsHdrSupported", hdr_supported ? 1 : 0);
      app.put("AppTitle", application.name);
      app.put("ID", application.id);
      if (include_shortcuts) {
        for (const auto &shortcut : application.shortcuts) {
          auto &node = app.add("Shortcut", shortcut.name);
          node.put("<xmlattr>.key", shortcut.key);
          node.put("<xmlattr>.modifiers", shortcut.modifiers);
        }
      }
    }
    return tree;
  }
}  // namespace nvhttp
