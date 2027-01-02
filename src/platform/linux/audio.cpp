/**
 * @file src/platform/linux/audio.cpp
 * @brief Definitions for audio control on Linux.
 */
// standard includes
#include <algorithm>
#include <array>
#include <bitset>
#include <chrono>
#include <span>
#include <sstream>
#include <thread>

// lib includes
#include <boost/regex.hpp>
#include <pulse/error.h>
#include <pulse/pulseaudio.h>
#include <pulse/simple.h>

// local includes
#include "src/config.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/thread_safe.h"

namespace platf {
  using namespace std::literals;

  /**
   * @brief PulseAudio position for each `speaker::speaker_e`, in `speaker_e` order.
   */
  constexpr std::array<pa_channel_position_t, speaker::MAX_SPEAKERS> position_mapping {
    PA_CHANNEL_POSITION_FRONT_LEFT,
    PA_CHANNEL_POSITION_FRONT_RIGHT,
    PA_CHANNEL_POSITION_FRONT_CENTER,
    PA_CHANNEL_POSITION_LFE,
    PA_CHANNEL_POSITION_REAR_LEFT,
    PA_CHANNEL_POSITION_REAR_RIGHT,
    PA_CHANNEL_POSITION_SIDE_LEFT,
    PA_CHANNEL_POSITION_SIDE_RIGHT,
  };

  /**
   * @brief Convert a PulseAudio operation result to a log string.
   *
   * @param name Human-readable name to assign.
   * @param mapping Opus channel mapping table for the requested layout.
   * @param channels Number of audio channels in the stream.
   * @return Value converted to string.
   */
  std::string to_string(const char *name, const std::uint8_t *mapping, int channels) {
    std::stringstream ss;

    ss << "rate=48000 sink_name="sv << name << " format=float channels="sv << channels << " channel_map="sv;
    std::for_each_n(mapping, channels - 1, [&ss](std::uint8_t pos) {
      ss << pa_channel_position_to_string(position_mapping[pos]) << ',';
    });

    ss << pa_channel_position_to_string(position_mapping[mapping[channels - 1]]);

    ss << " sink_properties=device.description="sv << name;
    auto result = ss.str();

    BOOST_LOG(debug) << "null-sink args: "sv << result;
    return result;
  }

  /**
   * @brief PulseAudio recording stream and channel metadata.
   */
  struct mic_attr_t: public mic_t {
    util::safe_ptr<pa_simple, &pa_simple_free> mic;  ///< PulseAudio simple recording stream for microphone capture.

    /**
     * @brief Deliver a captured audio sample to Sunshine's audio pipeline.
     *
     * @param sample_buf Sample buf.
     * @return Capture status reported to the streaming pipeline.
     */
    capture_e sample(std::vector<float> &sample_buf) override {
      auto sample_size = sample_buf.size();

      auto buf = sample_buf.data();
      int status;
      if (pa_simple_read(mic.get(), buf, sample_size * sizeof(float), &status)) {
        BOOST_LOG(error) << "pa_simple_read() failed: "sv << pa_strerror(status);

        return capture_e::capture_error;
      }

      return capture_e::ok;
    }
  };

  /**
   * @brief Fill a PulseAudio channel map with the canonical layout for a channel count.
   *
   * Capture always uses the canonical layout, never the Opus channel mapping: the Opus mapping
   * is applied by the multistream encoder and undone by the client, so applying it here too
   * would leave the samples permuted. `speaker::map_stereo`, `map_surround51` and
   * `map_surround71` are the identity over `speaker::speaker_e`, so the canonical position of
   * channel `i` is `position_mapping[i]`.
   *
   * @param channels Number of audio channels in the stream.
   * @param pa_map Channel map to fill; left untouched when `channels` is out of range.
   * @return `true` when the channel count maps onto a known speaker layout.
   */
  bool fill_canonical_channel_map(int channels, pa_channel_map &pa_map) {
    if (channels < 1 || channels > speaker::MAX_SPEAKERS) {
      return false;
    }

    pa_channel_map_init(&pa_map);
    pa_map.channels = static_cast<std::uint8_t>(channels);
    for (int i = 0; i < channels; ++i) {
      pa_map.map[i] = position_mapping[i];
    }

    return true;
  }

  /**
   * @brief Create a microphone capture stream for the requested layout.
   * @details Capture always uses the canonical channel layout; Opus mapping is applied by the encoder.
   *
   * @param channels Number of audio channels in the stream.
   * @param sample_rate Audio sample rate in hertz.
   * @param frame_size Number of samples captured per audio frame.
   * @param source_name Source name.
   * @return Microphone capture object for the requested audio layout, or nullptr on failure.
   */
  std::unique_ptr<mic_t> microphone(int channels, std::uint32_t sample_rate, std::uint32_t frame_size, std::string source_name) {
    // Capture in the canonical channel layout, not the one described by the Opus mapping.
    //
    // The Opus mapping is applied by the multistream encoder in audio.cpp and is undone by
    // the client when it decodes, so the two cancel out. Passing it to PulseAudio as the
    // capture channel map makes PulseAudio reorder the samples as well, and that reordering
    // is never undone: the client ends up rendering permuted channels.
    //
    // This is invisible with the built-in mappings, which are all identities, but it
    // scrambles the audio whenever a client requests custom surround-params (the webOS
    // client asks for 0,1,4,5,2,3). The WASAPI backend ignores the mapping for this reason.
    //
    pa_channel_map pa_map;
    if (!fill_canonical_channel_map(channels, pa_map)) {
      BOOST_LOG(error) << "Unsupported channel count for audio capture: "sv << channels;
      return nullptr;
    }

    auto mic = std::make_unique<mic_attr_t>();

    pa_sample_spec ss {PA_SAMPLE_FLOAT32, sample_rate, (std::uint8_t) channels};

    pa_buffer_attr pa_attr = {
      .maxlength = uint32_t(-1),
      .tlength = uint32_t(-1),
      .prebuf = uint32_t(-1),
      .minreq = uint32_t(-1),
      .fragsize = uint32_t(frame_size * channels * sizeof(float))
    };

    int status;

    mic->mic.reset(
      pa_simple_new(nullptr, "sunshine", pa_stream_direction_t::PA_STREAM_RECORD, source_name.c_str(), "sunshine-record", &ss, &pa_map, &pa_attr, &status)
    );

    if (!mic->mic) {
      auto err_str = pa_strerror(status);
      BOOST_LOG(error) << "pa_simple_new() failed: "sv << err_str;
      return nullptr;
    }

    return mic;
  }

  namespace pa {
    template<bool B, class T>
    struct add_const_helper;

    /**
     * @brief Template helper that preserves constness for const inputs.
     */
    template<class T>
    struct add_const_helper<true, T> {
      /**
       * @brief PulseAudio object type passed to the safe pointer wrapper.
       */
      using type = const std::remove_pointer_t<T> *;
    };

    /**
     * @brief Template helper that leaves non-const inputs mutable.
     */
    template<class T>
    struct add_const_helper<false, T> {
      /**
       * @brief PulseAudio object type passed to the safe pointer wrapper.
       */
      using type = const T *;
    };

    /**
     * @brief PulseAudio callback info type with pointer constness normalized.
     */
    template<class T>
    using add_const_t = typename add_const_helper<std::is_pointer_v<T>, T>::type;

    /**
     * @brief Release memory allocated by PulseAudio.
     *
     * @param p Pointer allocated by PulseAudio and released with `pa_xfree`.
     */
    template<class T>
    void pa_free(T *p) {
      pa_xfree(p);
    }

    /**
     * @brief Owning pointer for a PulseAudio context.
     */
    using ctx_t = util::safe_ptr<pa_context, &pa_context_unref>;
    /**
     * @brief Owning pointer for a PulseAudio mainloop.
     */
    using loop_t = util::safe_ptr<pa_mainloop, &pa_mainloop_free>;
    /**
     * @brief Owning pointer for a PulseAudio asynchronous operation.
     */
    using op_t = util::safe_ptr<pa_operation, &pa_operation_unref>;
    /**
     * @brief Owning pointer for PulseAudio strings allocated with `pa_xmalloc`.
     */
    using string_t = util::safe_ptr<char, &pa_free<char>>;

    /**
     * @brief Callback wrapper for PulseAudio introspection results without an end marker.
     */
    template<class T>
    using cb_simple_t = std::function<void(ctx_t::pointer, add_const_t<T> i)>;

    /**
     * @brief Handle PulseAudio sink-input introspection results.
     *
     * @param ctx Native context object used by the operation or callback.
     * @param i PulseAudio introspection info supplied to the callback.
     * @param userdata Caller-provided pointer passed through the callback.
     */
    template<class T>
    void cb(ctx_t::pointer ctx, add_const_t<T> i, void *userdata) {  // NOSONAR(cpp:S5008): PulseAudio introspection callbacks require a void pointer for user data.
      auto &f = *(cb_simple_t<T> *) userdata;

      // Cannot similarly filter on eol here. Unless reported otherwise assume
      // we have no need for special filtering like cb?
      f(ctx, i);
    }

    /**
     * @brief Callback wrapper for PulseAudio introspection results with an end marker.
     */
    template<class T>
    using cb_t = std::function<void(ctx_t::pointer, add_const_t<T> i, int eol)>;

    /**
     * @brief Handle PulseAudio source introspection results.
     *
     * @param ctx Native context object used by the operation or callback.
     * @param i PulseAudio introspection info supplied to the callback.
     * @param eol PulseAudio end-of-list marker.
     * @param userdata Caller-provided pointer passed through the callback.
     */
    template<class T>
    void cb(ctx_t::pointer ctx, add_const_t<T> i, int eol, void *userdata) {  // NOSONAR(cpp:S5008): PulseAudio introspection callbacks require a void pointer for user data.
      auto &f = *(cb_t<T> *) userdata;

      // For some reason, pulseaudio calls this callback after disconnecting
      if (i && eol) {
        return;
      }

      f(ctx, i, eol);
    }

    /**
     * @brief Forward a PulseAudio integer callback value into a Sunshine alarm.
     * @details The PulseAudio callback signature supplies a context that is not needed to ring the alarm.
     *
     * @param i Integer value returned by the PulseAudio operation.
     * @param userdata Caller-provided pointer passed through the callback.
     */
    void cb_i(ctx_t::pointer, std::uint32_t i, void *userdata) {
      auto alarm = (safe::alarm_raw_t<int> *) userdata;

      alarm->ring(i);
    }

    /**
     * @brief Translate PulseAudio context state changes into server events.
     *
     * @param ctx Native context object used by the operation or callback.
     * @param userdata Caller-provided pointer passed through the callback.
     */
    void ctx_state_cb(ctx_t::pointer ctx, void *userdata) {
      const auto &f = *(std::function<void(ctx_t::pointer)> *) userdata;

      f(ctx);
    }

    /**
     * @brief Record completion of a PulseAudio asynchronous operation.
     * @details The PulseAudio callback signature supplies a context that is not needed to report completion.
     *
     * @param status Native status code returned by the platform API.
     * @param userdata Caller-provided pointer passed through the callback.
     */
    void success_cb(ctx_t::pointer, int status, void *userdata) {
      assert(userdata != nullptr);

      auto alarm = (safe::alarm_raw_t<int> *) userdata;
      alarm->ring(status ? 0 : 1);
    }

    /**
     * @brief Module index of each of Sunshine's virtual sinks, in `null_sinks` order.
     */
    using null_modules_t = std::array<std::uint32_t, 3>;

    /**
     * @brief Whether each of Sunshine's virtual sinks is in the sink list, in `null_sinks` order.
     */
    using null_found_t = std::array<bool, 3>;

    /**
     * @brief Loads a virtual sink from its name and channel mapping.
     *
     * Returns the module index of the new sink, or PA_INVALID_INDEX on failure.
     */
    using null_loader_t = std::function<std::uint32_t(const char *name, std::span<const std::uint8_t> channel_mapping)>;

    /**
     * @brief Name and channel mapping of one of Sunshine's virtual sinks.
     */
    struct null_sink_t {
      const char *name;  ///< Sink name.
      std::span<const std::uint8_t> channel_mapping;  ///< Speaker order of the sink's channels.
    };

    /**
     * @brief Sunshine's virtual sinks: stereo, 5.1 and 7.1.
     */
    constexpr std::array<null_sink_t, 3> null_sinks {{
      {"sink-sunshine-stereo", speaker::map_stereo},
      {"sink-sunshine-surround51", speaker::map_surround51},
      {"sink-sunshine-surround71", speaker::map_surround71},
    }};

    /**
     * @brief Record a listed sink if it is one of Sunshine's virtual sinks.
     *
     * A sink defined natively in PipeWire (e.g. a `support.null-audio-sink` in pipewire.conf.d)
     * has no owner module, so it is listed with PA_INVALID_INDEX as its module. `found` is what
     * tells that it exists.
     *
     * @param listed Sink from the server's sink list.
     * @param modules Set to the sink's owner module when it matches.
     * @param found Set when the sink matches.
     */
    void match_null_sink(const pa_sink_info &listed, null_modules_t &modules, null_found_t &found) {
      for (std::size_t i = 0; i < null_sinks.size(); ++i) {
        if (!std::strcmp(listed.name, null_sinks[i].name)) {
          modules[i] = listed.owner_module;
          found[i] = true;
          return;
        }
      }
    }

    /**
     * @brief Load the virtual sinks that aren't listed.
     *
     * A listed sink is used as it is, even without an owner module: loading another sink with
     * the same name would leave two of them.
     *
     * @param found Whether each virtual sink is in the sink list.
     * @param modules Set to the new module of each sink loaded here.
     * @param load Loads a sink.
     * @return Names of the virtual sinks when all of them exist afterwards.
     */
    std::optional<sink_t::null_t> ensure_null_sinks(const null_found_t &found, null_modules_t &modules, const null_loader_t &load) {  // NOSONAR(cpp:S5213): Not a template so the unit tests can declare and call it.
      bool all_exist = true;
      for (std::size_t i = 0; i < null_sinks.size(); ++i) {
        if (!found[i]) {
          modules[i] = load(null_sinks[i].name, null_sinks[i].channel_mapping);
          all_exist = all_exist && modules[i] != PA_INVALID_INDEX;
        }
      }

      if (!all_exist) {
        return std::nullopt;
      }

      return sink_t::null_t {null_sinks[0].name, null_sinks[1].name, null_sinks[2].name};
    }

    /**
     * @brief PulseAudio server controller that creates and removes Sunshine sinks.
     */
    class server_t: public audio_control_t {
      enum ctx_event_e : int {
        ready,
        terminated,
        failed
      };

    public:
      loop_t loop;  ///< PulseAudio threaded mainloop instance.
      ctx_t ctx;  ///< PulseAudio threaded mainloop context.
      std::string requested_sink;  ///< Requested sink.

      null_modules_t index {PA_INVALID_INDEX, PA_INVALID_INDEX, PA_INVALID_INDEX};  ///< PulseAudio module indexes for Sunshine-created null sinks.

      std::unique_ptr<safe::event_t<ctx_event_e>> events;  ///< Event queue receiving PulseAudio context state changes.
      std::unique_ptr<std::function<void(ctx_t::pointer)>> events_cb;  ///< Callback that translates PulseAudio context updates into events.

      std::jthread worker;  ///< Thread running the PulseAudio mainloop.

      /**
       * @brief Initialize PulseAudio mainloop, context, and Sunshine null sinks.
       *
       * @return 0 on success; nonzero or negative platform status on failure.
       */
      int init() {
        events = std::make_unique<safe::event_t<ctx_event_e>>();
        loop.reset(pa_mainloop_new());
        ctx.reset(pa_context_new(pa_mainloop_get_api(loop.get()), "sunshine"));

        events_cb = std::make_unique<std::function<void(ctx_t::pointer)>>([this](ctx_t::pointer callback_ctx) {
          switch (pa_context_get_state(callback_ctx)) {
            case PA_CONTEXT_READY:
              events->raise(ready);
              break;
            case PA_CONTEXT_TERMINATED:
              BOOST_LOG(debug) << "PulseAudio context terminated"sv;
              events->raise(terminated);
              break;
            case PA_CONTEXT_FAILED:
              BOOST_LOG(debug) << "PulseAudio context failed"sv;
              events->raise(failed);
              break;
            case PA_CONTEXT_CONNECTING:
              BOOST_LOG(debug) << "Connecting to pulseaudio"sv;
            case PA_CONTEXT_UNCONNECTED:
            case PA_CONTEXT_AUTHORIZING:
            case PA_CONTEXT_SETTING_NAME:
              break;
          }
        });

        pa_context_set_state_callback(ctx.get(), ctx_state_cb, events_cb.get());

        auto status = pa_context_connect(ctx.get(), nullptr, PA_CONTEXT_NOFLAGS, nullptr);
        if (status) {
          BOOST_LOG(error) << "Couldn't connect to pulseaudio: "sv << pa_strerror(status);
          return -1;
        }

        worker = std::jthread {
          [](loop_t::pointer loop) {
            int retval;
            platf::set_thread_name("audio::pulseaudio");
            auto status = pa_mainloop_run(loop, &retval);

            if (status < 0) {
              BOOST_LOG(error) << "Couldn't run pulseaudio main loop"sv;
              return;
            }
          },
          loop.get()
        };

        auto event = events->pop();
        if (event == failed) {
          return -1;
        }

        return 0;
      }

      /**
       * @brief Create a PulseAudio null sink for one channel layout.
       *
       * @param name Human-readable name to assign.
       * @param channel_mapping Channel mapping.
       * @param channels Number of audio channels in the stream.
       * @return PulseAudio module index for the new sink, or PA_INVALID_INDEX on failure.
       */
      int load_null(const char *name, const std::uint8_t *channel_mapping, int channels) {
        auto alarm = safe::make_alarm<int>();

        op_t op {
          pa_context_load_module(
            ctx.get(),
            "module-null-sink",
            to_string(name, channel_mapping, channels).c_str(),
            cb_i,
            alarm.get()
          ),
        };

        alarm->wait();
        return *alarm->status();
      }

      /**
       * @brief Unload a Sunshine-created PulseAudio null sink.
       *
       * @param i PulseAudio introspection info supplied to the callback.
       * @return 0 when the sink is absent or unloaded; nonzero on PulseAudio failure.
       */
      int unload_null(std::uint32_t i) {
        if (i == PA_INVALID_INDEX) {
          return 0;
        }

        auto alarm = safe::make_alarm<int>();

        op_t op {
          pa_context_unload_module(ctx.get(), i, success_cb, alarm.get())
        };

        alarm->wait();

        if (*alarm->status()) {
          BOOST_LOG(error) << "Couldn't unload null-sink with index ["sv << i << "]: "sv << pa_strerror(pa_context_errno(ctx.get()));
          return -1;
        }

        return 0;
      }

      /**
       * @brief Query host and virtual sink names available to Sunshine.
       *
       * @return Host and virtual sink names when the backend can report them.
       */
      std::optional<sink_t> sink_info() override {
        if (config::audio.external_audio) {
          if (config::audio.sink.empty()) {
            BOOST_LOG(error) << "external_audio requires an explicit audio_sink";
            return std::nullopt;
          }

          // The shared capture code switches and restores playback when the selected sink
          // differs from host. Omit virtual sinks so the client cannot override the mixer.
          return sink_t {config::audio.sink, std::nullopt};
        }

        auto alarm = safe::make_alarm<int>();

        sink_t sink;

        // The owner module alone can't tell whether a sink exists: native PipeWire sinks have none
        null_found_t found {};

        cb_t<pa_sink_info *> f = [&](ctx_t::pointer callback_ctx, const pa_sink_info *sink_info, int eol) {
          if (!sink_info) {
            if (!eol) {
              BOOST_LOG(error) << "Couldn't get pulseaudio sink info: "sv << pa_strerror(pa_context_errno(callback_ctx));

              alarm->ring(-1);
            }

            alarm->ring(0);
            return;
          }

          // Ensure Sunshine won't create a sink that already exists.
          match_null_sink(*sink_info, index, found);
        };

        op_t op {pa_context_get_sink_info_list(ctx.get(), cb<pa_sink_info *>, &f)};

        if (!op) {
          BOOST_LOG(error) << "Couldn't create card info operation: "sv << pa_strerror(pa_context_errno(ctx.get()));

          return std::nullopt;
        }

        alarm->wait();

        if (*alarm->status()) {
          return std::nullopt;
        }

        auto sink_name = get_default_sink_name();
        sink.host = sink_name;

        sink.null = ensure_null_sinks(found, index, [this](const char *name, std::span<const std::uint8_t> channel_mapping) {
          auto module_index = static_cast<std::uint32_t>(load_null(name, channel_mapping.data(), static_cast<int>(channel_mapping.size())));
          if (module_index == PA_INVALID_INDEX) {
            BOOST_LOG(warning) << "Couldn't create virtual sink "sv << name << ": "sv << pa_strerror(pa_context_errno(ctx.get()));
          }
          return module_index;
        });

        if (sink_name.empty()) {
          BOOST_LOG(warning) << "Couldn't find an active default sink. Continuing with virtual audio only."sv;
        }

        return std::make_optional(std::move(sink));
      }

      /**
       * @brief Get default sink name.
       *
       * @return PulseAudio name of the current default sink, or an empty string.
       */
      std::string get_default_sink_name() {
        std::string sink_name;
        auto alarm = safe::make_alarm<int>();

        cb_simple_t<pa_server_info *> server_f = [&](ctx_t::pointer callback_ctx, const pa_server_info *server_info) {
          if (!server_info) {
            BOOST_LOG(error) << "Couldn't get pulseaudio server info: "sv << pa_strerror(pa_context_errno(callback_ctx));
            alarm->ring(-1);
          }

          if (server_info->default_sink_name) {
            sink_name = server_info->default_sink_name;
          }
          alarm->ring(0);
        };

        op_t server_op {pa_context_get_server_info(ctx.get(), cb<pa_server_info *>, &server_f)};
        alarm->wait();
        // No need to check status. If it failed just return default name.
        return sink_name;
      }

      /**
       * @brief Get monitor name.
       *
       * @param sink_name Sink name.
       * @return PulseAudio monitor source name for the supplied sink, or an empty string.
       */
      std::string get_monitor_name(const std::string &sink_name) {
        std::string monitor_name;
        auto alarm = safe::make_alarm<int>();

        if (sink_name.empty()) {
          return monitor_name;
        }

        cb_t<pa_sink_info *> sink_f = [&](ctx_t::pointer callback_ctx, const pa_sink_info *sink_info, int eol) {
          if (!sink_info) {
            if (!eol) {
              BOOST_LOG(error) << "Couldn't get pulseaudio sink info for ["sv << sink_name
                               << "]: "sv << pa_strerror(pa_context_errno(callback_ctx));
              alarm->ring(-1);
            }

            alarm->ring(0);
            return;
          }

          monitor_name = sink_info->monitor_source_name;
        };

        op_t sink_op {pa_context_get_sink_info_by_name(ctx.get(), sink_name.c_str(), cb<pa_sink_info *>, &sink_f)};

        if (!sink_op) {
          return {};
        }
        alarm->wait();
        BOOST_LOG(info) << "Found monitor by name: "sv << monitor_name;
        return monitor_name;
      }

      /**
       * @brief Create a microphone capture stream for the requested layout.
       * @details The common audio interface supplies an Opus mapping that canonical capture does not need.
       *
       * @param channels Number of audio channels in the stream.
       * @param sample_rate Audio sample rate in hertz.
       * @param frame_size Number of samples captured per audio frame.
       * @param continuous_audio Continuous audio.
       * @param host_audio_enabled Whether host playback should remain enabled during capture.
       * @return Microphone capture object for the requested audio layout.
       */
      std::unique_ptr<mic_t> microphone(const std::uint8_t *, int channels, std::uint32_t sample_rate, std::uint32_t frame_size, bool continuous_audio, [[maybe_unused]] bool host_audio_enabled) override {
        // Sink choice priority:
        // 1. Config sink
        // 2. Last sink swapped to (Usually virtual in this case)
        // 3. Default Sink
        // An attempt was made to always use default to match the switching mechanic,
        // but this happens right after the swap so the default returned by PA was not
        // the new one just set!
        auto sink_name = config::audio.sink;
        if (sink_name.empty() && !config::audio.external_audio) {
          sink_name = requested_sink.empty() ? get_default_sink_name() : requested_sink;
        }

        const auto monitor = get_monitor_name(sink_name);
        if (config::audio.external_audio && monitor.empty()) {
          BOOST_LOG(error) << "No monitor available for configured audio sink ["sv << sink_name << ']';
          return nullptr;
        }
        return ::platf::microphone(channels, sample_rate, frame_size, monitor);
      }

      bool is_sink_available(const std::string &sink) override {
        BOOST_LOG(warning) << "audio_control_t::is_sink_available() unimplemented: "sv << sink;
        return true;
      }

      /**
       * @brief Update the sink value on the backend.
       *
       * @param sink Audio sink name to route or capture.
       * @return Status from updating sink.
       */
      int set_sink(const std::string &sink) override {
        if (config::audio.external_audio) {
          return 0;
        }

        auto alarm = safe::make_alarm<int>();

        BOOST_LOG(info) << "Setting default sink to: ["sv << sink << "]"sv;
        op_t op {
          pa_context_set_default_sink(
            ctx.get(),
            sink.c_str(),
            success_cb,
            alarm.get()
          ),
        };

        if (!op) {
          BOOST_LOG(error) << "Couldn't create set default-sink operation: "sv << pa_strerror(pa_context_errno(ctx.get()));
          return -1;
        }

        alarm->wait();
        if (*alarm->status()) {
          BOOST_LOG(error) << "Couldn't set default-sink ["sv << sink << "]: "sv << pa_strerror(pa_context_errno(ctx.get()));

          return -1;
        }

        requested_sink = sink;

        return 0;
      }

      ~server_t() override {
        for (auto module_index : index) {
          unload_null(module_index);  // NOSONAR(cpp:S1048): unload_null logs failures instead of throwing.
        }

        if (worker.joinable()) {
          pa_context_disconnect(ctx.get());

          KITTY_WHILE_LOOP(auto event = events->pop(), event != terminated && event != failed, {
            event = events->pop();
          })

          pa_mainloop_quit(loop.get(), 0);
          worker.join();
        }
      }
    };

#ifdef SUNSHINE_TESTS
    /**
     * @brief Create a controller disconnected from the host audio server for routing tests.
     * @return A real PulseAudio controller whose server operations cannot succeed.
     */
    std::unique_ptr<audio_control_t> disconnected_audio_control() {
      auto audio = std::make_unique<server_t>();
      audio->loop.reset(pa_mainloop_new());
      audio->ctx.reset(pa_context_new(pa_mainloop_get_api(audio->loop.get()), "sunshine-test"));
      return audio;
    }
#endif

    /**
     * @brief Record a PulseAudio sink by the name used to look up its monitor.
     * @param sinks Suggestions indexed by the exact configuration value.
     * @param sink Playback sink reported by PulseAudio or PipeWire.
     */
    void add_sink(audio_sink_map_t &sinks, const pa_sink_info &sink) {
      if (sink.name && *sink.name) {
        sinks.try_emplace(sink.name, sink.description && *sink.description ? sink.description : sink.name);
      }
    }
  }  // namespace pa

  std::optional<audio_sink_map_t> audio_sinks() {
    // Use a separate read-only connection. The capture controller can create
    // null sinks and change routing, neither of which belongs on a settings page.
    pa::loop_t loop {pa_mainloop_new()};
    if (!loop) {
      return std::nullopt;
    }
    pa::ctx_t ctx {pa_context_new(pa_mainloop_get_api(loop.get()), "sunshine")};
    if (!ctx || pa_context_connect(ctx.get(), nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) < 0) {
      return std::nullopt;
    }

    audio_sink_map_t sinks;
    bool complete = false;
    pa::cb_t<pa_sink_info *> collect = [&sinks, &complete](pa_context *, const pa_sink_info *sink, int eol) {
      if (sink) {
        pa::add_sink(sinks, *sink);
      }
      complete = eol > 0;
    };
    const auto disconnect = util::fail_guard([&ctx]() {
      pa_context_disconnect(ctx.get());
    });

    // Bound both connection and enumeration when the sound server is unresponsive.
    const auto deadline = std::chrono::steady_clock::now() + 1s;
    const auto iterate = [&]() {
      return std::chrono::steady_clock::now() < deadline &&
             PA_CONTEXT_IS_GOOD(pa_context_get_state(ctx.get())) &&
             pa_mainloop_prepare(loop.get(), 50 * PA_USEC_PER_MSEC) >= 0 &&
             pa_mainloop_poll(loop.get()) >= 0 &&
             pa_mainloop_dispatch(loop.get()) >= 0;
    };
    while (pa_context_get_state(ctx.get()) != PA_CONTEXT_READY) {
      if (!iterate()) {
        return std::nullopt;
      }
    }

    pa::op_t op {pa_context_get_sink_info_list(ctx.get(), pa::cb<pa_sink_info *>, &collect)};
    if (!op) {
      return std::nullopt;
    }
    while (pa_operation_get_state(op.get()) == PA_OPERATION_RUNNING) {
      if (!iterate()) {
        pa_operation_cancel(op.get());
        return std::nullopt;
      }
    }
    if (!complete) {
      return std::nullopt;
    }
    return sinks;
  }

  /**
   * @brief Create the platform audio controller.
   */
  std::unique_ptr<audio_control_t> audio_control() {
    auto audio = std::make_unique<pa::server_t>();

    if (audio->init()) {
      return nullptr;
    }

    return audio;
  }
}  // namespace platf
