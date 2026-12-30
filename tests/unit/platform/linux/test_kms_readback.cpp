/**
 * @file tests/unit/platform/linux/test_kms_readback.cpp
 * @brief Tests for reading linear VKMS framebuffers without a GL import.
 */

#if defined(__linux__) && defined(SUNSHINE_BUILD_DRM)
  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <array>
  #include <cstdint>
  #include <string>
  #include <vector>

  // platform includes
  #include <fcntl.h>
  #include <sys/mman.h>
  #include <unistd.h>

  // local includes
  #include "src/platform/linux/kms_readback.h"

namespace {
  /**
   * @brief Exercise real memory mappings with a stand-in for DMA-BUF synchronization.
   */
  class KmsReadback: public BaseTest {
  protected:
    /**
     * @brief Populate a memory-backed plane and prepare a smaller output image.
     */
    void SetUp() override {
      BaseTest::SetUp();
      ASSERT_GE(fd.el, 0);
      // A four-byte plane offset, three pixels per row and a four-byte row pad.
      constexpr std::array<std::uint32_t, 12> pixels {0, 1, 2, 3, 0, 4, 5, 6, 0, 7, 8, 9};
      ASSERT_EQ(write(fd.el, pixels.data(), sizeof(pixels)), static_cast<ssize_t>(sizeof(pixels)));
      img.data = reinterpret_cast<std::uint8_t *>(output.data());
      img.width = 2;
      img.height = 2;
      img.row_pitch = 12;
      img.pixel_pitch = 4;
    }

    /**
     * @brief Read a rectangle and record the synchronization requests.
     *
     * @param x Left edge of the rectangle.
     * @param y Top edge of the rectangle.
     * @return True on a complete read.
     */
    bool read(int x = 1, int y = 1) {
      return platf::kms::read_linear_frame(surface, x, y, img, [this](int buffer, unsigned long request, const dma_buf_sync *sync) {
        EXPECT_EQ(buffer, fd.el);
        EXPECT_EQ(request, DMA_BUF_IOCTL_SYNC);
        requests.push_back(sync->flags);
        return requests.size() == fail_on ? -1 : 0;
      });
    }

    file_t fd {memfd_create("kms-frame", MFD_CLOEXEC)};  ///< Seekable, memory-backed framebuffer.
    egl::surface_descriptor_t surface {
      .width = 3,
      .height = 3,
      .fds = {fd.el, -1, -1, -1},
      .fourcc = DRM_FORMAT_XRGB8888,
      .modifier = DRM_FORMAT_MOD_LINEAR,
      .pitches = {16},
      .offsets = {4},
    };  ///< Single-plane VKMS scanout.
    std::array<std::uint32_t, 6> output {};  ///< Two padded rows.
    platf::img_t img;  ///< Destination image.
    std::vector<std::uint64_t> requests;  ///< CPU access markers in call order.
    std::size_t fail_on = 0;  ///< One-based index of the sync call to fail.
  };

  TEST_F(KmsReadback, ReadsCroppedXrgbFromExporterWithPaddedRows) {
    ASSERT_TRUE(read());
    EXPECT_EQ(output, (std::array<std::uint32_t, 6> {5, 6, 0, 8, 9, 0}));
    EXPECT_EQ(requests, (std::vector<std::uint64_t> {DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ}));
  }

  TEST_F(KmsReadback, ReadsArgbAtTopLeft) {
    surface.fourcc = DRM_FORMAT_ARGB8888;
    ASSERT_TRUE(read(0, 0));
    EXPECT_EQ(output, (std::array<std::uint32_t, 6> {1, 2, 0, 4, 5, 0}));
  }

  TEST_F(KmsReadback, LeavesOtherLayoutsToGl) {
    surface.modifier = DRM_FORMAT_MOD_INVALID;
    EXPECT_FALSE(read());
    surface.modifier = I915_FORMAT_MOD_X_TILED;
    EXPECT_FALSE(read());
    surface.modifier = DRM_FORMAT_MOD_LINEAR;
    surface.fourcc = DRM_FORMAT_XBGR8888;
    EXPECT_FALSE(read());
    surface.fourcc = DRM_FORMAT_XRGB8888;
    surface.fds[1] = fd.el;
    EXPECT_FALSE(read());
    EXPECT_TRUE(requests.empty());
  }

  TEST_F(KmsReadback, RejectsInvalidRectanglesAndPitches) {
    EXPECT_FALSE(read(-1, 0));
    EXPECT_FALSE(read(0, -1));
    EXPECT_FALSE(read(4, 0));
    EXPECT_FALSE(read(2, 1));
    EXPECT_FALSE(read(0, 2));
    img.width = 0;
    EXPECT_FALSE(read());
    img.width = 2;
    img.row_pitch = 7;
    EXPECT_FALSE(read());
    img.row_pitch = 12;
    surface.pitches[0] = 11;
    EXPECT_FALSE(read());
    EXPECT_TRUE(requests.empty());
  }

  TEST_F(KmsReadback, RejectsTruncatedOrMissingBufferBeforeAccess) {
    ASSERT_EQ(ftruncate(fd.el, 47), 0);
    EXPECT_FALSE(read());
    surface.fds[0] = -1;
    EXPECT_FALSE(read());
    EXPECT_TRUE(requests.empty());
  }

  TEST_F(KmsReadback, FallsBackWhenMappingIsUnavailable) {
    // A path descriptor can report the buffer size but cannot map the pixels.
    const auto path = "/proc/self/fd/" + std::to_string(fd.el);
    const file_t path_fd {open(path.c_str(), O_PATH | O_CLOEXEC)};
    ASSERT_GE(path_fd.el, 0);
    surface.fds[0] = path_fd.el;
    EXPECT_FALSE(read());
    EXPECT_TRUE(requests.empty());
  }

  TEST_F(KmsReadback, DoesNotReadWhenStartSyncFails) {
    fail_on = 1;
    EXPECT_FALSE(read());
    EXPECT_EQ(requests.size(), 1);
    EXPECT_EQ(output, (std::array<std::uint32_t, 6> {}));
  }

  TEST_F(KmsReadback, ReportsEndSyncFailure) {
    fail_on = 2;
    EXPECT_FALSE(read());
    EXPECT_EQ(requests.size(), 2);
  }
}  // namespace
#endif
