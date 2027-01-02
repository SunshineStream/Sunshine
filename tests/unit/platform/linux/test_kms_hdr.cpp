/**
 * @file tests/unit/platform/linux/test_kms_hdr.cpp
 * @brief Regression tests for KMS HDR property blob replacement.
 */

// test includes
#include "../../../tests_common.h"

// standard includes
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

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

  /**
   * @brief Connector identity used by the simulated DRM card.
   */
  struct connector_t {
    std::uint32_t crtc_id;  ///< Display controller to which the connector is attached.
    std::uint32_t connector_id;  ///< Connector property owner.
  };

  /**
   * @brief Simulate connector properties and short-lived DRM blobs without a display.
   */
  struct card_t {
    std::optional<std::uint64_t> id;  ///< Advertised HDR property value.
    bool readable = true;  ///< Whether the advertised blob still exists.
    int queries = 0;  ///< Number of property lookups.
    int reads = 0;  ///< Number of blob lookups.

    /**
     * @brief Return the property set of the selected connector.
     * @param connector Connector whose properties were requested.
     * @return Simulated property set containing the advertised HDR value.
     */
    std::optional<std::uint64_t> connector_props(std::uint32_t connector) {
      EXPECT_EQ(connector, 135u);
      ++queries;
      return id;
    }

    /**
     * @brief Check the requested property name.
     * @param props Property set returned by the card.
     * @param name Requested property.
     * @return HDR blob ID when the property exists.
     */
    std::optional<std::uint64_t> prop_value_by_name(std::optional<std::uint64_t> props, std::string_view name) const {
      EXPECT_EQ(name, "HDR_OUTPUT_METADATA");
      EXPECT_EQ(props, id);
      return props;
    }

    /**
     * @brief Attempt to read the currently advertised blob.
     * @param requested Blob ID requested by capture.
     * @return Owned metadata or null when the blob has disappeared.
     */
    std::unique_ptr<blob_t> property_blob(std::uint64_t requested) {
      EXPECT_EQ(requested, id);
      ++reads;
      return readable ? std::make_unique<blob_t>(snapshot) : nullptr;
    }
  };

  /**
   * @brief Mirrored outputs on CRTC 7 followed by an unrelated display.
   */
  constexpr std::array connectors {connector_t {7, 113}, connector_t {7, 135}, connector_t {8, 160}};
}  // namespace

TEST(KmsHdrMetadataTest, ReadsOnlyTheSelectedConnectorAndRetainsItsOriginalSnapshot) {
  platf::kms::hdr_metadata_t<std::unique_ptr<blob_t>> metadata;
  card_t card {159};
  ASSERT_TRUE(metadata.load(card, connectors, 7));
  ASSERT_NE(metadata.snapshot, nullptr);
  const auto *initial = metadata.snapshot.get();
  EXPECT_FALSE(metadata.changed(card));
  EXPECT_EQ(card.reads, 1);

  card.id = 146;
  card.readable = false;
  EXPECT_FALSE(metadata.changed(card));
  EXPECT_EQ(metadata.id, 159u);
  card.readable = true;
  EXPECT_FALSE(metadata.changed(card));
  EXPECT_EQ(metadata.id, 146u);
  EXPECT_EQ(metadata.snapshot.get(), initial);
  EXPECT_FALSE(metadata.changed(card));
  EXPECT_EQ(card.reads, 3);

  EXPECT_TRUE(metadata.load(card, connectors, 9));
  EXPECT_FALSE(metadata.connector_id.has_value());
  EXPECT_EQ(metadata.snapshot, nullptr);
  EXPECT_FALSE(metadata.changed(card));
  EXPECT_EQ(card.queries, 5);
}

TEST(KmsHdrMetadataTest, ClearsThePreviousSnapshotWithoutReadingAnInactiveProperty) {
  platf::kms::hdr_metadata_t<std::unique_ptr<blob_t>> metadata;
  card_t card {};
  for (const auto inactive : {std::optional<std::uint64_t> {0}, std::optional<std::uint64_t> {}}) {
    card.id = 159;
    ASSERT_TRUE(metadata.load(card, connectors, 7));
    ASSERT_NE(metadata.snapshot, nullptr);
    EXPECT_EQ(metadata.id, 159u);
    card.id = inactive;
    EXPECT_TRUE(metadata.load(card, connectors, 7));
    EXPECT_EQ(metadata.snapshot, nullptr);
    EXPECT_EQ(metadata.id, inactive);
  }
  EXPECT_EQ(card.reads, 2);
}

TEST(KmsHdrMetadataTest, DiscardsStaleMetadataWhenTheNewBlobDisappears) {
  platf::kms::hdr_metadata_t<std::unique_ptr<blob_t>> metadata;
  card_t card {159};
  ASSERT_TRUE(metadata.load(card, connectors, 7));
  card.id = 146;
  card.readable = false;
  EXPECT_FALSE(metadata.load(card, connectors, 7));
  EXPECT_EQ(metadata.id, 146u);
  EXPECT_EQ(metadata.snapshot, nullptr);
  card.readable = true;
  EXPECT_TRUE(metadata.changed(card));
}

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
