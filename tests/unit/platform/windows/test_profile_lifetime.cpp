/**
 * @file tests/unit/platform/windows/test_profile_lifetime.cpp
 * @brief Exercise NVIDIA profile transitions without changing the host driver.
 */

// test includes
#include "../../../tests_common.h"

#ifdef _WIN32
  // standard includes
  #include <string>

  // local includes
  #include <src/platform/windows/nvprefs/profile_lifetime.h>

namespace {
  using enum config::nv::dxgi_mode_e;
  using enum nvprefs::profile_event_e;

  /** @brief Record driver calls and model ownership of the global profile change. */
  struct fake_profiles_t {
    std::string calls;  ///< Driver operations in execution order.
    bool owns = false;  ///< Whether Sunshine holds the undo file.
    bool available = true;  ///< Whether the driver can be loaded.
    bool can_restore = true;  ///< Whether the driver accepts a restore.

    bool load() {
      calls += "load ";
      return available;
    }

    void unload() {
      calls += "unload ";
    }

    [[nodiscard]] bool owning_undo_file() const {
      return owns;
    }

    void restore_from_and_delete_undo_file_if_exists() {
      calls += "recover ";
    }

    void modify_application_profile() {
      calls += "app ";
    }

    void modify_global_profile() {
      calls += "global ";
      owns = true;
    }

    void restore_global_profile() {
      calls += "restore ";
      owns = !can_restore;
    }
  };
}  // namespace

TEST(NvidiaProfileLifetimeTest, StreamingLeavesIdleGamesAloneAndRestoresAfterDisconnect) {
  fake_profiles_t prefs;
  nvprefs::update_profiles(prefs, streaming, startup);
  EXPECT_EQ(prefs.calls, "load recover app unload ");
  EXPECT_FALSE(prefs.owns);

  prefs.calls.clear();
  nvprefs::update_profiles(prefs, streaming, stream_start);
  EXPECT_EQ(prefs.calls, "load recover app global unload ");
  EXPECT_TRUE(prefs.owns);

  prefs.calls.clear();
  nvprefs::update_profiles(prefs, streaming, stream_stop);
  nvprefs::update_profiles(prefs, streaming, shutdown);
  EXPECT_EQ(prefs.calls, "load restore unload ");
  EXPECT_FALSE(prefs.owns);
}

TEST(NvidiaProfileLifetimeTest, EnabledRefreshesOnConnectAndRestoresOnlyAtExit) {
  fake_profiles_t prefs;
  nvprefs::update_profiles(prefs, enabled, startup);
  nvprefs::update_profiles(prefs, enabled, stream_start);
  nvprefs::update_profiles(prefs, enabled, stream_stop);
  EXPECT_EQ(prefs.calls, "load recover app global unload load app global unload ");
  EXPECT_TRUE(prefs.owns);

  prefs.calls.clear();
  nvprefs::update_profiles(prefs, enabled, shutdown);
  EXPECT_EQ(prefs.calls, "load restore unload ");
}

TEST(NvidiaProfileLifetimeTest, DisabledStillRecoversAfterCrashesAndUpdatesTheApplication) {
  fake_profiles_t prefs;
  nvprefs::update_profiles(prefs, disabled, startup);
  nvprefs::update_profiles(prefs, disabled, stream_start);
  nvprefs::update_profiles(prefs, disabled, stream_stop);
  nvprefs::update_profiles(prefs, disabled, shutdown);
  EXPECT_EQ(prefs.calls, "load recover app unload load recover app unload ");
}

TEST(NvidiaProfileLifetimeTest, MissingDriverDoesNotCreateOrRestoreAnOverride) {
  fake_profiles_t prefs;
  prefs.available = false;
  nvprefs::update_profiles(prefs, streaming, stream_start);
  nvprefs::update_profiles(prefs, streaming, stream_stop);
  EXPECT_EQ(prefs.calls, "load ");
}

TEST(NvidiaProfileLifetimeTest, RetainsUndoOnFailureAndRetriesAtExit) {
  fake_profiles_t prefs;
  prefs.owns = true;
  prefs.can_restore = false;
  nvprefs::update_profiles(prefs, streaming, stream_stop);
  EXPECT_TRUE(prefs.owns);
  prefs.available = false;
  nvprefs::update_profiles(prefs, streaming, shutdown);
  EXPECT_TRUE(prefs.owns);
  prefs.can_restore = true;
  prefs.available = true;
  nvprefs::update_profiles(prefs, streaming, shutdown);
  EXPECT_FALSE(prefs.owns);
  EXPECT_EQ(prefs.calls, "load restore unload load load restore unload ");
}
#endif
