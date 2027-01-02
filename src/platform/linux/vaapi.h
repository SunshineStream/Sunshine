/**
 * @file src/platform/linux/vaapi.h
 * @brief Declarations for VA-API hardware accelerated capture.
 */
#pragma once

// local includes
#include "misc.h"
#include "src/platform/common.h"

namespace egl {
  struct surface_descriptor_t;
}

namespace va {
  /**
   * @brief Set FFmpeg rate control and buffer options for a VA-API encoder.
   * @param codec_ctx Encoder context with the target bitrate and frame rate.
   * @param options FFmpeg dictionary to receive the selected mode and any quantizer.
   * @param vendor Driver vendor string, or nullptr when unavailable.
   * @param supported_modes Rate control capabilities reported by the driver.
   * @param video Encoder settings, including the optional buffer override.
   */
  void apply_rate_control(AVCodecContext &codec_ctx, AVDictionary **options, const char *vendor, unsigned int supported_modes, const config::video_t &video);

  /**
   * Width --> Width of the image
   * Height --> Height of the image
   * offset_x --> Horizontal offset of the image in the texture
   * offset_y --> Vertical offset of the image in the texture
   * file_t card --> The file descriptor of the render device used for encoding
   *
   * @param width Frame or display width in pixels.
   * @param height Frame or display height in pixels.
   * @param vram Whether the image should use GPU memory instead of system memory.
   * @return Constructed AVCodec encode device object.
   */
  std::unique_ptr<platf::avcodec_encode_device_t> make_avcodec_encode_device(int width, int height, bool vram);
  /**
   * @brief Create AVCodec encode device.
   *
   * @param width Frame or display width in pixels.
   * @param height Frame or display height in pixels.
   * @param offset_x Offset x.
   * @param offset_y Offset y.
   * @param vram Whether the image should use GPU memory instead of system memory.
   * @return Constructed AVCodec encode device object.
   */
  std::unique_ptr<platf::avcodec_encode_device_t> make_avcodec_encode_device(int width, int height, int offset_x, int offset_y, bool vram);
  /**
   * @brief Create AVCodec encode device.
   *
   * @param width Frame or display width in pixels.
   * @param height Frame or display height in pixels.
   * @param card Video device path or render node used for VAAPI.
   * @param offset_x Offset x.
   * @param offset_y Offset y.
   * @param vram Whether the image should use GPU memory instead of system memory.
   * @param rotation Quarter turns, counter-clockwise, that turn the capture upright (0-3); GPU
   *        memory (vram) only. width and height are the capture's, before turning.
   * @return Constructed AVCodec encode device object.
   */
  std::unique_ptr<platf::avcodec_encode_device_t> make_avcodec_encode_device(int width, int height, file_t &&card, int offset_x, int offset_y, bool vram, int rotation = 0);

  // Ensure the render device pointed to by fd is capable of encoding h264 with the hevc_mode configured
  /**
   * @brief Validate that the configured VAAPI device can be used.
   *
   * @param fd Native file descriptor to wrap or inspect.
   * @return True when the VAAPI device is usable for capture or encode.
   */
  bool validate(int fd);
}  // namespace va
