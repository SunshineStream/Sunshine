/**
 * @file tests/state_store_test_utils.h
 * @brief Local storage for tests that need SQLite file locks.
 */
#pragma once

// test includes
#include "tests_common.h"

// standard includes
#include <filesystem>
#include <system_error>

// lib includes
#include <boost/filesystem/operations.hpp>

namespace test_utils {
  /**
   * @brief Keep SQLite fixtures off shared build mounts such as FreeBSD CI's NFS workspace.
   */
  class ScopedStateDirectory {
  public:
    /**
     * @brief Reserve a fresh directory before creating any database files.
     */
    ScopedStateDirectory():
        path(std::filesystem::path(testing::TempDir()) / boost::filesystem::unique_path("sunshine-state-%%%%%%%%%%%%%%%%").string()) {
      if (!std::filesystem::create_directory(path)) {
        throw std::filesystem::filesystem_error("State fixture already exists", path, std::make_error_code(std::errc::file_exists));
      }
    }

    ScopedStateDirectory(const ScopedStateDirectory &) = delete;
    ScopedStateDirectory &operator=(const ScopedStateDirectory &) = delete;

    /**
     * @brief Remove only this test's database, journals and configuration.
     */
    ~ScopedStateDirectory() {
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
    }

    const std::filesystem::path path;  ///< Directory owned by this fixture.
  };
}  // namespace test_utils
