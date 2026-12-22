/**
 * @file src/settings.h
 * @brief Shared configuration schema and value validation.
 */
#pragma once

// lib includes
#include <nlohmann/json_fwd.hpp>

// local includes
#include "config.h"

namespace config {
  /**
   * @brief Return the native view of the Web UI setting definitions.
   * @return Options indexed by name, with package defaults applied.
   */
  const nlohmann::json &setting_definitions();

  /**
   * @brief Normalize one stored, imported or submitted preference.
   * @param name Setting key.
   * @param value Typed value or its configuration string representation.
   * @return Canonical value for storage.
   * @throws std::invalid_argument For an unknown setting or invalid value.
   */
  std::string setting_value(const std::string &name, const nlohmann::json &value);

  /**
   * @brief Validate an entire API replacement before opening a write transaction.
   * @param preferences JSON object of user preferences.
   * @return Validated explicit settings.
   */
  config_map_t validated_settings(const nlohmann::json &preferences);

  /**
   * @brief Fill unset options with their schema defaults before binding to the runtime.
   * @param settings Explicit preferences and transient command-line overrides.
   */
  void supply_defaults(config_map_t &settings);
}  // namespace config
