/**
 * @file src/platform/linux/vulkan_encode.h
 * @brief Declarations for FFmpeg Vulkan Video encoder.
 */
#pragma once

#include "src/platform/common.h"

#include <cstdint>
#include <functional>
#include <map>
#include <vector>

#ifdef SUNSHINE_BUILD_VULKAN
  #include <vulkan/vulkan.h>
#endif

extern "C" struct AVBufferRef;

namespace vk {

  /**
   * @brief Query DRM format modifiers supported by the Vulkan driver for common capture formats.
   *
   * This queries the Vulkan driver for modifiers it can import via VK_EXT_image_drm_format_modifier.
   * The returned map is keyed by DRM fourcc format code (e.g. DRM_FORMAT_ARGB8888).
   *
   * @return Map of DRM format to supported modifiers, or empty map if query fails.
   */
  std::map<std::uint32_t, std::vector<std::uint64_t>> get_supported_capture_modifiers();

  /**
   * @brief Initialize Vulkan hardware device for FFmpeg encoding.
   * @param encode_device The encode device (vk_t).
   * @param hw_device_buf Output hardware device buffer.
   * @return 0 on success, negative on error.
   */
  int vulkan_init_avcodec_hardware_input_buffer(platf::avcodec_encode_device_t *encode_device, AVBufferRef **hw_device_buf);

  /**
   * @brief Create a Vulkan encode device for RAM capture.
   *
   * @param width Frame or display width in pixels.
   * @param height Frame or display height in pixels.
   * @return Constructed AVCodec encode device ram object.
   */
  std::unique_ptr<platf::avcodec_encode_device_t> make_avcodec_encode_device_ram(int width, int height);

  /**
   * @brief Create a Vulkan encode device for VRAM capture.
   *
   * @param width Frame or display width in pixels.
   * @param height Frame or display height in pixels.
   * @param offset_x Offset x.
   * @param offset_y Offset y.
   * @return Constructed AVCodec encode device VRAM object.
   */
  std::unique_ptr<platf::avcodec_encode_device_t> make_avcodec_encode_device_vram(int width, int height, int offset_x, int offset_y);

  /**
   * @brief Check if FFmpeg Vulkan Video encoding is available.
   *
   * @return True when FFmpeg Vulkan Video encoding is available.
   */
  bool validate();

#if defined(SUNSHINE_BUILD_VULKAN) || defined(DOXYGEN)
  /**
   * @brief Import a DMA-BUF as memory dedicated to the image it will be bound to.
   *
   * @param dev Vulkan device that owns the image.
   * @param image Image created for the DMA-BUF.
   * @param fd DMA-BUF file descriptor. The driver owns it after a successful import.
   * @param size Allocation size from the image's memory requirements.
   * @param memory_type Index of the memory type to import into.
   * @param memory Imported memory, set on success.
   * @param allocate Memory allocation function, replaceable in unit tests.
   * @return Result of the allocation.
   */
  VkResult import_dmabuf_memory(VkDevice dev, VkImage image, int fd, VkDeviceSize size, std::uint32_t memory_type, VkDeviceMemory *memory, const std::function<decltype(vkAllocateMemory)> &allocate = vkAllocateMemory);
#endif

}  // namespace vk
