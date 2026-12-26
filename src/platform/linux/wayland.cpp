/**
 * @file src/platform/linux/wayland.cpp
 * @brief Definitions for Wayland capture.
 */
// standard includes
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <format>
#include <limits>
#include <mutex>
#include <string_view>
#include <system_error>

// platform includes
#include <drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <poll.h>
#include <sys/mman.h>
#if defined(__FreeBSD__)
  #include <sys/types.h>
#else
  #include <sys/sysmacros.h>
#endif
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-util.h>
#include <xf86drm.h>

// lib includes
#include <lizardbyte/common/env.h>

// local includes
#include "graphics.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/round_robin.h"
#include "src/utility.h"
#include "wayland.h"

extern const wl_interface wl_output_interface;  ///< Wayland output interface.

using namespace std::literals;

// Disable warning for converting incompatible functions
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wpmf-conversions"

namespace wl {

  namespace {
    const gbm_bo_accessors_t gbm_bo_accessors {
      .get_plane_count = gbm_bo_get_plane_count,
      .get_fd_for_plane = gbm_bo_get_fd_for_plane,
      .get_stride_for_plane = gbm_bo_get_stride_for_plane,
      .get_offset = gbm_bo_get_offset,
      .get_modifier = gbm_bo_get_modifier,
    };

    int open_render_node(const char *path) {
      return open(path, O_RDWR | O_CLOEXEC);
    }

    const gbm_device_accessors_t gbm_device_accessors {
      .open_render_node = open_render_node,
      .create_device = gbm_create_device,
      .destroy_device = gbm_device_destroy,
    };
  }  // namespace

  gbm_device_t::~gbm_device_t() {
    reset();
  }

  bool gbm_device_t::init(const std::string &render_path, const gbm_device_accessors_t &device_accessors) {
    reset();
    accessors = device_accessors;

    drm_fd = device_accessors.open_render_node(render_path.c_str());
    if (drm_fd < 0) {
      BOOST_LOG(error) << "[wayland] Failed to open DRM render node: "sv << render_path;
      return false;
    }

    device = device_accessors.create_device(drm_fd);
    if (!device) {
      BOOST_LOG(error) << "[wayland] Failed to create GBM device"sv;
      reset();
      return false;
    }

    return true;
  }

  void gbm_device_t::reset() {
    if (device) {
      accessors.destroy_device(device);
      device = nullptr;
    }

    // gbm_device_destroy() does not close the descriptor the device was created from
    if (drm_fd >= 0) {
      close(drm_fd);
      drm_fd = -1;
    }
  }

  // Helper to call C++ method from wayland C callback
  template<class T, class Method, Method m, class... Params>
  static auto classCall(void *data, Params... params) -> decltype(((*reinterpret_cast<T *>(data)).*m)(params...)) {  // NOSONAR(cpp:S5008): Wayland listener callbacks require a void pointer for user data.
    return ((*reinterpret_cast<T *>(data)).*m)(params...);
  }

/**
 * @def CLASS_CALL(c, m)
 * @brief Macro for CLASS CALL.
 */
#define CLASS_CALL(c, m) classCall<c, decltype(&c::m), &c::m>

  // Define buffer params listener
  static const struct zwp_linux_buffer_params_v1_listener params_listener = {
    .created = dmabuf_t::buffer_params_created,
    .failed = dmabuf_t::buffer_params_failed
  };

  int display_t::init(const char *display_name) {
    std::string env_display_name;
    if (!display_name) {
      if (lizardbyte::common::get_env("WAYLAND_DISPLAY", env_display_name)) {
        display_name = env_display_name.c_str();
      }
    }

    if (!display_name) {
      BOOST_LOG(error) << "[wayland] Environment variable WAYLAND_DISPLAY has not been defined"sv;
      return -1;
    }

    display_internal.reset(wl_display_connect(display_name));
    if (!display_internal) {
      BOOST_LOG(error) << "[wayland] Couldn't connect to Wayland display: "sv << display_name;
      return -1;
    }

    BOOST_LOG(info) << "[wayland] Found display ["sv << display_name << ']';

    return 0;
  }

  void display_t::roundtrip() {
    wl_display_roundtrip(display_internal.get());
  }

  /**
   * @brief Waits up to the specified timeout to dispatch new events on the wl_display.
   * @param timeout The timeout in milliseconds.
   * @return `true` if new events were dispatched or `false` if the timeout expired.
   */
  bool display_t::dispatch(std::chrono::milliseconds timeout) {
    // Check if any events are queued already. If not, flush
    // outgoing events, and prepare to wait for readability.
    if (wl_display_prepare_read(display_internal.get()) == 0) {
      wl_display_flush(display_internal.get());

      // Wait for an event to come in
      struct pollfd pfd = {};
      pfd.fd = wl_display_get_fd(display_internal.get());
      pfd.events = POLLIN;
      if (poll(&pfd, 1, timeout.count()) == 1 && (pfd.revents & POLLIN)) {
        // Read the new event(s)
        wl_display_read_events(display_internal.get());
      } else {
        // We timed out, so unlock the queue now
        wl_display_cancel_read(display_internal.get());
        return false;
      }
    }

    // Dispatch any existing or new pending events
    wl_display_dispatch_pending(display_internal.get());
    return true;
  }

  wl_registry *display_t::registry() {
    return wl_display_get_registry(display_internal.get());
  }

  std::optional<dev_t> main_device([[maybe_unused]] wl_display *display) {
#ifdef ZWP_LINUX_DMABUF_V1_GET_DEFAULT_FEEDBACK_SINCE_VERSION  // wayland-protocols 1.24 or later
    struct feedback_t {
      util::safe_ptr<zwp_linux_dmabuf_v1, zwp_linux_dmabuf_v1_destroy> dmabuf;
      std::optional<dev_t> device;
    };

    static constexpr auto ignore {[](auto...) {
      // Only the main device is of interest.
    }};
    static constexpr zwp_linux_dmabuf_feedback_v1_listener feedback_listener {
      .done = ignore,
      .format_table = [](void *, zwp_linux_dmabuf_feedback_v1 *, std::int32_t fd, std::uint32_t) {  // NOSONAR(cpp:S5008): Required by the Wayland C listener signature.
        close(fd);
      },
      .main_device = [](void *data, zwp_linux_dmabuf_feedback_v1 *, wl_array *device) {  // NOSONAR(cpp:S5008): Required by the Wayland C listener signature.
        if (dev_t id; device->size == sizeof(id)) {
          std::memcpy(&id, device->data, sizeof(id));
          static_cast<feedback_t *>(data)->device = id;
        }
      },
      .tranche_done = ignore,
      .tranche_target_device = ignore,
      .tranche_formats = ignore,
      .tranche_flags = ignore,
    };
    static constexpr wl_registry_listener registry_listener {
      .global = [](void *data, wl_registry *registry, std::uint32_t id, const char *interface, std::uint32_t version) {  // NOSONAR(cpp:S5008): Required by the Wayland C listener signature.
        if (constexpr std::uint32_t feedback_version {4}; version >= feedback_version && std::string_view {interface} == zwp_linux_dmabuf_v1_interface.name) {
          static_cast<feedback_t *>(data)->dmabuf.reset(static_cast<zwp_linux_dmabuf_v1 *>(wl_registry_bind(registry, id, &zwp_linux_dmabuf_v1_interface, feedback_version)));
        }
      },
      .global_remove = ignore,
    };

    // The caller keeps the connection but does not read it, so the compositor must hear that these objects are gone.
    const auto flush = util::fail_guard([display] {
      wl_display_flush(display);
    });
    feedback_t state;
    util::safe_ptr<wl_registry, &wl_registry_destroy> registry {wl_display_get_registry(display)};
    wl_registry_add_listener(registry.get(), &registry_listener, &state);
    if (wl_display_roundtrip(display) < 0 || !state.dmabuf) {
      return std::nullopt;
    }

    util::safe_ptr<zwp_linux_dmabuf_feedback_v1, zwp_linux_dmabuf_feedback_v1_destroy> feedback {zwp_linux_dmabuf_v1_get_default_feedback(state.dmabuf.get())};
    zwp_linux_dmabuf_feedback_v1_add_listener(feedback.get(), &feedback_listener, &state);
    if (wl_display_roundtrip(display) < 0) {
      return std::nullopt;
    }
    return state.device;
#else
    return std::nullopt;
#endif
  }

  std::optional<pci_bus_id> device_pci_id(dev_t device, const std::filesystem::path &sysfs) {
    std::error_code ec;
    const auto link = std::filesystem::read_symlink(sysfs / std::format("{}:{}", major(device), minor(device)) / "device", ec);
    return parse_pci_bus_id(link.filename().string());
  }

  bool cuda_can_import(bool compositor_reported, const std::optional<pci_bus_id> &compositor, const std::optional<pci_bus_id> &cuda, std::string_view egl_vendor, std::optional<bool> intel_gpu) {
    if (!egl_vendor.contains("NVIDIA")) {
      return false;
    }
    if (compositor_reported) {
      return compositor && cuda == compositor;
    }
    return intel_gpu.has_value() && !*intel_gpu;
  }

  monitor_t::monitor_t(wl_output *output):
      output {output},
      wl_listener {
        .geometry = &CLASS_CALL(monitor_t, wl_geometry),
        .mode = &CLASS_CALL(monitor_t, wl_mode),
        .done = &CLASS_CALL(monitor_t, wl_done),
        .scale = &CLASS_CALL(monitor_t, wl_scale),
      },
      xdg_listener {
        &CLASS_CALL(monitor_t, xdg_position),
        &CLASS_CALL(monitor_t, xdg_size),
        &CLASS_CALL(monitor_t, xdg_done),
        &CLASS_CALL(monitor_t, xdg_name),
        &CLASS_CALL(monitor_t, xdg_description)
      } {
  }

  inline void monitor_t::xdg_name(zxdg_output_v1 *, const char *name) {
    this->name = name;

    BOOST_LOG(info) << "[wayland] Name: "sv << this->name;
  }

  void monitor_t::xdg_description(zxdg_output_v1 *, const char *description) {
    this->description = description;

    BOOST_LOG(info) << "[wayland] Found monitor: "sv << this->description;
  }

  void monitor_t::xdg_position(zxdg_output_v1 *, std::int32_t x, std::int32_t y) {
    viewport.offset_x = x;
    viewport.offset_y = y;

    BOOST_LOG(info) << "[wayland] Offset: "sv << x << 'x' << y;
  }

  void monitor_t::xdg_size(zxdg_output_v1 *, std::int32_t width, std::int32_t height) {
    viewport.logical_width = width;
    viewport.logical_height = height;
    BOOST_LOG(info) << "[wayland] Logical size: "sv << width << 'x' << height;
  }

  void monitor_t::wl_mode(
    wl_output *wl_output,
    std::uint32_t flags,
    std::int32_t width,
    std::int32_t height,
    std::int32_t refresh
  ) {
    BOOST_LOG(info) << "[wayland] Resolution: "sv << width << 'x' << height;

    if (!(flags & WL_OUTPUT_MODE_CURRENT)) {
      return;
    }

    viewport.width = width;
    viewport.height = height;
    refresh_mhz = refresh;
  }

  void monitor_t::listen(zxdg_output_manager_v1 *output_manager) {
    auto xdg_output = zxdg_output_manager_v1_get_xdg_output(output_manager, output);
    zxdg_output_v1_add_listener(xdg_output, &xdg_listener, this);
    wl_output_add_listener(output, &wl_listener, this);
  }

  interface_t::interface_t() noexcept
      :
      screencopy_manager {nullptr},
      dmabuf_interface {nullptr},
      output_manager {nullptr},
      listener {
        &CLASS_CALL(interface_t, add_interface),
        &CLASS_CALL(interface_t, del_interface)
      },
      dmabuf_listener {
        &CLASS_CALL(interface_t, dmabuf_format),
        &CLASS_CALL(interface_t, dmabuf_modifier)
      } {
  }

  void interface_t::listen(wl_registry *registry) {
    wl_registry_add_listener(registry, &listener, this);
  }

  void interface_t::dmabuf_format(zwp_linux_dmabuf_v1 *zwp_linux_dmabuf, uint32_t format) {
    // Modifier events supply the explicit format/modifier pairs used for allocation.
  }

  void interface_t::dmabuf_modifier(zwp_linux_dmabuf_v1 *zwp_linux_dmabuf, uint32_t format, uint32_t modifier_hi, uint32_t modifier_lo) {
    const auto modifier = (static_cast<std::uint64_t>(modifier_hi) << 32) | modifier_lo;
    if (modifier != DRM_FORMAT_MOD_INVALID) {
      supported_modifiers[format].push_back(modifier);
    }
  }

  void interface_t::add_interface(
    wl_registry *registry,
    std::uint32_t id,
    const char *interface_name,
    std::uint32_t version
  ) {
    BOOST_LOG(debug) << "[wayland] Available interface: "sv << interface_name << '(' << id << ") version "sv << version;

    if (!std::strcmp(interface_name, wl_output_interface.name)) {
      BOOST_LOG(info) << "[wayland] Found interface: "sv << interface_name << '(' << id << ") version "sv << version;
      monitors.emplace_back(
        std::make_unique<monitor_t>(
          (wl_output *) wl_registry_bind(registry, id, &wl_output_interface, 2)
        )
      );
    } else if (!std::strcmp(interface_name, zxdg_output_manager_v1_interface.name)) {
      BOOST_LOG(info) << "[wayland] Found interface: "sv << interface_name << '(' << id << ") version "sv << version;
      output_manager = (zxdg_output_manager_v1 *) wl_registry_bind(registry, id, &zxdg_output_manager_v1_interface, version);

      interface[XDG_OUTPUT] = true;
    } else if (!std::strcmp(interface_name, zwlr_screencopy_manager_v1_interface.name)) {
      BOOST_LOG(info) << "[wayland] Found interface: "sv << interface_name << '(' << id << ") version "sv << version;
      screencopy_manager = (zwlr_screencopy_manager_v1 *) wl_registry_bind(registry, id, &zwlr_screencopy_manager_v1_interface, version);
      screencopy_version = version;

      interface[WLR_EXPORT_DMABUF] = true;
    } else if (!std::strcmp(interface_name, zwp_linux_dmabuf_v1_interface.name)) {
      BOOST_LOG(info) << "[wayland] Found interface: "sv << interface_name << '(' << id << ") version "sv << version;
      dmabuf_interface = (zwp_linux_dmabuf_v1 *) wl_registry_bind(registry, id, &zwp_linux_dmabuf_v1_interface, std::min(version, 3u));
      zwp_linux_dmabuf_v1_add_listener(dmabuf_interface, &dmabuf_listener, this);

      interface[LINUX_DMABUF] = true;
    } else if (!std::strcmp(interface_name, wl_shm_interface.name)) {
      BOOST_LOG(info) << "[wayland] Found interface: "sv << interface_name << '(' << id << ") version "sv << version;
      shm_interface = (wl_shm *) wl_registry_bind(registry, id, &wl_shm_interface, 1);
    }
  }

  void interface_t::del_interface(wl_registry *registry, uint32_t id) {
    BOOST_LOG(info) << "[wayland] Delete: "sv << id;
  }

  // Initialize GBM
  bool dmabuf_t::init_gbm() {
    if (gbm) {
      return true;
    }

    return gbm.init(platf::resolve_render_device(), gbm_device_accessors);
  }

  // Cleanup GBM
  void dmabuf_t::cleanup_gbm() {
    if (current_bo) {
      gbm_bo_destroy(current_bo);
      current_bo = nullptr;
    }

    if (current_wl_buffer) {
      wl_buffer_destroy(current_wl_buffer);
      current_wl_buffer = nullptr;
    }
  }

  std::map<std::uint32_t, std::vector<std::uint64_t>> intersect_modifiers(
    const std::map<std::uint32_t, std::vector<std::uint64_t>> &compositor_modifiers,
    const std::map<std::uint32_t, std::vector<std::uint64_t>> &encoder_modifiers
  ) {
    std::map<std::uint32_t, std::vector<std::uint64_t>> result;

    for (const auto &[format, comp_mods] : compositor_modifiers) {
      auto it = encoder_modifiers.find(format);
      if (it == encoder_modifiers.end()) {
        continue;
      }

      const auto &enc_mods = it->second;
      std::vector<std::uint64_t> common;

      for (auto mod : comp_mods) {
        if (std::find(enc_mods.begin(), enc_mods.end(), mod) != enc_mods.end()) {
          common.push_back(mod);
        }
      }

      if (!common.empty()) {
        BOOST_LOG(debug) << "[wayland] Format 0x"sv << std::hex << format << std::dec
                         << " has "sv << common.size() << " common modifiers"sv;
        result[format] = std::move(common);
      }
    }

    return result;
  }

  bool should_attempt_linear_copy(bool prefer_linear_copy, const std::vector<std::uint64_t> &modifiers) {
    return prefer_linear_copy && std::find(modifiers.begin(), modifiers.end(), DRM_FORMAT_MOD_LINEAR) != modifiers.end();
  }

  const std::vector<std::uint64_t> *find_advertised_modifiers(const std::map<std::uint32_t, std::vector<std::uint64_t>> *modifiers, std::uint32_t format) {
    if (modifiers) {
      if (const auto it = modifiers->find(format); it != modifiers->end() && !it->second.empty()) {
        return &it->second;
      }
    }
    return nullptr;
  }

  // Destroy the per-frame SHM Wayland objects, keeping the memfd mapping
  void dmabuf_t::cleanup_shm() {
    if (shm.buffer) {
      wl_buffer_destroy(shm.buffer);
      shm.buffer = nullptr;
    }

    if (shm.pool) {
      wl_shm_pool_destroy(shm.pool);
      shm.pool = nullptr;
    }
  }

  // Release the memfd mapping as well
  void dmabuf_t::destroy_shm() {
    cleanup_shm();

    if (shm.mapping && shm.size > 0) {
      munmap(shm.mapping, shm.size);
      shm.mapping = nullptr;
      shm.size = 0;
    }

    if (shm.fd >= 0) {
      close(shm.fd);
      shm.fd = -1;
    }
  }

  bool dmabuf_t::init_shm(std::size_t size) {
    if (size == shm.size) {
      return true;
    }

    destroy_shm();

    shm.fd = memfd_create("sunshine-shm", 0);
    if (shm.fd < 0) {
      BOOST_LOG(error) << "[wayland] memfd_create failed: "sv << strerror(errno);
      return false;
    }

    if (ftruncate(shm.fd, size) < 0) {
      BOOST_LOG(error) << "[wayland] ftruncate failed: "sv << strerror(errno);
      close(shm.fd);
      shm.fd = -1;
      return false;
    }

    shm.mapping = static_cast<std::uint8_t *>(mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, shm.fd, 0));
    if (shm.mapping == MAP_FAILED) {
      BOOST_LOG(error) << "[wayland] mmap failed: "sv << strerror(errno);
      shm.mapping = nullptr;
      close(shm.fd);
      shm.fd = -1;
      return false;
    }

    shm.size = size;
    return true;
  }

  std::optional<std::size_t> shm_buffer_size(std::uint32_t format, std::uint32_t width, std::uint32_t height, std::uint32_t stride) {
    std::uint32_t bpp;
    switch (format) {
      case WL_SHM_FORMAT_XRGB8888:
      case WL_SHM_FORMAT_ARGB8888:
      case WL_SHM_FORMAT_XBGR8888:
      case WL_SHM_FORMAT_ABGR8888:
        bpp = 4;
        break;
      case WL_SHM_FORMAT_RGB888:
      case WL_SHM_FORMAT_BGR888:
        bpp = 3;
        break;
      default:
        return std::nullopt;
    }

    if (constexpr auto limit = std::numeric_limits<std::int32_t>::max(); !width || !height || !stride || width > limit || height > limit || stride > limit || width > stride / bpp || height > limit / stride) {
      return std::nullopt;
    }

    return static_cast<std::size_t>(stride) * height;
  }

  // SHM creation helper
  void dmabuf_t::create_and_copy_shm(zwlr_screencopy_frame_v1 *frame) {
    auto needed = shm_buffer_size(shm_info.format, shm_info.width, shm_info.height, shm_info.stride);

    if (!needed || !init_shm(*needed)) {
      zwlr_screencopy_frame_v1_destroy(frame);
      status = REINIT;
      return;
    }

    // The compositor may hold a reference to the previous buffer, so hand it a fresh one
    cleanup_shm();

    shm.pool = wl_shm_create_pool(shm.interface, shm.fd, shm.size);
    if (!shm.pool) {
      BOOST_LOG(error) << "[wayland] Failed to create SHM pool"sv;
      zwlr_screencopy_frame_v1_destroy(frame);
      status = REINIT;
      return;
    }

    shm.buffer = wl_shm_pool_create_buffer(
      shm.pool,
      0,
      shm_info.width,
      shm_info.height,
      shm_info.stride,
      shm_info.format
    );
    if (!shm.buffer) {
      BOOST_LOG(error) << "[wayland] Failed to create SHM buffer"sv;
      cleanup_shm();
      zwlr_screencopy_frame_v1_destroy(frame);
      status = REINIT;
      return;
    }

    shm.active = true;

    static std::once_flag shm_format_log_flag;
    std::call_once(shm_format_log_flag, [&] {
      BOOST_LOG(info) << "[wayland] SHM capture: "sv
                      << shm_info.width << "x"sv << shm_info.height
                      << " stride="sv << shm_info.stride
                      << " format=0x"sv << std::hex << shm_info.format << std::dec;
    });

    if (with_damage) {
      zwlr_screencopy_frame_v1_copy_with_damage(frame, shm.buffer);
    } else {
      zwlr_screencopy_frame_v1_copy(frame, shm.buffer);
    }
    pending_copy = frame;
  }

  dmabuf_t::dmabuf_t():
      current_frame {&frames[0]},
      listener {
        &CLASS_CALL(dmabuf_t, buffer),
        &CLASS_CALL(dmabuf_t, flags),
        &CLASS_CALL(dmabuf_t, ready),
        &CLASS_CALL(dmabuf_t, failed),
        &CLASS_CALL(dmabuf_t, damage),
        &CLASS_CALL(dmabuf_t, linux_dmabuf),
        &CLASS_CALL(dmabuf_t, buffer_done),
      } {
  }

  // Start capture
  void dmabuf_t::listen(
    zwlr_screencopy_manager_v1 *screencopy_manager,
    zwp_linux_dmabuf_v1 *dmabuf_interface_in,
    const std::map<std::uint32_t, std::vector<std::uint64_t>> *compositor_formats_in,
    wl_shm *shm_interface_in,
    wl_output *output,
    bool blend_cursor,
    const std::map<std::uint32_t, std::vector<std::uint64_t>> *encoder_formats_in,
    bool prefer_linear_copy_in
  ) {
    capture_context = {screencopy_manager, output, blend_cursor};
    dmabuf_interface = dmabuf_interface_in;
    supported_modifiers = compositor_formats_in;
    encoder_modifiers = encoder_formats_in;
    prefer_linear_copy = prefer_linear_copy_in;
    shm.interface = shm_interface_in;
    // Reset state
    shm_info.supported = false;
    dmabuf_info.supported = false;

    // Create new frame
    auto frame = zwlr_screencopy_manager_v1_capture_output(
      screencopy_manager,
      blend_cursor ? 1 : 0,
      output
    );

    // Store frame data pointer for callbacks
    zwlr_screencopy_frame_v1_set_user_data(frame, this);

    // Add listener
    zwlr_screencopy_frame_v1_add_listener(frame, &listener, this);

    status = WAITING;
  }

  dmabuf_t::~dmabuf_t() {
    cleanup_gbm();
    destroy_shm();

    for (auto &frame : frames) {
      frame.destroy();
    }

    gbm.reset();
  }

  // Buffer format callback
  void dmabuf_t::buffer(
    zwlr_screencopy_frame_v1 *frame,
    uint32_t format,
    uint32_t width,
    uint32_t height,
    uint32_t stride
  ) {
    shm_info.supported = true;
    shm_info.format = format;
    shm_info.width = width;
    shm_info.height = height;
    shm_info.stride = stride;
  }

  // DMA-BUF format callback
  void dmabuf_t::linux_dmabuf(
    zwlr_screencopy_frame_v1 *frame,
    std::uint32_t format,
    std::uint32_t width,
    std::uint32_t height
  ) {
    dmabuf_info.supported = true;
    dmabuf_info.format = format;
    dmabuf_info.width = width;
    dmabuf_info.height = height;
  }

  // Flags callback
  void dmabuf_t::flags(zwlr_screencopy_frame_v1 *frame, std::uint32_t flags) {
    y_invert = flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT;
    BOOST_LOG(verbose) << "Frame flags: "sv << flags << (y_invert ? " (y_invert)" : "");
  }

  std::optional<std::uint32_t> export_gbm_bo_planes(gbm_bo *bo, frame_t &frame, const gbm_bo_accessors_t &accessors) {
    frame.destroy();

    const auto plane_count = accessors.get_plane_count(bo);
    if (plane_count <= 0 || plane_count > static_cast<int>(std::size(frame.sd.fds))) {
      BOOST_LOG(error) << "[wayland] GBM buffer has unsupported plane count ["sv << plane_count << ']';
      return std::nullopt;
    }

    frame.sd.modifier = accessors.get_modifier(bo);
    for (auto plane = 0; plane < plane_count; ++plane) {
      frame.sd.fds[plane] = accessors.get_fd_for_plane(bo, plane);
      if (frame.sd.fds[plane] < 0) {
        BOOST_LOG(error) << "[wayland] Failed to export DMA-BUF plane ["sv << plane << ']';
        frame.destroy();
        return std::nullopt;
      }

      frame.sd.pitches[plane] = accessors.get_stride_for_plane(bo, plane);
      frame.sd.offsets[plane] = accessors.get_offset(bo, plane);
    }

    return static_cast<std::uint32_t>(plane_count);
  }

  // DMA-BUF creation helper — returns false when the caller should fall back to SHM
  bool dmabuf_t::create_and_copy_dmabuf(zwlr_screencopy_frame_v1 *frame) {
    if (!init_gbm()) {
      BOOST_LOG(error) << "Failed to initialize GBM"sv;
      return false;
    }

    // Create GBM buffer - prefer encoder-intersected modifiers when available
    const std::map<std::uint32_t, std::vector<std::uint64_t>> *modifiers_to_use = encoder_modifiers ? encoder_modifiers : supported_modifiers;
    if (const auto *advertised = find_advertised_modifiers(modifiers_to_use, dmabuf_info.format); advertised) {
      if (should_attempt_linear_copy(prefer_linear_copy, *advertised)) {
        // Cross-GPU encode (e.g. NVENC on a headless NVIDIA GPU while the compositor
        // renders on AMD/Intel) cannot import vendor-tiled modifiers, so request a
        // linear buffer the encoder is guaranteed to import instead. Note: no
        // GBM_BO_USE_LINEAR here, Mesa rejects that flag with modifiers2.
        constexpr std::uint64_t linear_modifier = DRM_FORMAT_MOD_LINEAR;
        current_bo = gbm_bo_create_with_modifiers2(gbm.get(), dmabuf_info.width, dmabuf_info.height, dmabuf_info.format, &linear_modifier, 1, GBM_BO_USE_RENDERING);
        if (!current_bo) {
          BOOST_LOG(debug) << "Linear screencopy buffer unavailable, falling back to compositor modifiers"sv;
        }
      }
      if (!current_bo) {
        current_bo = gbm_bo_create_with_modifiers2(gbm.get(), dmabuf_info.width, dmabuf_info.height, dmabuf_info.format, advertised->data(), advertised->size(), GBM_BO_USE_RENDERING);
      }
    }

    if (!current_bo) {
      current_bo = gbm_bo_create(gbm.get(), dmabuf_info.width, dmabuf_info.height, dmabuf_info.format, GBM_BO_USE_RENDERING);
    }

    if (!current_bo) {
      BOOST_LOG(error) << "Failed to create GBM buffer"sv;
      return false;
    }

    // Export every memory plane into the surface descriptor
    auto next_frame = get_next_frame();
    const auto plane_count = export_gbm_bo_planes(current_bo, *next_frame, gbm_bo_accessors);
    if (!plane_count.has_value()) {
      gbm_bo_destroy(current_bo);
      current_bo = nullptr;
      return false;
    }

    // Create linux-dmabuf buffer
    auto params = zwp_linux_dmabuf_v1_create_params(dmabuf_interface);
    for (std::uint32_t plane = 0; plane < *plane_count; ++plane) {
      zwp_linux_buffer_params_v1_add(
        params,
        next_frame->sd.fds[plane],
        plane,
        next_frame->sd.offsets[plane],
        next_frame->sd.pitches[plane],
        next_frame->sd.modifier >> 32,
        next_frame->sd.modifier & 0xffffffff
      );
    }

    // Add listener for buffer creation
    zwp_linux_buffer_params_v1_add_listener(params, &params_listener, frame);

    // Create Wayland buffer (async - callback will handle copy)
    zwp_linux_buffer_params_v1_create(params, dmabuf_info.width, dmabuf_info.height, dmabuf_info.format, 0);

    return true;
  }

  // Buffer done callback - time to create buffer
  void dmabuf_t::buffer_done(zwlr_screencopy_frame_v1 *frame) {
    auto next_frame = get_next_frame();
    shm.active = false;

    // Prefer DMA-BUF if supported
    if (dmabuf_info.supported && dmabuf_interface && allow_dmabuf && !gbm_failed) {
      // Store format info first
      next_frame->sd.fourcc = dmabuf_info.format;
      next_frame->sd.width = dmabuf_info.width;
      next_frame->sd.height = dmabuf_info.height;

      // Create and start copy
      if (create_and_copy_dmabuf(frame)) {
        return;
      }

      // GBM allocation is not going to start working later on, so stop retrying it
      gbm_failed = true;
      cleanup_gbm();

      if (shm_info.supported && shm.interface) {
        BOOST_LOG(warning) << "[wayland] DMA-BUF capture failed, falling back to SHM"sv;
        create_and_copy_shm(frame);
        return;
      }

      BOOST_LOG(error) << "[wayland] DMA-BUF capture failed and no SHM fallback is available"sv;
      zwlr_screencopy_frame_v1_destroy(frame);
      status = REINIT;
    } else if (shm_info.supported && shm.interface) {
      create_and_copy_shm(frame);
    } else {
      BOOST_LOG(error) << "[wayland] No supported buffer types"sv;
      zwlr_screencopy_frame_v1_destroy(frame);
      status = REINIT;
    }
  }

  // Buffer params created callback
  void dmabuf_t::buffer_params_created(
    void *data,
    struct zwp_linux_buffer_params_v1 *params,
    struct wl_buffer *buffer
  ) {
    auto frame = static_cast<zwlr_screencopy_frame_v1 *>(data);
    auto self = static_cast<dmabuf_t *>(zwlr_screencopy_frame_v1_get_user_data(frame));

    // Store for cleanup
    self->current_wl_buffer = buffer;

    // Start the actual copy
    zwp_linux_buffer_params_v1_destroy(params);
    if (self->with_damage) {
      zwlr_screencopy_frame_v1_copy_with_damage(frame, buffer);
    } else {
      zwlr_screencopy_frame_v1_copy(frame, buffer);
    }
    self->pending_copy = frame;
  }

  // Buffer params failed callback
  void dmabuf_t::buffer_params_failed(
    void *data,
    struct zwp_linux_buffer_params_v1 *params
  ) {
    auto frame = static_cast<zwlr_screencopy_frame_v1 *>(data);
    auto self = static_cast<dmabuf_t *>(zwlr_screencopy_frame_v1_get_user_data(frame));

    BOOST_LOG(error) << "[wayland] Failed to create buffer from params"sv;
    self->cleanup_gbm();
    self->get_next_frame()->destroy();

    // The compositor rejected our DMA-BUF; retrying it would loop, so take the SHM path
    self->gbm_failed = true;

    zwp_linux_buffer_params_v1_destroy(params);
    if (self->shm_info.supported && self->shm.interface) {
      self->create_and_copy_shm(frame);
      return;
    }

    zwlr_screencopy_frame_v1_destroy(frame);
    self->status = REINIT;
  }

#if defined(__linux__)
  fence_wait_e wait_acquire(int fd, std::chrono::steady_clock::time_point deadline, decltype(&::ppoll) poll_plane) {
    using enum fence_wait_e;
    if (fd < 0) {
      return error;
    }

    pollfd descriptor {fd, POLLIN, 0};
    for (;;) {
      const auto remaining = deadline - std::chrono::steady_clock::now();
      if (remaining <= 0ns) {
        return timeout;
      }

      const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(remaining);
      const auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(remaining - seconds);
      const timespec wait {seconds.count(), nanos.count()};
      const int result = poll_plane(&descriptor, 1, &wait, nullptr);
      if (result < 0 && errno == EINTR) {
        continue;
      }
      if (result == 0) {
        return timeout;
      }
      if (result < 0 || !(descriptor.revents & POLLIN) || (descriptor.revents & (POLLERR | POLLHUP | POLLNVAL))) {
        return error;
      }
      return std::chrono::steady_clock::now() < deadline ? signalled : timeout;
    }
  }

  bool dmabuf_t::finish_acquire(std::chrono::steady_clock::time_point deadline, decltype(&::ppoll) poll_plane) {
    if (current_frame->is_shm) {
      return true;  // The protocol guarantees that SHM pixels are available at ready.
    }

    // GBM exports a descriptor per plane, in order. Wait on every plane because
    // they can have separate backing buffers. Repeated buffers share the same deadline.
    const auto &fds = current_frame->sd.fds;
    auto result = fence_wait_e::error;
    for (int fd : fds) {
      if (fd < 0) {
        break;
      }
      result = wait_acquire(fd, deadline, poll_plane);
      if (result != fence_wait_e::signalled) {
        break;
      }
    }
    if (result == fence_wait_e::signalled) {
      return true;
    }

    current_frame->destroy();
    // A dropped frame may have consumed the only damage on a now-still output.
    current_frame->frame_timestamp.reset();
    const auto now = std::chrono::steady_clock::now();
    ++fence_drops;
    if (fence_drops == 1 || now - last_fence_log >= 1min) {
      last_fence_log = now;
      BOOST_LOG(warning) << "[wayland] Dropped DMA-BUF frame: "sv
                         << (result == fence_wait_e::timeout ? "acquire deadline expired"sv : "fence descriptor or poll failed"sv)
                         << " ("sv << fence_drops << " fence drops this capture)"sv;
    }
    return false;
  }
#endif

  screencopy_request_e dmabuf_t::next_request(bool requested_cursor, bool cursor, bool event_driven) const {
    return next_screencopy_request(status == WAITING, requested_cursor, cursor, event_driven, current_frame->frame_timestamp.has_value());
  }

  // Ready callback
  void dmabuf_t::ready(
    zwlr_screencopy_frame_v1 *frame,
    std::uint32_t tv_sec_hi,
    std::uint32_t tv_sec_lo,
    std::uint32_t tv_nsec
  ) {
    // The compositor has answered. DMA-BUF writes may still be in flight.
    current_frame->destroy();
    current_frame = get_next_frame();

    std::uint64_t sec = (std::uint64_t(tv_sec_hi) << 32) | tv_sec_lo;
    auto ready_ts = std::chrono::seconds(sec) + std::chrono::nanoseconds(tv_nsec);
    current_frame->frame_timestamp = std::chrono::steady_clock::time_point {
      std::chrono::duration_cast<std::chrono::steady_clock::duration>(ready_ts)
    };

    if (shm.active) {
      // wlr_t::snapshot() checks these against the configured resolution
      current_frame->sd.width = shm_info.width;
      current_frame->sd.height = shm_info.height;

      // Copy out — the compositor writes the next frame into the same mapping
      const auto *src = shm.mapping;
      current_frame->shm_data.assign(src, src + static_cast<std::size_t>(shm_info.stride) * shm_info.height);
      current_frame->shm_stride = shm_info.stride;
      current_frame->shm_format = shm_info.format;
      current_frame->is_shm = true;
      current_frame->shm_y_invert = y_invert;

      cleanup_shm();
    } else {
      current_frame->is_shm = false;

      // Keep the GBM buffer alive but destroy the Wayland objects
      if (current_wl_buffer) {
        wl_buffer_destroy(current_wl_buffer);
        current_wl_buffer = nullptr;
      }

      cleanup_gbm();
    }

    zwlr_screencopy_frame_v1_destroy(frame);
    pending_copy = nullptr;
    status = READY;
  }

  // Failed callback
  void dmabuf_t::failed(zwlr_screencopy_frame_v1 *frame) {
    BOOST_LOG(error) << "[wayland] Frame capture failed"sv;

    const bool retry_shm = pending_copy == frame && current_wl_buffer && !shm.active && !gbm_failed && shm_info.supported && shm.interface;

    // Clean up resources
    cleanup_gbm();
    cleanup_shm();
    auto next_frame = get_next_frame();
    next_frame->destroy();

    zwlr_screencopy_frame_v1_destroy(frame);
    pending_copy = nullptr;
    if (retry_shm) {
      // A failed screencopy is terminal. Retry with a new request, immediately,
      // so an unchanged output does not leave the SHM fallback waiting for damage.
      gbm_failed = true;
      with_damage = false;
      BOOST_LOG(warning) << "[wayland] DMA-BUF copy failed, retrying capture with SHM"sv;
      listen(capture_context.manager, dmabuf_interface, supported_modifiers, shm.interface, capture_context.output, capture_context.blend_cursor, encoder_modifiers, prefer_linear_copy);
      return;
    }
    status = REINIT;
  }

  bool dmabuf_t::cancel() {
    if (!pending_copy) {
      return false;
    }

    zwlr_screencopy_frame_v1_destroy(pending_copy);
    pending_copy = nullptr;

    // Same as a failed copy: the buffer the compositor was to fill is not needed anymore
    cleanup_gbm();
    cleanup_shm();
    get_next_frame()->destroy();

    status = READY;
    return true;
  }

  // Only called if using zwlr_screencopy_frame_v1_copy_with_damage()
  void dmabuf_t::damage(
    zwlr_screencopy_frame_v1 *frame,
    std::uint32_t x,
    std::uint32_t y,
    std::uint32_t width,
    std::uint32_t height
  ) {
    // Capture and encoding consume the whole buffer, so no damage rectangles are tracked.
  };

  void frame_t::destroy() {
    for (auto x = 0; x < 4; ++x) {
      if (sd.fds[x] >= 0) {
        close(sd.fds[x]);

        sd.fds[x] = -1;
      }
    }
  }

  frame_t::frame_t() {
    // File descriptors aren't open
    sd.fds.fill(-1);
  };

  /**
   * @brief Refresh the monitor list reported by the display server.
   */
  std::vector<std::unique_ptr<monitor_t>> monitors(const char *display_name) {
    display_t display;

    if (display.init(display_name)) {
      return {};
    }

    interface_t interface;
    interface.listen(display.registry());

    display.roundtrip();

    if (!interface[interface_t::XDG_OUTPUT]) {
      BOOST_LOG(error) << "[wayland] Missing Wayland wire XDG_OUTPUT"sv;
      return {};
    }

    for (auto &monitor : interface.monitors) {
      monitor->listen(interface.output_manager);
    }

    display.roundtrip();

    return std::move(interface.monitors);
  }

  static bool validate() {
    display_t display;

    return display.init() == 0;
  }

  /**
   * @brief Initialize Wayland registry interfaces required for capture.
   */
  int init() {
    static bool validated = validate();

    return !validated;
  }

}  // namespace wl

#pragma GCC diagnostic pop
