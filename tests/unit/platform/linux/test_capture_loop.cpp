/**
 * @file tests/unit/platform/linux/test_capture_loop.cpp
 * @brief Regression tests for the KMS and X11 capture loop.
 */
#if defined(__linux__) || defined(__FreeBSD__)
  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <array>
  #include <atomic>
  #include <chrono>
  #include <memory>

  // local includes
  #include "src/platform/linux/capture_loop.h"

using namespace std::chrono_literals;
using platf::capture_e;

TEST(PacedCaptureLoop, DeliversTimeoutAndFrameAndSamplesCursorForEachSnapshot) {
  std::atomic<bool> cursor {false};
  logging::time_delta_periodic_logger logger {debug, "Capture loop test"};
  const auto frame = std::make_shared<platf::img_t>();
  int snapshots = 0;
  int pushes = 0;

  const auto status = platf::run_paced_capture_loop(
    [&](std::shared_ptr<platf::img_t> &&image, bool frame_captured) {
      ++pushes;
      if (pushes == 1) {
        EXPECT_FALSE(frame_captured);
        EXPECT_FALSE(image);
        cursor.store(true);
        return true;
      }
      EXPECT_TRUE(frame_captured);
      EXPECT_EQ(image, frame);
      return false;
    },
    cursor,
    0ns,
    logger,
    [&](std::shared_ptr<platf::img_t> &image, bool cursor_visible) {
      ++snapshots;
      if (snapshots == 1) {
        EXPECT_FALSE(cursor_visible);
        return capture_e::timeout;
      }
      if (snapshots > 2) {
        ADD_FAILURE() << "Capture should stop after the receiver refuses a frame";
        return capture_e::interrupted;
      }
      EXPECT_TRUE(cursor_visible);
      image = frame;
      return capture_e::ok;
    }
  );

  EXPECT_EQ(status, capture_e::ok);
  EXPECT_EQ(snapshots, 2);
  EXPECT_EQ(pushes, 2);
}

TEST(PacedCaptureLoop, StopsOnRejectedTimeout) {
  std::atomic<bool> cursor {true};
  logging::time_delta_periodic_logger logger {debug, "Capture loop test"};
  int pushes = 0;
  int snapshots = 0;
  const auto status = platf::run_paced_capture_loop(
    [&](std::shared_ptr<platf::img_t> &&, bool frame_captured) {
      ++pushes;
      EXPECT_FALSE(frame_captured);
      return false;
    },
    cursor,
    0ns,
    logger,
    [&](std::shared_ptr<platf::img_t> &, bool) {
      return ++snapshots == 1 ? capture_e::timeout : capture_e::interrupted;
    }
  );
  EXPECT_EQ(status, capture_e::ok);
  EXPECT_EQ(pushes, 1);
  EXPECT_EQ(snapshots, 1);
}

TEST(PacedCaptureLoop, ReturnsTerminalStatusesWithoutPushing) {
  std::atomic<bool> cursor {true};
  logging::time_delta_periodic_logger logger {debug, "Capture loop test"};
  for (auto terminal_status : std::array {capture_e::reinit, capture_e::capture_error, capture_e::interrupted, static_cast<capture_e>(-1)}) {
    const auto status = platf::run_paced_capture_loop(
      [](std::shared_ptr<platf::img_t> &&, bool) {
        ADD_FAILURE() << "Terminal snapshot status should not push an image";
        return false;
      },
      cursor,
      0ns,
      logger,
      [terminal_status](std::shared_ptr<platf::img_t> &, bool) {
        return terminal_status;
      }
    );
    EXPECT_EQ(status, terminal_status);
  }
}

TEST(PacedCaptureLoop, PacesEachSnapshotWithGivenPacer) {
  std::atomic<bool> cursor {true};
  int paces = 0;
  int snapshots = 0;
  std::chrono::steady_clock::time_point first_frame;
  const auto status = platf::run_paced_capture_loop(
    [](std::shared_ptr<platf::img_t> &&, bool) {
      return true;
    },
    cursor,
    [&](std::chrono::steady_clock::time_point &next_frame) {
      if (++paces == 1) {
        first_frame = next_frame;
      }
      EXPECT_EQ(next_frame, first_frame + 1ms * (paces - 1));
      next_frame += 1ms;
    },
    [&](std::shared_ptr<platf::img_t> &, bool) {
      EXPECT_EQ(paces, snapshots + 1);
      return ++snapshots == 3 ? capture_e::interrupted : capture_e::timeout;
    }
  );
  EXPECT_EQ(status, capture_e::interrupted);
  EXPECT_EQ(paces, 3);
  EXPECT_EQ(snapshots, 3);
}
#endif
