/**
 * @file tests/unit/platform/linux/test_pipewire.cpp
 * @brief Test PipeWire buffer negotiation, stream lifecycle handling, and capture display teardown.
 */
#if defined(SUNSHINE_BUILD_KWIN) || defined(SUNSHINE_BUILD_PORTAL)
  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <array>
  #include <cerrno>
  #include <chrono>
  #include <cstdint>
  #include <cstdlib>
  #include <filesystem>
  #include <fstream>
  #include <future>
  #include <memory>
  #include <optional>
  #include <string>
  #include <thread>
  #include <tuple>
  #include <utility>
  #include <vector>

  // lib includes
  #include <fcntl.h>
  #include <sys/socket.h>
  #include <sys/stat.h>
  #include <unistd.h>

  // local includes
  #include "src/logging.h"
  #include "src/platform/linux/pipewire.cpp"

using namespace std::literals;

  #ifdef SUNSHINE_BUILD_PORTAL
namespace portal {
  bool check_stream_dead_for_testing(std::shared_ptr<pipewire::shared_state_t> shared_state, bool &negotiate_maxframerate, platf::capture_e &out_status);
}  // namespace portal
  #endif

namespace {
  /**
   * @brief PipeWire display without a capture backend behind it.
   *
   * The tests create it with std::make_shared, as every backend creates its display.
   */
  class test_display_t: public pipewire::pipewire_display_t {
  public:
    int configure_stream([[maybe_unused]] const std::string &display_name, [[maybe_unused]] int &out_pipewire_fd, [[maybe_unused]] uint32_t &out_pipewire_node, [[maybe_unused]] uint64_t &out_pipewire_objectserial) override {
      return -1;
    }

    /**
     * @brief Connect the display's PipeWire core to a socket, as for a stream from the portal.
     *
     * @param fd Connected socket. The display owns it afterwards.
     * @param state Callback state for the new connection.
     * @return Result of pipewire_t::init(): 0 on success.
     */
    int connect(int fd, std::shared_ptr<pipewire::shared_state_t> state = std::make_shared<pipewire::shared_state_t>()) {
      return pipewire.init(fd, PW_ID_ANY, SPA_ID_INVALID, std::move(state));
    }
  };

  /**
   * @brief Deliver a valid raw format to a stream, with or without its DMA-BUF modifier.
   *
   * @param data Stream state receiving the format.
   * @param dma Whether the compositor supplies a DMA-BUF modifier.
   * @param update_params Receives the parameters the stream answers with.
   */
  void apply_raw_format(pipewire::stream_data_t &data, bool dma, decltype(&pw_stream_update_params) update_params) {
    std::array<uint8_t, 256> storage {};
    spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage.data(), storage.size());
    spa_pod_frame frame {};
    const spa_rectangle size {640, 480};
    const spa_fraction framerate {60, 1};  // Required by PipeWire 0.3's raw format parser.
    spa_pod_builder_push_object(&builder, &frame, SPA_TYPE_OBJECT_Format, SPA_PARAM_Format);
    spa_pod_builder_add(
      &builder,
      SPA_FORMAT_mediaType,
      SPA_POD_Id(SPA_MEDIA_TYPE_video),
      SPA_FORMAT_mediaSubtype,
      SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
      SPA_FORMAT_VIDEO_format,
      SPA_POD_Id(SPA_VIDEO_FORMAT_BGRx),
      SPA_FORMAT_VIDEO_size,
      SPA_POD_Rectangle(&size),
      SPA_FORMAT_VIDEO_framerate,
      SPA_POD_Fraction(&framerate),
      0
    );
    if (dma) {
      spa_pod_builder_add(&builder, SPA_FORMAT_VIDEO_modifier, SPA_POD_Long(DRM_FORMAT_MOD_LINEAR), 0);
    }
    auto *format = static_cast<const spa_pod *>(spa_pod_builder_pop(&builder, &frame));
    ASSERT_NE(format, nullptr);
    pipewire::pipewire_t::apply_format(data, SPA_PARAM_Format, format, update_params);
  }

  /**
   * @brief Drive display startup and capture with synthetic formats and recording converter factories.
   */
  class negotiation_display_t: public test_display_t {
  public:
    /**
     * @brief Set up a display with local import capabilities but no negotiated format.
     * @param type Encoder memory type.
     * @param dma_formats Number of DMA-BUF formats available locally.
     * @param nvidia Whether the display GPU is NVIDIA.
     */
    negotiation_display_t(platf::mem_type_e type, int dma_formats, bool nvidia = false) {
      mem_type = type;
      formats.resize(dma_formats);
      display_is_nvidia = nvidia;
      width = 640;
      height = 480;
      shared_state = std::make_shared<pipewire::shared_state_t>();
      data.shared = shared_state;
    }

    /**
     * @brief Deliver a valid raw format with or without its DMA-BUF modifier.
     * @param dma Whether the compositor supplies a DMA-BUF modifier.
     */
    void negotiate(bool dma) {
      apply_raw_format(data, dma, [](pw_stream *, const spa_pod **params, uint32_t n_params) {
        EXPECT_GT(n_params, 0U);
        EXPECT_NE(spa_pod_find_prop(params[0], nullptr, SPA_PARAM_BUFFERS_dataType), nullptr);
        return 0;
      });
      EXPECT_EQ(shared_state->buffer_type.load(), dma ? SPA_DATA_DmaBuf : SPA_DATA_MemPtr);
    }

    /**
     * @brief Complete the same negotiation wait used by initialization, with an immediate deadline.
     */
    void finish_startup() {
      wait_for_negotiation(0ms);
    }

    /**
     * @brief Wake the snapshot with a synthetic buffer and run the real frame-storage guard.
     * @param type Buffer type for the frame.
     * @param fd File descriptor for a synthetic DMA-BUF plane.
     * @param size Number of bytes present in the frame.
     * @return Status reported to the capture loop.
     */
    platf::capture_e capture_frame(uint32_t type, int fd = -1, uint32_t size = 16) {
      spa_chunk chunk {};
      chunk.size = size;
      chunk.stride = 8;
      spa_data plane {};
      plane.chunk = &chunk;
      plane.type = type;
      plane.fd = fd;
      spa_buffer buffer {};
      buffer.n_datas = 1;
      buffer.datas = &plane;
      pw_buffer current {};
      current.buffer = &buffer;
      data.current_buffer = &current;
      data.buffer_a.resize(16);
      data.local_stride = 8;
      pipewire.set_frame_ready(true);
      std::shared_ptr<platf::img_t> img;
      const auto status = snapshot(
        [&](auto &out) {
          out = alloc_img();
          return true;
        },
        img,
        100ms,
        false
      );
      data.current_buffer = nullptr;
      if (img) {
        pipewire::pipewire_t::close_img_fds(static_cast<egl::img_descriptor_t *>(img.get()));
      }
      return status;
    }

  #ifdef SUNSHINE_BUILD_PORTAL
    /**
     * @brief Simulate a startup error and consume the real capture loop's recovery status.
     * @return The capture loop's selected status.
     */
    std::optional<platf::capture_e> fail_startup() {
      pipewire::pipewire_t::on_stream_state_changed(&data, PW_STREAM_STATE_PAUSED, PW_STREAM_STATE_ERROR, "no more input formats");
      return dead_stream_status();
    }

    bool negotiate_maxframerate = true;  ///< Whether portal startup should still request maxFramerate.
  #endif

    std::optional<std::pair<platf::mem_type_e, bool>> selected_factory;  ///< Type and VRAM argument passed to the converter factory.

  protected:
    std::unique_ptr<platf::avcodec_encode_device_t> make_converter(platf::mem_type_e type, bool vram) override {
      selected_factory.emplace(type, vram);
      return std::make_unique<platf::avcodec_encode_device_t>();
    }

    platf::capture_e fill_capture_frame(platf::img_t *img, uint32_t expected_type) override {
      return pipewire::pipewire_t::copy_frame(img, data, expected_type);
    }

  #ifdef SUNSHINE_BUILD_PORTAL
    bool check_stream_dead(platf::capture_e &status) override {
      return portal::check_stream_dead_for_testing(shared_state, negotiate_maxframerate, status);
    }
  #endif

  private:
    pipewire::stream_data_t data {};  ///< Data populated by the format callback and synthetic frame delivery.
  };

  /**
   * @brief Check whether a file descriptor is open.
   *
   * @param fd File descriptor to check.
   * @return True when fd refers to an open file.
   */
  bool is_open(int fd) {
    return fcntl(fd, F_GETFD) != -1 || errno != EBADF;
  }

  /**
   * @brief Check whether PipeWire can create a client context with the installed configuration.
   *
   * pw_context_new() fails when client.conf is not installed, for example where only the PipeWire library is.
   *
   * @return True when a context can be created.
   */
  bool can_create_pipewire_context() {
    pw_loop *loop = pw_loop_new(nullptr);
    if (!loop) {
      return false;
    }
    pw_context *context = pw_context_new(loop, nullptr, 0);
    const bool created = context != nullptr;
    if (context) {
      pw_context_destroy(context);
    }
    pw_loop_destroy(loop);
    return created;
  }

  /**
   * @brief Set an environment variable while the object lives, then restore the previous value.
   *
   * The display logs right before and inside the scope. Draining those records first prevents the logging formatter
   * from reading environment-dependent state concurrently with `setenv()` or `unsetenv()` on older glibc releases.
   */
  class scoped_env_t {
  public:
    /**
     * @brief Save the previous environment value and install a temporary replacement.
     *
     * @param name Environment variable to override.
     * @param value Temporary value used while this guard exists.
     */
    scoped_env_t(const char *name, const std::string &value):
        name_ {name} {
      logging::log_flush();
      if (const char *previous = std::getenv(name)) {  // NOSONAR(cpp:S1874): `_dupenv_s` not available
        previous_ = previous;
      }
      setenv(name, value.c_str(), 1);
    }

    /**
     * @brief Restore the saved value or remove a variable that was originally absent.
     */
    ~scoped_env_t() {
      logging::log_flush();
      if (previous_) {
        setenv(name_, previous_->c_str(), 1);
      } else {
        unsetenv(name_);
      }
    }

    /**
     * @brief Disable copying of an active environment override.
     */
    scoped_env_t(const scoped_env_t &) = delete;

    /**
     * @brief Disable assignment of an active environment override.
     */
    scoped_env_t &operator=(const scoped_env_t &) = delete;

  private:
    const char *name_;  ///< Environment variable restored when the guard is destroyed.
    std::optional<std::string> previous_;  ///< Previous value, or no value when the variable was absent.
  };

  /**
   * @brief Destroy a display on another thread and wait for the teardown a limited time.
   *
   * A teardown that deadlocks then fails the test instead of hanging the test run.
   *
   * @param display Display to destroy. It is empty afterwards.
   * @param limit How long to wait.
   * @return True when the teardown finished in time.
   */
  bool reset_within(std::shared_ptr<test_display_t> &display, std::chrono::milliseconds limit) {
    auto finished = std::make_shared<std::promise<void>>();
    auto done = finished->get_future();
    std::jthread teardown {[display = std::move(display), finished]() mutable {
      display.reset();
      finished->set_value();
    }};
    teardown.detach();  // NOSONAR(cpp:S5962): a hung teardown must fail the test, not hang the test run
    return done.wait_for(limit) == std::future_status::ready;
  }

  /**
   * @brief Let init() fail with the given PipeWire client configuration, then check that teardown finishes and closes the stream fd.
   *
   * @param client_conf Content of client.conf, or no value to leave client.conf out.
   */
  void expect_failed_init_closes_stream_fd(const std::optional<std::string> &client_conf) {
    auto directory_template = (std::filesystem::temp_directory_path() / "sunshine-test-pipewire-XXXXXX").string();  // NOSONAR(cpp:S5443): mkdtemp creates a private unique directory.
    const auto *directory = mkdtemp(directory_template.data());
    ASSERT_NE(directory, nullptr);
    const std::filesystem::path config_dir {directory};
    if (client_conf) {
      std::ofstream config {config_dir / "client.conf"};
      config << *client_conf;
    }

    std::array<int, 2> sockets {};
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets.data()), 0);
    const int stream_fd = sockets[0];
    struct stat stream {};
    ASSERT_EQ(fstat(stream_fd, &stream), 0);

    auto display = std::make_shared<test_display_t>();
    {
      scoped_env_t config_env {"PIPEWIRE_CONFIG_DIR", config_dir.string()};
      EXPECT_NE(display->connect(stream_fd), 0);
    }
    std::filesystem::remove_all(config_dir);

    ASSERT_TRUE(reset_within(display, 5s)) << "the display teardown after a failed init() did not finish";

    // PipeWire did not take the stream fd over, so the display must have closed it.
    struct stat after {};
    const bool leaked = fstat(stream_fd, &after) == 0 && after.st_dev == stream.st_dev && after.st_ino == stream.st_ino;
    EXPECT_FALSE(leaked) << "the display left open the stream fd that PipeWire did not take over";
    if (leaked) {
      close(stream_fd);
    }
    close(sockets[1]);
  }

  constexpr int ACQUIRE_FD = 1001;  ///< Stand-in for the fd of a buffer's acquire syncobj; it is never used as a real fd.
  constexpr int RELEASE_FD = 1002;  ///< Stand-in for the fd of a buffer's release syncobj; it is never used as a real fd.
  constexpr uint64_t ACQUIRE_POINT = 7;  ///< Acquire point of the synthetic frames.
  constexpr uint64_t RELEASE_POINT = 8;  ///< Release point of the synthetic frames.

  /**
   * @brief Handle the fake syncobj layer hands out for a syncobj fd.
   *
   * @param syncobj_fd Syncobj fd, ACQUIRE_FD or RELEASE_FD.
   * @return The handle.
   */
  constexpr uint32_t handle_of(int syncobj_fd) {
    return static_cast<uint32_t>(syncobj_fd) + 1;
  }

  /**
   * @brief PipeWire stream state backed by a fake syncobj layer and a buffer queue that only records.
   */
  class sync_stream_t {
  public:
    sync_stream_t() {
      data.loop = pw_thread_loop_new("sunshine-test", nullptr);
      // Never dereferenced: the hold only checks it and passes it on to queue_buffer.
      data.stream = reinterpret_cast<pw_stream *>(this);  // NOSONAR(cpp:S3630): lets the function pointer below find this object
      data.queue_buffer = [](pw_stream *stream, pw_buffer *buffer) {
        reinterpret_cast<sync_stream_t *>(stream)->queued.push_back(buffer);  // NOSONAR(cpp:S3630): see above
        return 0;
      };
      data.sync.ops = pipewire::syncobj_ops_t {
        .import_handle = [this](int syncobj_fd) {
          imported.push_back(syncobj_fd);
          const bool fails = (syncobj_fd == ACQUIRE_FD && !import_acquire) || (syncobj_fd == RELEASE_FD && !import_release);
          return fails ? 0U : handle_of(syncobj_fd);
        },
        .destroy_handle = [this](uint32_t handle) {
          destroyed.push_back(handle);
        },
        .wait = [this](uint32_t handle, uint64_t point, std::chrono::nanoseconds) {
          waited.emplace_back(handle, point);
          return acquired;
        },
        .signal = [this](uint32_t handle, uint64_t point) {
          signalled.emplace_back(handle, point);
          return signals;
        },
        .attach_fence = [this](uint32_t handle, uint64_t point, int fence_fd) {
          attached.emplace_back(handle, point, fence_fd);
          return attach;
        },
        .merge_fences = [this](int fence_fd, int other_fence_fd) {
          merged.emplace_back(fence_fd, other_fence_fd);
          return merge ? dup(fence_fd) : -1;
        },
        .wait_fence = [this](int fence_fd) {
          waited_fences.push_back(fence_fd);
          return fence_signals;
        },
      };
    }

    sync_stream_t(const sync_stream_t &) = delete;
    sync_stream_t &operator=(const sync_stream_t &) = delete;

    ~sync_stream_t() {
      data.current_hold.reset();
      pw_thread_loop_destroy(data.loop);
    }

    pipewire::stream_data_t data;  ///< Stream state under test.

    bool import_acquire = true;  ///< Whether importing the acquire syncobj succeeds.
    bool import_release = true;  ///< Whether importing the release syncobj succeeds.
    bool acquired = true;  ///< Result of waiting for an acquire point.
    bool attach = true;  ///< Whether a fence can be attached to a release point.
    bool merge = true;  ///< Whether two fences can be merged.
    bool fence_signals = true;  ///< Whether a fence that is waited for signals in time.
    bool signals = true;  ///< Whether a timeline point can be signalled.

    std::vector<int> imported;  ///< Syncobj fds imported so far.
    std::vector<uint32_t> destroyed;  ///< Handles destroyed so far.
    std::vector<std::pair<uint32_t, uint64_t>> waited;  ///< Timeline points waited for.
    std::vector<std::pair<uint32_t, uint64_t>> signalled;  ///< Timeline points signalled.
    std::vector<std::tuple<uint32_t, uint64_t, int>> attached;  ///< Timeline points a fence was attached to.
    std::vector<std::pair<int, int>> merged;  ///< Pairs of fences merged.
    std::vector<int> waited_fences;  ///< Fences waited for on the CPU.
    std::vector<pw_buffer *> queued;  ///< Buffers returned to the producer.
  };

  /**
   * @brief Synthetic DMA-BUF buffer with one plane, optionally followed by the syncobjs of an explicit-sync timeline.
   */
  struct frame_buffer_t {
    /**
     * @brief Build the buffer.
     *
     * @param plane_fd File descriptor of the plane.
     * @param syncobjs Number of syncobj blocks after the plane. Two make a complete timeline.
     * @param timeline_meta Whether the buffer carries the timeline metadata.
     */
    explicit frame_buffer_t(int plane_fd, uint32_t syncobjs = 2, bool timeline_meta = true) {
      timeline.flags = SPA_META_SYNC_TIMELINE_UNSCHEDULED_RELEASE;
      timeline.acquire_point = ACQUIRE_POINT;
      timeline.release_point = RELEASE_POINT;
      meta.type = SPA_META_SyncTimeline;
      meta.size = sizeof(timeline);
      meta.data = &timeline;
      chunk.size = 16;
      chunk.stride = 8;
      datas[0].type = SPA_DATA_DmaBuf;
      datas[0].fd = plane_fd;
      datas[0].chunk = &chunk;
      datas[1].type = SPA_DATA_SyncObj;
      datas[1].fd = ACQUIRE_FD;
      datas[2].type = SPA_DATA_SyncObj;
      datas[2].fd = RELEASE_FD;
      buffer.n_metas = timeline_meta ? 1 : 0;
      buffer.metas = &meta;
      buffer.n_datas = 1 + syncobjs;
      buffer.datas = datas.data();
      pw.buffer = &buffer;
    }

    frame_buffer_t(const frame_buffer_t &) = delete;
    frame_buffer_t &operator=(const frame_buffer_t &) = delete;

    /**
     * @brief Find the buffer's timeline as the stream callbacks do.
     *
     * @return The timeline.
     */
    pipewire::sync_timeline_t find_timeline() {
      return pipewire::find_sync_timeline(&buffer);
    }

    spa_meta_sync_timeline timeline {};  ///< Timeline metadata.
    spa_meta meta {};  ///< Metadata entry pointing at `timeline`.
    spa_chunk chunk {};  ///< Chunk of the plane.
    std::array<spa_data, 3> datas {};  ///< The plane, then the acquire and release syncobjs.
    spa_buffer buffer {};  ///< SPA buffer.
    pw_buffer pw {};  ///< PipeWire buffer.
  };

  /**
   * @brief Open a file descriptor to hand over as a fence.
   *
   * @return The file descriptor.
   */
  int open_fence() {
    return open("/dev/null", O_RDONLY | O_CLOEXEC);
  }

  /**
   * @brief Initialize PipeWire as the capture backends do before they create a display.
   */
  class PipeWireDisplayTest: public BaseTest {
  protected:
    void SetUp() override {
      BaseTest::SetUp();
      ASSERT_TRUE(pipewire::pipewire_display_t::init_pipewire_and_check_hwdevice_type(platf::mem_type_e::system));
    }
  };

  /**
   * @brief The explicit sync tests create thread loops, which need PipeWire to be initialized.
   */
  using PipeWireExplicitSyncTest = PipeWireDisplayTest;

  /**
   * @brief Display that captures synthetic explicit-sync frames with the real snapshot().
   */
  class sync_display_t: public negotiation_display_t {
  public:
    sync_display_t():
        negotiation_display_t {platf::mem_type_e::cuda, 1, true} {
      negotiate(true);
      finish_startup();
    }

    ~sync_display_t() override {
      // The deferred hold returns its buffer to `stream`, which is destroyed before the base class
      pipewire.defer_release(nullptr);
    }

    /**
     * @brief Offer a frame to the capture thread and take a snapshot of it.
     *
     * @param frame Frame to capture.
     * @param img Receives the captured image.
     * @param deadline Time the snapshot may take. Generous by default, since the frame is already there.
     * @return Status reported to the capture loop.
     */
    platf::capture_e snapshot_frame(frame_buffer_t &frame, std::shared_ptr<platf::img_t> &img, std::chrono::milliseconds deadline = 1s) {
      pipewire::pipewire_t::set_current_dmabuf(stream.data, &frame.pw);
      pipewire.set_frame_ready(true);
      return snapshot(
        [this](auto &out) {
          out = pooled;
          return true;
        },
        img,
        deadline,
        false
      );
    }

    sync_stream_t stream;  ///< Stream state the frames are delivered through.
    std::shared_ptr<platf::img_t> pooled = alloc_img();  ///< The only image of the pool the snapshot draws from.

  protected:
    platf::capture_e fill_capture_frame(platf::img_t *img, uint32_t expected_type) override {
      return pipewire::pipewire_t::copy_frame(img, stream.data, expected_type);
    }
  };
}  // namespace

TEST_F(PipeWireDisplayTest, VulkanOffersOnlySharedLayoutsForEachFormat) {
  const auto display = pipewire::query_dmabuf_formats(
    EGL_NO_DISPLAY,
    [](EGLDisplay, EGLint, EGLint *formats, EGLint *count) -> EGLBoolean {
      formats[0] = DRM_FORMAT_XRGB8888;
      formats[1] = DRM_FORMAT_ARGB8888;
      *count = 2;
      return EGL_TRUE;
    },
    [](EGLDisplay, EGLint format, EGLint, EGLuint64KHR *modifiers, EGLBoolean *, EGLint *count) -> EGLBoolean {
      modifiers[0] = I915_FORMAT_MOD_Y_TILED_CCS;
      modifiers[1] = DRM_FORMAT_MOD_LINEAR;
      *count = format == DRM_FORMAT_XRGB8888 ? 2 : 1;
      return EGL_TRUE;
    }
  );
  const pipewire::modifier_map_t encoder {
    {DRM_FORMAT_XRGB8888, {DRM_FORMAT_MOD_LINEAR}},
    {DRM_FORMAT_ARGB8888, {DRM_FORMAT_MOD_LINEAR}}
  };
  const auto offers = pipewire::capture_formats(platf::mem_type_e::vulkan, display, encoder, false);
  ASSERT_EQ(offers.size(), 1U);
  EXPECT_EQ(offers.front().format, SPA_VIDEO_FORMAT_BGRx);
  EXPECT_EQ(offers.front().modifiers, (std::vector<std::uint64_t> {DRM_FORMAT_MOD_LINEAR}));

  // The enum contains the preferred layout followed by every selectable layout.
  pipewire::pipewire_t stream;
  alignas(8) std::array<uint8_t, 1024> storage {};
  spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage.data(), storage.size());
  const auto *param = stream.build_format_parameter(&builder, 1920, 1080, {60, 1}, offers.front());
  ASSERT_NE(param, nullptr);
  const auto *prop = spa_pod_find_prop(param, nullptr, SPA_FORMAT_VIDEO_modifier);
  ASSERT_NE(prop, nullptr);
  ASSERT_TRUE(spa_pod_is_choice(&prop->value));
  const auto *choice = reinterpret_cast<const spa_pod_choice *>(&prop->value);
  ASSERT_EQ(SPA_POD_CHOICE_N_VALUES(choice), 2U);
  const auto *values = static_cast<const std::int64_t *>(SPA_POD_CHOICE_VALUES(choice));
  EXPECT_EQ(values[0], DRM_FORMAT_MOD_LINEAR);
  EXPECT_EQ(values[1], DRM_FORMAT_MOD_LINEAR);
}

TEST(PipeWireBufferTest, VulkanRejectsMissingAndDisjointCapabilities) {
  const pipewire::modifier_map_t display {{DRM_FORMAT_XRGB8888, {I915_FORMAT_MOD_Y_TILED_CCS}}};
  const pipewire::modifier_map_t encoder {
    {DRM_FORMAT_ARGB8888, {I915_FORMAT_MOD_Y_TILED_CCS}},
    {DRM_FORMAT_XRGB8888, {DRM_FORMAT_MOD_LINEAR}}
  };
  using enum platf::mem_type_e;
  EXPECT_TRUE(pipewire::capture_formats(vulkan, display, encoder, false).empty());
  EXPECT_TRUE(pipewire::capture_formats(vulkan, display, {}, true).empty());
  EXPECT_TRUE(pipewire::capture_formats(vulkan, {}, encoder, false).empty());
  EXPECT_TRUE(pipewire::query_dmabuf_formats(EGL_NO_DISPLAY, nullptr, nullptr).empty());
}

TEST(PipeWireBufferTest, VulkanPreservesTenBitAndCompositorPreferenceOrder) {
  const pipewire::modifier_map_t display {
    {DRM_FORMAT_XRGB8888, {DRM_FORMAT_MOD_LINEAR}},
    {DRM_FORMAT_XBGR2101010, {I915_FORMAT_MOD_Y_TILED, DRM_FORMAT_MOD_LINEAR}}
  };
  const pipewire::modifier_map_t encoder {
    {DRM_FORMAT_XRGB8888, {DRM_FORMAT_MOD_LINEAR}},
    {DRM_FORMAT_XBGR2101010, {DRM_FORMAT_MOD_LINEAR, I915_FORMAT_MOD_Y_TILED}}
  };
  const auto offers = pipewire::capture_formats(platf::mem_type_e::vulkan, display, encoder, true);
  ASSERT_EQ(offers.size(), 2U);
  EXPECT_EQ(offers[0].format, SPA_VIDEO_FORMAT_xBGR_210LE);
  EXPECT_EQ(offers[0].modifiers, display.at(DRM_FORMAT_XBGR2101010));
  EXPECT_EQ(offers[1].format, SPA_VIDEO_FORMAT_BGRx);
}

TEST(PipeWireBufferTest, OtherConvertersRetainMemoryFallbackAndNativeLayouts) {
  const pipewire::modifier_map_t display {{DRM_FORMAT_XRGB8888, {I915_FORMAT_MOD_Y_TILED_CCS}}};
  for (const auto type : {platf::mem_type_e::vaapi, platf::mem_type_e::cuda}) {
    const auto offers = pipewire::capture_formats(type, display, {}, true);
    ASSERT_EQ(offers.size(), pipewire::format_map.size() + 1);
    EXPECT_EQ(offers.front().modifiers, display.at(DRM_FORMAT_XRGB8888));
    EXPECT_TRUE(offers.back().modifiers.empty());
  }
  for (const auto type : {platf::mem_type_e::system, platf::mem_type_e::cuda}) {
    const auto offers = pipewire::capture_formats(type, display, {}, false);
    ASSERT_EQ(offers.size(), pipewire::format_map.size());
    for (const auto &offer : offers) {
      EXPECT_TRUE(offer.modifiers.empty());
    }
  }
}

TEST(PipeWireBufferTest, FailedEglQueriesDoNotAdvertiseLayouts) {
  const auto read_formats = [](EGLDisplay, EGLint, EGLint *formats, EGLint *count) -> EGLBoolean {
    formats[0] = DRM_FORMAT_XRGB8888;
    formats[1] = DRM_FORMAT_ARGB8888;
    *count = 2;
    return EGL_TRUE;
  };
  const auto read_modifiers = [](EGLDisplay, EGLint format, EGLint, EGLuint64KHR *, EGLBoolean *, EGLint *count) -> EGLBoolean {
    *count = 0;
    return format == DRM_FORMAT_ARGB8888 ? EGL_TRUE : EGL_FALSE;
  };
  EXPECT_TRUE(pipewire::query_dmabuf_formats(EGL_NO_DISPLAY, read_formats, nullptr).empty());
  EXPECT_TRUE(pipewire::query_dmabuf_formats(EGL_NO_DISPLAY, read_formats, read_modifiers).empty());
  EXPECT_TRUE(pipewire::query_dmabuf_formats(EGL_NO_DISPLAY, [](EGLDisplay, EGLint, EGLint *, EGLint *) -> EGLBoolean {
                return EGL_FALSE;
              },
                                             read_modifiers)
                .empty());
}

TEST_F(PipeWireDisplayTest, MaximumModifierListsLeaveRoomForAllMemoryOffers) {
  pipewire::modifier_map_t display;
  for (const auto &fmt : pipewire::format_map) {
    display[fmt.fourcc].resize(MAX_DMABUF_MODIFIERS);
  }
  const auto offers = pipewire::capture_formats(platf::mem_type_e::vaapi, display, {}, false);
  ASSERT_EQ(offers.size(), 2 * pipewire::format_map.size());
  pipewire::pipewire_t stream;
  alignas(8) std::array<uint8_t, pipewire::format_buffer_size> storage {};
  spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage.data(), storage.size());
  for (const auto &offer : offers) {
    const auto *param = stream.build_format_parameter(&builder, 1920, 1080, {60, 1}, offer);
    ASSERT_NE(param, nullptr);
    EXPECT_EQ(spa_pod_find_prop(param, nullptr, SPA_FORMAT_VIDEO_modifier) == nullptr, offer.modifiers.empty());
  }
}

TEST(PipeWireBufferTest, NegotiationDistinguishesPendingMemoryAndDmabuf) {
  EXPECT_EQ(pipewire::pipewire_t::negotiated_buffer_type(nullptr, DRM_FORMAT_XRGB8888), SPA_ID_INVALID);
  pipewire::shared_state_t shared;
  EXPECT_EQ(shared.buffer_type.load(), SPA_ID_INVALID);

  std::array<uint8_t, 256> storage {};
  spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage.data(), storage.size());
  auto *memory = static_cast<spa_pod *>(spa_pod_builder_add_object(
    &builder,
    SPA_TYPE_OBJECT_Format,
    SPA_PARAM_Format,
    SPA_FORMAT_VIDEO_format,
    SPA_POD_Id(SPA_VIDEO_FORMAT_BGRx)
  ));
  // A locally importable format is not evidence that the compositor supplied DMA-BUF.
  EXPECT_EQ(pipewire::pipewire_t::negotiated_buffer_type(memory, DRM_FORMAT_XRGB8888), SPA_DATA_MemPtr);

  builder = SPA_POD_BUILDER_INIT(storage.data(), storage.size());
  auto *dmabuf = static_cast<spa_pod *>(spa_pod_builder_add_object(
    &builder,
    SPA_TYPE_OBJECT_Format,
    SPA_PARAM_Format,
    SPA_FORMAT_VIDEO_modifier,
    SPA_POD_Long(DRM_FORMAT_MOD_LINEAR)
  ));
  EXPECT_EQ(pipewire::pipewire_t::negotiated_buffer_type(dmabuf, DRM_FORMAT_XRGB8888), SPA_DATA_DmaBuf);
  EXPECT_EQ(pipewire::pipewire_t::negotiated_buffer_type(dmabuf, 0), SPA_DATA_MemPtr);
}

TEST(PipeWireBufferTest, StorageChangesAreRejectedBeforeCopyingFrame) {
  pipewire::stream_data_t data {};
  spa_chunk chunk {};
  chunk.size = 16;
  chunk.stride = 8;
  spa_data plane {};
  plane.chunk = &chunk;
  plane.fd = -1;
  spa_buffer buffer {};
  buffer.n_datas = 1;
  buffer.datas = &plane;
  pw_buffer current {};
  current.buffer = &buffer;
  data.current_buffer = &current;
  data.buffer_a.resize(16, 42);
  data.local_stride = 8;
  data.format.info.raw.format = SPA_VIDEO_FORMAT_BGRx;

  for (auto type : {SPA_DATA_MemPtr, SPA_DATA_MemFd}) {
    plane.type = type;
    pipewire::img_descriptor_t img {};
    img.sd.fds.fill(-1);
    EXPECT_EQ(pipewire::pipewire_t::copy_frame(&img, data, SPA_DATA_DmaBuf), platf::capture_e::reinit);
    EXPECT_EQ(img.data, nullptr);
    EXPECT_EQ(img.sd.fds[0], -1);
    EXPECT_EQ(pipewire::pipewire_t::copy_frame(&img, data, SPA_DATA_MemPtr), platf::capture_e::ok);
    EXPECT_EQ(img.data, data.buffer_a.data());
    EXPECT_EQ(img.row_pitch, 8);
    EXPECT_EQ(img.pixel_pitch, 4);
    EXPECT_FALSE(img.data_owned);
  }

  plane.type = SPA_DATA_DmaBuf;
  pipewire::img_descriptor_t img {};
  img.sd.fds.fill(-1);
  EXPECT_EQ(pipewire::pipewire_t::copy_frame(&img, data, SPA_DATA_MemPtr), platf::capture_e::reinit);
  EXPECT_EQ(img.data, nullptr);
  EXPECT_EQ(img.sd.fds[0], -1);

  // A new display may use DMA-BUF again; no process-wide fallback is latched.
  plane.fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
  ASSERT_GE(plane.fd, 0);
  EXPECT_EQ(pipewire::pipewire_t::copy_frame(&img, data, SPA_DATA_DmaBuf), platf::capture_e::ok);
  EXPECT_GE(img.sd.fds[0], 0);
  EXPECT_NE(img.sd.fds[0], plane.fd);
  pipewire::pipewire_t::close_img_fds(&img);
  close(plane.fd);

  plane.type = SPA_DATA_Invalid;
  EXPECT_EQ(pipewire::pipewire_t::copy_frame(&img, data, SPA_DATA_MemPtr), platf::capture_e::capture_error);
  chunk.size = 0;
  EXPECT_EQ(pipewire::pipewire_t::copy_frame(&img, data, SPA_DATA_MemPtr), platf::capture_e::timeout);
  buffer.n_datas = 0;
  EXPECT_EQ(pipewire::pipewire_t::copy_frame(&img, data, SPA_DATA_MemPtr), platf::capture_e::timeout);
}

TEST_F(PipeWireDisplayTest, VaapiFactoryUsesNegotiatedStorageRatherThanLocalDmaFormats) {
  for (bool dma : {false, true}) {
    SCOPED_TRACE(dma);
    negotiation_display_t display {platf::mem_type_e::vaapi, 1};
    display.negotiate(dma);
    display.finish_startup();
    EXPECT_NE(display.make_avcodec_encode_device(platf::pix_fmt_e {}), nullptr);
    ASSERT_TRUE(display.selected_factory);
    EXPECT_EQ(display.selected_factory->first, platf::mem_type_e::vaapi);
    EXPECT_EQ(display.selected_factory->second, dma);
  }
}

TEST_F(PipeWireDisplayTest, CudaFactoryUsesDmaBufOnlyForNegotiatedDmaBufOnNvidia) {
  for (bool nvidia : {false, true}) {
    for (bool dma : {false, true}) {
      SCOPED_TRACE(::testing::Message() << "nvidia=" << nvidia << " dma=" << dma);
      negotiation_display_t display {platf::mem_type_e::cuda, 1, nvidia};
      display.negotiate(dma);
      display.finish_startup();
      EXPECT_NE(display.make_avcodec_encode_device(platf::pix_fmt_e {}), nullptr);
      ASSERT_TRUE(display.selected_factory);
      EXPECT_EQ(display.selected_factory->first, platf::mem_type_e::cuda);
      EXPECT_EQ(display.selected_factory->second, nvidia && dma);
    }
  }
}

TEST_F(PipeWireDisplayTest, PendingMemoryConverterRequestsReinitOnLateDmaBuf) {
  negotiation_display_t display {platf::mem_type_e::vaapi, 1};
  display.finish_startup();
  EXPECT_NE(display.make_avcodec_encode_device(platf::pix_fmt_e {}), nullptr);
  ASSERT_TRUE(display.selected_factory);
  EXPECT_FALSE(display.selected_factory->second);
  display.negotiate(true);
  EXPECT_EQ(display.capture_frame(SPA_DATA_DmaBuf), platf::capture_e::reinit);
  EXPECT_EQ(display.capture_frame(SPA_DATA_Invalid), platf::capture_e::capture_error);
  EXPECT_EQ(display.capture_frame(SPA_DATA_MemPtr, -1, 0), platf::capture_e::timeout);
}

  #ifdef SUNSHINE_BUILD_VULKAN
TEST_F(PipeWireDisplayTest, PendingVulkanProbeAcceptsLateDmaBufButRejectsRealMemoryFrames) {
  negotiation_display_t display {platf::mem_type_e::vulkan, 1};
  display.finish_startup();
  ASSERT_NE(display.make_avcodec_encode_device(platf::pix_fmt_e {}), nullptr);
  ASSERT_TRUE(display.selected_factory);
  EXPECT_TRUE(display.selected_factory->second);
  display.negotiate(true);

  const auto fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
  ASSERT_GE(fd, 0);
  EXPECT_EQ(display.capture_frame(SPA_DATA_DmaBuf, fd), platf::capture_e::ok);
  close(fd);
  display.negotiate(false);
  EXPECT_EQ(display.capture_frame(SPA_DATA_MemPtr), platf::capture_e::reinit);
}

TEST_F(PipeWireDisplayTest, VulkanFactoryRejectsConfirmedMemoryAndPendingWithoutDmaFormats) {
  negotiation_display_t memory {platf::mem_type_e::vulkan, 1};
  memory.negotiate(false);
  memory.finish_startup();
  EXPECT_EQ(memory.make_avcodec_encode_device(platf::pix_fmt_e {}), nullptr);
  EXPECT_FALSE(memory.selected_factory);

  negotiation_display_t unavailable {platf::mem_type_e::vulkan, 0};
  unavailable.finish_startup();
  EXPECT_EQ(unavailable.make_avcodec_encode_device(platf::pix_fmt_e {}), nullptr);
  EXPECT_FALSE(unavailable.selected_factory);
}

    #ifdef SUNSHINE_BUILD_PORTAL
TEST_F(PipeWireDisplayTest, PendingVulkanProbeKeepsPortalStartupRetryReachable) {
  negotiation_display_t display {platf::mem_type_e::vulkan, 1};
  display.finish_startup();
  ASSERT_NE(display.make_avcodec_encode_device(platf::pix_fmt_e {}), nullptr);
  EXPECT_EQ(display.fail_startup(), platf::capture_e::reinit);
  EXPECT_FALSE(display.negotiate_maxframerate);
}
    #endif
  #endif

TEST(PipeWireStreamStateTest, RecordsStartupUntilTheStreamIsReplaced) {
  pipewire::stream_data_t data {};
  data.shared = std::make_shared<pipewire::shared_state_t>();
  EXPECT_FALSE(data.shared->has_streamed.load());

  pipewire::pipewire_t::on_stream_state_changed(&data, PW_STREAM_STATE_CONNECTING, PW_STREAM_STATE_PAUSED, nullptr);
  EXPECT_FALSE(data.shared->has_streamed.load());
  EXPECT_FALSE(data.shared->stream_dead.load());

  pipewire::pipewire_t::on_stream_state_changed(&data, PW_STREAM_STATE_PAUSED, PW_STREAM_STATE_STREAMING, nullptr);
  EXPECT_TRUE(data.shared->has_streamed.load());
  EXPECT_FALSE(data.shared->stream_dead.load());

  pipewire::pipewire_t::on_stream_state_changed(&data, PW_STREAM_STATE_STREAMING, PW_STREAM_STATE_ERROR, "no more input formats");
  EXPECT_TRUE(data.shared->has_streamed.load());
  EXPECT_TRUE(data.shared->stream_dead.exchange(false));

  pipewire::pipewire_t::on_stream_state_changed(&data, PW_STREAM_STATE_ERROR, PW_STREAM_STATE_UNCONNECTED, nullptr);
  EXPECT_TRUE(data.shared->has_streamed.load());
  EXPECT_TRUE(data.shared->stream_dead.load());
}

TEST(PipeWireStreamStateTest, StreamingWithoutSharedStateIsIgnored) {
  pipewire::stream_data_t data {};
  pipewire::pipewire_t::on_stream_state_changed(&data, PW_STREAM_STATE_PAUSED, PW_STREAM_STATE_STREAMING, nullptr);
  EXPECT_FALSE(data.shared);
}

  #ifdef SUNSHINE_BUILD_PORTAL
TEST_F(PipeWireDisplayTest, PortalRetainsMaxFramerateAfterAnEstablishedStreamFails) {
  for (const bool handle_pause_first : {false, true}) {
    SCOPED_TRACE(handle_pause_first);
    pipewire::stream_data_t data {};
    data.shared = std::make_shared<pipewire::shared_state_t>();
    bool negotiate_maxframerate = true;
    auto status = platf::capture_e::ok;

    pipewire::pipewire_t::on_stream_state_changed(&data, PW_STREAM_STATE_PAUSED, PW_STREAM_STATE_STREAMING, nullptr);
    pw_buffer buffer {};
    data.current_buffer = &buffer;
    data.frame_ready = true;
    pipewire::pipewire_t::on_stream_state_changed(&data, PW_STREAM_STATE_STREAMING, PW_STREAM_STATE_PAUSED, nullptr);
    EXPECT_FALSE(data.frame_ready);
    EXPECT_EQ(data.current_buffer, nullptr);
    ASSERT_TRUE(data.shared->stream_dead.load());

    // The capture thread may handle the pause before or after PipeWire reports the later error.
    if (handle_pause_first) {
      EXPECT_TRUE(data.shared->stream_dead.exchange(false));
      EXPECT_FALSE(portal::check_stream_dead_for_testing(data.shared, negotiate_maxframerate, status));
      EXPECT_TRUE(negotiate_maxframerate);
      EXPECT_EQ(status, platf::capture_e::ok);
    }

    pipewire::pipewire_t::on_stream_state_changed(&data, PW_STREAM_STATE_PAUSED, PW_STREAM_STATE_ERROR, "no more input formats");
    ASSERT_TRUE(data.shared->stream_dead.exchange(false));
    EXPECT_FALSE(portal::check_stream_dead_for_testing(data.shared, negotiate_maxframerate, status));
    EXPECT_TRUE(negotiate_maxframerate);
    EXPECT_EQ(status, platf::capture_e::ok);
  }
}

TEST_F(PipeWireDisplayTest, PortalRetriesWithoutMaxFramerateOnlyIfTheStreamNeverStarted) {
  pipewire::stream_data_t data {};
  data.shared = std::make_shared<pipewire::shared_state_t>();
  bool negotiate_maxframerate = true;
  auto status = platf::capture_e::ok;

  pipewire::pipewire_t::on_stream_state_changed(&data, PW_STREAM_STATE_CONNECTING, PW_STREAM_STATE_PAUSED, nullptr);
  pipewire::pipewire_t::on_stream_state_changed(&data, PW_STREAM_STATE_PAUSED, PW_STREAM_STATE_ERROR, "no more input formats");
  ASSERT_TRUE(data.shared->stream_dead.exchange(false));
  EXPECT_TRUE(portal::check_stream_dead_for_testing(data.shared, negotiate_maxframerate, status));
  EXPECT_FALSE(negotiate_maxframerate);
  EXPECT_EQ(status, platf::capture_e::reinit);

  status = platf::capture_e::ok;
  EXPECT_FALSE(portal::check_stream_dead_for_testing(data.shared, negotiate_maxframerate, status));
  EXPECT_FALSE(negotiate_maxframerate);
  EXPECT_EQ(status, platf::capture_e::ok);
}
  #endif

TEST_F(PipeWireDisplayTest, NewConnectionResetsStartupHistory) {
  std::array<int, 2> sockets {};
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets.data()), 0);
  auto state = std::make_shared<pipewire::shared_state_t>();
  state->has_streamed.store(true);
  state->buffer_type.store(SPA_DATA_DmaBuf);
  auto display = std::make_shared<test_display_t>();
  display->connect(sockets[0], state);
  EXPECT_FALSE(state->has_streamed.load());
  EXPECT_EQ(state->buffer_type.load(), SPA_ID_INVALID);
  display.reset();
  close(sockets[1]);
}

TEST_F(PipeWireDisplayTest, DisplayDestroyedBeforeInitKeepsStandardInput) {
  // Make sure fd 0 is open, so that closing it is visible even when the runner closed standard input.
  int opened_stdin = -1;
  if (!is_open(STDIN_FILENO)) {
    opened_stdin = open("/dev/null", O_RDONLY);  // NOSONAR(cpp:S1874): `_sopen_s` not available
    ASSERT_EQ(opened_stdin, STDIN_FILENO);
  }
  const int saved_stdin = fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 3);
  ASSERT_GE(saved_stdin, 0);
  struct stat before {};
  ASSERT_EQ(fstat(STDIN_FILENO, &before), 0);

  // configure_stream() failed, so init() never ran: the display owns no descriptor.
  auto display = std::make_shared<test_display_t>();
  display.reset();

  struct stat after {};
  const bool stdin_open = fstat(STDIN_FILENO, &after) == 0;
  EXPECT_TRUE(stdin_open) << "the display closed fd 0";
  if (stdin_open) {
    EXPECT_EQ(after.st_dev, before.st_dev);
    EXPECT_EQ(after.st_ino, before.st_ino);
  }

  // Leave fd 0 as the test found it, also after a failure.
  dup2(saved_stdin, STDIN_FILENO);
  close(saved_stdin);
  if (opened_stdin >= 0) {
    close(opened_stdin);
  }
}

TEST_F(PipeWireDisplayTest, TeardownDoesNotCloseFdThatPipeWireClosed) {
  if (!can_create_pipewire_context()) {
    GTEST_SKIP() << "PipeWire cannot create a client context; client.conf is probably not installed";
  }

  // Opened first, so that it cannot take the number of the stream fd later.
  const int placeholder = open("/dev/null", O_RDONLY | O_CLOEXEC);
  ASSERT_GE(placeholder, 0);
  std::array<int, 2> sockets {};
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets.data()), 0);
  const int stream_fd = sockets[0];

  auto display = std::make_shared<test_display_t>();
  ASSERT_EQ(display->connect(stream_fd), 0);

  // The remote end goes away. PipeWire then closes the stream fd on its own thread.
  close(sockets[1]);
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (is_open(stream_fd) && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(10ms);
  }
  ASSERT_FALSE(is_open(stream_fd)) << "PipeWire did not close the stream fd after the remote end went away";

  // Another part of the process opens a file and gets the free number.
  const int reused = fcntl(placeholder, F_DUPFD_CLOEXEC, stream_fd);
  close(placeholder);
  ASSERT_EQ(reused, stream_fd);

  display.reset();

  EXPECT_TRUE(is_open(reused)) << "the display closed a descriptor that it no longer owned";
  close(reused);
}

TEST_F(PipeWireDisplayTest, TeardownAfterFailedContextClosesStreamFd) {
  // Without client.conf, pw_context_new() fails.
  expect_failed_init_closes_stream_fd(std::nullopt);
}

TEST_F(PipeWireDisplayTest, TeardownAfterFailedConnectionClosesStreamFd) {
  // With a client.conf that loads no modules, PipeWire creates the context, but without the native protocol
  // pw_context_connect_fd() fails and does not take the stream fd over.
  expect_failed_init_closes_stream_fd("context.properties = { }\ncontext.modules = [ ]\n");
}

TEST(PipeWireLibraryVersionTest, ExplicitSyncNeedsPipeWire12) {
  EXPECT_TRUE(pipewire::supports_sync_timeline("1.2.0"));
  EXPECT_TRUE(pipewire::supports_sync_timeline("1.6.9"));
  EXPECT_TRUE(pipewire::supports_sync_timeline("2.0.0"));
  // The headers this was built against agree with the check
  EXPECT_EQ(pipewire::supports_sync_timeline(pw_get_headers_version()), static_cast<bool>(PW_CHECK_VERSION(1, 2, 0)));

  EXPECT_FALSE(pipewire::supports_sync_timeline("1.1.83"));
  EXPECT_FALSE(pipewire::supports_sync_timeline("1.0.5"));
  EXPECT_FALSE(pipewire::supports_sync_timeline("0.3.48"));
  EXPECT_FALSE(pipewire::supports_sync_timeline("1"));
  EXPECT_FALSE(pipewire::supports_sync_timeline(""));
  EXPECT_FALSE(pipewire::supports_sync_timeline("unknown"));
}

TEST_F(PipeWireExplicitSyncTest, TimelineNeedsMetadataAndBothSyncobjs) {
  frame_buffer_t complete {-1};
  const auto timeline = complete.find_timeline();
  ASSERT_EQ(timeline.meta, &complete.timeline);
  EXPECT_EQ(timeline.acquire_fd, ACQUIRE_FD);
  EXPECT_EQ(timeline.release_fd, RELEASE_FD);

  frame_buffer_t one_syncobj {-1, 1};
  EXPECT_EQ(one_syncobj.find_timeline().meta, nullptr);

  frame_buffer_t no_metadata {-1, 2, false};
  EXPECT_EQ(no_metadata.find_timeline().meta, nullptr);
}

TEST_F(PipeWireExplicitSyncTest, HoldWaitsForTheProducerAndSignalsTheReleasePoint) {
  sync_stream_t stream;
  frame_buffer_t frame {-1};
  {
    pipewire::buffer_hold_t hold {stream.data, &frame.pw, frame.find_timeline()};
    EXPECT_EQ(stream.imported, (std::vector {ACQUIRE_FD, RELEASE_FD}));
    // The producer is told that the release point will be signalled.
    EXPECT_EQ(frame.timeline.flags & SPA_META_SYNC_TIMELINE_UNSCHEDULED_RELEASE, 0U);
    EXPECT_FALSE(stream.data.sync.import_warned);

    EXPECT_TRUE(hold.wait_acquire(5ms));
    stream.acquired = false;
    EXPECT_FALSE(hold.wait_acquire(5ms));
    EXPECT_EQ(stream.waited, (std::vector<std::pair<uint32_t, uint64_t>> {{handle_of(ACQUIRE_FD), ACQUIRE_POINT}, {handle_of(ACQUIRE_FD), ACQUIRE_POINT}}));

    EXPECT_TRUE(stream.signalled.empty());
    EXPECT_TRUE(stream.queued.empty());
  }

  // Nothing read the buffer, so it is released right away.
  EXPECT_EQ(stream.signalled, (std::vector<std::pair<uint32_t, uint64_t>> {{handle_of(RELEASE_FD), RELEASE_POINT}}));
  EXPECT_TRUE(stream.attached.empty());
  EXPECT_EQ(stream.destroyed, (std::vector {handle_of(RELEASE_FD), handle_of(ACQUIRE_FD)}));
  EXPECT_EQ(stream.queued, (std::vector {&frame.pw}));
}

TEST_F(PipeWireExplicitSyncTest, HoldWithoutSyncobjHandlesIsNotReadable) {
  sync_stream_t stream;
  stream.data.shared = std::make_shared<pipewire::shared_state_t>();
  stream.import_acquire = false;
  stream.import_release = false;
  frame_buffer_t frame {-1};
  const int fence = open_fence();
  ASSERT_GE(fence, 0);
  {
    pipewire::buffer_hold_t hold {stream.data, &frame.pw, frame.find_timeline()};
    // Without a release handle the promise to signal the release point cannot be made, which is logged once.
    EXPECT_NE(frame.timeline.flags & SPA_META_SYNC_TIMELINE_UNSCHEDULED_RELEASE, 0U);
    EXPECT_TRUE(stream.data.sync.import_warned);
    // The buffer can neither be waited for nor handed back properly, so it must not be read.
    EXPECT_FALSE(hold.wait_acquire(5ms));
    EXPECT_TRUE(stream.waited.empty());
    // Nothing could wait for a read later: its consumer has to finish it.
    EXPECT_FALSE(hold.add_read_fence(fence));
    EXPECT_FALSE(is_open(fence));
  }

  // The producer would never reuse a buffer whose release point stays unsignalled: it is withheld
  // and the stream is rebuilt.
  EXPECT_TRUE(stream.signalled.empty());
  EXPECT_TRUE(stream.attached.empty());
  EXPECT_TRUE(stream.destroyed.empty());
  EXPECT_TRUE(stream.queued.empty());
  EXPECT_TRUE(stream.data.shared->stream_dead.load());
}

TEST_F(PipeWireExplicitSyncTest, HoldWithoutAcquireHandleIsNotReadableButStillReleased) {
  sync_stream_t stream;
  stream.import_acquire = false;
  frame_buffer_t frame {-1};
  {
    pipewire::buffer_hold_t hold {stream.data, &frame.pw, frame.find_timeline()};
    EXPECT_TRUE(stream.data.sync.import_warned);
    EXPECT_FALSE(hold.wait_acquire(5ms));
    EXPECT_TRUE(stream.waited.empty());
  }

  // The release point was promised, so it is signalled for the unread buffer.
  EXPECT_EQ(stream.signalled, (std::vector<std::pair<uint32_t, uint64_t>> {{handle_of(RELEASE_FD), RELEASE_POINT}}));
  EXPECT_EQ(stream.queued, (std::vector {&frame.pw}));
}

TEST_F(PipeWireExplicitSyncTest, ReadFenceIsAttachedToTheReleasePoint) {
  sync_stream_t stream;
  frame_buffer_t frame {-1};
  const int fence = open_fence();
  ASSERT_GE(fence, 0);
  {
    pipewire::buffer_hold_t hold {stream.data, &frame.pw, frame.find_timeline()};
    EXPECT_TRUE(hold.add_read_fence(fence));
    EXPECT_TRUE(is_open(fence));
  }

  // The producer waits for the read itself; nothing is signalled or waited for here.
  EXPECT_EQ(stream.attached, (std::vector<std::tuple<uint32_t, uint64_t, int>> {{handle_of(RELEASE_FD), RELEASE_POINT, fence}}));
  EXPECT_TRUE(stream.signalled.empty());
  EXPECT_TRUE(stream.waited_fences.empty());
  EXPECT_FALSE(is_open(fence));
  EXPECT_EQ(stream.queued, (std::vector {&frame.pw}));
}

TEST_F(PipeWireExplicitSyncTest, ReadFencesOfSeveralConsumersAreMerged) {
  sync_stream_t stream;
  frame_buffer_t frame {-1};
  const int first = open_fence();
  const int second = open_fence();
  ASSERT_GE(first, 0);
  ASSERT_GE(second, 0);
  {
    pipewire::buffer_hold_t hold {stream.data, &frame.pw, frame.find_timeline()};
    EXPECT_TRUE(hold.add_read_fence(first));
    EXPECT_TRUE(hold.add_read_fence(second));
    EXPECT_EQ(stream.merged, (std::vector<std::pair<int, int>> {{first, second}}));
    // Only the merged fence is kept.
    EXPECT_FALSE(is_open(first));
    EXPECT_FALSE(is_open(second));
  }

  ASSERT_EQ(stream.attached.size(), 1U);
  const int merged = std::get<2>(stream.attached.front());
  EXPECT_NE(merged, first);
  EXPECT_NE(merged, second);
  EXPECT_FALSE(is_open(merged));
}

TEST_F(PipeWireExplicitSyncTest, ReadFenceThatCannotBeMergedIsLeftToItsConsumer) {
  sync_stream_t stream;
  stream.merge = false;
  frame_buffer_t frame {-1};
  const int first = open_fence();
  const int second = open_fence();
  ASSERT_GE(first, 0);
  ASSERT_GE(second, 0);
  {
    pipewire::buffer_hold_t hold {stream.data, &frame.pw, frame.find_timeline()};
    EXPECT_TRUE(hold.add_read_fence(first));
    // The second read cannot be tracked, so its consumer is told to finish it. No bounded wait stands in for that.
    EXPECT_FALSE(hold.add_read_fence(second));
    EXPECT_TRUE(stream.waited_fences.empty());
    EXPECT_TRUE(is_open(first));
    EXPECT_FALSE(is_open(second));
  }

  EXPECT_EQ(stream.attached, (std::vector<std::tuple<uint32_t, uint64_t, int>> {{handle_of(RELEASE_FD), RELEASE_POINT, first}}));
  EXPECT_FALSE(is_open(first));
}

TEST_F(PipeWireExplicitSyncTest, ReleaseWaitsForAFenceThatCannotBeAttached) {
  sync_stream_t stream;
  stream.attach = false;
  frame_buffer_t frame {-1};
  const int fence = open_fence();
  ASSERT_GE(fence, 0);
  {
    pipewire::buffer_hold_t hold {stream.data, &frame.pw, frame.find_timeline()};
    EXPECT_TRUE(hold.add_read_fence(fence));
  }

  // The read is finished on the CPU before the producer is told that the buffer is free.
  EXPECT_EQ(stream.waited_fences, (std::vector {fence}));
  EXPECT_EQ(stream.signalled, (std::vector<std::pair<uint32_t, uint64_t>> {{handle_of(RELEASE_FD), RELEASE_POINT}}));
  EXPECT_EQ(stream.queued, (std::vector {&frame.pw}));
  EXPECT_FALSE(is_open(fence));
}

TEST_F(PipeWireExplicitSyncTest, BufferWithAPendingReadIsWithheldAndTheStreamRestarted) {
  sync_stream_t stream;
  stream.data.shared = std::make_shared<pipewire::shared_state_t>();
  stream.attach = false;
  stream.fence_signals = false;
  frame_buffer_t frame {-1};
  const int fence = open_fence();
  ASSERT_GE(fence, 0);
  {
    pipewire::buffer_hold_t hold {stream.data, &frame.pw, frame.find_timeline()};
    EXPECT_TRUE(hold.add_read_fence(fence));
  }

  // The read may still be in flight and the producer cannot wait for it: it must not get the buffer back.
  EXPECT_EQ(stream.waited_fences, (std::vector {fence}));
  EXPECT_TRUE(stream.signalled.empty());
  EXPECT_TRUE(stream.queued.empty());
  // The capture loop rebuilds the stream instead.
  EXPECT_TRUE(stream.data.shared->stream_dead.load());
  EXPECT_FALSE(is_open(fence));
}

TEST_F(PipeWireExplicitSyncTest, BufferWhoseReleasePointCannotBeSignalledIsWithheldAndTheStreamRestarted) {
  sync_stream_t stream;
  stream.data.shared = std::make_shared<pipewire::shared_state_t>();
  stream.signals = false;
  frame_buffer_t frame {-1};
  {
    const pipewire::buffer_hold_t hold {stream.data, &frame.pw, frame.find_timeline()};
  }

  // Signalling was tried and failed, so the producer would never reuse the buffer.
  EXPECT_EQ(stream.signalled, (std::vector<std::pair<uint32_t, uint64_t>> {{handle_of(RELEASE_FD), RELEASE_POINT}}));
  EXPECT_TRUE(stream.queued.empty());
  EXPECT_TRUE(stream.data.shared->stream_dead.load());
}

TEST_F(PipeWireExplicitSyncTest, RemovedBuffersAreNotReturned) {
  sync_stream_t stream;
  frame_buffer_t picked_up {-1};
  frame_buffer_t pending {-1};
  auto hold = std::make_shared<pipewire::buffer_hold_t>(stream.data, &picked_up.pw, picked_up.find_timeline());
  pipewire::pipewire_t::set_current_dmabuf(stream.data, &pending.pw);
  ASSERT_TRUE(stream.data.current_hold);

  pipewire::pipewire_t::invalidate_buffers(stream.data);

  // PipeWire has freed both buffers: neither the pending frame nor the one in use may be queued again.
  EXPECT_FALSE(stream.data.current_hold);
  EXPECT_EQ(stream.data.current_buffer, nullptr);
  EXPECT_FALSE(stream.data.frame_ready);
  hold.reset();
  EXPECT_TRUE(stream.queued.empty());
  // Their release points are still signalled, in case the producer waits on them.
  EXPECT_EQ(stream.signalled.size(), 2U);
}

TEST_F(PipeWireExplicitSyncTest, RemovedBuffersLeaveAFrameWithoutATimelineAlone) {
  sync_stream_t stream;
  frame_buffer_t plain {-1, 0, false};
  pipewire::pipewire_t::set_current_dmabuf(stream.data, &plain.pw);

  pipewire::pipewire_t::invalidate_buffers(stream.data);

  // Streams without explicit sync behave as they did before.
  EXPECT_EQ(stream.data.current_buffer, &plain.pw);
  EXPECT_TRUE(stream.data.frame_ready);
  EXPECT_TRUE(stream.queued.empty());
}

TEST_F(PipeWireExplicitSyncTest, HoldOutlivingTheStreamDoesNotReturnItsBuffer) {
  sync_stream_t stream;
  frame_buffer_t frame {-1};
  {
    pipewire::buffer_hold_t hold {stream.data, &frame.pw, frame.find_timeline()};
    stream.data.stream = nullptr;
  }
  EXPECT_TRUE(stream.queued.empty());
}

TEST_F(PipeWireExplicitSyncTest, NewFrameReturnsThePreviousOneUnlessItIsStillRead) {
  sync_stream_t stream;
  frame_buffer_t plain {-1, 0, false};
  frame_buffer_t first {-1};
  frame_buffer_t second {-1};

  // A buffer without a timeline is returned when the next frame replaces it, as before.
  pipewire::pipewire_t::set_current_dmabuf(stream.data, &plain.pw);
  EXPECT_FALSE(stream.data.current_hold);
  EXPECT_TRUE(stream.data.frame_ready);
  EXPECT_EQ(stream.data.current_buffer, &plain.pw);
  pipewire::pipewire_t::set_current_dmabuf(stream.data, &first.pw);
  EXPECT_EQ(stream.queued, (std::vector {&plain.pw}));
  EXPECT_TRUE(stream.data.current_hold);

  // A frame with a timeline that nobody picked up is released and returned by its hold.
  pipewire::pipewire_t::set_current_dmabuf(stream.data, &second.pw);
  EXPECT_EQ(stream.queued, (std::vector {&plain.pw, &first.pw}));
  EXPECT_EQ(stream.signalled.size(), 1U);
  EXPECT_EQ(stream.data.current_buffer, &second.pw);
}

TEST_F(PipeWireExplicitSyncTest, FrameWithoutSyncobjSupportIsTreatedAsPlain) {
  sync_stream_t stream;
  stream.data.sync.ops.reset();
  frame_buffer_t frame {-1};
  frame_buffer_t next {-1};

  pipewire::pipewire_t::set_current_dmabuf(stream.data, &frame.pw);
  EXPECT_FALSE(stream.data.current_hold);
  pipewire::return_unused_buffer(stream.data, &next.pw);
  EXPECT_EQ(stream.queued, (std::vector {&next.pw}));
}

TEST_F(PipeWireExplicitSyncTest, UnusedBufferIsReleasedAndReturned) {
  sync_stream_t stream;
  frame_buffer_t plain {-1, 0, false};
  frame_buffer_t synced {-1};

  pipewire::return_unused_buffer(stream.data, &plain.pw);
  EXPECT_EQ(stream.queued, (std::vector {&plain.pw}));
  EXPECT_TRUE(stream.imported.empty());

  pipewire::return_unused_buffer(stream.data, &synced.pw);
  EXPECT_EQ(stream.queued, (std::vector {&plain.pw, &synced.pw}));
  EXPECT_EQ(stream.signalled, (std::vector<std::pair<uint32_t, uint64_t>> {{handle_of(RELEASE_FD), RELEASE_POINT}}));
}

TEST_F(PipeWireExplicitSyncTest, CopiedFrameTakesTheHoldAndOnlyThePlanes) {
  sync_stream_t stream;
  const int plane_fd = open_fence();
  ASSERT_GE(plane_fd, 0);
  frame_buffer_t frame {plane_fd};
  pipewire::pipewire_t::set_current_dmabuf(stream.data, &frame.pw);

  pipewire::img_descriptor_t img {};
  img.sd.fds.fill(-1);
  ASSERT_EQ(pipewire::pipewire_t::copy_frame(&img, stream.data, SPA_DATA_DmaBuf), platf::capture_e::ok);

  // The image owns the buffer now, and its consumers can report their reads.
  EXPECT_TRUE(img.hold);
  EXPECT_FALSE(img.read_sync.expired());
  EXPECT_FALSE(stream.data.current_hold);
  EXPECT_EQ(stream.data.current_buffer, nullptr);
  // The syncobjs after the plane are not part of the image.
  EXPECT_GE(img.sd.fds[0], 0);
  EXPECT_EQ(img.sd.fds[1], -1);
  EXPECT_EQ(img.sd.fds[2], -1);
  EXPECT_TRUE(stream.queued.empty());

  img.hold.reset();
  EXPECT_EQ(stream.queued, (std::vector {&frame.pw}));
  EXPECT_TRUE(img.read_sync.expired());
  // Resetting the image forgets the frame's read sync along with its planes.
  img.reset();
  EXPECT_EQ(img.sd.fds[0], -1);
  close(plane_fd);
}

TEST_F(PipeWireExplicitSyncTest, PausedStreamReturnsThePendingFrame) {
  sync_stream_t stream;
  stream.data.shared = std::make_shared<pipewire::shared_state_t>();
  frame_buffer_t frame {-1};
  pipewire::pipewire_t::set_current_dmabuf(stream.data, &frame.pw);

  pipewire::pipewire_t::on_stream_state_changed(&stream.data, PW_STREAM_STATE_STREAMING, PW_STREAM_STATE_PAUSED, nullptr);

  EXPECT_FALSE(stream.data.current_hold);
  EXPECT_EQ(stream.queued, (std::vector {&frame.pw}));
}

/**
 * @brief Check the answer to a format for which no explicit sync is requested.
 *
 * @param params Parameters the stream answers with.
 * @param n_params Number of entries in `params`.
 * @return 0, as pw_stream_update_params() does on success.
 */
static int expect_plain_layout(pw_stream *, const spa_pod **params, uint32_t n_params) {
  EXPECT_EQ(n_params, 3U);
  EXPECT_EQ(spa_pod_find_prop(params[0], nullptr, SPA_PARAM_BUFFERS_metaType), nullptr);
  return 0;
}

/**
 * @brief Check the answer to a format for which explicit sync is requested.
 *
 * The timeline layout comes first, with the plain layout after it for producers without explicit sync.
 *
 * @param params Parameters the stream answers with.
 * @param n_params Number of entries in `params`.
 * @return 0, as pw_stream_update_params() does on success.
 */
static int expect_timeline_layout(pw_stream *, const spa_pod **params, uint32_t n_params) {
  EXPECT_EQ(n_params, 5U);
  if (n_params == 5) {
    // Mandatory, so that a producer without the metadata cannot pick this layout.
    const auto *meta_type = spa_pod_find_prop(params[0], nullptr, SPA_PARAM_BUFFERS_metaType);
    EXPECT_NE(meta_type, nullptr);
    if (meta_type) {
      EXPECT_NE(meta_type->flags & SPA_POD_PROP_FLAG_MANDATORY, 0U);
    }
    EXPECT_NE(spa_pod_find_prop(params[1], nullptr, SPA_PARAM_META_type), nullptr);
    EXPECT_NE(spa_pod_find_prop(params[2], nullptr, SPA_PARAM_BUFFERS_dataType), nullptr);
    EXPECT_EQ(spa_pod_find_prop(params[2], nullptr, SPA_PARAM_BUFFERS_metaType), nullptr);
  }
  return 0;
}

TEST_F(PipeWireExplicitSyncTest, SyncTimelineIsRequestedOnlyForDmaBufWithSyncobjSupport) {
  sync_stream_t stream;
  stream.data.shared = std::make_shared<pipewire::shared_state_t>();

  // The consumers of this stream do not report their reads.
  apply_raw_format(stream.data, true, expect_plain_layout);
  EXPECT_EQ(stream.data.shared->buffer_type.load(), SPA_DATA_DmaBuf);

  stream.data.sync.requested = true;
  apply_raw_format(stream.data, false, expect_plain_layout);
  EXPECT_EQ(stream.data.shared->buffer_type.load(), SPA_DATA_MemPtr);

  apply_raw_format(stream.data, true, expect_timeline_layout);
  EXPECT_EQ(stream.data.shared->buffer_type.load(), SPA_DATA_DmaBuf);
}

TEST_F(PipeWireExplicitSyncTest, SyncobjOperationsWorkOnARealDevice) {
  const int drm_fd = pipewire::open_syncobj_device();
  if (drm_fd < 0) {
    GTEST_SKIP() << "no DRM device with timeline syncobjs";
  }
  const auto ops = pipewire::make_syncobj_ops(drm_fd);

  // A timeline as a producer shares it, and two fences that have already signalled.
  uint32_t producer = 0;
  int timeline_fd = -1;
  ASSERT_EQ(drmSyncobjCreate(drm_fd, 0, &producer), 0);
  ASSERT_EQ(drmSyncobjHandleToFD(drm_fd, producer, &timeline_fd), 0);
  uint32_t signalled = 0;
  int first_fence = -1;
  int second_fence = -1;
  ASSERT_EQ(drmSyncobjCreate(drm_fd, DRM_SYNCOBJ_CREATE_SIGNALED, &signalled), 0);
  ASSERT_EQ(drmSyncobjExportSyncFile(drm_fd, signalled, &first_fence), 0);
  ASSERT_EQ(drmSyncobjExportSyncFile(drm_fd, signalled, &second_fence), 0);

  EXPECT_EQ(ops.import_handle(-1), 0U);
  const uint32_t timeline = ops.import_handle(timeline_fd);
  ASSERT_NE(timeline, 0U);

  // A point is only reached once it has been signalled.
  EXPECT_FALSE(ops.wait(timeline, 1, 1ms));
  EXPECT_TRUE(ops.signal(timeline, 1));
  EXPECT_TRUE(ops.wait(timeline, 1, 1ms));

  // Fences are merged where the platform has sync_file merging, otherwise the caller is told to wait.
  EXPECT_EQ(ops.merge_fences(-1, -1), -1);
  const int merged = ops.merge_fences(first_fence, second_fence);
  #ifdef SYNC_IOC_MERGE
  ASSERT_GE(merged, 0);
  #else
  ASSERT_EQ(merged, -1);
  #endif
  const int fence = merged >= 0 ? merged : first_fence;
  EXPECT_TRUE(ops.wait_fence(fence));

  // A point with a fence attached is reached when the fence signals.
  EXPECT_FALSE(ops.wait(timeline, 2, 1ms));
  EXPECT_FALSE(ops.attach_fence(timeline, 2, -1));
  EXPECT_TRUE(ops.attach_fence(timeline, 2, fence));
  EXPECT_TRUE(ops.wait(timeline, 2, 1ms));

  ops.destroy_handle(timeline);
  for (const int fd : {merged, first_fence, second_fence, timeline_fd}) {
    if (fd >= 0) {
      close(fd);
    }
  }
  drmSyncobjDestroy(drm_fd, signalled);
  drmSyncobjDestroy(drm_fd, producer);
  close(drm_fd);

  // A stream that may use explicit sync opens the device when a DMA-BUF format arrives.
  pipewire::stream_data_t data {};
  data.shared = std::make_shared<pipewire::shared_state_t>();
  data.sync.requested = true;
  apply_raw_format(data, true, expect_timeline_layout);
  ASSERT_GE(data.sync.drm_fd, 0);
  EXPECT_TRUE(data.sync.ops);
  data.sync.ops.reset();
  close(data.sync.drm_fd);
}

TEST_F(PipeWireExplicitSyncTest, NegotiationDropsThePendingFrame) {
  sync_stream_t stream;
  frame_buffer_t frame {-1};
  pipewire::pipewire_t::set_current_dmabuf(stream.data, &frame.pw);

  pipewire::pipewire_t::apply_format(stream.data, SPA_PARAM_Latency, nullptr, pw_stream_update_params);

  EXPECT_FALSE(stream.data.current_hold);
  EXPECT_EQ(stream.data.current_buffer, nullptr);
  EXPECT_EQ(stream.queued, (std::vector {&frame.pw}));
}

TEST_F(PipeWireExplicitSyncTest, PendingReadOfARemovedBufferDoesNotRestartTheStream) {
  sync_stream_t stream;
  stream.data.shared = std::make_shared<pipewire::shared_state_t>();
  stream.attach = false;
  stream.fence_signals = false;
  frame_buffer_t frame {-1};
  const int fence = open_fence();
  ASSERT_GE(fence, 0);
  auto hold = std::make_shared<pipewire::buffer_hold_t>(stream.data, &frame.pw, frame.find_timeline());
  EXPECT_TRUE(hold->add_read_fence(fence));

  pipewire::pipewire_t::invalidate_buffers(stream.data);
  hold.reset();

  // The producer cannot reuse a buffer that no longer exists, so there is nothing to protect.
  EXPECT_TRUE(stream.queued.empty());
  EXPECT_FALSE(stream.data.shared->stream_dead.load());
  EXPECT_FALSE(is_open(fence));
}

TEST_F(PipeWireExplicitSyncTest, SnapshotKeepsTheBufferUntilTheImageIsDropped) {
  const int plane_fd = open_fence();
  ASSERT_GE(plane_fd, 0);
  {
    auto display = std::make_shared<sync_display_t>();
    frame_buffer_t frame {plane_fd};
    std::shared_ptr<platf::img_t> img;
    ASSERT_EQ(display->snapshot_frame(frame, img), platf::capture_e::ok);

    // The producer finished the frame before it was handed out.
    EXPECT_EQ(display->stream.waited.size(), 1U);
    // The consumers get the pooled image, which stays in use together with the buffer.
    EXPECT_EQ(img.get(), display->pooled.get());
    EXPECT_GT(display->pooled.use_count(), 1);
    EXPECT_TRUE(display->stream.queued.empty());
    EXPECT_TRUE(display->stream.signalled.empty());

    img.reset();
    EXPECT_EQ(display->pooled.use_count(), 1);
    EXPECT_EQ(display->stream.queued, (std::vector {&frame.pw}));
    EXPECT_EQ(display->stream.signalled.size(), 1U);
    pipewire::pipewire_t::close_img_fds(static_cast<egl::img_descriptor_t *>(display->pooled.get()));
  }
  close(plane_fd);
}

TEST_F(PipeWireExplicitSyncTest, SnapshotDropsAFrameWhoseAcquirePointDoesNotSignal) {
  const int plane_fd = open_fence();
  ASSERT_GE(plane_fd, 0);
  {
    auto display = std::make_shared<sync_display_t>();
    display->stream.acquired = false;
    frame_buffer_t frame {plane_fd};
    std::shared_ptr<platf::img_t> img;

    // The producer may still be writing the frame: it is not handed out.
    EXPECT_EQ(display->snapshot_frame(frame, img, 20ms), platf::capture_e::timeout);
    EXPECT_EQ(display->stream.waited.size(), 1U);

    // The frame is given back unread.
    EXPECT_EQ(display->stream.queued, (std::vector {&frame.pw}));
    EXPECT_EQ(static_cast<egl::img_descriptor_t *>(display->pooled.get())->sd.fds[0], -1);
  }
  close(plane_fd);
}

TEST_F(PipeWireExplicitSyncTest, SnapshotDropsAFrameWhoseSyncobjsCannotBeImported) {
  const int plane_fd = open_fence();
  ASSERT_GE(plane_fd, 0);
  for (const bool acquire_fails : {true, false}) {
    auto display = std::make_shared<sync_display_t>();
    display->stream.import_acquire = !acquire_fails;
    display->stream.import_release = acquire_fails;
    frame_buffer_t frame {plane_fd};
    std::shared_ptr<platf::img_t> img;

    // Without either syncobj the frame can neither be waited for nor handed back properly.
    EXPECT_EQ(display->snapshot_frame(frame, img, 20ms), platf::capture_e::timeout);
    EXPECT_TRUE(display->stream.waited.empty());
    EXPECT_EQ(static_cast<egl::img_descriptor_t *>(display->pooled.get())->sd.fds[0], -1);
    // The unread buffer goes back to the producer only if its release point could be signalled.
    EXPECT_EQ(display->stream.queued.size(), acquire_fails ? 1U : 0U);
  }
  close(plane_fd);
}

TEST_F(PipeWireExplicitSyncTest, SnapshotOfAnUnsharedDisplayKeepsTheBufferUntilTheNextFrame) {
  const int plane_fd = open_fence();
  ASSERT_GE(plane_fd, 0);
  {
    // Nothing can keep this display alive for the consumers of its images.
    sync_display_t display;
    frame_buffer_t first {plane_fd};
    frame_buffer_t second {plane_fd};
    std::shared_ptr<platf::img_t> img;

    ASSERT_EQ(display.snapshot_frame(first, img), platf::capture_e::ok);
    EXPECT_EQ(img, display.pooled);
    img.reset();
    EXPECT_TRUE(display.stream.queued.empty());

    ASSERT_EQ(display.snapshot_frame(second, img), platf::capture_e::ok);
    EXPECT_EQ(display.stream.queued, (std::vector {&first.pw}));
    img.reset();
    pipewire::pipewire_t::close_img_fds(static_cast<egl::img_descriptor_t *>(display.pooled.get()));
  }
  close(plane_fd);
}

TEST(PipeWireReadSyncTest, ReadsAreReportedWithAFenceOrFinished) {
  /**
   * @brief Read sync that records the fences it receives.
   */
  struct recorder_t: egl::read_sync_t {
    bool add_read_fence(int fence_fd) override {
      fences.push_back(fence_fd);
      return accepts;
    }

    bool accepts = true;  ///< Whether the fences are taken over.
    std::vector<int> fences;  ///< Fences received so far.
  };

  int exported = 0;
  int finished = 0;
  int fence_fd = 42;
  const egl::read_sync_ops_t ops {
    .export_fence = [&exported, &fence_fd] {
      exported++;
      return fence_fd;
    },
    .finish = [&finished] {
      finished++;
    },
  };
  egl::img_descriptor_t img {};
  img.sd.fds.fill(-1);

  // An image without explicit sync needs nothing from its consumers.
  egl::finish_reads(img, ops);
  EXPECT_EQ(exported, 0);
  EXPECT_EQ(finished, 0);

  const auto recorder = std::make_shared<recorder_t>();
  img.read_sync = recorder;
  egl::finish_reads(img, ops);
  EXPECT_EQ(recorder->fences, (std::vector {42}));
  EXPECT_EQ(finished, 0);

  // A fence the backend cannot wait for does not replace finishing the reads.
  recorder->accepts = false;
  egl::finish_reads(img, ops);
  EXPECT_EQ(recorder->fences.size(), 2U);
  EXPECT_EQ(finished, 1);

  // Without a fence to hand over, the reads are finished before the image is released.
  fence_fd = -1;
  egl::finish_reads(img, ops);
  EXPECT_EQ(recorder->fences.size(), 2U);
  EXPECT_EQ(finished, 2);
}
#endif
