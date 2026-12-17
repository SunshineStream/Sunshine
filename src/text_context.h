/**
 * @file src/text_context.h
 * @brief Correlate completed pointer gestures with Windows editable focus.
 * @details Uses the remote text context v1 wire format introduced in
 * https://github.com/AlkaidLab/foundation-sunshine/pull/1029.
 */
#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <vector>

namespace text_context {
  using clock_t = std::chrono::steady_clock;  ///< Monotonic gesture clock.
  using session_id = std::uint64_t;  ///< Negotiated connection identifier.
  using element_id = std::vector<int>;  ///< Opaque UIA runtime ID, local to this desktop.
  using packet_t = std::array<std::uint8_t, 76>;  ///< Foundation text context v1 payload, little endian.
  constexpr std::uint32_t host_flag = 0x200;  ///< x-ss-general.featureFlags.
  constexpr std::uint32_t client_flag = 0x10;  ///< x-ml-general.featureFlags.
  constexpr std::uint16_t message_type = 0x550c;  ///< Reliable host-to-client control message.
  constexpr std::uint64_t mouse_pointer = 1ULL << 32;  ///< Distinct from every 32-bit touch ID.

  /** @brief A pointer position in physical desktop pixels. */
  struct point_t {
    int x;  ///< Horizontal desktop coordinate.
    int y;  ///< Vertical desktop coordinate.
  };

  /** @brief Physical pixel bounds, with exclusive right and bottom edges. */
  struct rect_t {
    int left;  ///< Inclusive left edge.
    int top;  ///< Inclusive top edge.
    int right;  ///< Exclusive right edge.
    int bottom;  ///< Exclusive bottom edge.
    /** @brief Compare the physical edges.
     * @param other Rectangle to compare.
     * @return Whether all four edges match.
     */
    bool operator==(const rect_t &other) const = default;
    /** @brief Test a desktop point against these bounds.
     * @param x Horizontal coordinate in pixels.
     * @param y Vertical coordinate in pixels.
     * @return Whether the point lies inside the rectangle.
     */
    bool contains(int x, int y) const;
  };

  /** @brief Target captured during a press, accessed under the router lock. */
  struct target_t {
    element_id identity;  ///< Runtime ID of the hit editor or its editable ancestor.
    std::uintptr_t native_edit {};  ///< Exact Win32 Edit handle when the desktop exposes one.
  };

  /** @brief Geometry and non-content metadata of a confirmed focused editor. */
  struct editor_t {
    rect_t bounds;  ///< Physical screen rectangle.
    std::optional<rect_t> caret;  ///< Screen caret when supplied by the host.
    bool password;  ///< Whether the provider marks the field as a password.
    element_id identity;  ///< Runtime ID of the focused editor.
    std::uintptr_t native_handle {};  ///< Native window exposed by this UIA element, when available.
  };

  /** @brief Events accepted by the gesture correlator. */
  enum class action_e {
    down,  ///< Start a press.
    move,  ///< Update a held pointer.
    up,  ///< Complete a press.
    cancel,  ///< Cancel this pointer.
    cancel_touches  ///< Cancel all touch contacts.
  };

  /** @brief Stateful correlation shared by all subscribers to one desktop. Caller serializes access. */
  class router_t {
  public:
    /**
     * @brief Start tracking a newly negotiated transport connection.
     *
     * @param id Connection that negotiated text context.
     */
    void subscribe(session_id id);
    /**
     * @brief Drop all pending and published state belonging to this connection.
     *
     * @param id Connection that negotiated text context.
     */
    void unsubscribe(session_id id);
    /**
     * @brief Record one input transition. True requests a fresh UIA snapshot.
     *
     * @param id Connection that negotiated text context.
     * @param pointer_id Touch contact or mouse pointer identifier.
     * @param action Input transition.
     * @param position Physical desktop position of this input transition.
     * @param capture Physical desktop bounds of the captured display.
     * @param now Monotonic time of the event.
     * @param target Handle or runtime ID captured during this press. An unresolved target expires on release.
     * @return Whether the caller should request a focused editor snapshot.
     */
    bool pointer(session_id id, std::uint64_t pointer_id, action_e action, point_t position, rect_t capture, clock_t::time_point now, std::shared_ptr<const target_t> target = {});

    /**
     * @brief Fence each provider query against concurrent gestures and disconnects.
     *
     * @return Current observation generation.
     */
    std::uint64_t generation() const {
      return epoch;
    }

    /**
     * @brief Whether an observation can affect a recent gesture or published focus.
     *
     * @param now Monotonic time of the event.
     * @return True if the router has an active owner or a recent pending click.
     */
    bool interested(clock_t::time_point now) const;
    /**
     * @brief Route the current editor snapshot if it is still relevant to this generation.
     *
     * @param generation Generation sampled before querying the provider.
     * @param editor Current writable editor, or empty on blur.
     * @param now Monotonic time of the event.
     */
    void observe(std::uint64_t generation, std::optional<editor_t> editor, clock_t::time_point now);
    /**
     * @brief Move the queued v1 updates out without allocating on empty polls.
     *
     * @param id Connection that negotiated text context.
     * @return State transitions in publication order.
     */
    std::vector<packet_t> drain(session_id id);

    /**
     * @brief Whether the last subscribed connection has gone away.
     *
     * @return True if there are no subscribed connections.
     */
    bool empty() const {
      return sessions.empty();
    }

  private:
    struct gesture_t {
      std::uint64_t pointer;
      int x;
      int y;
      rect_t capture;
      clock_t::time_point time;
      std::shared_ptr<const target_t> target;
      bool cancelled {};  ///< Motion, display changes or a second touch disqualified this press.
    };

    struct session_t {
      std::map<std::uint64_t, gesture_t> pressed;
      std::optional<gesture_t> pending;
      std::vector<packet_t> outgoing;
      std::uint32_t revision {};
      std::uint64_t activation {};
    };

    static void begin_press(session_t &session, gesture_t gesture);
    void release_owner();
    static void publish(session_t &session, const gesture_t &gesture, const editor_t *editor);
    std::map<session_id, session_t> sessions;
    std::optional<session_id> owner;
    std::optional<gesture_t> active_gesture;
    std::optional<rect_t> active_bounds;
    element_id active_identity;
    std::uint64_t epoch {};
  };
}  // namespace text_context
