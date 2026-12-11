/**
 * @file tests/unit/test_audio.cpp
 * @brief Test src/audio.*.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <array>
#include <atomic>
#include <bitset>
#include <cstdint>
#include <cstdio>
#include <format>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// local includes
#include <src/audio.h>
#include <src/config.h>
#include <src/rtsp.h>
#include <src/stream.h>

namespace audio {
  void encodeThread(std::shared_ptr<safe::queue_t<std::vector<float>>> samples, config_t config, stream::session_t *channel_data);
}

using namespace audio;

TEST(LostAudioReportTest, IsRateLimited) {
  using namespace std::chrono_literals;
  const auto start = std::chrono::steady_clock::time_point {} + 1h;
  auto last_report = std::chrono::steady_clock::time_point {};
  double pending_ms = 0;

  // Nothing lost: nothing to report
  EXPECT_FALSE(lost_audio_report(0, "cause", start, last_report, pending_ms).has_value());

  // 20 ms lost: reported at once, since nothing was reported before
  auto first = lost_audio_report(20, "cause", start, last_report, pending_ms);
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(*first, "Lost 20 ms of audio: cause");
  EXPECT_EQ(last_report, start);
  EXPECT_EQ(pending_ms, 0);

  // 10 ms more within the interval: held back and accumulated
  EXPECT_FALSE(lost_audio_report(10, "cause", start + 5s, last_report, pending_ms).has_value());
  EXPECT_EQ(pending_ms, 10);

  // Another 30 ms once the interval has passed: reported together
  auto second = lost_audio_report(30, "cause", start + 10s, last_report, pending_ms);
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(*second, "Lost 40 ms of audio: cause");
  EXPECT_EQ(pending_ms, 0);
}

TEST(AudioLayoutTest, CustomMappingRemainsContiguousAndUsesAllEightChannels) {
  const stream_params_t params {8, 6, 2, {0, 1, 4, 5, 2, 3, 6, 7}};
  auto copy = params;
  EXPECT_EQ(copy.channelCount, 8);
  EXPECT_EQ(copy.streams, 6);
  EXPECT_EQ(copy.coupledStreams, 2);
  EXPECT_EQ(copy.mapping.size(), 8U);
  EXPECT_EQ(copy.mapping.back(), 7);
  EXPECT_EQ(copy.mapping.data() + 7, &copy.mapping[7]);
  copy.mapping[0] = 7;
  EXPECT_EQ(params.mapping[0], 0);
  EXPECT_EQ(stream_configs.size(), MAX_STREAM_CONFIG);
  EXPECT_EQ(stream_configs[HIGH_SURROUND71].channelCount, 8);
}

TEST(AudioPacketSessionTest, EncoderPreservesTheReceivingSession) {
  stream::config_t stream_config {};
  rtsp_stream::launch_session_t launch_session {};
  launch_session.gcm_key.resize(16);
  launch_session.iv.resize(16);
  auto session = stream::session::alloc(stream_config, launch_session);
  ASSERT_NE(session.get(), nullptr);
  config_t config {.packetDuration = 5, .channels = 2, .mask = 0x3};
  auto samples = std::make_shared<safe::queue_t<std::vector<float>>>();
  auto packets = mail::man->queue<packet_t>(mail::audio_packets);
  std::jthread worker([&samples, &config, &session] {
    audio::encodeThread(samples, config, session.get());
  });
  auto stop_worker = util::fail_guard([&samples] {
    samples->stop();
  });
  ASSERT_TRUE(samples->raise(std::vector<float>(480, 0.0F)));
  auto packet = packets->pop(2s);
  ASSERT_TRUE(packet);
  EXPECT_EQ(packet->first, session.get());
  EXPECT_GT(packet->second.size(), 0U);
}

struct AudioTest: PlatformTestSuite, testing::WithParamInterface<std::tuple<std::basic_string_view<char>, config_t>> {
  void SetUp() override {
    BaseTest::SetUp();
    m_config = std::get<1>(GetParam());
    m_mail = std::make_shared<safe::mail_raw_t>();
  }

  config_t m_config;
  safe::mail_t m_mail;
};

constexpr std::bitset<config_t::MAX_FLAGS> config_flags(const int flag = -1) {
  auto result = std::bitset<config_t::MAX_FLAGS>();
  if (flag >= 0) {
    result.set(flag);
  }
  return result;
}

INSTANTIATE_TEST_SUITE_P(
  Configurations,
  AudioTest,
  testing::Values(
    std::make_tuple("HIGH_STEREO", config_t {.packetDuration = 5, .channels = 2, .mask = 0x3, .customStreamParams = {}, .flags = config_flags(config_t::HIGH_QUALITY)}),
    std::make_tuple("SURROUND51", config_t {.packetDuration = 5, .channels = 6, .mask = 0x3F, .customStreamParams = {}, .flags = config_flags()}),
    std::make_tuple("SURROUND71", config_t {.packetDuration = 5, .channels = 8, .mask = 0x63F, .customStreamParams = {}, .flags = config_flags()}),
    std::make_tuple("SURROUND51_CUSTOM", config_t {5, 6, 0x3F, {6, 4, 2, {0, 1, 4, 5, 2, 3}}, config_flags(config_t::CUSTOM_SURROUND_PARAMS)})
  ),
  [](const auto &info) {
    return std::string(std::get<0>(info.param));
  }
);

TEST_P(AudioTest, TestEncode) {
  std::jthread timer([this] {
    // Terminate the audio capture after 100 ms
    std::this_thread::sleep_for(100ms);
    const auto shutdown_event = m_mail->event<bool>(mail::shutdown);
    const auto audio_packets = m_mail->queue<packet_t>(mail::audio_packets);
    shutdown_event->raise(true);
    audio_packets->stop();
  });
  std::jthread capture([this] {
    const auto packets = m_mail->queue<packet_t>(mail::audio_packets);
    const auto shutdown_event = m_mail->event<bool>(mail::shutdown);
    while (const auto packet = packets->pop()) {
      if (shutdown_event->peek()) {
        break;
      }
      if (auto packet_data = packet->second; packet_data.size() == 0) {
        FAIL() << "Empty packet data";
      }
    }
  });
  audio::capture(m_mail, m_config, nullptr);

  timer.join();
  capture.join();
}

namespace {
  /**
   * @brief Virtual sink names shared by the capture-routing tests.
   */
  std::optional<platf::sink_t::null_t> test_null_sinks() {
    return platf::sink_t::null_t {"virtual-stereo", "virtual-surround51", "virtual-surround71"};
  }
}  // namespace

/**
 * @brief Capture-only startup must target the host sink when nothing is configured.
 *
 * Without a swap, applications stay on the host default, so capturing the
 * virtual sink's monitor would yield silence.
 */
TEST(CaptureRoutingTest, CaptureOnlyUsesHostSinkWhenNothingConfigured) {
  for (const auto host_audio : {false, true}) {
    const capture_routing_input_t input {
      .keep_default_requested = true,
      .platform_supports_keep_default = true,
      .host_audio_enabled = host_audio,
      .channel_count = 2,
      .host_sink = "hw-default",
      .config_sink = "",
      .null_sinks = test_null_sinks(),
    };
    const auto routing = resolve_capture_routing(input);
    EXPECT_EQ(routing.action, sink_action_e::capture_only) << "host_audio=" << host_audio;
    EXPECT_EQ(routing.target, "hw-default") << "host_audio=" << host_audio;
  }
}

/**
 * @brief Capture-only startup must target the configured sink when one is set.
 */
TEST(CaptureRoutingTest, CaptureOnlyUsesConfiguredSinkWhenSet) {
  for (const auto host_audio : {false, true}) {
    const capture_routing_input_t input {
      .keep_default_requested = true,
      .platform_supports_keep_default = true,
      .host_audio_enabled = host_audio,
      .channel_count = 2,
      .host_sink = "hw-default",
      .config_sink = "eq-sink",
      .null_sinks = test_null_sinks(),
    };
    const auto routing = resolve_capture_routing(input);
    EXPECT_EQ(routing.action, sink_action_e::capture_only) << "host_audio=" << host_audio;
    EXPECT_EQ(routing.target, "eq-sink") << "host_audio=" << host_audio;
  }
}

/**
 * @brief Swap-path startup must preserve the historical virtual sink selection.
 */
TEST(CaptureRoutingTest, SwapPathKeepsVirtualSinkSelection) {
  const capture_routing_input_t stereo_input {
    .keep_default_requested = false,
    .platform_supports_keep_default = true,
    .host_audio_enabled = false,
    .channel_count = 2,
    .host_sink = "hw-default",
    .config_sink = "",
    .null_sinks = test_null_sinks(),
  };
  const auto stereo = resolve_capture_routing(stereo_input);
  EXPECT_EQ(stereo.action, sink_action_e::swap_default);
  EXPECT_EQ(stereo.target, "virtual-stereo");

  const capture_routing_input_t surround_input {
    .keep_default_requested = false,
    .platform_supports_keep_default = true,
    .host_audio_enabled = false,
    .channel_count = 6,
    .host_sink = "hw-default",
    .config_sink = "",
    .null_sinks = test_null_sinks(),
  };
  const auto surround = resolve_capture_routing(surround_input);
  EXPECT_EQ(surround.action, sink_action_e::swap_default);
  EXPECT_EQ(surround.target, "virtual-surround51");

  const capture_routing_input_t configured_input {
    .keep_default_requested = false,
    .platform_supports_keep_default = true,
    .host_audio_enabled = true,
    .channel_count = 2,
    .host_sink = "hw-default",
    .config_sink = "eq-sink",
    .null_sinks = test_null_sinks(),
  };
  const auto configured = resolve_capture_routing(configured_input);
  EXPECT_EQ(configured.action, sink_action_e::swap_default);
  EXPECT_EQ(configured.target, "eq-sink");

  // An explicit audio_sink pin beats the virtual sink even when host playback is off.
  const capture_routing_input_t configured_muted_input {
    .keep_default_requested = false,
    .platform_supports_keep_default = true,
    .host_audio_enabled = false,
    .channel_count = 2,
    .host_sink = "hw-default",
    .config_sink = "eq-sink",
    .null_sinks = test_null_sinks(),
  };
  const auto configured_muted = resolve_capture_routing(configured_muted_input);
  EXPECT_EQ(configured_muted.action, sink_action_e::swap_default);
  EXPECT_EQ(configured_muted.target, "eq-sink");

  // Legacy backends take the swap path even when keep-default is requested.
  const capture_routing_input_t legacy_input {
    .keep_default_requested = true,
    .platform_supports_keep_default = false,
    .host_audio_enabled = false,
    .channel_count = 2,
    .host_sink = "hw-default",
    .config_sink = "",
    .null_sinks = test_null_sinks(),
  };
  const auto legacy = resolve_capture_routing(legacy_input);
  EXPECT_EQ(legacy.action, sink_action_e::swap_default);
  EXPECT_EQ(legacy.target, "virtual-stereo");
}

/**
 * @brief Startup without virtual sinks must fall back to the host sink.
 */
TEST(CaptureRoutingTest, FallsBackToHostWithoutVirtualSinks) {
  const capture_routing_input_t capture_input {
    .keep_default_requested = true,
    .platform_supports_keep_default = true,
    .host_audio_enabled = false,
    .channel_count = 2,
    .host_sink = "hw-default",
    .config_sink = "",
    .null_sinks = std::nullopt,
  };
  const auto routing = resolve_capture_routing(capture_input);
  EXPECT_EQ(routing.action, sink_action_e::capture_only);
  EXPECT_EQ(routing.target, "hw-default");

  // Swap path with no alternative: the target already is the host, so there is nothing to swap.
  const capture_routing_input_t swap_input {
    .keep_default_requested = false,
    .platform_supports_keep_default = true,
    .host_audio_enabled = false,
    .channel_count = 2,
    .host_sink = "hw-default",
    .config_sink = "",
    .null_sinks = std::nullopt,
  };
  const auto swap = resolve_capture_routing(swap_input);
  EXPECT_EQ(swap.action, sink_action_e::none);
  EXPECT_EQ(swap.target, "hw-default");
}

namespace {
  /**
   * @brief Minimal backend that never learned the keep-default behavior.
   */
  class legacy_audio_control_t: public platf::audio_control_t {
  public:
    int set_sink(const std::string &sink) override {
      set_sink_called = true;
      last_sink = sink;
      return 0;
    }

    std::unique_ptr<platf::mic_t> microphone(const std::uint8_t *, int, std::uint32_t, std::uint32_t, bool, bool) override {
      return nullptr;
    }

    bool is_sink_available(const std::string &) override {
      return true;
    }

    std::optional<platf::sink_t> sink_info() override {
      return std::nullopt;
    }

    bool set_sink_called = false;  ///< Whether the legacy swap path ran.
    std::string last_sink;  ///< Most recent sink passed to set_sink().
  };
}  // namespace

static_assert(resolve_availability_probe_sink(true, true, "host", "cfg") == "cfg");
static_assert(resolve_availability_probe_sink(true, true, "host", "") == "host");
static_assert(resolve_availability_probe_sink(true, false, "host", "cfg") == "host");
static_assert(resolve_availability_probe_sink(false, true, "host", "cfg") == "host");
static_assert(resolve_availability_probe_sink(false, true, "", "cfg") == "cfg");
static_assert(resolve_availability_probe_sink(false, false, "", "") == "");

/**
 * @brief The availability probe sink is a pure function of the routing inputs.
 */
TEST(AvailabilityProbeSinkTest, ResolvesProbeSinkWithoutGlobals) {
  EXPECT_EQ(resolve_availability_probe_sink(true, true, "hw-default", "configured-sink"), "configured-sink");
  EXPECT_EQ(resolve_availability_probe_sink(true, true, "hw-default", ""), "hw-default");
  EXPECT_EQ(resolve_availability_probe_sink(false, true, "hw-default", "configured-sink"), "hw-default");
  EXPECT_EQ(resolve_availability_probe_sink(true, false, "hw-default", "configured-sink"), "hw-default");
  EXPECT_EQ(resolve_availability_probe_sink(false, false, "", "configured-sink"), "configured-sink");
  EXPECT_EQ(resolve_availability_probe_sink(false, false, "", ""), "");
}

/**
 * @brief A backend that never learned keep-default must keep swap-and-restore behavior.
 *
 * The NVI select_sink() with capture_only falls back to set_sink() when the
 * backend reports no keep-default support, so legacy backends keep the
 * historical swap path instead of silently capturing nothing.
 */
TEST(NviSelectSinkTest, LegacyBackendFallsBackToSetSink) {
  legacy_audio_control_t control;
  EXPECT_FALSE(control.supports_keep_default_sink());
  EXPECT_EQ(control.select_sink("any-sink", platf::sink_route_mode_e::capture_only), 0);
  EXPECT_TRUE(control.set_sink_called);
  EXPECT_EQ(control.last_sink, "any-sink");
  EXPECT_EQ(control.recorded_sink(), "any-sink");
}

/**
 * @brief Swap mode records the sink only when the backend swap succeeds.
 */
TEST(NviSelectSinkTest, FailedSwapRecordsNothing) {
  struct failing_audio_control_t: public platf::audio_control_t {
    int set_sink(const std::string &) override {
      return -1;
    }

    std::unique_ptr<platf::mic_t> microphone(const std::uint8_t *, int, std::uint32_t, std::uint32_t, bool, bool) override {
      return nullptr;
    }

    bool is_sink_available(const std::string &) override {
      return true;
    }

    std::optional<platf::sink_t> sink_info() override {
      return std::nullopt;
    }
  };

  failing_audio_control_t control;
  EXPECT_EQ(control.select_sink("any-sink", platf::sink_route_mode_e::swap_default), -1);
  EXPECT_EQ(control.recorded_sink(), "");
}

/**
 * @brief Concurrent select_sink/recorded_sink readers and writers stay consistent.
 *
 * The NVI shell serializes the recorded sink under one mutex, so hammering it
 * from several threads must never crash and every observed snapshot must be a
 * value some thread actually wrote (insertion into the witness set precedes
 * the write, so membership always holds).
 */
TEST(NviSelectSinkTest, ConcurrentSnapshotSafety) {
  legacy_audio_control_t control;
  constexpr int thread_count = 4;
  constexpr int iterations = 200;

  std::mutex witness_mutex;
  std::set<std::string, std::less<>> written;

  auto writer = [&](int id) {
    for (int i = 0; i < iterations; ++i) {
      const std::string sink = std::format("sink-{}-{}", id, i);
      {
        std::lock_guard lock {witness_mutex};
        written.insert(sink);
      }
      EXPECT_EQ(control.select_sink(sink, platf::sink_route_mode_e::capture_only), 0);
      const std::string snapshot = control.recorded_sink();
      const std::lock_guard lock {witness_mutex};
      EXPECT_TRUE(written.contains(snapshot)) << "snapshot: " << snapshot;
    }
  };

  std::vector<std::jthread> threads;
  threads.reserve(thread_count);
  for (int id = 0; id < thread_count; ++id) {
    threads.emplace_back(writer, id);
  }
}

namespace {
  /**
   * @brief Backend that records which sink the availability probe checks.
   */
  class probe_audio_control_t: public platf::audio_control_t {
  public:
    /**
     * @brief Create a probe backend with a controlled keep-default capability.
     * @param supports_keep Whether capture-only selection is supported without swapping.
     */
    explicit probe_audio_control_t(bool supports_keep):
        supports_keep {supports_keep} {
    }

    int set_sink(const std::string &) override {
      return 0;
    }

    std::unique_ptr<platf::mic_t> microphone(const std::uint8_t *, int, std::uint32_t, std::uint32_t, bool, bool) override {
      return nullptr;
    }

    bool is_sink_available(const std::string &sink) override {
      probed_sink = sink;
      return true;
    }

    std::optional<platf::sink_t> sink_info() override {
      return std::nullopt;
    }

    bool supports_keep_default_sink() const override {
      return supports_keep;
    }

    bool supports_keep;  ///< Whether this backend supports keep-default capture.
    std::string probed_sink;  ///< Sink most recently passed to is_sink_available().
  };

  /**
   * @brief Build an audio context whose host sink differs from the configured sink.
   * @param supports_keep Whether the fake backend supports keep-default capture.
   * @param probed Receives the fake backend so tests can inspect the probed sink.
   * @return Audio context with host sink "hw-default".
   */
  audio_ctx_t make_probe_ctx(bool supports_keep, probe_audio_control_t *&probed) {
    auto control = std::make_unique<probe_audio_control_t>(supports_keep);
    probed = control.get();

    audio_ctx_t ctx {};
    ctx.control = std::move(control);
    ctx.restore_sink = false;
    ctx.sink.host = "hw-default";
    return ctx;
  }

  /**
   * @brief Preserve the global audio config while a probe test rewrites it.
   */
  struct audio_config_guard_t {
    audio_config_guard_t() = default;
    audio_config_guard_t(const audio_config_guard_t &) = delete;
    audio_config_guard_t &operator=(const audio_config_guard_t &) = delete;
    audio_config_guard_t(audio_config_guard_t &&) = delete;
    audio_config_guard_t &operator=(audio_config_guard_t &&) = delete;

    bool keep_default_sink = config::audio.keep_default_sink;  ///< Saved keep_default_sink value.
    std::string sink = config::audio.sink;  ///< Saved audio_sink value.

    ~audio_config_guard_t() noexcept {
      try {
        config::audio.keep_default_sink = keep_default_sink;
        config::audio.sink = sink;
      } catch (...) {
        std::fputs("audio_config_guard_t: failed to restore audio config\n", stderr);
      }
    }
  };
}  // namespace

TEST(SinkAvailabilityProbeTest, KeepDefaultProbesConfiguredSink) {
  const audio_config_guard_t guard;
  config::audio.keep_default_sink = true;
  config::audio.sink = "configured-sink";

  probe_audio_control_t *probed = nullptr;
  auto ctx = make_probe_ctx(true, probed);

  EXPECT_TRUE(is_audio_ctx_sink_available(ctx));
  EXPECT_EQ(probed->probed_sink, "configured-sink");
}

TEST(SinkAvailabilityProbeTest, KeepDefaultWithoutConfiguredSinkProbesHostSink) {
  const audio_config_guard_t guard;
  config::audio.keep_default_sink = true;
  config::audio.sink.clear();

  probe_audio_control_t *probed = nullptr;
  auto ctx = make_probe_ctx(true, probed);

  EXPECT_TRUE(is_audio_ctx_sink_available(ctx));
  EXPECT_EQ(probed->probed_sink, "hw-default");
}

TEST(SinkAvailabilityProbeTest, SwapModeProbesHostSink) {
  const audio_config_guard_t guard;
  config::audio.keep_default_sink = false;
  config::audio.sink = "configured-sink";

  probe_audio_control_t *probed = nullptr;
  auto ctx = make_probe_ctx(true, probed);

  EXPECT_TRUE(is_audio_ctx_sink_available(ctx));
  EXPECT_EQ(probed->probed_sink, "hw-default");
}

TEST(SinkAvailabilityProbeTest, UnsupportedBackendProbesHostSink) {
  const audio_config_guard_t guard;
  config::audio.keep_default_sink = true;
  config::audio.sink = "configured-sink";

  probe_audio_control_t *probed = nullptr;
  auto ctx = make_probe_ctx(false, probed);

  EXPECT_TRUE(is_audio_ctx_sink_available(ctx));
  EXPECT_EQ(probed->probed_sink, "hw-default");
}

namespace {
  /**
   * @brief Microphone stub that never blocks the capture loop.
   */
  class stub_mic_t: public platf::mic_t {
  public:
    platf::capture_e sample(std::vector<float> &frame_buffer) override {
      (void) frame_buffer;
      return platf::capture_e::timeout;
    }
  };

  /**
   * @brief Backend that records the capture() orchestration calls for verification.
   *
   * Only set_sink() is virtual on the NVI shell: capture-only selection is
   * handled by the base and never reaches the backend when supported.
   */
  class recording_audio_control_t: public platf::audio_control_t {
  public:
    int set_sink(const std::string &sink) override {
      calls.push_back("set_sink:" + sink);
      return set_sink_status;
    }

    bool supports_keep_default_sink() const override {
      return supports_keep;
    }

    std::unique_ptr<platf::mic_t> microphone(const std::uint8_t *mapping, int channels, std::uint32_t sample_rate, std::uint32_t frame_size, bool continuous_audio, bool host_audio_enabled) override {
      (void) mapping;
      (void) channels;
      (void) sample_rate;
      (void) frame_size;
      (void) continuous_audio;
      (void) host_audio_enabled;
      calls.emplace_back("microphone");
      return std::make_unique<stub_mic_t>();
    }

    bool is_sink_available(const std::string &) override {
      return true;
    }

    std::optional<platf::sink_t> sink_info() override {
      return std::nullopt;
    }

    /**
     * @brief Find the position of a recorded call in the call sequence.
     * @param prefix Call name prefix to search for.
     * @return Index of the first matching call, or calls.size() when absent.
     */
    std::size_t call_index(std::string_view prefix) const {
      for (std::size_t i = 0; i < calls.size(); ++i) {
        if (calls[i].compare(0, prefix.size(), prefix) == 0) {
          return i;
        }
      }
      return calls.size();
    }

    bool supports_keep = true;  ///< Whether capture-only selection is supported without swapping.
    int set_sink_status = 0;  ///< Status returned by set_sink().
    std::vector<std::string> calls;  ///< Recorded call sequence in invocation order.
  };

  /**
   * @brief Build a capture-only routing that never touches the host default.
   * @return Startup plan targeting the saved host sink.
   */
  capture_routing_t make_capture_routing() {
    const capture_routing_input_t input {
      .keep_default_requested = true,
      .platform_supports_keep_default = true,
      .host_audio_enabled = false,
      .channel_count = 2,
      .host_sink = "hw-default",
      .config_sink = "",
      .null_sinks = std::nullopt,
    };
    return resolve_capture_routing(input);
  }

  /**
   * @brief Build a swap routing that swaps to the virtual sink and restores it.
   * @return Startup plan targeting the virtual stereo sink.
   */
  capture_routing_t make_swap_routing() {
    const capture_routing_input_t input {
      .keep_default_requested = false,
      .platform_supports_keep_default = true,
      .host_audio_enabled = false,
      .channel_count = 2,
      .host_sink = "hw-default",
      .config_sink = "",
      .null_sinks = test_null_sinks(),
    };
    return resolve_capture_routing(input);
  }

  /**
   * @brief Build a no-op routing with nothing to swap.
   * @return Startup plan targeting the host sink it already points at.
   */
  capture_routing_t make_none_routing() {
    const capture_routing_input_t input {
      .keep_default_requested = false,
      .platform_supports_keep_default = true,
      .host_audio_enabled = false,
      .channel_count = 2,
      .host_sink = "hw-default",
      .config_sink = "",
      .null_sinks = std::nullopt,
    };
    return resolve_capture_routing(input);
  }
}  // namespace

/**
 * @brief The capture-only path must record without swapping the host default.
 *
 * The NVI shell handles capture_only without ever calling the backend's
 * set_sink(), so the backend sees no swap call and the target is visible
 * through the shared recorded sink.
 */
TEST(CaptureSinkDispatchTest, CapturePathSkipsBackendSwap) {
  recording_audio_control_t control;
  const auto routing = make_capture_routing();
  ASSERT_EQ(routing.action, sink_action_e::capture_only);

  EXPECT_TRUE(select_audio_capture_sink(control, routing));
  EXPECT_EQ(control.call_index("set_sink"), control.calls.size());
  EXPECT_EQ(control.recorded_sink(), "hw-default");
}

/**
 * @brief Capture-only on a legacy backend must fall back to the swap path.
 */
TEST(CaptureSinkDispatchTest, LegacyCaptureFallsBackToSetSink) {
  recording_audio_control_t control;
  control.supports_keep = false;
  const auto routing = make_capture_routing();
  ASSERT_EQ(routing.action, sink_action_e::capture_only);

  EXPECT_TRUE(select_audio_capture_sink(control, routing));
  EXPECT_EQ(control.call_index("set_sink:hw-default"), 0U);
  EXPECT_EQ(control.recorded_sink(), "hw-default");
}

/**
 * @brief A failed legacy fallback must abort before any further setup.
 */
TEST(CaptureSinkDispatchTest, LegacyFallbackFailureAbortsStartup) {
  recording_audio_control_t control;
  control.supports_keep = false;
  control.set_sink_status = -1;

  EXPECT_FALSE(select_audio_capture_sink(control, make_capture_routing()));
}

/**
 * @brief The swap path must swap the host default through the NVI shell.
 */
TEST(CaptureSinkDispatchTest, SwapPathUsesSetSink) {
  recording_audio_control_t control;
  const auto routing = make_swap_routing();
  ASSERT_EQ(routing.action, sink_action_e::swap_default);

  EXPECT_TRUE(select_audio_capture_sink(control, routing));
  EXPECT_EQ(control.call_index("set_sink:" + routing.target), 0U);
  EXPECT_EQ(control.recorded_sink(), routing.target);
}

/**
 * @brief A failed swap must abort before any further setup.
 */
TEST(CaptureSinkDispatchTest, SwapFailureAbortsStartup) {
  recording_audio_control_t control;
  control.set_sink_status = -1;

  EXPECT_FALSE(select_audio_capture_sink(control, make_swap_routing()));
  EXPECT_TRUE(control.recorded_sink().empty());
}

/**
 * @brief A no-op routing must skip the sink call entirely.
 */
TEST(CaptureSinkDispatchTest, NonePathSkipsSinkCall) {
  recording_audio_control_t control;
  const auto routing = make_none_routing();
  ASSERT_EQ(routing.action, sink_action_e::none);

  EXPECT_TRUE(select_audio_capture_sink(control, routing));
  EXPECT_TRUE(control.calls.empty());
  EXPECT_TRUE(control.recorded_sink().empty());
}

/**
 * @brief The restore flag must follow the routing decision in both modes.
 */
TEST(CaptureRestoreTest, RecordsRoutingRestoreDecision) {
  using enum audio::sink_action_e;
  audio_ctx_t ctx {};
  ctx.restore_sink = true;
  ctx.restore_sink = make_capture_routing().action == swap_default;
  EXPECT_FALSE(ctx.restore_sink);

  ctx.restore_sink = make_swap_routing().action == swap_default;
  EXPECT_TRUE(ctx.restore_sink);

  ctx.restore_sink = make_none_routing().action == swap_default;
  EXPECT_FALSE(ctx.restore_sink);
}

namespace {
  /**
   * @brief Backend that exercises the NVI shell with plain set_sink recording.
   */
  class record_audio_control_t: public platf::audio_control_t {
  public:
    int set_sink(const std::string &) override {
      return 0;
    }

    bool supports_keep_default_sink() const override {
      return true;
    }

    std::unique_ptr<platf::mic_t> microphone(const std::uint8_t *, int, std::uint32_t, std::uint32_t, bool, bool) override {
      return nullptr;
    }

    bool is_sink_available(const std::string &) override {
      return true;
    }

    std::optional<platf::sink_t> sink_info() override {
      return std::nullopt;
    }
  };
}  // namespace

/**
 * @brief The NVI shell must record capture-only selections for microphone().
 */
TEST(BaseSinkRecordTest, CaptureOnlyIsSnapshotVisible) {
  record_audio_control_t control;
  EXPECT_EQ(control.recorded_sink(), "");
  EXPECT_EQ(control.select_sink("recorded-sink", platf::sink_route_mode_e::capture_only), 0);
  EXPECT_EQ(control.recorded_sink(), "recorded-sink");
}

/**
 * @brief The NVI shell must record successful swaps for microphone().
 */
TEST(BaseSinkRecordTest, SwapIsSnapshotVisible) {
  record_audio_control_t control;
  EXPECT_EQ(control.select_sink("swap-sink", platf::sink_route_mode_e::swap_default), 0);
  EXPECT_EQ(control.recorded_sink(), "swap-sink");
}

/**
 * @brief restore_sink() must swap back without touching the recorded sink.
 */
TEST(BaseSinkRecordTest, RestoreSwapsBackWithoutRecording) {
  record_audio_control_t control;
  EXPECT_EQ(control.select_sink("recorded-sink", platf::sink_route_mode_e::capture_only), 0);
  EXPECT_EQ(control.restore_sink("hw-default"), 0);
  EXPECT_EQ(control.recorded_sink(), "recorded-sink");
}
