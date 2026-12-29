#include <gtest/gtest.h>

#include <optional>
#include <string>

#include "../Devices/GPU/GpuDetector.hpp"
#include "../Libraries/NvApiLibrary.hpp"

TEST(NvApiDecode, ConvertsFixedPointToCelsius) {
  EXPECT_EQ(NvApiLibrary::decodeTemperature(64 * 256), 64);
  // fractional part is truncated
  EXPECT_EQ(NvApiLibrary::decodeTemperature(64 * 256 + 255), 64);
}

TEST(NvApiDecode, RejectsOutOfRangeValues) {
  EXPECT_EQ(NvApiLibrary::decodeTemperature(0), std::nullopt);
  EXPECT_EQ(NvApiLibrary::decodeTemperature(-5 * 256), std::nullopt);
  EXPECT_EQ(NvApiLibrary::decodeTemperature(255 * 256), std::nullopt);
  EXPECT_EQ(NvApiLibrary::decodeTemperature(300 * 256), std::nullopt);
  EXPECT_EQ(NvApiLibrary::decodeTemperature(1 * 256), 1);
  EXPECT_EQ(NvApiLibrary::decodeTemperature(254 * 256), 254);
}

TEST(NvApiDecode, PicksHotspotAndVramSlots) {
  NvApiThermals thermals{};
  thermals.values[0] = 40 * 256; // the regular core sensor must not leak in
  thermals.values[9] = 71 * 256;
  thermals.values[15] = 66 * 256;

  const NvApiTemperatures t = NvApiLibrary::decodeThermals(thermals);
  EXPECT_EQ(t.hotspot, 71);
  EXPECT_EQ(t.vram, 66);
}

TEST(NvApiDecode, MissingSensorStaysEmpty) {
  NvApiThermals thermals{};
  thermals.values[9] = 71 * 256;

  const NvApiTemperatures t = NvApiLibrary::decodeThermals(thermals);
  EXPECT_EQ(t.hotspot, 71);
  EXPECT_EQ(t.vram, std::nullopt);
}

TEST(NvApiDecode, ConvertsMicrovoltsToVolts) {
  EXPECT_DOUBLE_EQ(*NvApiLibrary::decodeVoltage(875'000), 0.875);
  EXPECT_DOUBLE_EQ(*NvApiLibrary::decodeVoltage(1'081'000), 1.081);
}

TEST(NvApiDecode, ZeroVoltageMeansNoReading) {
  EXPECT_EQ(NvApiLibrary::decodeVoltage(0), std::nullopt);
}

TEST(NvApiBus, ParsesBusFromPciAddress) {
  EXPECT_EQ(NvApiLibrary::busFromPciAddress("0000:06:00.0"), 6U);
  EXPECT_EQ(NvApiLibrary::busFromPciAddress("0000:af:00.0"), 0xafU);
}

TEST(NvApiBus, RejectsMalformedAddresses) {
  EXPECT_EQ(NvApiLibrary::busFromPciAddress(""), std::nullopt);
  EXPECT_EQ(NvApiLibrary::busFromPciAddress("06:00.0"), std::nullopt);
  EXPECT_EQ(NvApiLibrary::busFromPciAddress("0000:zz:00.0"), std::nullopt);
}

// needs the proprietary driver and a card it exposes thermals for
TEST(NvApiHardware, ReadsPlausibleTemperatures) {
  GpuCardInfo nvidia;
  bool found = false;
  for (auto &card : GpuDetector::detect("/sys/class/drm")) {
    if (card.vendorId == PCI_VENDOR_NVIDIA) {
      nvidia = card;
      found = true;
      break;
    }
  }
  if (!found)
    GTEST_SKIP() << "no NVIDIA GPU present";

  const auto nvapi = NvApiLibrary::acquire();
  if (nvapi == nullptr)
    GTEST_SKIP() << "libnvidia-api unavailable";

  NvApiGpu gpu;
  ASSERT_TRUE(nvapi->findGpu(nvidia.pciAddress, gpu));
  const auto temps = nvapi->readTemperatures(gpu);
  ASSERT_TRUE(temps.has_value());
  const auto volts = nvapi->readCoreVoltage(gpu);
  GTEST_LOG_(INFO) << "voltage=" << (volts ? std::to_string(*volts) : "n/a");
  if (volts) {
    EXPECT_GT(*volts, 0.3);
    EXPECT_LT(*volts, 1.5);
  }
  GTEST_LOG_(INFO) << "mask=" << gpu.thermalsMask << " hotspot="
                   << (temps->hotspot ? std::to_string(*temps->hotspot) : "n/a")
                   << " vram=" << (temps->vram ? std::to_string(*temps->vram) : "n/a");
  if (!temps->hotspot && !temps->vram)
    GTEST_SKIP() << "card exposes neither hotspot nor VRAM temperature";
  for (const auto &t : {temps->hotspot, temps->vram}) {
    if (t) {
      EXPECT_GT(*t, 0);
      EXPECT_LT(*t, 130);
    }
  }
}
