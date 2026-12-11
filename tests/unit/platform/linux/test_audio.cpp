/**
 * @file tests/unit/platform/linux/test_audio.cpp
 * @brief Tests for Linux audio sink handling and the capture channel map.
 */

#ifdef __linux__

  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <algorithm>
  #include <chrono>
  #include <string>
  #include <vector>

  // lib includes
  #include <pulse/pulseaudio.h>

  // local includes
  #include "src/config.h"
  #include "src/platform/common.h"
  #include "src/thread_safe.h"

namespace platf {
  bool fill_canonical_channel_map(int channels, pa_channel_map &pa_map);

  namespace pa {
    /**
     * @brief Forward a PulseAudio integer result to the caller's alarm.
     * @param value Result supplied by PulseAudio.
     * @param userdata Alarm receiving the result.
     */
    void cb_i(pa_context *, std::uint32_t value, void *userdata);

    /**
     * @brief Forward PulseAudio operation completion to the caller's alarm.
     * @param status Nonzero on success, zero on failure.
     * @param userdata Alarm receiving the translated result.
     */
    void success_cb(pa_context *, int status, void *userdata);
  }  // namespace pa
}  // namespace platf

namespace {
  /**
   * @brief Collect the speaker positions a channel map describes.
   *
   * @param pa_map Channel map to read.
   * @return The positions of its channels, in channel order.
   */
  std::vector<pa_channel_position_t> positions_of(const pa_channel_map &pa_map) {
    return {pa_map.map, pa_map.map + pa_map.channels};
  }
}  // namespace

/**
 * @brief Capture must use the canonical layout, whatever Opus mapping the client asked for.
 *
 * The Opus mapping is applied by the multistream encoder and undone by the client when it
 * decodes, so applying it to the captured PCM as well leaves the client rendering permuted
 * channels. The webOS client requests 0,1,4,5,2,3, which would put the centre channel on the
 * rear left speaker.
 */
TEST(LinuxAudioChannelMap, Surround51UsesCanonicalOrder) {
  pa_channel_map pa_map;
  ASSERT_TRUE(platf::fill_canonical_channel_map(6, pa_map));

  const std::vector<pa_channel_position_t> expected {
    PA_CHANNEL_POSITION_FRONT_LEFT,
    PA_CHANNEL_POSITION_FRONT_RIGHT,
    PA_CHANNEL_POSITION_FRONT_CENTER,
    PA_CHANNEL_POSITION_LFE,
    PA_CHANNEL_POSITION_REAR_LEFT,
    PA_CHANNEL_POSITION_REAR_RIGHT
  };
  EXPECT_EQ(positions_of(pa_map), expected);
}

/**
 * @brief Stereo capture maps onto the two front channels.
 */
TEST(LinuxAudioChannelMap, StereoUsesCanonicalOrder) {
  pa_channel_map pa_map;
  ASSERT_TRUE(platf::fill_canonical_channel_map(2, pa_map));

  const std::vector<pa_channel_position_t> expected {
    PA_CHANNEL_POSITION_FRONT_LEFT,
    PA_CHANNEL_POSITION_FRONT_RIGHT
  };
  EXPECT_EQ(positions_of(pa_map), expected);
}

/**
 * @brief 7.1 capture adds the two side channels to the 5.1 layout.
 */
TEST(LinuxAudioChannelMap, Surround71UsesCanonicalOrder) {
  pa_channel_map pa_map;
  ASSERT_TRUE(platf::fill_canonical_channel_map(8, pa_map));

  const std::vector<pa_channel_position_t> expected {
    PA_CHANNEL_POSITION_FRONT_LEFT,
    PA_CHANNEL_POSITION_FRONT_RIGHT,
    PA_CHANNEL_POSITION_FRONT_CENTER,
    PA_CHANNEL_POSITION_LFE,
    PA_CHANNEL_POSITION_REAR_LEFT,
    PA_CHANNEL_POSITION_REAR_RIGHT,
    PA_CHANNEL_POSITION_SIDE_LEFT,
    PA_CHANNEL_POSITION_SIDE_RIGHT
  };
  EXPECT_EQ(positions_of(pa_map), expected);
}

/**
 * @brief The map the backend hands PulseAudio must be a valid one.
 */
TEST(LinuxAudioChannelMap, ProducesValidPulseAudioMaps) {
  for (const int channels : {2, 6, 8}) {
    pa_channel_map pa_map;
    ASSERT_TRUE(platf::fill_canonical_channel_map(channels, pa_map)) << "channels: " << channels;
    EXPECT_TRUE(pa_channel_map_valid(&pa_map)) << "channels: " << channels;
  }
}

/**
 * @brief Channel counts with no known speaker layout are rejected rather than read out of bounds.
 */
TEST(LinuxAudioChannelMap, RejectsUnsupportedChannelCounts) {
  pa_channel_map pa_map;
  EXPECT_FALSE(platf::fill_canonical_channel_map(0, pa_map));
  EXPECT_FALSE(platf::fill_canonical_channel_map(-1, pa_map));
  EXPECT_FALSE(platf::fill_canonical_channel_map(platf::speaker::MAX_SPEAKERS + 1, pa_map));
}

/**
 * @brief PulseAudio integer callbacks ring the supplied alarm without requiring a context.
 */
TEST(LinuxAudioCallbackTest, ForwardsIntegerResultWithoutContext) {
  safe::alarm_raw_t<int> alarm;
  platf::pa::cb_i(nullptr, 42, &alarm);

  ASSERT_TRUE(alarm.wait_for(std::chrono::milliseconds {0}));
  ASSERT_TRUE(alarm.status().has_value());
  EXPECT_EQ(*alarm.status(), 42);
}

/**
 * @brief PulseAudio success callbacks preserve the zero-success and one-failure alarm convention.
 */
TEST(LinuxAudioCallbackTest, TranslatesSuccessAndFailureWithoutContext) {
  for (const int status : {0, 1, -1}) {
    safe::alarm_raw_t<int> alarm;
    platf::pa::success_cb(nullptr, status, &alarm);

    ASSERT_TRUE(alarm.wait_for(std::chrono::milliseconds {0}));
    ASSERT_TRUE(alarm.status().has_value());
    EXPECT_EQ(*alarm.status(), status == 0 ? 1 : 0);
  }
}

namespace {
  /**
   * @brief Restore the keep_default_sink setting when a test scope ends.
   */
  class keep_default_sink_guard_t {
  public:
    /**
     * @brief Save the current keep-default audio settings.
     */
    keep_default_sink_guard_t():
        original_keep_ {config::audio.keep_default_sink},
        original_sink_ {config::audio.sink} {
    }

    /**
     * @brief Restore the saved keep-default audio settings.
     */
    ~keep_default_sink_guard_t() {
      config::audio.keep_default_sink = original_keep_;
      config::audio.sink = original_sink_;
    }

  private:
    bool original_keep_;  ///< keep_default_sink value present before the test changed the setting.
    std::string original_sink_;  ///< audio_sink value present before the test changed the setting.
  };

  /**
   * @brief Read-only PulseAudio sink-name probe that never loads modules.
   */
  struct sink_name_probe_t {
    std::vector<std::string> names;  ///< Sink names observed in the graph.
    safe::alarm_raw_t<int> *done = nullptr;  ///< Alarm rung when listing completes.
  };

  /**
   * @brief Collect one sink name per PulseAudio introspection callback.
   *
   * @param info PulseAudio introspection info supplied to the callback.
   * @param userdata Caller-provided pointer passed through the callback.
   */
  void collect_sink_name(pa_context *, const pa_sink_info *info, int, void *userdata) {
    auto *probe = static_cast<sink_name_probe_t *>(userdata);
    if (info == nullptr || info->name == nullptr) {
      probe->done->ring(0);
      return;
    }
    probe->names.emplace_back(info->name);
  }

  /**
   * @brief Whether any Sunshine null sink is currently in the PulseAudio graph.
   *
   * Read-only introspection through a private connection: unlike
   * audio_control_t::sink_info(), it never loads modules, so it establishes
   * the pre-existing graph state for the no-creation assertion below.
   *
   * @return True when a `sink-sunshine-*` sink is present, or when the graph
   *         cannot be queried (fail closed: skip the strong assertion).
   */
  bool sunshine_null_sinks_preexist() {
    util::safe_ptr<pa_mainloop, &pa_mainloop_free> loop {pa_mainloop_new()};
    if (!loop) {
      return true;
    }
    util::safe_ptr<pa_context, &pa_context_unref> ctx {
      pa_context_new(pa_mainloop_get_api(loop.get()), "sunshine-test-sink-probe")
    };
    if (!ctx || pa_context_connect(ctx.get(), nullptr, PA_CONTEXT_NOFLAGS, nullptr) < 0) {
      return true;
    }

    int status = 0;
    for (int attempt = 0; attempt < 100; ++attempt) {
      const auto state = pa_context_get_state(ctx.get());
      if (state == PA_CONTEXT_READY) {
        break;
      }
      if (state == PA_CONTEXT_FAILED || state == PA_CONTEXT_TERMINATED) {
        return true;
      }
      pa_mainloop_iterate(loop.get(), 1, &status);
    }
    if (pa_context_get_state(ctx.get()) != PA_CONTEXT_READY) {
      return true;
    }

    sink_name_probe_t probe {};
    safe::alarm_raw_t<int> done;
    probe.done = &done;
    util::safe_ptr<pa_operation, &pa_operation_unref> op {
      pa_context_get_sink_info_list(ctx.get(), collect_sink_name, &probe)
    };
    if (!op) {
      return true;
    }

    for (int attempt = 0; attempt < 100 && !done.wait_for(std::chrono::milliseconds {10}); ++attempt) {
      pa_mainloop_iterate(loop.get(), 1, &status);
    }
    if (!done.status().has_value()) {
      return true;
    }

    pa_context_disconnect(ctx.get());
    return std::any_of(probe.names.begin(), probe.names.end(), [](const std::string &name) {
      return name.rfind("sink-sunshine-", 0) == 0;
    });
  }
}  // namespace

TEST(KeepDefaultSinkAudioTest, CaptureSinkKeepsHostDefaultSink) {
  keep_default_sink_guard_t guard;
  config::audio.keep_default_sink = true;

  auto control = platf::audio_control();
  if (!control) {
    GTEST_SKIP() << "PulseAudio is unavailable in this environment";
  }

  ASSERT_TRUE(control->supports_keep_default_sink());

  auto before = control->sink_info();
  ASSERT_TRUE(before.has_value());

  // A nonexistent sink proves the capture path never swaps: set_sink would fail with -1.
  EXPECT_EQ(control->select_sink("sunshine-test-nonexistent-sink", platf::sink_route_mode_e::capture_only), 0);
  // The sink must be recorded for the monitor lookup in microphone().
  EXPECT_EQ(control->recorded_sink(), "sunshine-test-nonexistent-sink");

  auto after = control->sink_info();
  ASSERT_TRUE(after.has_value());
  EXPECT_EQ(after->host, before->host);
}

/**
 * @brief Keep-default with a non-virtual sink must not create virtual sinks.
 *
 * The keep-default path captures the configured (or host) monitor directly, so
 * resolving sink info must skip virtual-sink creation unless the configured sink
 * explicitly names one of the Sunshine null sinks.
 */
TEST(KeepDefaultSinkAudioTest, NonVirtualSinkCreatesNoNullSinks) {
  keep_default_sink_guard_t guard;
  config::audio.keep_default_sink = true;
  config::audio.sink.clear();

  auto control = platf::audio_control();
  if (!control) {
    GTEST_SKIP() << "PulseAudio is unavailable in this environment";
  }

  const bool preexisting_null_sinks = sunshine_null_sinks_preexist();

  auto baseline = control->sink_info();
  ASSERT_TRUE(baseline.has_value());

  // With no pre-existing virtual sinks, keep-default resolution must not
  // create any: a baseline-vs-after equality check alone cannot catch an
  // unconditional ensure_sink(), since both sides would agree it ran.
  // Sinks adopted from another session or persistent config are not created
  // here, so the strong check only applies to a clean graph.
  if (!preexisting_null_sinks) {
    EXPECT_FALSE(baseline->null.has_value())
      << "keep-default sink resolution created virtual sinks on an empty graph";
  }

  config::audio.sink = "sunshine-test-non-virtual-sink";
  auto after = control->sink_info();
  ASSERT_TRUE(after.has_value());
  EXPECT_EQ(after->host, baseline->host);
  EXPECT_EQ(after->null.has_value(), baseline->null.has_value());
}

TEST(NullSinkOwnershipTest, AdoptedSinksSurvivePeerTeardown) {
  auto first = platf::audio_control();
  if (!first) {
    GTEST_SKIP() << "PulseAudio is unavailable in this environment";
  }

  auto first_sink = first->sink_info();
  ASSERT_TRUE(first_sink.has_value());
  ASSERT_TRUE(first_sink->null.has_value()) << "Sunshine null sinks missing from the graph";

  // A second session adopts the same sinks; tearing it down must not unload
  // sinks it didn't create (previously this yanked routed streams back to
  // the host default on every disconnect).
  {
    auto second = platf::audio_control();
    ASSERT_TRUE(second) << "PulseAudio rejected a second control connection";
    auto second_sink = second->sink_info();
    ASSERT_TRUE(second_sink.has_value());
    ASSERT_TRUE(second_sink->null.has_value());
  }

  auto after = first->sink_info();
  ASSERT_TRUE(after.has_value());
  EXPECT_TRUE(after->null.has_value()) << "Peer teardown unloaded adopted null sinks";
}

#endif  // __linux__
