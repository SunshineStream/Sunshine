/**
 * @file tests/unit/platform/windows/test_silence_pacer.cpp
 * @brief Test src/platform/windows/silence_pacer.h.
 */

// test includes
#include "../../../tests_common.h"

#ifdef _WIN32
  // standard includes
  #include <chrono>

  // local includes
  #include "src/platform/windows/silence_pacer.h"

using namespace std::chrono_literals;

namespace {
  constexpr platf::audio::silence_pacer_t::clock::time_point start_time {1h};

  platf::audio::silence_pacer_t make_pacer() {
    platf::audio::silence_pacer_t pacer;
    pacer.start(5ms, 30ms, start_time);
    return pacer;
  }

  int take_due_frames(platf::audio::silence_pacer_t &pacer, platf::audio::silence_pacer_t::clock::time_point now) {
    int frames = 0;
    while (pacer.take_due_frame(now)) {
      ++frames;
    }
    return frames;
  }
}  // namespace

TEST(SilencePacerTest, WaitsForTheGracePeriod) {
  auto pacer = make_pacer();

  EXPECT_FALSE(pacer.take_due_frame(start_time + 29ms));
  EXPECT_TRUE(pacer.take_due_frame(start_time + 30ms));
  EXPECT_FALSE(pacer.take_due_frame(start_time + 30ms));
}

TEST(SilencePacerTest, LatePacketsDoNotTriggerSilence) {
  auto pacer = make_pacer();

  for (auto now = start_time; now < start_time + 1s; now += 25ms) {
    EXPECT_FALSE(pacer.take_due_frame(now));
    pacer.audio_captured(now);
  }
}

TEST(SilencePacerTest, OvershootingWaitsKeepRealTime) {
  auto pacer = make_pacer();

  int frames = 0;
  for (auto now = start_time + 30ms; now < start_time + 1030ms; now += 16ms) {
    frames += take_due_frames(pacer, now);
  }

  // One second holds 200 frames of 5 ms. The last wait can leave a few of them pending.
  EXPECT_GE(frames, 196);
  EXPECT_LE(frames, 200);
}

TEST(SilencePacerTest, AudioRestartsTheGracePeriod) {
  auto pacer = make_pacer();
  ASSERT_TRUE(pacer.take_due_frame(start_time + 30ms));

  pacer.audio_captured(start_time + 32ms);

  EXPECT_FALSE(pacer.take_due_frame(start_time + 61ms));
  EXPECT_TRUE(pacer.take_due_frame(start_time + 62ms));
}

TEST(SilencePacerTest, LongStallsAreNotReplayed) {
  auto pacer = make_pacer();

  EXPECT_EQ(take_due_frames(pacer, start_time + 1h), 1);
}

TEST(SilencePacerTest, ReportsTheTimeUntilSilenceIsDue) {
  const auto pacer = make_pacer();

  EXPECT_EQ(pacer.time_until_due(start_time), 30ms);
  EXPECT_EQ(pacer.time_until_due(start_time + 29500us), 1ms);
  EXPECT_EQ(pacer.time_until_due(start_time + 30ms), 0ms);
  EXPECT_EQ(pacer.time_until_due(start_time + 1h), 0ms);
}
#endif
