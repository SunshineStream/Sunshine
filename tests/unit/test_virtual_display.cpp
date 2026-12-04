/**
 * @file tests/unit/test_virtual_display.cpp
 * @brief Test the virtual display parts of src/display_device.* and src/process.*.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <memory>
#include <optional>
#include <string>

// local includes
#include <src/config.h>
#include <src/display_device.h>
#include <src/rtsp.h>

namespace {
  /**
   * @brief What the fake saw, kept outside it so tests can check it after the fake is handed over.
   */
  struct fake_state_t {
    display_device::virtual_display_status_e next_status {display_device::virtual_display_status_e::ok};
    std::optional<display_device::virtual_display_request_t> created {};
    bool up {false};
    bool pending {false};
    int removed {0};
  };

  /**
   * @brief A virtual display that records calls.
   */
  class fake_virtual_display_t: public display_device::virtual_display_t {
  public:
    explicit fake_virtual_display_t(std::shared_ptr<fake_state_t> state):
        state {std::move(state)} {}

    display_device::virtual_display_status_e create(const display_device::virtual_display_request_t &request) override {
      if (state->next_status == display_device::virtual_display_status_e::ok) {
        state->created = request;
        state->up = true;
      }
      return state->next_status;
    }

    void remove() override {
      if (state->up) {
        state->up = false;
        ++state->removed;
      }
    }

    [[nodiscard]] std::optional<std::string> name() const override {
      return state->up ? std::optional<std::string> {"424242"} : std::nullopt;
    }

    [[nodiscard]] bool removal_pending() const override {
      return state->pending;
    }

  private:
    std::shared_ptr<fake_state_t> state;
  };

  class VirtualDisplayTest: public ::testing::Test {
  protected:
    void SetUp() override {
      display_device::test_install_virtual_display(std::make_unique<fake_virtual_display_t>(state));
      video_config.virtual_display = true;
      session.width = 1920;
      session.height = 1080;
      session.fps = 60;
    }

    void TearDown() override {
      display_device::test_install_virtual_display(nullptr);
    }

    std::shared_ptr<fake_state_t> state {std::make_shared<fake_state_t>()};
    config::video_t video_config {};
    rtsp_stream::launch_session_t session {};
  };
}  // namespace

TEST_F(VirtualDisplayTest, CreatesDisplayAtClientMode) {
  EXPECT_FALSE(display_device::prepare_virtual_display(video_config, session).has_value());
  ASSERT_TRUE(state->created.has_value());
  EXPECT_EQ(state->created->width, 1920u);
  EXPECT_EQ(state->created->height, 1080u);
  EXPECT_EQ(state->created->refresh_rate_millihz, 60'000u);
}

TEST_F(VirtualDisplayTest, CapturesVirtualDisplayWhileUp) {
  ASSERT_FALSE(display_device::prepare_virtual_display(video_config, session).has_value());
  EXPECT_EQ(display_device::virtual_display_name(), std::optional<std::string> {"424242"});
  EXPECT_EQ(display_device::map_output_name("anything"), "424242");

  const auto environment {display_device::virtual_display_environment()};
  ASSERT_FALSE(environment.empty());
  EXPECT_EQ(environment[0].first, "SUNSHINE_VIRTUAL_DISPLAY_ID");
  EXPECT_EQ(environment[0].second, "424242");
}

TEST_F(VirtualDisplayTest, RevertRemovesDisplay) {
  ASSERT_FALSE(display_device::prepare_virtual_display(video_config, session).has_value());
  display_device::revert_configuration();
  EXPECT_EQ(state->removed, 1);
  EXPECT_FALSE(display_device::virtual_display_name().has_value());
  EXPECT_TRUE(display_device::virtual_display_environment().empty());
}

TEST_F(VirtualDisplayTest, DisabledOptionRemovesLeftoverDisplay) {
  ASSERT_FALSE(display_device::prepare_virtual_display(video_config, session).has_value());
  video_config.virtual_display = false;
  EXPECT_FALSE(display_device::prepare_virtual_display(video_config, session).has_value());
  EXPECT_EQ(state->removed, 1);
}

TEST_F(VirtualDisplayTest, LockedSessionIsReportedToClient) {
  state->next_status = display_device::virtual_display_status_e::session_locked;
  const auto error {display_device::prepare_virtual_display(video_config, session)};
  ASSERT_TRUE(error.has_value());
  EXPECT_NE(error->find("is locked"), std::string::npos) << *error;
  EXPECT_FALSE(display_device::virtual_display_name().has_value());
}

TEST_F(VirtualDisplayTest, AsleepDisplaysAreReportedToClient) {
  state->next_status = display_device::virtual_display_status_e::displays_asleep;
  const auto error {display_device::prepare_virtual_display(video_config, session)};
  ASSERT_TRUE(error.has_value());
  EXPECT_NE(error->find("asleep"), std::string::npos) << *error;
}

TEST_F(VirtualDisplayTest, UnsupportedModeNamesTheMode) {
  state->next_status = display_device::virtual_display_status_e::unsupported_mode;
  session.fps = 1000;
  const auto error {display_device::prepare_virtual_display(video_config, session)};
  ASSERT_TRUE(error.has_value());
  EXPECT_NE(error->find("1920x1080@1000"), std::string::npos) << *error;
}

TEST_F(VirtualDisplayTest, FailureIsReportedToClient) {
  state->next_status = display_device::virtual_display_status_e::failed;
  const auto error {display_device::prepare_virtual_display(video_config, session)};
  ASSERT_TRUE(error.has_value());
  EXPECT_NE(error->find("couldn't be created"), std::string::npos) << *error;
}

TEST_F(VirtualDisplayTest, RemovalPendingIsPassedThrough) {
  EXPECT_FALSE(display_device::virtual_display_removal_pending());
  state->pending = true;
  EXPECT_TRUE(display_device::virtual_display_removal_pending());
}

TEST_F(VirtualDisplayTest, UnsupportedPlatformStreamsConfiguredDisplay) {
  display_device::test_install_virtual_display(nullptr);
  EXPECT_FALSE(display_device::prepare_virtual_display(video_config, session).has_value());
  EXPECT_FALSE(display_device::virtual_display_name().has_value());
  EXPECT_FALSE(display_device::virtual_display_removal_pending());
  EXPECT_EQ(display_device::map_output_name("7"), "7");
}
