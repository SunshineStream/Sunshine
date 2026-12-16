/**
 * @file src/platform/linux/kms_hdr.h
 * @brief Detect changes to a KMS connector's HDR metadata during capture.
 */
#pragma once

// standard includes
#include <cstdint>
#include <cstring>
#include <optional>

namespace platf::kms {
  /**
   * @brief Check whether the connector's HDR metadata requires capture to restart.
   *
   * A compositor can replace an immutable DRM blob with an identical one. Keep the
   * original bytes for the lifetime of the display, even after the kernel drops
   * the old ID. Only the capture thread needs to track replacement IDs.
   *
   * @param cached_id Last ID known to describe the display's metadata.
   * @param snapshot Blob read when the display was initialized, or null if unavailable.
   * @param id Current HDR_OUTPUT_METADATA property value.
   * @param read_blob Read a DRM blob by ID, returning null if it disappeared.
   * @return True if the metadata changed or became available after an initial read failure.
   */
  template<class Blob, class ReadBlob>
  bool hdr_metadata_changed(std::optional<std::uint64_t> &cached_id, const Blob *snapshot, std::optional<std::uint64_t> id, ReadBlob read_blob) {
    if (!id.value_or(0) || !cached_id.value_or(0)) {
      return id != cached_id;
    }
    if (snapshot && id == cached_id) {
      return false;
    }

    const auto blob = read_blob(*id);
    if (!blob) {
      // The property may have changed again during the read. Retry next frame.
      return false;
    }
    if (!snapshot || blob->length != snapshot->length || std::memcmp(blob->data, snapshot->data, blob->length) != 0) {
      return true;
    }

    cached_id = id;
    return false;
  }
}  // namespace platf::kms
