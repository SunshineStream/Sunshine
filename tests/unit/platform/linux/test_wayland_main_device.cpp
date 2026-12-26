/**
 * @file tests/unit/platform/linux/test_wayland_main_device.cpp
 * @brief Test how Sunshine finds the GPU that the compositor renders on.
 */
#ifdef SUNSHINE_BUILD_WAYLAND
  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <array>
  #include <chrono>
  #include <cstring>
  #include <filesystem>
  #include <future>
  #include <memory>
  #include <optional>
  #include <thread>

  // lib includes
  #include <poll.h>
  #include <sys/socket.h>
  #if defined(__FreeBSD__)
    #include <sys/types.h>
  #else
    #include <sys/sysmacros.h>
  #endif
  #include <wayland-server.h>

  // local includes
  #include <src/platform/linux/wayland.h>

  #ifdef ZWP_LINUX_DMABUF_V1_GET_DEFAULT_FEEDBACK_SINCE_VERSION  // wayland-protocols 1.24 or later
namespace {
  /**
   * @brief Compositor on a private connection that reports a GPU through DMA-BUF feedback.
   */
  class WaylandMainDeviceTest: public testing::Test {  // NOSONAR(cpp:S3656): TEST_F generates subclasses that access the shared fixture state.
  protected:
    /**
     * @brief Ask a compositor for its GPU.
     * @param version Offered version of the DMA-BUF protocol, or 0 for none.
     * @return Device number that Sunshine sees.
     */
    std::optional<dev_t> ask(int version) {
      std::array<int, 2> sockets;
      if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets.data()) != 0) {
        ADD_FAILURE() << "no socket pair";
        return std::nullopt;
      }
      std::array<int, 2> table;
      if (pipe(table.data()) != 0) {
        ADD_FAILURE() << "no pipe";
        return std::nullopt;
      }
      format_table = table[1];
      released = {};
      auto all_released = released.get_future();
      const std::jthread compositor {[this, version, socket = sockets[0]] {
        auto *server = wl_display_create();
        if (version) {
          wl_global_create(server, &zwp_linux_dmabuf_v1_interface, version, this, bind);
        }
        wl_client_create(server, socket);
        // The loop ends when the client disconnects.
        while (!wl_list_empty(wl_display_get_client_list(server))) {
          wl_event_loop_dispatch(wl_display_get_event_loop(server), -1);
          wl_display_flush_clients(server);
        }
        wl_display_destroy(server);
      }};
      const std::unique_ptr<wl_display, decltype(&wl_display_disconnect)> client {wl_display_connect_to_fd(sockets[1]), wl_display_disconnect};
      const auto device = wl::main_device(client.get());
      EXPECT_EQ(wl_display_get_error(client.get()), 0) << "the caller still needs the connection";
      if (version >= 4) {
        EXPECT_EQ(all_released.wait_for(std::chrono::seconds {5}), std::future_status::ready) << "the compositor would send updates that nobody reads";
      }
      close(table[1]);
      pollfd reader {.fd = table[0], .events = POLLIN};
      EXPECT_EQ(poll(&reader, 1, 0), 1) << "the format table is still open";
      close(table[0]);
      return device;
    }

    std::optional<dev_t> reported {makedev(226, 128)};  ///< Device number in the feedback, or empty to send none.

  private:
    int format_table {-1};  ///< Sent as the format table.
    std::promise<void> released;  ///< Set when the client destroyed the protocol object, which it does last.

    /**
     * @brief Create the DMA-BUF factory of the compositor and report when the client destroys it.
     * @param client Client that binds the factory.
     * @param data Test fixture.
     * @param version Bound version of the DMA-BUF protocol.
     * @param id Object identifier of the factory.
     */
    static void bind(wl_client *client, void *data, std::uint32_t version, std::uint32_t id) {  // NOSONAR(cpp:S5008): Required by the Wayland C callback signature.

      static const struct {
        void (*destroy)(wl_client *, wl_resource *);
        void (*create_params)(wl_client *, wl_resource *, std::uint32_t);
        void (*get_default_feedback)(wl_client *, wl_resource *, std::uint32_t);
      } requests {destroy, nullptr, get_feedback};

      const auto on_destroy = [](wl_resource *resource) {
        static_cast<WaylandMainDeviceTest *>(wl_resource_get_user_data(resource))->released.set_value();
      };

      wl_resource_set_implementation(wl_resource_create(client, &zwp_linux_dmabuf_v1_interface, static_cast<int>(version), id), &requests, data, on_destroy);
    }

    /**
     * @brief Send the format table and, if there is one, the main device.
     * @param client Client that asks for the feedback.
     * @param factory DMA-BUF factory that received the request.
     * @param id Object identifier of the feedback.
     */
    static void get_feedback(wl_client *client, wl_resource *factory, std::uint32_t id) {
      static const struct {
        void (*destroy)(wl_client *, wl_resource *);
      } requests {destroy};

      constexpr std::uint32_t done_event {0};
      constexpr std::uint32_t format_table_event {1};
      constexpr std::uint32_t main_device_event {2};
      const auto &test = *static_cast<WaylandMainDeviceTest *>(wl_resource_get_user_data(factory));
      auto *feedback = wl_resource_create(client, &zwp_linux_dmabuf_feedback_v1_interface, wl_resource_get_version(factory), id);
      wl_resource_set_implementation(feedback, &requests, nullptr, nullptr);
      wl_resource_post_event(feedback, format_table_event, test.format_table, 0U);
      if (test.reported.has_value()) {
        wl_array device;
        wl_array_init(&device);
        std::memcpy(wl_array_add(&device, sizeof(dev_t)), &*test.reported, sizeof(dev_t));
        wl_resource_post_event(feedback, main_device_event, &device);
        wl_array_release(&device);
      }
      wl_resource_post_event(feedback, done_event);
    }

    /**
     * @brief Destroy a protocol object at the request of the client.
     * @param resource Protocol object to destroy.
     */
    static void destroy(wl_client *, wl_resource *resource) {
      wl_resource_destroy(resource);
    }
  };
}  // namespace

TEST_F(WaylandMainDeviceTest, ReportsTheCompositorGpu) {
  EXPECT_EQ(ask(4), makedev(226, 128));
}

TEST_F(WaylandMainDeviceTest, UnknownWithoutFeedback) {
  EXPECT_EQ(ask(0), std::nullopt);
  EXPECT_EQ(ask(3), std::nullopt);
  reported.reset();
  EXPECT_EQ(ask(4), std::nullopt);
}

  #endif

TEST(WaylandGpuTest, ReadsThePciAddressOfADevice) {
  const auto sysfs = std::filesystem::path {SUNSHINE_TEST_BIN_DIR} / "main_device_tests";
  std::filesystem::remove_all(sysfs);
  std::filesystem::create_directories(sysfs / "226:128");
  std::filesystem::create_directories(sysfs / "226:129");
  std::filesystem::create_symlink("../../../0000:0f:00.0", sysfs / "226:128" / "device");
  std::filesystem::create_symlink("../../../simple-framebuffer.0", sysfs / "226:129" / "device");

  EXPECT_EQ(wl::device_pci_id(makedev(226, 128), sysfs), wl::parse_pci_bus_id("00000000:0F:00.0")) << "the form that CUDA reports";
  EXPECT_EQ(wl::device_pci_id(makedev(226, 129), sysfs), std::nullopt) << "not a PCI device";
  EXPECT_EQ(wl::device_pci_id(makedev(226, 130), sysfs), std::nullopt) << "unknown device";
  std::filesystem::remove_all(sysfs);
}

TEST(WaylandGpuTest, CudaImportsOnlyFromItsOwnGpu) {
  constexpr wl::pci_bus_id first {.bus = 1};
  constexpr wl::pci_bus_id second {.bus = 2};
  EXPECT_TRUE(wl::cuda_can_import(true, first, first, "NVIDIA", true)) << "an Intel GPU does not matter";
  EXPECT_FALSE(wl::cuda_can_import(true, first, second, "NVIDIA", true)) << "another NVIDIA GPU";
  EXPECT_FALSE(wl::cuda_can_import(true, first, std::nullopt, "NVIDIA", true)) << "CUDA does not report its GPU";
  EXPECT_FALSE(wl::cuda_can_import(true, std::nullopt, first, "NVIDIA", true)) << "the compositor's GPU is not on a PCI bus";
  EXPECT_FALSE(wl::cuda_can_import(true, std::nullopt, std::nullopt, "NVIDIA", true));
  EXPECT_FALSE(wl::cuda_can_import(true, first, first, "Mesa Project", true)) << "modifiers of another driver";
}

TEST(WaylandGpuTest, CudaImportDependsOnIntelOnlyWithoutAReport) {
  constexpr wl::pci_bus_id gpu {.bus = 1};
  EXPECT_FALSE(wl::cuda_can_import(true, std::nullopt, gpu, "NVIDIA", false)) << "the reported GPU decides";
  EXPECT_FALSE(wl::cuda_can_import(false, std::nullopt, gpu, "NVIDIA", true)) << "the compositor can render on the Intel GPU";
  EXPECT_TRUE(wl::cuda_can_import(false, std::nullopt, gpu, "NVIDIA", false)) << "only NVIDIA GPUs";
  EXPECT_FALSE(wl::cuda_can_import(false, std::nullopt, gpu, "NVIDIA", std::nullopt)) << "no known GPU vendor";
  EXPECT_FALSE(wl::cuda_can_import(false, std::nullopt, gpu, "Mesa Project", false)) << "modifiers of another driver";
}
#endif
