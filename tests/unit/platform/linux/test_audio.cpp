/**
 * @file tests/unit/platform/linux/test_audio.cpp
 * @brief Tests for Linux audio capture and sink selection.
 */

#ifdef __linux__

  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <array>
  #include <chrono>
  #include <cstdint>
  #include <functional>
  #include <memory>
  #include <optional>
  #include <span>
  #include <string>
  #include <string_view>
  #include <vector>

  // lib includes
  #include <pulse/pulseaudio.h>

  // local includes
  #include "src/config.h"
  #include "src/platform/common.h"
  #include "src/thread_safe.h"
  #include "src/utility.h"

namespace platf {
  bool fill_canonical_channel_map(int channels, pa_channel_map &pa_map);

  namespace pa {
    std::unique_ptr<audio_control_t> disconnected_audio_control();
    void add_sink(audio_sink_map_t &sinks, const pa_sink_info &sink);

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

    /**
     * @brief Module index of each of Sunshine's virtual sinks: stereo, 5.1 and 7.1.
     */
    using null_modules_t = std::array<std::uint32_t, 3>;

    /**
     * @brief Whether each of Sunshine's virtual sinks is in the sink list: stereo, 5.1 and 7.1.
     */
    using null_found_t = std::array<bool, 3>;

    /**
     * @brief Loads a virtual sink from its name and channel mapping and returns its module index.
     */
    using null_loader_t = std::function<std::uint32_t(const char *name, std::span<const std::uint8_t> channel_mapping)>;

    /**
     * @brief Record a listed sink if it is one of Sunshine's virtual sinks.
     * @param listed Sink from the server's sink list.
     * @param modules Set to the sink's owner module when it matches.
     * @param found Set when the sink matches.
     */
    void match_null_sink(const pa_sink_info &listed, null_modules_t &modules, null_found_t &found);

    /**
     * @brief Load the virtual sinks that aren't listed.
     * @param found Whether each virtual sink is in the sink list.
     * @param modules Set to the new module of each sink loaded here.
     * @param load Loads a sink.
     * @return Names of the virtual sinks when all of them exist afterwards.
     */
    std::optional<sink_t::null_t> ensure_null_sinks(const null_found_t &found, null_modules_t &modules, const null_loader_t &load);
  }  // namespace pa
}  // namespace platf

/**
 * @brief External routing requires no server changes and never substitutes the default monitor.
 */
TEST(PulseAudioTest, ExternalAudioLeavesPlaybackToTheMixer) {
  const auto saved = config::audio;
  auto restore = util::fail_guard([&saved] {
    config::audio = saved;
  });
  config::audio.external_audio = true;
  config::audio.sink = "effect_input.eq10";

  const auto control = platf::pa::disconnected_audio_control();
  const auto sink = control->sink_info();
  ASSERT_TRUE(sink);
  EXPECT_EQ(sink->host, config::audio.sink);
  EXPECT_FALSE(sink->null);
  EXPECT_EQ(control->set_sink("another-sink"), 0);

  // A disconnected server cannot resolve the requested monitor.
  for (const bool host_audio : {false, true}) {
    EXPECT_FALSE(control->microphone(nullptr, 2, 48000, 240, false, host_audio));
  }

  config::audio.sink.clear();
  EXPECT_FALSE(control->sink_info());
}

TEST(PulseAudioTest, SinkSuggestionsUseMonitorLookupNamesAndIgnoreUnnamedSinks) {
  platf::audio_sink_map_t sinks;
  pa_sink_info info {};
  platf::pa::add_sink(sinks, info);
  info.name = "";
  platf::pa::add_sink(sinks, info);
  EXPECT_TRUE(sinks.empty());
  info.name = "alsa_output.usb-1";
  info.description = "USB Speakers";
  platf::pa::add_sink(sinks, info);
  info.name = "custom_sink";
  info.description = nullptr;
  platf::pa::add_sink(sinks, info);
  EXPECT_EQ(sinks.at("alsa_output.usb-1"), "USB Speakers");
  EXPECT_EQ(sinks.at("custom_sink"), "custom_sink");
}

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
   * @brief A sink as the server lists it.
   * @param name Sink name.
   * @param owner_module Module that owns the sink, or PA_INVALID_INDEX for a native PipeWire sink.
   * @return Sink info with only the fields sink discovery reads.
   */
  pa_sink_info listed_sink(const char *name, std::uint32_t owner_module) {
    pa_sink_info info {};
    info.name = name;
    info.owner_module = owner_module;
    return info;
  }

  /**
   * @brief A sink that one call to the loader was asked for.
   */
  struct load_call_t {
    std::string name;  ///< Name of the sink to load.
    std::size_t channels;  ///< Channel count of its mapping.
  };

  /**
   * @brief Run sink discovery over a sink list, as `server_t::sink_info()` does.
   * @param sinks Sink list reported by the server.
   * @param modules Module indexes, updated by discovery.
   * @param loads Receives one entry per sink the loader was asked to load.
   * @param failing_sink Name of a sink whose load fails, or nullptr.
   * @return Names of the virtual sinks when all of them exist.
   */
  std::optional<platf::sink_t::null_t> discover_null_sinks(const std::vector<pa_sink_info> &sinks, platf::pa::null_modules_t &modules, std::vector<load_call_t> &loads, const char *failing_sink = nullptr) {
    platf::pa::null_found_t found {};
    for (const auto &sink : sinks) {
      platf::pa::match_null_sink(sink, modules, found);
    }

    return platf::pa::ensure_null_sinks(found, modules, [&](const char *name, std::span<const std::uint8_t> channel_mapping) {
      loads.push_back({name, channel_mapping.size()});
      if (failing_sink && std::string_view {name} == failing_sink) {
        return static_cast<std::uint32_t>(PA_INVALID_INDEX);
      }
      return static_cast<std::uint32_t>(100 + loads.size());
    });
  }

  constexpr auto stereo = "sink-sunshine-stereo";  ///< Name of Sunshine's stereo sink.
  constexpr auto surround51 = "sink-sunshine-surround51";  ///< Name of Sunshine's 5.1 sink.
  constexpr auto surround71 = "sink-sunshine-surround71";  ///< Name of Sunshine's 7.1 sink.
  constexpr std::uint32_t no_module = PA_INVALID_INDEX;  ///< Owner module of a native PipeWire sink.
}  // namespace

/**
 * @brief Native PipeWire sinks (no owner module) are used as they are and nothing is loaded.
 *
 * Loading them again would create a second sink with the same name, and Sunshine would fall
 * back to capturing the host sink's monitor.
 */
TEST(LinuxAudioNullSinkTest, UsesNativeSinksWithoutLoading) {
  platf::pa::null_modules_t modules {no_module, no_module, no_module};
  std::vector<load_call_t> loads;

  const auto null = discover_null_sinks({listed_sink("alsa_output.pci-0000_00_1f.3.analog-stereo", 3), listed_sink(stereo, no_module), listed_sink(surround51, no_module), listed_sink(surround71, no_module)}, modules, loads);

  EXPECT_TRUE(loads.empty());
  ASSERT_TRUE(null.has_value());
  EXPECT_EQ(null->stereo, stereo);
  EXPECT_EQ(null->surround51, surround51);
  EXPECT_EQ(null->surround71, surround71);
  EXPECT_EQ(modules, (platf::pa::null_modules_t {no_module, no_module, no_module}));
}

/**
 * @brief With a module-backed stereo sink and a native 7.1 sink listed, only the 5.1 sink is loaded.
 *
 * The stereo sink keeps its owner module so it is still unloaded on shutdown.
 */
TEST(LinuxAudioNullSinkTest, LoadsOnlyTheMissingSink) {
  platf::pa::null_modules_t modules {no_module, no_module, no_module};
  std::vector<load_call_t> loads;

  const auto null = discover_null_sinks({listed_sink(surround71, no_module), listed_sink(stereo, 42)}, modules, loads);

  ASSERT_EQ(loads.size(), 1u);
  EXPECT_EQ(loads[0].name, surround51);
  EXPECT_EQ(loads[0].channels, 6u);
  ASSERT_TRUE(null.has_value());
  EXPECT_EQ(null->surround51, surround51);
  EXPECT_EQ(modules, (platf::pa::null_modules_t {42, 101, no_module}));
}

/**
 * @brief With none of the sinks listed, all three are loaded with their channel mappings.
 */
TEST(LinuxAudioNullSinkTest, LoadsAllSinksWhenNoneAreListed) {
  platf::pa::null_modules_t modules {no_module, no_module, no_module};
  std::vector<load_call_t> loads;

  const auto null = discover_null_sinks({listed_sink("alsa_output.usb-headset.analog-stereo", 5)}, modules, loads);

  ASSERT_EQ(loads.size(), 3u);
  EXPECT_EQ(loads[0].name, stereo);
  EXPECT_EQ(loads[0].channels, 2u);
  EXPECT_EQ(loads[1].name, surround51);
  EXPECT_EQ(loads[1].channels, 6u);
  EXPECT_EQ(loads[2].name, surround71);
  EXPECT_EQ(loads[2].channels, 8u);
  EXPECT_TRUE(null.has_value());
  EXPECT_EQ(modules, (platf::pa::null_modules_t {101, 102, 103}));
}

/**
 * @brief When one sink fails to load, the others are still loaded but no virtual sinks are reported.
 */
TEST(LinuxAudioNullSinkTest, ReportsNoSinksWhenOneFailsToLoad) {
  platf::pa::null_modules_t modules {no_module, no_module, no_module};
  std::vector<load_call_t> loads;

  const auto null = discover_null_sinks({}, modules, loads, surround51);

  EXPECT_EQ(loads.size(), 3u);
  EXPECT_FALSE(null.has_value());
  EXPECT_EQ(modules, (platf::pa::null_modules_t {101, no_module, 103}));
}

#endif  // __linux__
