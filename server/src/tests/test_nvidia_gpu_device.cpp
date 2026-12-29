#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <unistd.h>

#include "../Devices/GPU/GpuDetector.hpp"
#include "../Devices/GPU/NvidiaGpuDevice.hpp"
#include "../Sensor/SensorType.hpp"

namespace fs = std::filesystem;

namespace {

class NvidiaGpuDeviceTest : public ::testing::Test {
protected:
  void SetUp() override {
    static std::atomic<unsigned> counter{0};
    root = fs::temp_directory_path() / ("nvidia_gpu_device_test_" + std::to_string(::getpid()) +
                                        "_" + std::to_string(counter.fetch_add(1)));
    devicePath = root / "0000:06:00.0";
    hwmonPath = devicePath / "hwmon" / "hwmon2";
    fs::create_directories(hwmonPath);
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(root, ec);
  }

  static void writeFile(const fs::path &path, const std::string &contents) {
    std::ofstream f{path, std::ios::trunc};
    f << contents;
  }

  GpuCardInfo card() {
    return GpuCardInfo{.cardPath = root / "card0",
                       .devicePath = devicePath,
                       .hwmonPath = hwmonPath,
                       .pciAddress = "0000:06:00.0",
                       .driver = "nouveau",
                       .vendorId = PCI_VENDOR_NVIDIA,
                       .deviceId = 0x2484};
  }

  static nlohmann::json findSensor(const nlohmann::json &sensors, const std::string &name) {
    for (const auto &s : sensors) {
      if (s.value("name", std::string{}) == name)
        return s;
    }
    return nlohmann::json{};
  }

  fs::path root;
  fs::path devicePath;
  fs::path hwmonPath;
};

// first NVIDIA card in the real system, or false
bool findRealNvidiaCard(GpuCardInfo &out) {
  for (auto &card : GpuDetector::detect("/sys/class/drm")) {
    if (card.vendorId == PCI_VENDOR_NVIDIA) {
      out = card;
      return true;
    }
  }
  return false;
}

} // namespace

// exercises the hwmon fallback (nouveau); NVML/NvAPI need real hardware
TEST_F(NvidiaGpuDeviceTest, ReadsHwmonSensorsWithoutNvml) {
  writeFile(hwmonPath / "temp1_label", "GPU core");
  writeFile(hwmonPath / "temp1_input", "52000");
  writeFile(hwmonPath / "fan1_input", "900");

  std::set<fs::path> hwmonPaths{hwmonPath};
  NvidiaGpuDevice device{card(), hwmonPaths, false};
  device.initialize();
  device.read();

  const nlohmann::json j = device.serialize();
  EXPECT_EQ(j["type"].get<int>(), static_cast<int>(DeviceType::GPU));
  EXPECT_EQ(j["name"], "NVIDIA GPU (10de:2484)");
  EXPECT_DOUBLE_EQ(findSensor(j["sensors"], "GPU core")["readings"]["value"].get<double>(), 52.0);
  EXPECT_DOUBLE_EQ(findSensor(j["sensors"], "fan1")["readings"]["value"].get<double>(), 900.0);
}

TEST_F(NvidiaGpuDeviceTest, ClaimsItsHwmonPath) {
  writeFile(hwmonPath / "temp1_input", "52000");

  std::set<fs::path> hwmonPaths{hwmonPath};
  NvidiaGpuDevice device{card(), hwmonPaths, false};
  device.initialize();

  EXPECT_TRUE(hwmonPaths.empty());
}

TEST_F(NvidiaGpuDeviceTest, DisabledNvmlAddsNoNvApiTemperatures) {
  std::set<fs::path> hwmonPaths{hwmonPath};
  NvidiaGpuDevice device{card(), hwmonPaths, false};
  device.initialize();
  device.read();

  const nlohmann::json j = device.serialize();
  EXPECT_FALSE(j.contains("sensors"));
}

TEST_F(NvidiaGpuDeviceTest, SurvivesCardWithoutAnyMetrics) {
  GpuCardInfo bare = card();
  bare.hwmonPath.clear();

  std::set<fs::path> hwmonPaths{};
  NvidiaGpuDevice device{bare, hwmonPaths, false};
  device.initialize();
  EXPECT_NO_THROW(device.read());
}

TEST(NvidiaGpuDeviceHardware, ExposesNvmlAndExtraTemperatures) {
  GpuCardInfo real;
  if (!findRealNvidiaCard(real))
    GTEST_SKIP() << "no NVIDIA GPU present";

  std::set<fs::path> hwmonPaths;
  NvidiaGpuDevice device{real, hwmonPaths};
  device.initialize();
  device.read();

  const nlohmann::json j = device.serialize();
  if (!j.contains("sensors"))
    GTEST_SKIP() << "NVML unavailable";

  const auto core = [&](const std::string &n) {
    for (const auto &s : j["sensors"]) {
      if (s.value("name", std::string{}) == n &&
          s["type"].get<int>() == static_cast<int>(SensorType::TEMPERATURE))
        return s;
    }
    return nlohmann::json{};
  };

  for (const auto &sensor : j["sensors"]) {
    if (sensor.value("name", std::string{}) == "GPU core voltage") {
      EXPECT_EQ(sensor["type"].get<int>(), static_cast<int>(SensorType::VOLTAGE));
      const double v = sensor["readings"]["value"].get<double>();
      EXPECT_GT(v, 0.3);
      EXPECT_LT(v, 1.5);
    }
  }

  const auto coreTemp = core("GPU core");
  ASSERT_FALSE(coreTemp.empty());
  const double base = coreTemp["readings"]["value"].get<double>();

  // extra temperatures are optional per card, but when present must be sane
  for (const char *n : {"GPU hotspot", "GPU memory"}) {
    const auto t = core(n);
    if (t.empty())
      continue;
    const double v = t["readings"]["value"].get<double>();
    EXPECT_GT(v, 0.0) << n;
    EXPECT_LT(v, 130.0) << n;
    EXPECT_LT(std::abs(v - base), 60.0) << n;
  }
}
