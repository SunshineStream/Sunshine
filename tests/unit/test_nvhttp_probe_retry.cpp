/**
 * @file tests/unit/test_nvhttp_probe_retry.cpp
 * @brief Test the encoder probe retry before a stream starts.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <chrono>
#include <functional>
#include <vector>

// local includes
#include <src/nvhttp.h>

namespace {
  using namespace std::chrono_literals;

  /**
   * @brief A fake clock that only the fake sleep moves forward, recording each pause.
   */
  struct fake_time_t {
    std::chrono::steady_clock::time_point now_point {};  ///< Current fake time.
    std::vector<std::chrono::milliseconds> sleeps;  ///< Pauses taken, in order.
    bool cancelled = false;  ///< Whether Sunshine is shutting down.
    bool cancel_during_sleep = false;  ///< Shut down in the middle of the next pause.

    /**
     * @brief The fake clock, pause and stop signal, as nvhttp::probe_until_ready() takes them.
     *
     * @return Functions that read and move this fake time.
     */
    nvhttp::probe_wait_t wait() {
      return {
        .now = [this] {
          return now_point;
        },
        .sleep = [this](std::chrono::milliseconds duration) {
          sleeps.push_back(duration);
          if (cancel_during_sleep) {
            cancelled = true;
            duration /= 2;
          }
          now_point += duration;
        },
        .cancelled = [this] {
          return cancelled;
        },
      };
    }

    /**
     * @brief Time the pauses took in all.
     *
     * @return Sum of the pauses asked for.
     */
    std::chrono::milliseconds slept() const {
      std::chrono::milliseconds total {};
      for (const auto &pause : sleeps) {
        total += pause;
      }
      return total;
    }

    /**
     * @brief Run nvhttp::probe_until_ready() with this clock, 10 seconds of wait and 500 ms between attempts.
     *
     * @param probe Returns `0` once it succeeds.
     * @return The result of nvhttp::probe_until_ready().
     */
    int run(const std::function<int()> &probe) {
      return nvhttp::probe_until_ready(probe, now_point + 10s, 500ms, wait());
    }
  };
}  // namespace

// An encoder that works at once: no pause before the stream.
TEST(ProbeUntilReady, FirstSuccessDoesNotWait) {
  fake_time_t time;
  int calls = 0;
  const auto works = [&calls] {
    ++calls;
    return 0;
  };
  EXPECT_EQ(time.run(works), 0);
  EXPECT_EQ(calls, 1);
  EXPECT_TRUE(time.sleeps.empty());
}

// The display lights up after a few attempts (woken by the request): the stream starts instead of a refusal.
TEST(ProbeUntilReady, SucceedsOnceADisplayLightsUp) {
  fake_time_t time;
  int calls = 0;
  const auto lights_up_on_the_fourth = [&calls] {
    return ++calls <= 3 ? -1 : 0;
  };
  EXPECT_EQ(time.run(lights_up_on_the_fourth), 0);
  EXPECT_EQ(calls, 4);
  EXPECT_EQ(time.sleeps, (std::vector<std::chrono::milliseconds>(3, 500ms)));
}

// No display ever: the refusal comes once the wait is over, after an attempt every interval.
TEST(ProbeUntilReady, GivesUpAfterTheWait) {
  fake_time_t time;
  int calls = 0;
  const auto never_works = [&calls] {
    ++calls;
    return -1;
  };
  EXPECT_EQ(time.run(never_works), -1);
  EXPECT_EQ(calls, 21);
  EXPECT_EQ(time.sleeps.size(), 20u);
}

// A probe that takes long (here 9.9 s, and they do take seconds): the last pause is cut to the time left, so the
// last attempt starts at the end of the wait, not half a second after it.
TEST(ProbeUntilReady, LastPauseIsCutToTheTimeLeft) {
  fake_time_t time;
  const auto start = time.now_point;
  std::vector<std::chrono::milliseconds> started;
  const auto slow_and_never_works = [&time, &started, start] {
    started.push_back(std::chrono::duration_cast<std::chrono::milliseconds>(time.now_point - start));
    time.now_point += 9900ms;
    return -1;
  };
  EXPECT_EQ(time.run(slow_and_never_works), -1);
  EXPECT_EQ(started, (std::vector<std::chrono::milliseconds> {0ms, 10s}));
  EXPECT_EQ(time.sleeps, (std::vector<std::chrono::milliseconds> {100ms}));
}

// The wait already over (the second run before a stream): one attempt, no pause.
TEST(ProbeUntilReady, TriesOnceWithNoTimeLeft) {
  fake_time_t time;
  int calls = 0;
  const auto never_works = [&calls] {
    ++calls;
    return -1;
  };
  EXPECT_EQ(nvhttp::probe_until_ready(never_works, time.now_point - 1s, 500ms, time.wait()), -1);
  EXPECT_EQ(calls, 1);
  EXPECT_TRUE(time.sleeps.empty());
}

// Sunshine shutting down during a pause: no further attempt, even one that would pass.
TEST(ProbeUntilReady, StopsWhenSunshineShutsDownDuringAPause) {
  fake_time_t time;
  time.cancel_during_sleep = true;
  int calls = 0;
  const auto works_on_the_second = [&calls] {
    return ++calls == 1 ? -1 : 0;
  };
  EXPECT_EQ(time.run(works_on_the_second), -1);
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(time.sleeps.size(), 1u);
}

// Sunshine shutting down while a probe runs: its success doesn't start a stream.
TEST(ProbeUntilReady, RefusesAProbeThatPassedDuringShutdown) {
  fake_time_t time;
  const auto works_while_shutting_down = [&time] {
    time.cancelled = true;
    return 0;
  };
  EXPECT_EQ(time.run(works_while_shutting_down), -1);
  EXPECT_TRUE(time.sleeps.empty());
}

// Sunshine already shutting down: no probe at all.
TEST(ProbeUntilReady, DoesNotProbeDuringShutdown) {
  fake_time_t time;
  time.cancelled = true;
  int calls = 0;
  const auto works = [&calls] {
    ++calls;
    return 0;
  };
  EXPECT_EQ(time.run(works), -1);
  EXPECT_EQ(calls, 0);
}

namespace {
  /**
   * @brief Simulate encoder probes and successive display checks.
   */
  struct probe_run_t {
    int calls = 0;  ///< Number of encoder probes.
    int checks = 0;  ///< Number of display checks.
    std::vector<bool> displays;  ///< What each display check answers.

    /**
     * @brief Run the display transition check with scripted probe results.
     *
     * @param first_result Result of the initial probe.
     * @param second_result Result if the probe runs again.
     * @return Result of the last probe performed.
     */
    int probe_again_with(int first_result, int second_result) {
      return nvhttp::probe_again_if_display_appeared(
        [this, first_result, second_result] {
          return ++calls == 1 ? first_result : second_result;
        },
        [this] {
          return displays[checks++];
        }
      );
    }
  };
}  // namespace

TEST(ProbeAgainIfDisplayAppeared, ProbesOnceWithADisplayFromTheStart) {
  probe_run_t run {.displays = {true}};

  EXPECT_EQ(run.probe_again_with(0, 1), 0);
  EXPECT_EQ(run.calls, 1);
}

TEST(ProbeAgainIfDisplayAppeared, ProbesOnceWithNoDisplayAtAll) {
  probe_run_t run {.displays = {false, false}};

  EXPECT_EQ(run.probe_again_with(1, 0), 1);
  EXPECT_EQ(run.calls, 1);
}

TEST(ProbeAgainIfDisplayAppeared, ProbesAgainWhenADisplayAppearedDuringAProbeThatPassed) {
  probe_run_t run {.displays = {false, true}};

  EXPECT_EQ(run.probe_again_with(0, 0), 0);
  EXPECT_EQ(run.calls, 2);
}

TEST(ProbeAgainIfDisplayAppeared, ReturnsTheResultOfTheSecondProbe) {
  probe_run_t run {.displays = {false, true}};

  EXPECT_EQ(run.probe_again_with(1, 0), 0);
  EXPECT_EQ(run.calls, 2);
}

// A display lights up 2 s into the wait and no encoder ever works: the run made because the display appeared
// gets what is left of the same 10 s, here nothing, so one more attempt and no more pauses.
TEST(ProbeForStream, BothRunsShareOneWait) {
  fake_time_t time;
  const auto start = time.now_point;
  int calls = 0;
  const auto never_works = [&calls] {
    ++calls;
    return -1;
  };
  const auto lit_after_two_seconds = [&time, start] {
    return time.now_point - start >= 2s;
  };
  EXPECT_EQ(nvhttp::probe_for_stream(never_works, lit_after_two_seconds, 10s, 500ms, time.wait()), -1);
  EXPECT_EQ(calls, 22);
  EXPECT_EQ(time.sleeps.size(), 20u);
  EXPECT_EQ(time.slept(), 10s);
  EXPECT_EQ(time.now_point - start, 10s);
}

// A display lights up 2 s into the wait and an encoder passes then: the second run passes at once too.
TEST(ProbeForStream, ProbesAgainAtOnceWhenADisplayAppeared) {
  fake_time_t time;
  const auto start = time.now_point;
  int calls = 0;
  const auto lit_after_two_seconds = [&time, start] {
    return time.now_point - start >= 2s;
  };
  const auto works_with_a_display = [&calls, &lit_after_two_seconds] {
    ++calls;
    return lit_after_two_seconds() ? 0 : -1;
  };
  EXPECT_EQ(nvhttp::probe_for_stream(works_with_a_display, lit_after_two_seconds, 10s, 500ms, time.wait()), 0);
  EXPECT_EQ(calls, 6);
  EXPECT_EQ(time.slept(), 2s);
}

// No display check answers "appeared" (any capture method but KMS): one run, as without the display check.
TEST(ProbeForStream, ProbesOnceWithADisplayFromTheStart) {
  fake_time_t time;
  int calls = 0;
  const auto works = [&calls] {
    ++calls;
    return 0;
  };
  const auto lit = [] {
    return true;
  };
  EXPECT_EQ(nvhttp::probe_for_stream(works, lit, 10s, 500ms, time.wait()), 0);
  EXPECT_EQ(calls, 1);
  EXPECT_TRUE(time.sleeps.empty());
}

// Sunshine shutting down during the wait, with a display lit meanwhile: the second run doesn't probe.
TEST(ProbeForStream, ShutdownStopsBothRuns) {
  fake_time_t time;
  time.cancel_during_sleep = true;
  int calls = 0;
  const auto never_works = [&calls] {
    ++calls;
    return -1;
  };
  int checks = 0;
  const auto lit_on_the_second_check = [&checks] {
    return ++checks > 1;
  };
  EXPECT_EQ(nvhttp::probe_for_stream(never_works, lit_on_the_second_check, 10s, 500ms, time.wait()), -1);
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(time.sleeps.size(), 1u);
}

// Sunshine shutting down while the last display lookup runs: the encoder that worked is not reported.
TEST(ProbeForStream, ShutdownDuringFinalDisplayCheckRejectsSuccess) {
  fake_time_t time;
  int checks = 0;
  const auto cached_encoder = [] {
    return 0;
  };
  const auto blank = [&time, &checks] {
    if (++checks == 2) {
      time.cancelled = true;
    }
    return false;
  };
  EXPECT_EQ(nvhttp::probe_for_stream(cached_encoder, blank, 10s, 500ms, time.wait()), -1);
  EXPECT_EQ(checks, 2);
}

// Sunshine already shutting down: no probe and no display lookup.
TEST(ProbeForStream, AlreadyShuttingDownLooksUpNothing) {
  fake_time_t time;
  time.cancelled = true;
  int calls = 0;
  const auto works = [&calls] {
    ++calls;
    return 0;
  };
  int checks = 0;
  const auto lit = [&checks] {
    ++checks;
    return true;
  };
  EXPECT_EQ(nvhttp::probe_for_stream(works, lit, 10s, 500ms, time.wait()), -1);
  EXPECT_EQ(calls, 0);
  EXPECT_EQ(checks, 0);
}
