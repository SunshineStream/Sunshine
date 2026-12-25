/**
 * @file tests/unit/test_virtual_display.cpp
 * @brief Test the virtual display parts of src/display_device.* and src/process.*.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

// lib includes
#include <virtual_display/driver/fake_display_backend.h>

// local includes
#include <src/config.h>
#include <src/display_device.h>
#include <src/rtsp.h>
#include <src/utility.h>

namespace {
  namespace vdd = virtual_display::driver;

  class VirtualDisplayTest: public ::testing::Test {
  protected:
    void SetUp() override {
      display_device::test_install_display_backend(backend);
      video_config.virtual_display = true;
      session.width = 1920;
      session.height = 1080;
      session.fps = 60;
    }

    void TearDown() override {
      display_device::test_install_display_backend(nullptr);
    }

    /**
     * @brief Hold the current display, then release it while the session is locked, so its removal is pending.
     */
    void leave_pending_removal() {
      ASSERT_FALSE(display_device::prepare_virtual_display(video_config, session).has_value());
      host()->set_settles_manually(true);
      host()->set_unavailable(vdd::UnavailableReason::SessionLocked);
      display_device::revert_configuration();
      ASSERT_TRUE(host()->is_removal_pending());
    }

    [[nodiscard]] const std::shared_ptr<vdd::FakeDisplayHost> &host() const {
      return backend->host();
    }

    std::shared_ptr<vdd::FakeDisplayBackend> backend {vdd::FakeDisplayBackend::create(vdd::FakeDisplayBackend::macos_like())};
    config::video_t video_config {};
    rtsp_stream::launch_session_t session {};
  };
}  // namespace

TEST_F(VirtualDisplayTest, CreatesDisplayAtClientMode) {
  EXPECT_FALSE(display_device::prepare_virtual_display(video_config, session).has_value());
  const auto created {host()->created()};
  ASSERT_EQ(created.size(), 1u);
  EXPECT_EQ(created[0].mode, (vdd::DisplayMode {1920, 1080, 60'000}));
  EXPECT_EQ(created[0].display_name, "Sunshine");
  EXPECT_NE(created[0].display_id, 0u);
}

TEST_F(VirtualDisplayTest, CapturesVirtualDisplayWhileUp) {
  ASSERT_FALSE(display_device::prepare_virtual_display(video_config, session).has_value());
  const auto name {display_device::virtual_display_name()};
  ASSERT_TRUE(name.has_value());
  EXPECT_FALSE(name->empty());
  EXPECT_EQ(display_device::map_output_name("anything"), *name);

  const auto environment {display_device::virtual_display_environment()};
  ASSERT_FALSE(environment.empty());
  EXPECT_EQ(environment[0].first, "SUNSHINE_VIRTUAL_DISPLAY_ID");
  EXPECT_EQ(environment[0].second, *name);
}

TEST_F(VirtualDisplayTest, SameModeKeepsDisplay) {
  ASSERT_FALSE(display_device::prepare_virtual_display(video_config, session).has_value());
  const auto name {display_device::virtual_display_name()};
  ASSERT_FALSE(display_device::prepare_virtual_display(video_config, session).has_value());
  EXPECT_EQ(host()->created().size(), 1u);
  EXPECT_EQ(display_device::virtual_display_name(), name);
}

TEST_F(VirtualDisplayTest, OtherModeReplacesDisplay) {
  ASSERT_FALSE(display_device::prepare_virtual_display(video_config, session).has_value());
  const auto name {display_device::virtual_display_name()};
  session.width = 2560;
  session.height = 1440;
  session.fps = 120;
  ASSERT_FALSE(display_device::prepare_virtual_display(video_config, session).has_value());
  const auto created {host()->created()};
  ASSERT_EQ(created.size(), 2u);
  EXPECT_EQ(created[1].mode, (vdd::DisplayMode {2560, 1440, 120'000}));
  EXPECT_EQ(host()->live_display_count(), 1u);
  EXPECT_NE(display_device::virtual_display_name(), name);
}

TEST_F(VirtualDisplayTest, RevertRemovesDisplay) {
  ASSERT_FALSE(display_device::prepare_virtual_display(video_config, session).has_value());
  display_device::revert_configuration();
  EXPECT_EQ(host()->removed_count(), 1u);
  EXPECT_FALSE(display_device::virtual_display_name().has_value());
  EXPECT_TRUE(display_device::virtual_display_environment().empty());
}

TEST_F(VirtualDisplayTest, DisabledOptionRemovesLeftoverDisplay) {
  ASSERT_FALSE(display_device::prepare_virtual_display(video_config, session).has_value());
  video_config.virtual_display = false;
  EXPECT_FALSE(display_device::prepare_virtual_display(video_config, session).has_value());
  EXPECT_EQ(host()->removed_count(), 1u);
  EXPECT_EQ(host()->live_display_count(), 0u);
}

TEST_F(VirtualDisplayTest, LockedSessionIsReportedToClient) {
  host()->set_unavailable(vdd::UnavailableReason::SessionLocked);
  const auto error {display_device::prepare_virtual_display(video_config, session)};
  ASSERT_TRUE(error.has_value());
  EXPECT_NE(error->find("is locked"), std::string::npos) << *error;
  EXPECT_FALSE(display_device::virtual_display_name().has_value());
}

TEST_F(VirtualDisplayTest, AsleepDisplaysAreReportedToClient) {
  host()->set_unavailable(vdd::UnavailableReason::DisplaysAsleep);
  const auto error {display_device::prepare_virtual_display(video_config, session)};
  ASSERT_TRUE(error.has_value());
  EXPECT_NE(error->find("asleep"), std::string::npos) << *error;
  EXPECT_TRUE(host()->created().empty()) << "not woken and retried";
}

TEST_F(VirtualDisplayTest, BusyBackendIsReportedToClient) {
  host()->set_unavailable(vdd::UnavailableReason::BackendBusy);
  const auto error {display_device::prepare_virtual_display(video_config, session)};
  ASSERT_TRUE(error.has_value());
  EXPECT_NE(error->find("is not responding"), std::string::npos) << *error;
  EXPECT_FALSE(display_device::virtual_display_name().has_value());
}

TEST_F(VirtualDisplayTest, SettlingRemovalIsReportedToClient) {
  leave_pending_removal();
  host()->set_unavailable(vdd::UnavailableReason::None);  // Unlocked, but settling until complete_pending_removals.
  session.width = 2560;
  session.height = 1440;
  const auto error {display_device::prepare_virtual_display(video_config, session)};
  ASSERT_TRUE(error.has_value());
  EXPECT_NE(error->find("still being removed"), std::string::npos) << *error;

  host()->complete_pending_removals();
  EXPECT_FALSE(display_device::prepare_virtual_display(video_config, session).has_value());
}

TEST_F(VirtualDisplayTest, SameModeReclaimsPendingDisplay) {
  leave_pending_removal();
  // Reusing it adds and removes nothing, so it's fine while locked.
  EXPECT_FALSE(display_device::prepare_virtual_display(video_config, session).has_value());
  EXPECT_EQ(host()->created().size(), 1u);
  EXPECT_FALSE(host()->is_removal_pending());
}

TEST_F(VirtualDisplayTest, UnsupportedModeNamesTheMode) {
  session.fps = 1000;
  const auto error {display_device::prepare_virtual_display(video_config, session)};
  ASSERT_TRUE(error.has_value());
  EXPECT_NE(error->find("1920x1080@1000"), std::string::npos) << *error;
}

TEST_F(VirtualDisplayTest, FailureIsReportedToClient) {
  host()->fail_next(vdd::BackendStatus::Failed);
  const auto error {display_device::prepare_virtual_display(video_config, session)};
  ASSERT_TRUE(error.has_value());
  EXPECT_NE(error->find("couldn't be created"), std::string::npos) << *error;
  EXPECT_FALSE(display_device::virtual_display_name().has_value());
}

TEST_F(VirtualDisplayTest, FailedModeChangeIsRecoveredOnNextLaunch) {
  host()->set_failed_change_mode_loses_display(true);
  ASSERT_FALSE(display_device::prepare_virtual_display(video_config, session).has_value());
  host()->fail_next(vdd::BackendStatus::Failed);
  session.width = 2560;
  session.height = 1440;
  const auto error {display_device::prepare_virtual_display(video_config, session)};
  ASSERT_TRUE(error.has_value());
  EXPECT_NE(error->find("couldn't be created"), std::string::npos) << *error;
  EXPECT_FALSE(display_device::virtual_display_name().has_value()) << "the display was lost";
  EXPECT_TRUE(display_device::virtual_display_missing(video_config)) << "capture must end instead of falling back";

  EXPECT_FALSE(display_device::prepare_virtual_display(video_config, session).has_value());
  EXPECT_TRUE(display_device::virtual_display_name().has_value());
  EXPECT_FALSE(display_device::virtual_display_missing(video_config));
  EXPECT_EQ(host()->live_display_count(), 1u);
}

#ifdef __linux__
TEST_F(VirtualDisplayTest, OnlyAConfiguredDisplayCanBeMissing) {
  EXPECT_TRUE(display_device::virtual_display_missing(video_config)) << "not created yet";
  ASSERT_FALSE(display_device::prepare_virtual_display(video_config, session).has_value());
  EXPECT_FALSE(display_device::virtual_display_missing(video_config));
  display_device::revert_configuration();
  EXPECT_TRUE(display_device::virtual_display_missing(video_config)) << "a stream must not continue on another display";
  video_config.virtual_display = false;
  EXPECT_FALSE(display_device::virtual_display_missing(video_config));
}

TEST_F(VirtualDisplayTest, ConfiguredOutputIsIgnoredBeforeTheDisplayIsUp) {
  const auto restore {util::fail_guard([original = config::video.virtual_display]() {
    config::video.virtual_display = original;
  })};
  config::video.virtual_display = true;
  EXPECT_EQ(display_device::map_output_name("unplugged"), "");
  config::video.virtual_display = false;
  EXPECT_EQ(display_device::map_output_name("unplugged"), "unplugged");
}

TEST_F(VirtualDisplayTest, OtherCaptureMethodIsReportedToClient) {
  video_config.capture = "portal";
  const auto error {display_device::prepare_virtual_display(video_config, session)};
  ASSERT_TRUE(error.has_value());
  EXPECT_NE(error->find("only with KWin capture"), std::string::npos) << *error;
  EXPECT_TRUE(host()->created().empty());

  video_config.capture = "kwin";
  EXPECT_FALSE(display_device::prepare_virtual_display(video_config, session).has_value());
}
#else
TEST_F(VirtualDisplayTest, OnlyAHeldDisplayCanBeMissing) {
  EXPECT_FALSE(display_device::virtual_display_missing(video_config)) << "no virtual display";
  ASSERT_FALSE(display_device::prepare_virtual_display(video_config, session).has_value());
  EXPECT_FALSE(display_device::virtual_display_missing(video_config));
  display_device::revert_configuration();
  EXPECT_FALSE(display_device::virtual_display_missing(video_config)) << "released on purpose";
}
#endif

TEST_F(VirtualDisplayTest, RemovalPendingIsPassedThrough) {
  EXPECT_FALSE(display_device::virtual_display_removal_pending());
  leave_pending_removal();
  EXPECT_TRUE(display_device::virtual_display_removal_pending());
  host()->set_unavailable(vdd::UnavailableReason::None);
  host()->complete_pending_removals();
  EXPECT_FALSE(display_device::virtual_display_removal_pending());
}

TEST_F(VirtualDisplayTest, UnavailableBackendIsReportedToClient) {
  auto capabilities {vdd::FakeDisplayBackend::macos_like()};
  capabilities.availability = vdd::BackendStatus::Unsupported;
  capabilities.detail = "too old";
  display_device::test_install_display_backend(vdd::FakeDisplayBackend::create(capabilities));
  const auto error {display_device::prepare_virtual_display(video_config, session)};
  ASSERT_TRUE(error.has_value()) << "not the configured display instead";
  EXPECT_NE(error->find("aren't available on this host (too old)"), std::string::npos) << *error;
  EXPECT_FALSE(display_device::virtual_display_name().has_value());
}

TEST_F(VirtualDisplayTest, UnsupportedPlatformIsReportedToClient) {
  display_device::test_install_display_backend(nullptr);
  const auto error {display_device::prepare_virtual_display(video_config, session)};
  ASSERT_TRUE(error.has_value()) << "not the configured display instead";
  EXPECT_NE(error->find("aren't supported on this host"), std::string::npos) << *error;
  EXPECT_FALSE(display_device::virtual_display_name().has_value());
  EXPECT_FALSE(display_device::virtual_display_removal_pending());
  EXPECT_EQ(display_device::map_output_name("7"), "7");
}

TEST_F(VirtualDisplayTest, UnsupportedPlatformWithoutVirtualDisplayStreamsConfiguredDisplay) {
  display_device::test_install_display_backend(nullptr);
  video_config.virtual_display = false;
  EXPECT_FALSE(display_device::prepare_virtual_display(video_config, session).has_value());
}

namespace {
  /**
   * @brief Count encoder probes and fail them on request.
   */
  struct probe_t {
    int failures {0};  ///< Probes left to fail.
    int calls {0};  ///< Probes so far.

    /**
     * @brief Get a probe callable for prepare_stream_display().
     * @return A function returning nonzero while failures are left.
     */
    std::function<int()> fn() {
      return [this]() {
        ++calls;
        return failures > 0 ? failures-- : 0;
      };
    }
  };
}  // namespace

TEST_F(VirtualDisplayTest, StreamDisplayIsPreparedAndProbed) {
  probe_t probe;
  const auto prepared {display_device::prepare_stream_display(video_config, session, probe.fn())};
  EXPECT_FALSE(prepared.error.has_value());
  EXPECT_TRUE(prepared.changed_virtual_display) << "created";
  EXPECT_EQ(probe.calls, 1);
  EXPECT_TRUE(display_device::virtual_display_name().has_value());
}

TEST_F(VirtualDisplayTest, EncoderFailureAfterModeReplacementReleasesDisplay) {
  probe_t probe;
  ASSERT_FALSE(display_device::prepare_stream_display(video_config, session, probe.fn()).error.has_value());

  // A resume at another mode replaces the display, then the encoders fail on it.
  session.width = 1280;
  session.height = 720;
  probe.failures = 1;
  const auto prepared {display_device::prepare_stream_display(video_config, session, probe.fn())};
  ASSERT_TRUE(prepared.error.has_value());
  EXPECT_NE(prepared.error->find("Failed to initialize video capture/encoding"), std::string::npos) << *prepared.error;
  EXPECT_TRUE(prepared.changed_virtual_display);
  EXPECT_FALSE(display_device::virtual_display_name().has_value()) << "released, not left at the failed mode";
  EXPECT_EQ(host()->live_display_count(), 0u);

  // The next resume creates a fresh display.
  EXPECT_FALSE(display_device::prepare_stream_display(video_config, session, probe.fn()).error.has_value());
  EXPECT_EQ(host()->live_display_count(), 1u);
}

TEST_F(VirtualDisplayTest, EncoderFailureAtSameModeKeepsDisplay) {
  probe_t probe;
  ASSERT_FALSE(display_device::prepare_stream_display(video_config, session, probe.fn()).error.has_value());
  const auto name {display_device::virtual_display_name()};

  probe.failures = 1;
  const auto prepared {display_device::prepare_stream_display(video_config, session, probe.fn())};
  ASSERT_TRUE(prepared.error.has_value());
  EXPECT_FALSE(prepared.changed_virtual_display);
  EXPECT_EQ(display_device::virtual_display_name(), name) << "unchanged, so it stays for the next attempt";
}

TEST_F(VirtualDisplayTest, RefusedResumeKeepsDisplay) {
  probe_t probe;
  ASSERT_FALSE(display_device::prepare_stream_display(video_config, session, probe.fn()).error.has_value());
  const auto name {display_device::virtual_display_name()};

  host()->set_unavailable(vdd::UnavailableReason::SessionLocked);
  session.width = 1280;
  session.height = 720;
  const auto prepared {display_device::prepare_stream_display(video_config, session, probe.fn())};
  ASSERT_TRUE(prepared.error.has_value());
  EXPECT_NE(prepared.error->find("is locked"), std::string::npos) << *prepared.error;
  EXPECT_FALSE(prepared.changed_virtual_display);
  EXPECT_EQ(probe.calls, 1) << "not probed after the refusal";
  EXPECT_EQ(display_device::virtual_display_name(), name);
}

TEST_F(VirtualDisplayTest, FailedReplacementThatLostTheDisplayReleasesTheLease) {
  probe_t probe;
  ASSERT_FALSE(display_device::prepare_stream_display(video_config, session, probe.fn()).error.has_value());

  host()->set_failed_change_mode_loses_display(true);
  host()->fail_next(vdd::BackendStatus::Failed);
  session.width = 1280;
  session.height = 720;
  const auto prepared {display_device::prepare_stream_display(video_config, session, probe.fn())};
  ASSERT_TRUE(prepared.error.has_value());
  EXPECT_TRUE(prepared.changed_virtual_display) << "the old display is gone";
}

namespace {
  using namespace std::chrono_literals;

  /**
   * @brief Holds calls that create or change a display until the test lets them through.
   */
  class gate_t {
  public:
    /**
     * @brief Wait while the gate is closed.
     */
    void pass() {
      std::unique_lock lock {mutex_};
      cv_.wait(lock, [this]() {
        return open_;
      });
    }

    /**
     * @brief Close or open the gate.
     * @param open Whether calls go through.
     */
    void set_open(const bool open) {
      {
        std::lock_guard lock {mutex_};
        open_ = open;
      }
      cv_.notify_all();
    }

  private:
    std::mutex mutex_;
    std::condition_variable cv_;
    bool open_ {true};
  };

  /**
   * @brief A lease whose change_mode waits at a gate.
   */
  class gated_lease_t: public vdd::DisplayLease {
  public:
    gated_lease_t(std::unique_ptr<vdd::DisplayLease> inner, std::shared_ptr<gate_t> gate):
        inner_ {std::move(inner)},
        gate_ {std::move(gate)} {
    }

    [[nodiscard]] vdd::TemporaryDisplay display() const override {
      return inner_->display();
    }

    [[nodiscard]] vdd::OperationResult change_mode(const vdd::DisplayMode &mode) override {
      gate_->pass();
      return inner_->change_mode(mode);
    }

    void release() override {
      inner_->release();
    }

  private:
    std::unique_ptr<vdd::DisplayLease> inner_;
    std::shared_ptr<gate_t> gate_;
  };

  /**
   * @brief A backend whose acquire and change_mode wait at a gate, like a display that's slow to come up.
   */
  class gated_backend_t: public vdd::DisplayBackend {
  public:
    gated_backend_t(std::shared_ptr<vdd::DisplayBackend> inner, std::shared_ptr<gate_t> gate):
        inner_ {std::move(inner)},
        gate_ {std::move(gate)} {
    }

    [[nodiscard]] vdd::BackendCapabilities capabilities() const override {
      return inner_->capabilities();
    }

    [[nodiscard]] vdd::AcquireResult acquire(const vdd::TemporaryDisplayRequest &request) override {
      gate_->pass();
      auto result {inner_->acquire(request)};
      if (result.lease) {
        result.lease = std::make_unique<gated_lease_t>(std::move(result.lease), gate_);
      }
      return result;
    }

    [[nodiscard]] bool is_removal_pending() const override {
      return inner_->is_removal_pending();
    }

  private:
    std::shared_ptr<vdd::DisplayBackend> inner_;
    std::shared_ptr<gate_t> gate_;
  };

  /**
   * @brief Virtual display tests with a display that can be made slow to come up.
   */
  class SlowVirtualDisplayTest: public VirtualDisplayTest {
  protected:
    void SetUp() override {
      VirtualDisplayTest::SetUp();
      display_device::test_install_display_backend(std::make_shared<gated_backend_t>(backend, gate));
      display_device::test_set_virtual_display_setup_timeout(50ms);
    }

    void TearDown() override {
      gate->set_open(true);
      display_device::test_wait_for_virtual_display_setup();
      VirtualDisplayTest::TearDown();
    }

    std::shared_ptr<gate_t> gate {std::make_shared<gate_t>()};
  };
}  // namespace

TEST_F(SlowVirtualDisplayTest, SlowDisplayTimesOutAndIsReleasedWhenItComesUp) {
  gate->set_open(false);
  const auto error {display_device::prepare_virtual_display(video_config, session)};
  ASSERT_TRUE(error.has_value());
  EXPECT_NE(error->find("took too long"), std::string::npos) << *error;

  const auto retry {display_device::prepare_virtual_display(video_config, session)};
  ASSERT_TRUE(retry.has_value());
  EXPECT_NE(retry->find("still being set up"), std::string::npos) << *retry;

  gate->set_open(true);
  display_device::test_wait_for_virtual_display_setup();
  EXPECT_EQ(host()->live_display_count(), 0u) << "released when it came up, since nobody was waiting";
  EXPECT_FALSE(display_device::virtual_display_name().has_value());

  EXPECT_FALSE(display_device::prepare_virtual_display(video_config, session).has_value()) << "the next attempt";
  EXPECT_EQ(host()->live_display_count(), 1u);
}

TEST_F(SlowVirtualDisplayTest, SlowReplacementTimesOutAndIsReleasedWhenItComesUp) {
  ASSERT_FALSE(display_device::prepare_virtual_display(video_config, session).has_value());
  gate->set_open(false);
  session.width = 1280;
  session.height = 720;
  const auto error {display_device::prepare_virtual_display(video_config, session)};
  ASSERT_TRUE(error.has_value());
  EXPECT_NE(error->find("took too long"), std::string::npos) << *error;

  gate->set_open(true);
  display_device::test_wait_for_virtual_display_setup();
  EXPECT_EQ(host()->live_display_count(), 0u) << "the replacement isn't left up at a mode nobody streams";
  EXPECT_FALSE(display_device::virtual_display_name().has_value());
}

TEST_F(SlowVirtualDisplayTest, SlowRefusalLeavesTheDisplayInPlace) {
  ASSERT_FALSE(display_device::prepare_virtual_display(video_config, session).has_value());
  const auto name {display_device::virtual_display_name()};
  gate->set_open(false);
  host()->set_unavailable(vdd::UnavailableReason::SessionLocked);
  session.width = 1280;
  session.height = 720;
  ASSERT_TRUE(display_device::prepare_virtual_display(video_config, session).has_value());

  gate->set_open(true);
  display_device::test_wait_for_virtual_display_setup();
  EXPECT_EQ(display_device::virtual_display_name(), name) << "the refused change left the display as it was";
  EXPECT_EQ(host()->live_display_count(), 1u);
}

TEST_F(SlowVirtualDisplayTest, DisplayInTimeIsKept) {
  const auto prepared {display_device::prepare_stream_display(video_config, session, [] {
    return 0;
  })};
  EXPECT_FALSE(prepared.error.has_value());
  EXPECT_TRUE(display_device::virtual_display_name().has_value());
}
