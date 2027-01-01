/**
 * @file tests/unit/platform/linux/test_wayland_output_order.cpp
 * @brief Verify primary monitor discovery against a private Wayland compositor.
 */
#if defined(SUNSHINE_BUILD_WAYLAND) && defined(SUNSHINE_BUILD_KWIN)
  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <array>
  #include <cstdlib>
  #include <filesystem>
  #include <string>
  #include <system_error>
  #include <thread>

  // lib includes
  #include <wayland-server.h>

  // local includes
  #include <src/platform/linux/wayland.h>
  #include <src/utility.h>

namespace {
  /**
   * @brief Output order events advertised by the private compositor.
   */
  enum class order_e {
    absent,  ///< No output order global.
    incomplete,  ///< Connector names without a done event.
    complete,  ///< Connector names followed by done.
  };

  /**
   * @brief Bind a monitor and keep its connector name for the corresponding XDG output.
   */
  void bind_output(wl_client *client, void *data, std::uint32_t version, std::uint32_t id) {  // NOSONAR(cpp:S5008): Wayland global bind callback.
    auto *output = wl_resource_create(client, &wl_output_interface, version, id);
    wl_resource_set_user_data(output, data);
  }

  /**
   * @brief Answer get_xdg_output with the name of the requested wl_output.
   */
  int dispatch_xdg(const void *, void *target, std::uint32_t opcode, const wl_message *, wl_argument *args) {  // NOSONAR(cpp:S5008): Wayland request dispatcher.
    auto *manager = static_cast<wl_resource *>(target);
    if (opcode == ZXDG_OUTPUT_MANAGER_V1_DESTROY) {
      wl_resource_destroy(manager);
      return 0;
    }
    auto *output = reinterpret_cast<wl_resource *>(args[1].o);  // NOSONAR(cpp:S3630): Server-side Wayland object arguments are wl_resource pointers.
    auto *xdg = wl_resource_create(wl_resource_get_client(manager), &zxdg_output_v1_interface, 2, args[0].n);
    wl_resource_post_event(xdg, 3, static_cast<const char *>(wl_resource_get_user_data(output)));  // name
    wl_resource_post_event(xdg, 2);  // done
    return 0;
  }

  /**
   * @brief Advertise XDG output names independently of the KDE output order.
   */
  void bind_manager(wl_client *client, void *, std::uint32_t version, std::uint32_t id) {  // NOSONAR(cpp:S5008): Wayland global bind callback.
    auto *manager = wl_resource_create(client, &zxdg_output_manager_v1_interface, version, id);
    wl_resource_set_dispatcher(manager, dispatch_xdg, nullptr, nullptr, nullptr);
  }

  /**
   * @brief Handle the order protocol's only request, destroy.
   */
  int destroy_order(const void *, void *target, std::uint32_t, const wl_message *, wl_argument *) {  // NOSONAR(cpp:S5008): Wayland request dispatcher.
    wl_resource_destroy(static_cast<wl_resource *>(target));
    return 0;
  }

  /**
   * @brief Announce the second monitor first and optionally complete the list.
   */
  void bind_order(wl_client *client, void *data, std::uint32_t version, std::uint32_t id) {  // NOSONAR(cpp:S5008): Wayland global bind callback.
    auto *order = wl_resource_create(client, &kde_output_order_v1_interface, version, id);
    wl_resource_set_dispatcher(order, destroy_order, nullptr, nullptr, nullptr);
    wl_resource_post_event(order, 0, "DP-1");  // output
    wl_resource_post_event(order, 0, "DP-3");
    if (*static_cast<const order_e *>(data) == order_e::complete) {
      wl_resource_post_event(order, 1);  // done
    }
  }

  /**
   * @brief Discover two monitors without touching the user's desktop or environment.
   * @param order Whether the compositor sends a complete list, a partial list, or no list.
   */
  void expect_primary(order_e order) {
    auto directory = (std::filesystem::temp_directory_path() / "sunshine-wayland-XXXXXX").string();  // NOSONAR(cpp:S5443): mkdtemp creates a private directory.
    ASSERT_NE(mkdtemp(directory.data()), nullptr);
    auto cleanup = util::fail_guard([&directory] {
      std::error_code ec;
      std::filesystem::remove(directory, ec);
    });
    const auto socket = directory + "/display";
    auto *server = wl_display_create();
    ASSERT_NE(server, nullptr);
    auto destroy = util::fail_guard([server] {
      wl_display_destroy_clients(server);
      wl_display_destroy(server);
    });
    ASSERT_EQ(wl_display_add_socket(server, socket.c_str()), 0);
    std::array<std::string, 2> connectors {"DP-3", "DP-1"};
    for (auto &connector : connectors) {
      ASSERT_NE(wl_global_create(server, &wl_output_interface, 2, connector.data(), bind_output), nullptr);
    }
    ASSERT_NE(wl_global_create(server, &zxdg_output_manager_v1_interface, 2, nullptr, bind_manager), nullptr);
    if (order != order_e::absent) {
      ASSERT_NE(wl_global_create(server, &kde_output_order_v1_interface, 1, &order, bind_order), nullptr);
    }

    std::jthread compositor {[server](std::stop_token stop) {
      auto *loop = wl_display_get_event_loop(server);
      while (!stop.stop_requested()) {
        wl_event_loop_dispatch(loop, 10);
        wl_display_flush_clients(server);
      }
    }};
    const auto monitors = wl::monitors(socket.c_str());
    ASSERT_EQ(monitors.size(), 2U);
    EXPECT_EQ(monitors[0]->name, "DP-3");
    EXPECT_FALSE(monitors[0]->primary);
    EXPECT_EQ(monitors[1]->name, "DP-1");
    EXPECT_EQ(monitors[1]->primary, order == order_e::complete);
  }
}  // namespace

/**
 * @brief The primary name must match the XDG connector, not the registry position.
 */
TEST(WaylandOutputOrderTest, MatchesCompletedOrderToConnectorNames) {
  expect_primary(order_e::complete);
}

/**
 * @brief Without a completed order, the compositor does not express a preference.
 */
TEST(WaylandOutputOrderTest, IgnoresMissingAndIncompleteOrder) {
  expect_primary(order_e::absent);
  expect_primary(order_e::incomplete);
}
#endif
