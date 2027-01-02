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

  /**
   * @brief Keep the HDR property and its initial payload for the captured connector.
   * @tparam BlobPtr Owning pointer to a DRM property blob.
   */
  template<class BlobPtr>
  struct hdr_metadata_t {
    std::optional<std::uint32_t> connector_id;  ///< Connector used to read the HDR property.
    std::optional<std::uint64_t> id;  ///< Last matching blob ID, tracked by the capture thread.
    BlobPtr snapshot;  ///< Immutable metadata shared by capture and encoder setup.

    /**
     * @brief Select the captured connector and retain its current HDR metadata.
     *
     * As in display initialization, the last matching connector supplies the
     * metadata when several connectors share a CRTC.
     *
     * @param card DRM card providing connector properties and blobs.
     * @param connectors Connected displays on the card.
     * @param crtc_id Display controller used by the captured plane.
     * @return False only if the connector advertised a blob that could not be read.
     */
    template<class Card, class Connectors>
    bool load(Card &card, const Connectors &connectors, std::uint32_t crtc_id) {
      connector_id.reset();
      for (const auto &connector : connectors) {
        if (connector.crtc_id == crtc_id) {
          connector_id = connector.connector_id;
        }
      }

      id = read_id(card);
      if (!id.value_or(0)) {
        snapshot.reset();
        return true;
      }

      snapshot = card.property_blob(*id);
      return static_cast<bool>(snapshot);
    }

    /**
     * @brief Compare the selected connector's current property with the retained snapshot.
     * @param card DRM card providing connector properties and blobs.
     * @return True when capture needs to restart.
     */
    template<class Card>
    bool changed(Card &card) {
      return hdr_metadata_changed(id, snapshot.get(), read_id(card), [&card](std::uint64_t blob_id) {
        return card.property_blob(blob_id);
      });
    }

  private:
    /**
     * @brief Query the HDR property of the captured connector.
     * @param card DRM card providing connector properties.
     * @return Blob ID, zero for a disabled property or no value without a connector or property.
     */
    template<class Card>
    std::optional<std::uint64_t> read_id(Card &card) const {
      if (!connector_id) {
        return std::nullopt;
      }
      const auto props = card.connector_props(*connector_id);
      return card.prop_value_by_name(props, "HDR_OUTPUT_METADATA");
    }
  };
}  // namespace platf::kms
