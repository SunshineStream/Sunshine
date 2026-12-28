/**
 * @file src/platform/linux/drm_pci.h
 * @brief PCI device identity for Linux DMA-BUF capture.
 */
#pragma once

// standard includes
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

// platform includes
#include <xf86drm.h>

namespace platf {
  /**
   * @brief PCI bus address identifying one GPU.
   */
  struct pci_bus_id {
    std::uint32_t domain {};  ///< PCI domain number.
    std::uint8_t bus {};  ///< PCI bus number.
    std::uint8_t device {};  ///< PCI device number.
    std::uint8_t function {};  ///< PCI function number.

    /**
     * @brief Compare two PCI bus addresses for equality.
     * @return True when domain, bus, device, and function all match.
     */
    bool operator==(const pci_bus_id &) const = default;
  };

  /**
   * @brief Parse one hexadecimal PCI address component with full consumption.
   *
   * @param token Component text to parse, without any 0x prefix.
   * @param max_digits Maximum accepted component width.
   * @return Parsed value, or no value when the token is empty, too wide, or not plain hex.
   */
  inline std::optional<std::uint32_t> parse_pci_component(std::string_view token, std::size_t max_digits) {
    if (token.empty() || token.size() > max_digits) {
      return std::nullopt;
    }
    std::uint32_t value {};
    if (const auto result = std::from_chars(token.data(), token.data() + token.size(), value, 16); result.ec == std::errc {} && result.ptr == token.data() + token.size()) {
      return value;
    }
    return std::nullopt;
  }

  /**
   * @brief Parse a PCI bus id in sysfs or CUDA form.
   *
   * Accepts both the sysfs rendering ("dddd:bb:dd.f") and the CUDA rendering
   * ("dddddddd:BB:DD.F"); comparison is numeric so width and case differences
   * do not matter.
   *
   * @param bus_id Bus id text to parse.
   * @return Parsed address, or no value when the text is malformed.
   */
  inline std::optional<pci_bus_id> parse_pci_bus_id(std::string_view bus_id) {
    const auto first = bus_id.find(':');
    if (first == std::string_view::npos) {
      return std::nullopt;
    }
    const auto second = bus_id.find(':', first + 1);
    if (second == std::string_view::npos) {
      return std::nullopt;
    }
    const auto dot = bus_id.find('.', second + 1);
    if (dot == std::string_view::npos) {
      return std::nullopt;
    }
    const auto domain = parse_pci_component(bus_id.substr(0, first), 8);
    const auto bus = parse_pci_component(bus_id.substr(first + 1, second - first - 1), 2);
    const auto device = parse_pci_component(bus_id.substr(second + 1, dot - second - 1), 2);
    const auto function = parse_pci_component(bus_id.substr(dot + 1), 1);
    if (!domain.has_value() || !bus.has_value() || !device.has_value() || !function.has_value() || *function > 0x7) {
      return std::nullopt;
    }
    return pci_bus_id {*domain, static_cast<std::uint8_t>(*bus), static_cast<std::uint8_t>(*device), static_cast<std::uint8_t>(*function)};
  }

  /**
   * @brief Check whether CUDA can import frames directly from the selected DRM card.
   *
   * @param card Device behind the open KMS card, or null if the lookup failed.
   * @param cuda_bus_id PCI address of the CUDA device used by the encoder.
   * @return True only when both devices have the same PCI address.
   */
  inline bool can_import_cuda_frame(const drmDevice *card, const std::optional<std::string> &cuda_bus_id) {
    if (!card || card->bustype != DRM_BUS_PCI || !card->businfo.pci || !cuda_bus_id) {
      return false;
    }

    const auto &pci = *card->businfo.pci;
    return parse_pci_bus_id(*cuda_bus_id) == pci_bus_id {pci.domain, pci.bus, pci.dev, pci.func};
  }
}  // namespace platf
