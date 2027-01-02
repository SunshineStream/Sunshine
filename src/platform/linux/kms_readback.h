/**
 * @file src/platform/linux/kms_readback.h
 * @brief Read linear KMS framebuffers through their DMA-BUF exporter.
 */
#pragma once

// standard includes
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <utility>

// platform includes
#include <drm_fourcc.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>

// local includes
#include "graphics.h"
#include "src/utility.h"

namespace platf::kms {
  /**
   * @brief Copy a linear BGRX or BGRA scanout rectangle into a KMS RAM image.
   *
   * VKMS can import a compositor's framebuffer from a different GPU. Mapping that
   * import through the VKMS card can fail even when the original DMA-BUF is readable.
   * The RAM encoder ignores the fourth byte of each pixel.
   *
   * @param surface Exported framebuffer and its plane layout.
   * @param x Left edge of the CRTC in framebuffer pixels.
   * @param y Top edge of the CRTC in framebuffer pixels.
   * @param img Allocated output image defining the size of the rectangle.
   * @param drm_ioctl DRM ioctl wrapper used to synchronize CPU access.
   * @return True if the complete image was copied, false to use the GL path.
   */
  inline bool read_linear_frame(const egl::surface_descriptor_t &surface, int x, int y, img_t &img, const auto &drm_ioctl) {
    if (surface.fourcc != DRM_FORMAT_XRGB8888 && surface.fourcc != DRM_FORMAT_ARGB8888) {
      return false;
    }
    if (surface.modifier != DRM_FORMAT_MOD_LINEAR || std::ranges::any_of(std::span {surface.fds}.subspan(1), [](int fd) {
          return fd >= 0;
        })) {
      return false;
    }

    const auto fits = [](int origin, int length, int limit) {
      return origin >= 0 && length > 0 && origin <= limit && length <= limit - origin;
    };
    if (!fits(x, img.width, surface.width) || !fits(y, img.height, surface.height)) {
      return false;
    }

    const std::uint64_t pitch = surface.pitches[0];
    const auto row_bytes = static_cast<std::uint64_t>(img.width) * 4;
    if (pitch < static_cast<std::uint64_t>(surface.width) * 4 || std::cmp_less(img.row_pitch, row_bytes)) {
      return false;
    }

    // Map from byte zero because the plane offset need not be page aligned.
    const auto start = surface.offsets[0] + y * pitch + static_cast<std::uint64_t>(x) * 4;
    const auto end = start + (img.height - 1) * pitch + row_bytes;
    const int fd = surface.fds[0];
    if (struct stat buffer_stat {}; fstat(fd, &buffer_stat) != 0 || std::cmp_less(buffer_stat.st_size, end) || !std::in_range<std::size_t>(end)) {
      return false;
    }

    auto *mapping = mmap(nullptr, end, PROT_READ, MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED) {
      return false;
    }
    const auto unmap = util::fail_guard([mapping, end]() {
      munmap(mapping, end);
    });

    dma_buf_sync sync {DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
    if (drm_ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) != 0) {
      return false;
    }

    const auto *src = static_cast<const std::uint8_t *>(mapping) + start;
    for (int row = 0; row < img.height; ++row) {
      std::memcpy(img.data + static_cast<std::size_t>(row) * img.row_pitch, src + row * pitch, row_bytes);
    }

    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
    return drm_ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) == 0;
  }
}  // namespace platf::kms
