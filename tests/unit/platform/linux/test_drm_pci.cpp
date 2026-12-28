/**
 * @file tests/unit/platform/linux/test_drm_pci.cpp
 * @brief Tests for matching DRM capture devices to CUDA by PCI address.
 */

#if defined(SUNSHINE_BUILD_DRM) || defined(SUNSHINE_BUILD_WAYLAND)
  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <optional>

  // lib includes
  #include <xf86drm.h>

  // local includes
  #include "src/platform/linux/drm_pci.h"

TEST(DrmPciTest, ParsesCudaAndSysfsPciBusIds) {
  const auto cuda_form = platf::parse_pci_bus_id("00000000:0F:00.0");
  const auto short_cuda_form = platf::parse_pci_bus_id("0000:0F:00.0");
  const auto sysfs_form = platf::parse_pci_bus_id("0000:0f:00.0");
  ASSERT_TRUE(cuda_form.has_value());
  ASSERT_TRUE(short_cuda_form.has_value());
  ASSERT_TRUE(sysfs_form.has_value());
  EXPECT_EQ(*cuda_form, *sysfs_form);
  EXPECT_EQ(*short_cuda_form, *sysfs_form);
  EXPECT_EQ(cuda_form->domain, 0u);
  EXPECT_EQ(cuda_form->bus, 0x0fu);
  EXPECT_EQ(cuda_form->device, 0x00u);
  EXPECT_EQ(cuda_form->function, 0u);
}

TEST(DrmPciTest, RejectsMalformedPciBusIds) {
  for (const char *bus_id : {"", "0000:0f", "0000:0f:00", "0000::00.0", "0000:0f:000.0", "0000:0f:00.0:1", "0000:0f:00.8", "0000:0f:00.0 ", "pci:0000:0f:00.0", "0000:0g:00.0", "0x10de"}) {
    EXPECT_FALSE(platf::parse_pci_bus_id(bus_id).has_value()) << bus_id;
  }
}

TEST(DrmPciTest, KeepsDirectKmsCaptureOnTheCudaDevice) {
  drmPciBusInfo pci {.domain = 1, .bus = 0xaf, .dev = 2, .func = 3};
  drmDevice card {.bustype = DRM_BUS_PCI, .businfo = {.pci = &pci}};

  EXPECT_TRUE(platf::can_import_cuda_frame(&card, "0001:af:02.3"));
  EXPECT_TRUE(platf::can_import_cuda_frame(&card, "00000001:AF:02.3"));
}

TEST(DrmPciTest, UsesRamWhenKmsAndCudaAreOnDifferentGpus) {
  drmPciBusInfo pci {.domain = 0, .bus = 0x65, .dev = 0, .func = 0};
  drmDevice card {.bustype = DRM_BUS_PCI, .businfo = {.pci = &pci}};

  for (const char *other : {"0000:01:00.0", "0001:65:00.0", "0000:65:01.0", "0000:65:00.1"}) {
    EXPECT_FALSE(platf::can_import_cuda_frame(&card, other)) << other;
  }
}

TEST(DrmPciTest, RequiresBothPciAddressesForDirectKmsCapture) {
  drmPciBusInfo pci {};
  drmDevice card {.bustype = DRM_BUS_PCI, .businfo = {.pci = &pci}};

  EXPECT_FALSE(platf::can_import_cuda_frame(&card, std::nullopt));
  EXPECT_FALSE(platf::can_import_cuda_frame(&card, "invalid"));
  EXPECT_FALSE(platf::can_import_cuda_frame(nullptr, "0000:00:00.0"));
  card.businfo.pci = nullptr;
  EXPECT_FALSE(platf::can_import_cuda_frame(&card, "0000:00:00.0"));
  card.bustype = DRM_BUS_PLATFORM;
  EXPECT_FALSE(platf::can_import_cuda_frame(&card, "0000:00:00.0"));
}

#endif
