/**
 * @file tests/unit/platform/linux/test_kms_hdr.cpp
 * @brief Regression tests for KMS HDR property blob replacement.
 */

// test includes
#include "../../../tests_common.h"

// standard includes
#include <cstdint>
#include <optional>

// local includes
#include "src/platform/linux/kms_hdr.h"

namespace {
  /**
   * @brief Data returned by a simulated DRM property read.
   */
  struct blob_t {
    std::uint32_t length;  ///< Size of the property in bytes.
    const void *data;  ///< Property payload.
  };

  const blob_t snapshot {4, "A\0BC"};  ///< Original metadata retained after the kernel drops its ID.
}  // namespace

TEST(KmsHdrMetadataTest, TracksIdenticalReplacementsWithoutReadingRetiredIds) {
  std::optional<std::uint64_t> id = 159;
  const char bytes[] = {'A', '\0', 'B', 'C'};
  const blob_t replacement {sizeof(bytes), bytes};
  int reads = 0;
  const auto read = [&reads, &replacement](std::uint64_t requested) {
    ++reads;
    EXPECT_EQ(requested, 146u);
    return &replacement;
  };

  EXPECT_FALSE(platf::kms::hdr_metadata_changed(id, &snapshot, 159, read));
  EXPECT_FALSE(platf::kms::hdr_metadata_changed(id, &snapshot, 146, read));
  EXPECT_EQ(id, 146u);
  EXPECT_FALSE(platf::kms::hdr_metadata_changed(id, &snapshot, 146, read));
  EXPECT_EQ(reads, 1);
}

TEST(KmsHdrMetadataTest, RestartsOnDifferentBytesOrLength) {
  std::optional<std::uint64_t> id = 159;
  for (const auto &replacement : {blob_t {4, "A\0BD"}, blob_t {3, "A\0B"}}) {
    EXPECT_TRUE(platf::kms::hdr_metadata_changed(id, &snapshot, 146, [&replacement](std::uint64_t) {
      return &replacement;
    }));
    EXPECT_EQ(id, 159u);
  }
}

TEST(KmsHdrMetadataTest, RetriesAnUnreadableReplacementWithoutLosingTheSnapshot) {
  std::optional<std::uint64_t> id = 159;
  const blob_t *replacement = nullptr;
  const auto read = [&replacement](std::uint64_t) {
    return replacement;
  };

  EXPECT_FALSE(platf::kms::hdr_metadata_changed(id, &snapshot, 146, read));
  EXPECT_EQ(id, 159u);
  replacement = &snapshot;
  EXPECT_FALSE(platf::kms::hdr_metadata_changed(id, &snapshot, 146, read));
  EXPECT_EQ(id, 146u);
}

TEST(KmsHdrMetadataTest, RestartsWhenInitiallyUnreadableMetadataBecomesAvailable) {
  std::optional<std::uint64_t> id = 159;
  const blob_t *missing = nullptr;
  EXPECT_TRUE(platf::kms::hdr_metadata_changed(id, missing, 159, [](std::uint64_t) {
    return &snapshot;
  }));
}

TEST(KmsHdrMetadataTest, RestartsWhenMetadataIsEnabledOrRemoved) {
  const auto no_read = [](std::uint64_t) -> const blob_t * {
    ADD_FAILURE() << "An HDR state transition does not require a blob read";
    return nullptr;
  };
  const blob_t *missing = nullptr;
  std::optional<std::uint64_t> id;
  EXPECT_FALSE(platf::kms::hdr_metadata_changed(id, missing, std::nullopt, no_read));
  id = 0;
  EXPECT_FALSE(platf::kms::hdr_metadata_changed(id, missing, 0, no_read));
  EXPECT_TRUE(platf::kms::hdr_metadata_changed(id, missing, 159, no_read));
  id = 159;
  EXPECT_TRUE(platf::kms::hdr_metadata_changed(id, &snapshot, 0, no_read));
  EXPECT_TRUE(platf::kms::hdr_metadata_changed(id, &snapshot, std::nullopt, no_read));
}
