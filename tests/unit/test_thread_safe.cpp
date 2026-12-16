/**
 * @file tests/unit/test_thread_safe.cpp
 * @brief Tests for thread-safe utility types.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <thread>
#include <type_traits>
#include <utility>

// local includes
#include "src/thread_safe.h"

static_assert(!std::is_convertible_v<std::uint32_t, safe::queue_t<int>>);

/**
 * @brief Const event inspection observes state transitions without consuming the pending value.
 */
TEST(ThreadSafeEvent, ConstPeekPreservesPendingValuesAcrossStateChanges) {
  safe::event_t<int> event;
  const auto &view = event;
  EXPECT_FALSE(view.peek());
  event.raise(42);
  EXPECT_TRUE(view.peek());
  EXPECT_TRUE(view.peek());
  EXPECT_EQ(event.try_pop(), 42);
  EXPECT_FALSE(view.peek());
  event.raise(7);
  event.stop();
  EXPECT_FALSE(view.peek());
  EXPECT_FALSE(event.try_pop());
  event.reset();
  EXPECT_FALSE(view.peek());
  event.raise(9);
  EXPECT_TRUE(view.peek());
}

/**
 * @brief Mail cleanup removes an expired post while preserving an active post's owner.
 */
TEST(ThreadSafeMail, CleanupPreservesLivePostsAndRemovesExpiredPosts) {
  safe::mail_raw_t mailbox;
  const auto live = std::make_shared<int>(7);
  mailbox.id_to_post.try_emplace("live", live);
  mailbox.id_to_post.try_emplace("expired", std::weak_ptr<void> {});

  mailbox.cleanup();

  EXPECT_EQ(mailbox.id_to_post.size(), 1);
  EXPECT_EQ(mailbox.id_to_post.at("live").lock(), live);
  mailbox.cleanup();
  EXPECT_EQ(mailbox.id_to_post.size(), 1);
}

/**
 * @brief Repeated lookups reuse each live mailbox channel and preserve queued values.
 */
TEST(ThreadSafeMail, ReusesExistingEventAndQueueForDuplicateIdentifiers) {
  const auto mailbox = std::make_shared<safe::mail_raw_t>();
  const auto event = mailbox->event<int>("event");
  event->raise(0);
  const auto same_event = mailbox->event<int>("event");
  EXPECT_EQ(same_event, event);
  EXPECT_EQ(same_event->pop(), 0);

  const auto queue = mailbox->queue<int>("queue");
  ASSERT_TRUE(queue->raise(7));
  const auto same_queue = mailbox->queue<int>("queue");
  EXPECT_EQ(same_queue, queue);
  EXPECT_EQ(same_queue->pop(), 7);
  EXPECT_EQ(mailbox->id_to_post.size(), 2);
}

/**
 * @brief A snapshot taken before another consumer drains the queue cannot reserve an item.
 */
TEST(ThreadSafeQueue, TryPopReturnsEmptyWhenAnotherConsumerTookTheLastItem) {
  using namespace std::chrono_literals;
  const auto mailbox = std::make_shared<safe::mail_raw_t>();
  const auto queue = mailbox->queue<int>("feedback");
  const auto other = mailbox->queue<int>("feedback");
  ASSERT_TRUE(queue->raise(42));
  ASSERT_TRUE(queue->peek());
  ASSERT_EQ(other->pop(), 42);

  std::packaged_task read_task {[queue] {
    return queue->try_pop();
  }};
  auto result = read_task.get_future();
  std::jthread worker {std::move(read_task)};
  const auto status = result.wait_for(2s);
  queue->stop();  // Release the worker even if the regression returns.
  EXPECT_EQ(status, std::future_status::ready);
  EXPECT_FALSE(result.get());
}

/**
 * @brief Nonblocking reads preserve the order and ownership of queued packets.
 */
TEST(ThreadSafeQueue, TryPopMovesPacketsInOrder) {
  safe::queue_t<std::unique_ptr<int>> packets;
  ASSERT_TRUE(packets.raise(std::make_unique<int>(1)));
  ASSERT_TRUE(packets.raise(std::make_unique<int>(2)));
  auto first = packets.try_pop();
  auto second = packets.try_pop();
  ASSERT_TRUE(first);
  ASSERT_TRUE(second);
  EXPECT_EQ(*first, 1);
  EXPECT_EQ(*second, 2);
  EXPECT_FALSE(packets.try_pop());
  EXPECT_TRUE(packets.running());
}

/**
 * @brief A stopped queue retains pending contexts for shutdown cleanup.
 */
TEST(ThreadSafeQueue, TryPopLeavesPendingItemsForShutdown) {
  safe::queue_t<int> queue;
  ASSERT_TRUE(queue.raise(7));
  queue.stop();
  EXPECT_FALSE(queue.running());
  EXPECT_FALSE(queue.peek());
  EXPECT_FALSE(queue.try_pop());
  ASSERT_EQ(queue.unsafe().size(), 1U);
  EXPECT_EQ(queue.unsafe().front(), 7);
}

TEST(ThreadSafeQueue, RejectsNewestItemAtCapacity) {
  safe::queue_t<int> queue {1, safe::queue_t<int>::overflow_policy_e::reject};

  ASSERT_TRUE(queue.raise(1));
  EXPECT_FALSE(queue.raise(2));

  const auto value = queue.pop();
  ASSERT_TRUE(value);
  EXPECT_EQ(*value, 1);
}

TEST(ThreadSafeQueue, DropsQueuedItemsByDefaultAtCapacity) {
  safe::queue_t<int> queue {2};

  ASSERT_TRUE(queue.raise(1));
  ASSERT_TRUE(queue.raise(2));
  ASSERT_TRUE(queue.raise(3));

  const auto value = queue.pop();
  ASSERT_TRUE(value);
  EXPECT_EQ(*value, 3);
}

TEST(ThreadSafeQueue, CountsItemsLostAtCapacity) {
  safe::queue_t<int> dropping {2};
  ASSERT_TRUE(dropping.raise(1));
  ASSERT_TRUE(dropping.raise(2));
  EXPECT_EQ(dropping.take_dropped(), 0U);
  ASSERT_TRUE(dropping.raise(3));  // clears 1 and 2
  EXPECT_EQ(dropping.take_dropped(), 2U);
  EXPECT_EQ(dropping.take_dropped(), 0U);

  safe::queue_t<int> rejecting {1, safe::queue_t<int>::overflow_policy_e::reject};
  ASSERT_TRUE(rejecting.raise(1));
  EXPECT_FALSE(rejecting.raise(2));
  EXPECT_FALSE(rejecting.raise(3));
  EXPECT_EQ(rejecting.take_dropped(), 2U);
}

TEST(ThreadSafeQueue, UsesTheRequestedMailQueueBound) {
  const auto mailbox = std::make_shared<safe::mail_raw_t>();
  const auto queue = mailbox->queue<int>("queue", 2);
  ASSERT_TRUE(queue->raise(1));
  ASSERT_TRUE(queue->raise(2));
  EXPECT_EQ(queue->take_dropped(), 0U);
  ASSERT_TRUE(queue->raise(3));
  EXPECT_EQ(queue->take_dropped(), 2U);
}

TEST(ThreadSafeQueue, RejectsItemsAfterStop) {
  safe::queue_t<int> queue;

  queue.stop();

  EXPECT_FALSE(queue.raise(1));
}
