/**
 * @file src/xr_telemetry.cpp
 * @brief Host-side receiver for XR client telemetry.
 */

// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <bit>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

// lib includes
#include <boost/asio.hpp>
#include <nlohmann/json.hpp>

// local includes
#include "logging.h"
#include "xr_input.h"
#include "xr_wire.h"
#include "xr_telemetry.h"

using namespace std::literals;

namespace xr_telemetry {
  namespace {
    constexpr std::uint32_t k_magic = 0x41585231;  ///< AXR1 header magic.
    constexpr std::uint8_t k_version = 1;  ///< Supported protocol version.
    constexpr std::size_t k_header_size = 10;  ///< Magic (4), version (1), type (1), sequence (4).
    constexpr std::size_t k_receive_buffer_size = 4096;  ///< Largest datagram accepted by the receiver.
    constexpr std::size_t k_max_pending_depth_frames = 64;  ///< Bound on incomplete depth frames kept per receiver.
    constexpr std::uint64_t k_pending_depth_ttl_ns = 5'000'000'000ULL;  ///< Incomplete depth frame expiry.

    constexpr std::uint8_t k_gyro = 1;  ///< Raw gyroscope sample.
    constexpr std::uint8_t k_accel = 2;  ///< Raw accelerometer sample.
    constexpr std::uint8_t k_rotation = 3;  ///< Fused rotation-vector sample.
    constexpr std::uint8_t k_clock_ping = 4;  ///< Client clock ping.
    constexpr std::uint8_t k_clock_pong = 5;  ///< Host clock pong.
    constexpr std::uint8_t k_stats = 6;  ///< Client counters and clock offset.
    constexpr std::uint8_t k_head_pose = 7;  ///< 6DoF head pose.
    constexpr std::uint8_t k_display = 8;  ///< Display metrics.
    constexpr std::uint8_t k_hand = 9;  ///< Hand joints.
    constexpr std::uint8_t k_depth_chunk = 10;  ///< Chunked depth frame.
    constexpr std::uint8_t k_input = 11;  ///< Timestamped input event.

    constexpr std::array<const char *, 12> k_packet_names {
      "",
      "gyro",
      "accel",
      "rotation",
      "clock_ping",
      "clock_pong",
      "stats",
      "head_pose",
      "display",
      "hand",
      "depth_chunk",
      "input",
    };

    constexpr std::array<const char *, 4> k_depth_view_names {"mono", "left", "right", "camera2"};

    using udp = boost::asio::ip::udp;

    /**
     * @brief Read a big-endian 16-bit unsigned integer.
     *
     * @param p Pointer to two bytes.
     * @return Host-order value.
     */
    std::uint16_t read_u16_be(const std::uint8_t *p) {
      return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8) | p[1]);
    }

    /**
     * @brief Write a big-endian 32-bit unsigned integer.
     *
     * @param p Destination buffer.
     * @param value Value to write.
     */
    void write_u32_be(std::uint8_t *p, std::uint32_t value) {
      p[0] = static_cast<std::uint8_t>(value >> 24);
      p[1] = static_cast<std::uint8_t>(value >> 16);
      p[2] = static_cast<std::uint8_t>(value >> 8);
      p[3] = static_cast<std::uint8_t>(value);
    }

    /**
     * @brief Write a big-endian 64-bit unsigned integer.
     *
     * @param p Destination buffer.
     * @param value Value to write.
     */
    void write_u64_be(std::uint8_t *p, std::uint64_t value) {
      for (int i = 0; i < 8; ++i) {
        p[i] = static_cast<std::uint8_t>(value >> (56 - i * 8));
      }
    }

    /**
     * @brief Read the host's monotonic clock in nanoseconds.
     *
     * @return Nanoseconds since an unspecified epoch; only differences are meaningful.
     */
    std::uint64_t monotonic_ns() {
      return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch()
        )
          .count()
      );
    }

    /**
     * @brief Latest three-component IMU sample.
     */
    struct vector_sample_t {
      std::uint64_t time_ns = 0;  ///< Device monotonic timestamp in nanoseconds.
      float x = 0.0F;  ///< First axis.
      float y = 0.0F;  ///< Second axis.
      float z = 0.0F;  ///< Third axis.
    };

    /**
     * @brief Latest fused rotation-vector sample.
     */
    struct rotation_sample_t {
      std::uint64_t time_ns = 0;  ///< Device monotonic timestamp in nanoseconds.
      float x = 0.0F;  ///< Quaternion x.
      float y = 0.0F;  ///< Quaternion y.
      float z = 0.0F;  ///< Quaternion z.
      float w = 0.0F;  ///< Quaternion w.
    };

    /**
     * @brief Latest 6DoF head pose from the XR runtime.
     */
    struct head_pose_sample_t {
      std::uint64_t time_ns = 0;  ///< Device monotonic timestamp in nanoseconds.
      float px = 0.0F;  ///< Translation x in metres.
      float py = 0.0F;  ///< Translation y in metres.
      float pz = 0.0F;  ///< Translation z in metres.
      float qx = 0.0F;  ///< Rotation quaternion x.
      float qy = 0.0F;  ///< Rotation quaternion y.
      float qz = 0.0F;  ///< Rotation quaternion z.
      float qw = 0.0F;  ///< Rotation quaternion w.
    };

    /**
     * @brief Latest display metrics reported by the client.
     */
    struct display_sample_t {
      float refresh_hz = 0.0F;  ///< Display refresh rate.
      std::uint32_t width = 0;  ///< Physical width in pixels.
      std::uint32_t height = 0;  ///< Physical height in pixels.
      std::uint32_t density_dpi = 0;  ///< Display density in DPI.
    };

    /**
     * @brief One hand joint pose.
     */
    struct hand_joint_t {
      std::uint8_t joint = 0;  ///< Joint type ordinal.
      float px = 0.0F;  ///< Translation x.
      float py = 0.0F;  ///< Translation y.
      float pz = 0.0F;  ///< Translation z.
      float qx = 0.0F;  ///< Rotation quaternion x.
      float qy = 0.0F;  ///< Rotation quaternion y.
      float qz = 0.0F;  ///< Rotation quaternion z.
      float qw = 0.0F;  ///< Rotation quaternion w.
    };

    /**
     * @brief Latest snapshot of one hand.
     */
    struct hand_state_t {
      bool valid = false;  ///< Whether at least one packet for this hand was received.
      std::uint64_t time_ns = 0;  ///< Device monotonic timestamp in nanoseconds.
      std::vector<hand_joint_t> joints;  ///< Joint poses in the packet's order.
    };

    /**
     * @brief Latest client stats packet.
     */
    struct client_stats_t {
      std::uint64_t sent = 0;  ///< Packets the client's sender thread has sent.
      std::uint64_t dropped = 0;  ///< Packets the client has dropped.
      std::int64_t clock_offset_ns = 0;  ///< Client-computed host clock offset.
      std::uint64_t rtt_ns = 0;  ///< Client-computed clock RTT.
    };

    /**
     * @brief Per-view depth frame counters and latest chunk metadata.
     */
    struct depth_view_state_t {
      std::uint64_t chunks = 0;  ///< Chunk datagrams received for this view.
      std::uint64_t frames_started = 0;  ///< Distinct frame ids first seen for this view.
      std::uint64_t frames_complete = 0;  ///< Frames whose every chunk index was seen.
      std::uint16_t last_width = 0;  ///< Width from the latest chunk's metadata.
      std::uint16_t last_height = 0;  ///< Height from the latest chunk's metadata.
      std::uint8_t last_flags = 0;  ///< Flags byte from the latest chunk.
      std::uint32_t last_frame_id = 0;  ///< Frame id from the latest chunk.
      std::uint64_t last_time_ns = 0;  ///< Device timestamp from the latest chunk.
    };

    /**
     * @brief Seen chunks of an incomplete depth frame.
     */
    struct pending_depth_frame_t {
      std::uint16_t chunk_count = 0;  ///< Total chunks the sender declared.
      std::size_t seen_count = 0;  ///< Number of distinct chunk indexes seen so far.
      std::vector<bool> seen;  ///< Chunk indexes already received.
      std::uint64_t last_host_time_ns = 0;  ///< Host monotonic time of the latest chunk.
    };

    /**
     * @brief Mutable telemetry state shared between the IO thread and API readers.
     */
    struct telemetry_state_t {
      std::array<std::uint64_t, 12> packet_counts {};  ///< Valid datagrams per AXR1 type.
      std::uint64_t malformed_packets = 0;  ///< Datagrams rejected by validation.
      std::uint64_t bytes_received = 0;  ///< Bytes in valid datagrams.
      std::uint64_t clock_pings = 0;  ///< Valid clock pings received.
      std::uint64_t clock_pongs_sent = 0;  ///< Pongs successfully sent to pingers.
      std::optional<vector_sample_t> gyro;  ///< Latest gyroscope sample.
      std::optional<vector_sample_t> accel;  ///< Latest accelerometer sample.
      std::optional<rotation_sample_t> rotation;  ///< Latest rotation-vector sample.
      std::optional<head_pose_sample_t> head_pose;  ///< Latest head pose.
      std::optional<display_sample_t> display;  ///< Latest display metrics.
      std::array<hand_state_t, 2> hands;  ///< Latest left (0) and right (1) hand snapshots.
      std::optional<client_stats_t> stats;  ///< Latest client stats packet.
      std::array<depth_view_state_t, 4> depth_views;  ///< Counters for mono, left, right, camera2 depth.
      std::map<std::pair<std::uint8_t, std::uint32_t>, pending_depth_frame_t> pending_depth;  ///< Incomplete depth frames keyed by (view, frame_id).
      xr_input::state_t input;  ///< Latest decoded input events.
    };

    /**
     * @brief JSON array from three coordinates.
     *
     * @param x First coordinate.
     * @param y Second coordinate.
     * @param z Third coordinate.
     * @return Three-element JSON array.
     */
    nlohmann::json vec3_json(float x, float y, float z) {
      return nlohmann::json::array({x, y, z});
    }

    /**
     * @brief JSON array from four quaternion components.
     *
     * @param x Quaternion x.
     * @param y Quaternion y.
     * @param z Quaternion z.
     * @param w Quaternion w.
     * @return Four-element JSON array.
     */
    nlohmann::json quat_json(float x, float y, float z, float w) {
      return nlohmann::json::array({x, y, z, w});
    }

    /**
     * @brief Serialize all telemetry state and receiver state to JSON.
     *
     * @param state Telemetry snapshot.
     * @param listening Whether the socket is currently running.
     * @param port Bound UDP port, or 0 when not bound.
     * @return Status object exposed by the HTTP API.
     */
    nlohmann::json state_json(const telemetry_state_t &state, bool listening, std::uint16_t port) {
      nlohmann::json packets = nlohmann::json::object();
      for (std::size_t type = 1; type < k_packet_names.size(); ++type) {
        packets[k_packet_names[type]] = state.packet_counts[type];
      }

      nlohmann::json result {
        {"listening", listening},
        {"port", port},
        {"packets", std::move(packets)},
        {"malformed_packets", state.malformed_packets},
        {"bytes_received", state.bytes_received},
        {"clock", {{"pings", state.clock_pings}, {"pongs_sent", state.clock_pongs_sent}}},
        {"gyro", nullptr},
        {"accel", nullptr},
        {"rotation", nullptr},
        {"head_pose", nullptr},
        {"display", nullptr},
        {"hands", nlohmann::json::array()},
        {"depth", nlohmann::json::array()},
        {"client_stats", nullptr},
        {"input", xr_input::to_json(state.input)},
      };

      if (state.gyro) {
        result["gyro"] = {{"time_ns", state.gyro->time_ns}, {"value", vec3_json(state.gyro->x, state.gyro->y, state.gyro->z)}};
      }
      if (state.accel) {
        result["accel"] = {{"time_ns", state.accel->time_ns}, {"value", vec3_json(state.accel->x, state.accel->y, state.accel->z)}};
      }
      if (state.rotation) {
        result["rotation"] = {{"time_ns", state.rotation->time_ns}, {"value", quat_json(state.rotation->x, state.rotation->y, state.rotation->z, state.rotation->w)}};
      }
      if (state.head_pose) {
        result["head_pose"] = {
          {"time_ns", state.head_pose->time_ns},
          {"position", vec3_json(state.head_pose->px, state.head_pose->py, state.head_pose->pz)},
          {"rotation", quat_json(state.head_pose->qx, state.head_pose->qy, state.head_pose->qz, state.head_pose->qw)},
        };
      }
      if (state.display) {
        result["display"] = {
          {"refresh_hz", state.display->refresh_hz},
          {"width", state.display->width},
          {"height", state.display->height},
          {"density_dpi", state.display->density_dpi},
        };
      }
      if (state.stats) {
        result["client_stats"] = {
          {"sent", state.stats->sent},
          {"dropped", state.stats->dropped},
          {"clock_offset_ns", state.stats->clock_offset_ns},
          {"rtt_ns", state.stats->rtt_ns},
        };
      }

      const std::array<const char *, 2> hand_names {"left", "right"};
      for (std::size_t i = 0; i < state.hands.size(); ++i) {
        const auto &hand = state.hands[i];
        nlohmann::json joints = nlohmann::json::array();
        for (const auto &joint : hand.joints) {
          joints.push_back({
            {"joint", joint.joint},
            {"position", vec3_json(joint.px, joint.py, joint.pz)},
            {"rotation", quat_json(joint.qx, joint.qy, joint.qz, joint.qw)},
          });
        }
        result["hands"].push_back({
          {"hand", hand_names[i]},
          {"active", hand.valid},
          {"time_ns", hand.time_ns},
          {"joint_count", hand.joints.size()},
          {"joints", std::move(joints)},
        });
      }

      for (std::size_t i = 0; i < state.depth_views.size(); ++i) {
        const auto &view = state.depth_views[i];
        result["depth"].push_back({
          {"view", k_depth_view_names[i]},
          {"chunks", view.chunks},
          {"frames_started", view.frames_started},
          {"frames_complete", view.frames_complete},
          {"last_frame_id", view.last_frame_id},
          {"last_width", view.last_width},
          {"last_height", view.last_height},
          {"last_flags", view.last_flags},
          {"last_time_ns", view.last_time_ns},
        });
      }

      return result;
    }
  }  // namespace

  /**
   * @brief Hidden receiver implementation and its IO state.
   */
  struct receiver::impl {
    boost::asio::io_context io_context;  ///< Async IO service for the receive loop.
    std::unique_ptr<udp::socket> socket;  ///< Bound UDP socket, or null when stopped.
    std::array<std::uint8_t, k_receive_buffer_size> receive_buffer {};  ///< Datagram staging buffer.
    udp::endpoint sender;  ///< Source endpoint of the datagram being handled.
    std::jthread worker;  ///< Thread running io_context.
    std::atomic<bool> running {false};  ///< True while the receive loop runs.
    std::atomic<bool> ever_started {false};  ///< True after a successful bind.
    std::atomic<std::uint16_t> bound_port {0};  ///< Bound UDP port.
    std::mutex mutex;  ///< Guards telemetry_state (all accessors are non-const).
    telemetry_state_t state;  ///< Latest parsed telemetry and counters.

    /**
     * @brief Increment the malformed datagram counter.
     */
    void note_malformed() {
      std::lock_guard lock(mutex);
      ++state.malformed_packets;
    }

    /**
     * @brief Apply a HEAD_POSE payload (36 bytes) to the state.
     *
     * @param p Pointer to the 36 payload bytes.
     * @param size Payload size in bytes (must be >= 36).
     * @return True when the payload was valid and applied.
     */
    bool apply_head_pose(const std::uint8_t *p, std::size_t size) {
      if (size < 36) {
        return false;
      }
      state.head_pose = head_pose_sample_t {
        .time_ns = xr_wire::read_u64_be(p),
        .px = xr_wire::read_f32_be(p + 8),
        .py = xr_wire::read_f32_be(p + 12),
        .pz = xr_wire::read_f32_be(p + 16),
        .qx = xr_wire::read_f32_be(p + 20),
        .qy = xr_wire::read_f32_be(p + 24),
        .qz = xr_wire::read_f32_be(p + 28),
        .qw = xr_wire::read_f32_be(p + 32),
      };
      return true;
    }

    /**
     * @brief Apply a HAND payload (12-byte header + 29 B/joint) to the state.
     *
     * @param p Pointer to the payload bytes.
     * @param size Payload size in bytes (must be >= 12 + 29 * joint_count).
     * @return True when the payload was valid and applied.
     */
    bool apply_hand(const std::uint8_t *p, std::size_t size) {
      if (size < 12) {
        return false;
      }
      const std::uint8_t hand_index = p[8];
      const std::uint8_t joint_count = p[9];
      if (hand_index > 1 || joint_count > 26) {
        return false;
      }
      if (const std::size_t joints_bytes = static_cast<std::size_t>(joint_count) * 29; size - 12 < joints_bytes) {
        return false;
      }
      hand_state_t hand;
      hand.valid = true;
      hand.time_ns = xr_wire::read_u64_be(p);
      hand.joints.reserve(joint_count);
      std::size_t offset = 12;
      for (std::uint8_t i = 0; i < joint_count; ++i, offset += 29) {
        hand.joints.push_back(hand_joint_t {
          .joint = p[offset],
          .px = xr_wire::read_f32_be(p + offset + 1),
          .py = xr_wire::read_f32_be(p + offset + 5),
          .pz = xr_wire::read_f32_be(p + offset + 9),
          .qx = xr_wire::read_f32_be(p + offset + 13),
          .qy = xr_wire::read_f32_be(p + offset + 17),
          .qz = xr_wire::read_f32_be(p + offset + 21),
          .qw = xr_wire::read_f32_be(p + offset + 25),
        });
      }
      state.hands[hand_index] = std::move(hand);
      return true;
    }

    /**
     * @brief Apply a DEPTH chunk: 22-byte meta is parsed by the caller
     * (frame_id, chunk_index/count, width/height, view, flags, time_ns);
     * this runs the pending-depth reassembly state machine, expiring stale
     * frames first and counting completion.
     */
    /**
     * @brief Parsed 22-byte DEPTH chunk meta header.
     */
    struct depth_chunk_meta_t {
      std::uint32_t frame_id = 0;  ///< Frame id the chunk belongs to.
      std::uint16_t chunk_index = 0;  ///< Zero-based chunk ordinal within the frame.
      std::uint16_t chunk_count = 0;  ///< Total chunks the frame is split into.
      std::uint16_t width = 0;  ///< Frame width in pixels.
      std::uint16_t height = 0;  ///< Frame height in pixels.
      std::uint8_t view = 0;  ///< View code (0 mono, 1 left, 2 right, 3 camera2 DEPTH16).
      std::uint8_t flags = 0;  ///< Wire flags (bit0 depth+confidence layout, bit1 confidence present, bit2 zlib).
      std::uint64_t time_ns = 0;  ///< Device monotonic timestamp.
    };

    /**
     * @brief Parse the 22-byte DEPTH chunk meta header.
     *
     * @param p Pointer to the 22 meta bytes (before the payload).
     * @param time_ns Device monotonic timestamp from the datagram header.
     * @return Parsed meta structure.
     */
    depth_chunk_meta_t parse_depth_chunk_meta(const std::uint8_t *p, std::uint64_t time_ns) {
      return depth_chunk_meta_t {
        .frame_id = xr_wire::read_u32_be(p),
        .chunk_index = read_u16_be(p + 4),
        .chunk_count = read_u16_be(p + 6),
        .width = read_u16_be(p + 8),
        .height = read_u16_be(p + 10),
        .view = p[12],
        .flags = p[13],
        .time_ns = time_ns,
      };
    }

    /**
     * @brief Run the pending-depth reassembly state machine for one chunk.
     *
     * Expire stale frames, admit a new frame id (bounded), mark the chunk seen,
     * and count completion into the per-view stats.
     *
     * @param meta Parsed 22-byte DEPTH chunk meta header.
     * @param now Host monotonic time in nanoseconds.
     * @return True when the chunk was valid and applied.
     */
    bool apply_depth_chunk(const depth_chunk_meta_t &meta, std::uint64_t now) {
      if (meta.chunk_count == 0 || meta.chunk_index >= meta.chunk_count || meta.chunk_count > 4096 ||
          meta.width == 0 || meta.height == 0 || meta.view >= state.depth_views.size()) {
        return false;
      }

      // Expire incomplete frames before deciding whether a new id fits.
      std::erase_if(state.pending_depth, [now](const auto &entry) {
        return now - entry.second.last_host_time_ns > k_pending_depth_ttl_ns;
      });

      const auto key = std::make_pair(meta.view, meta.frame_id);
      auto pending_it = state.pending_depth.find(key);
      if (pending_it == state.pending_depth.end()) {
        if (state.pending_depth.size() >= k_max_pending_depth_frames) {
          return false;
        }
        pending_depth_frame_t pending;
        pending.chunk_count = meta.chunk_count;
        pending.seen.assign(meta.chunk_count, false);
        pending.last_host_time_ns = now;
        pending_it = state.pending_depth.try_emplace(key, std::move(pending)).first;
        ++state.depth_views[meta.view].frames_started;
      } else {
        if (pending_it->second.chunk_count != meta.chunk_count) {
          return false;
        }
        pending_it->second.last_host_time_ns = now;
      }

      auto &pending = pending_it->second;
      if (!pending.seen[meta.chunk_index]) {
        pending.seen[meta.chunk_index] = true;
        ++pending.seen_count;
      }

      auto &view_state = state.depth_views[meta.view];
      ++view_state.chunks;
      view_state.last_width = meta.width;
      view_state.last_height = meta.height;
      view_state.last_flags = meta.flags;
      view_state.last_frame_id = meta.frame_id;
      view_state.last_time_ns = meta.time_ns;
      if (pending.seen_count == pending.chunk_count) {
        ++view_state.frames_complete;
        state.pending_depth.erase(pending_it);
      }
      return true;
    }


    /**
     * @brief Build the CLOCK_PONG reply for a CLOCK_PING datagram (8-byte payload).
     *
     * @param p Pointer to the 8 payload bytes.
     * @param size Payload size in bytes (must be >= 8).
     * @param sequence Packet sequence number echoed in the pong.
     * @param now Host monotonic time in nanoseconds.
     * @param pong Filled with the 34-byte CLOCK_PONG datagram.
     * @return True when the payload was valid and the pong filled.
     */
    bool apply_clock_ping(const std::uint8_t *p, std::size_t size, std::uint32_t sequence,
                          std::uint64_t now, std::optional<std::array<std::uint8_t, 34>> &pong) {
      if (size < 8) {
        return false;
      }
      const std::uint64_t t1 = xr_wire::read_u64_be(p);
      const std::uint64_t t2 = now;
      const std::uint64_t t3 = now;
      std::array<std::uint8_t, 34> reply {};
      write_u32_be(reply.data(), k_magic);
      reply[4] = k_version;
      reply[5] = k_clock_pong;
      write_u32_be(reply.data() + 6, sequence);
      write_u64_be(reply.data() + 10, t1);
      write_u64_be(reply.data() + 18, t2);
      write_u64_be(reply.data() + 26, t3);
      pong = reply;
      return true;
    }

    /**
     * @brief Apply a STATS payload (32 bytes) to the state.
     *
     * @param p Pointer to the 32 payload bytes.
     * @param size Payload size in bytes (must be >= 32).
     * @return True when the payload was valid and applied.
     */
    bool apply_stats(const std::uint8_t *p, std::size_t size) {
      if (size < 32) {
        return false;
      }
      state.stats = client_stats_t {
        .sent = xr_wire::read_u64_be(p),
        .dropped = xr_wire::read_u64_be(p + 8),
        .clock_offset_ns = xr_wire::read_i64_be(p + 16),
        .rtt_ns = xr_wire::read_u64_be(p + 24),
      };
      return true;
    }

    /**
     * @brief Validate and apply one packet's payload; must hold mutex when called by process.
     *
     * @param type AXR1 type byte, already in 1..10.
     * @param payload Payload bytes after the header.
     * @param sequence Packet sequence number.
     * @param now Host monotonic time in nanoseconds.
     * @param pong Filled with a CLOCK_PONG datagram when type is CLOCK_PING.
     * @return True when the payload was valid and applied.
     */
    bool apply_packet(std::uint8_t type, std::span<const std::uint8_t> payload, std::uint32_t sequence, std::uint64_t now, std::optional<std::array<std::uint8_t, 34>> &pong) {
      const auto *p = payload.data();
      const auto size = payload.size();

      switch (type) {
        case k_gyro:
        case k_accel:
          {
            if (size < 20) {
              return false;
            }
            const vector_sample_t sample {
              .time_ns = xr_wire::read_u64_be(p),
              .x = xr_wire::read_f32_be(p + 8),
              .y = xr_wire::read_f32_be(p + 12),
              .z = xr_wire::read_f32_be(p + 16),
            };
            if (type == k_gyro) {
              state.gyro = sample;
            } else {
              state.accel = sample;
            }
            return true;
          }

        case k_rotation:
          {
            if (size < 24) {
              return false;
            }
            state.rotation = rotation_sample_t {
              .time_ns = xr_wire::read_u64_be(p),
              .x = xr_wire::read_f32_be(p + 8),
              .y = xr_wire::read_f32_be(p + 12),
              .z = xr_wire::read_f32_be(p + 16),
              .w = xr_wire::read_f32_be(p + 20),
            };
            return true;
          }

        case k_clock_ping:
          return apply_clock_ping(p, size, sequence, now, pong);

        case k_clock_pong:
          return size >= 24;

        case k_stats:
          return apply_stats(p, size);

        case k_head_pose:
          {
            if (size < 36) {
              return false;
            }
            return apply_head_pose(p, size);
          }

        case k_display:
          {
            if (size < 16) {
              return false;
            }
            state.display = display_sample_t {
              .refresh_hz = xr_wire::read_f32_be(p),
              .width = xr_wire::read_u32_be(p + 4),
              .height = xr_wire::read_u32_be(p + 8),
              .density_dpi = xr_wire::read_u32_be(p + 12),
            };
            return true;
          }

        case k_hand:
          return apply_hand(p, size);

        case k_input:
          return xr_input::apply(state.input, payload);

        case k_depth_chunk:
          {
            if (size < 22) {
              return false;
            }
            return apply_depth_chunk(parse_depth_chunk_meta(p, xr_wire::read_u64_be(p + 14)), now);
          }


        default:
          return false;
      }
    }

    /**
     * @brief Process one received datagram and reply to clock pings.
     *
     * @param data Datagram bytes.
     * @param remote Source endpoint used for the clock-pong reply.
     */
    void process(std::span<const std::uint8_t> data, const udp::endpoint &remote) {
      if (data.size() < k_header_size) {
        note_malformed();
        return;
      }
      const std::uint8_t type = data[5];
      if (xr_wire::read_u32_be(data.data()) != k_magic || data[4] != k_version ||
          type < k_gyro || type > k_input) {
        note_malformed();
        return;
      }
      const std::uint32_t sequence = xr_wire::read_u32_be(data.data() + 6);
      const auto payload = data.subspan(k_header_size);
      const std::uint64_t now = monotonic_ns();
      std::optional<std::array<std::uint8_t, 34>> pong;

      {
        std::lock_guard lock(mutex);
        if (!apply_packet(type, payload, sequence, now, pong)) {
          ++state.malformed_packets;
          return;
        }
        ++state.packet_counts[type];
        state.bytes_received += data.size();
        if (type == k_clock_ping) {
          ++state.clock_pings;
        }
      }

      if (pong) {
        boost::system::error_code ec;
        socket->send_to(boost::asio::buffer(pong->data(), pong->size()), remote, 0, ec);
        if (ec) {
          BOOST_LOG(warning) << "XR telemetry: clock pong send failed: "sv << ec.message();
        } else {
          std::lock_guard lock(mutex);
          ++state.clock_pongs_sent;
        }
      }
    }

    /**
     * @brief Arm the next asynchronous receive.
     */
    void arm_receive() {
      socket->async_receive_from(boost::asio::buffer(receive_buffer.data(), receive_buffer.size()), sender, [this](const boost::system::error_code &ec, std::size_t bytes) {
        if (ec) {
          if (ec != boost::asio::error::operation_aborted) {
            BOOST_LOG(warning) << "XR telemetry: receive failed: "sv << ec.message();
          }
          return;
        }
        process(std::span<const std::uint8_t>(receive_buffer.data(), bytes), sender);
        if (running.load()) {
          arm_receive();
        }
      });
    }

    /**
     * @brief Bind the socket and start the IO thread.
     *
     * @param bind_address IPv4 address text, or empty for any IPv4 interface.
     * @param port UDP port, or 0 for an ephemeral port.
     * @return True when listening.
     */
    bool open(std::string_view bind_address, std::uint16_t port) {
      boost::system::error_code ec;
      auto address = boost::asio::ip::address_v4::any();
      if (!bind_address.empty()) {
        auto parsed = boost::asio::ip::make_address_v4(std::string(bind_address), ec);
        if (ec) {
          BOOST_LOG(warning) << "XR telemetry: bind_address is not an IPv4 address; binding all IPv4 interfaces"sv;
          ec.clear();
        } else {
          address = parsed;
        }
      }

      const udp::endpoint endpoint(address, port);
      auto sock = std::make_unique<udp::socket>(io_context);
      sock->open(endpoint.protocol(), ec);
      if (ec) {
        BOOST_LOG(warning) << "XR telemetry: could not open UDP socket: "sv << ec.message();
        return false;
      }
      sock->set_option(boost::asio::socket_base::reuse_address(true), ec);
      sock->bind(endpoint, ec);
      if (ec) {
        BOOST_LOG(warning) << "XR telemetry: could not bind UDP port "sv << port << ": "sv << ec.message();
        return false;
      }

      const udp::endpoint local = sock->local_endpoint(ec);
      if (ec) {
        BOOST_LOG(warning) << "XR telemetry: could not read bound UDP endpoint: "sv << ec.message();
        return false;
      }
      bound_port.store(local.port());
      socket = std::move(sock);
      running.store(true);
      ever_started.store(true);
      arm_receive();
      worker = std::jthread([this]() {
        io_context.run();
      });
      BOOST_LOG(info) << "XR telemetry receiver listening on UDP port "sv << bound_port.load();
      return true;
    }
  };

  receiver::receiver():
      impl_(std::make_unique<impl>()) {
  }

  receiver::~receiver() {
    try {
      stop();
    } catch (const std::exception &e) {
      // A destructor must not let exceptions escape (Sonar S1048): stop() joins
      // the receive thread and closes the socket; a failure here is swallowed
      // because there is no caller to handle it during teardown. Best-effort
      // stderr notes (teardown logging must not throw; fputs, not fprintf — S6494).
      std::fputs("xr_telemetry: receiver teardown suppressed: ", stderr);
      std::fputs(e.what(), stderr);
      std::fputs("\n", stderr);
    } catch (...) {
      std::fputs("xr_telemetry: receiver teardown suppressed: unknown error\n", stderr);
    }
  }

  bool receiver::start(std::string_view bind_address, std::uint16_t port) {
    if (impl_->running.load()) {
      return true;
    }
    if (impl_->ever_started.load()) {
      impl_ = std::make_unique<impl>();
    }
    return impl_->open(bind_address, port);
  }

  void receiver::stop() {
    if (!impl_ || !impl_->running.exchange(false)) {
      return;
    }
    impl_->io_context.stop();
    if (impl_->worker.joinable()) {
      impl_->worker.join();
    }
    impl_->socket.reset();
    BOOST_LOG(info) << "XR telemetry receiver stopped"sv;
  }

  bool receiver::is_running() const {
    return impl_ && impl_->running.load();
  }

  std::uint16_t receiver::port() const {
    return impl_ ? impl_->bound_port.load() : 0;
  }

  nlohmann::json receiver::status_json() const {
    if (!impl_) {
      telemetry_state_t empty;
      return state_json(empty, false, 0);
    }
    std::lock_guard lock(impl_->mutex);
    return state_json(impl_->state, impl_->running.load(), impl_->bound_port.load());
  }

  nlohmann::json receiver::input_json() const {
    if (!impl_) {
      return xr_input::to_json(xr_input::state_t {});
    }
    std::lock_guard lock(impl_->mutex);
    return xr_input::to_json(impl_->state.input);
  }

  namespace {
    /// Process-wide receiver started by Sunshine's main loop (owned by main).
    /// Function-local static behind a reference accessor: no namespace-scope
    /// mutable pointer (Sonar S5421), destruction order still well-defined.
    std::unique_ptr<receiver> &global_receiver() {
      static std::unique_ptr<receiver> instance;
      return instance;
    }

    /// Guards the process-wide receiver pointer (function-local static: no
    /// non-const namespace-scope mutable state).
    std::mutex &global_mutex() {
      static std::mutex m;
      return m;
    }
  }  // namespace

  bool start(std::string_view bind_address, std::uint16_t port) {
    std::lock_guard lock(global_mutex());
    if (global_receiver() && global_receiver()->is_running()) {
      return true;
    }
    auto candidate = std::make_unique<receiver>();
    if (!candidate->start(bind_address, port)) {
      return false;
    }
    global_receiver() = std::move(candidate);
    return true;
  }

  void stop() {
    std::unique_ptr<receiver> old;
    {
      std::lock_guard lock(global_mutex());
      old = std::move(global_receiver());
    }
    if (old) {
      old->stop();
    }
  }

  nlohmann::json status_json() {
    std::lock_guard lock(global_mutex());
    if (!global_receiver()) {
      receiver empty;
      return empty.status_json();
    }
    return global_receiver()->status_json();
  }

  nlohmann::json input_status_json() {
    std::lock_guard lock(global_mutex());
    if (!global_receiver()) {
      receiver empty;
      return empty.input_json();
    }
    return global_receiver()->input_json();
  }
}  // namespace xr_telemetry
