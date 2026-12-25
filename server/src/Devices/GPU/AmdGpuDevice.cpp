#include "AmdGpuDevice.hpp"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <iterator>
#include <memory>
#include <nlohmann/json.hpp>
#include <set>
#include <spdlog/spdlog.h>
#include <string>
#include <utility>

#include "Devices/Device.hpp"
#include "GpuDetector.hpp"
#include "Libraries/AmdSmiLibrary.hpp"
#include "Sensor/Sensor.hpp"
#include "Sensor/SensorType.hpp"
#include "Sensor/Source.hpp"
#include "Sensor/Transform.hpp"
#include "SharedHwmonParser.hpp"
#include "helpers.hpp"

namespace {
// AMD SMI marks unsupported readings with UINT16_MAX or UINT32_MAX
constexpr bool isAvailable(uint64_t value) {
  return value < UINT16_MAX;
}
} // namespace

AmdGpuDevice::AmdGpuDevice(GpuCardInfo card, std::set<std::filesystem::path> &hwmonPaths) :
    AmdGpuDevice(std::move(card), hwmonPaths, true) {}

AmdGpuDevice::AmdGpuDevice(GpuCardInfo card, std::set<std::filesystem::path> &hwmonPaths,
                           bool allowAmdSmi) :
    Device(card.cardPath.filename().string(), DeviceType::GPU),
    card(std::move(card)),
    hwmonPaths(hwmonPaths),
    allowAmdSmi(allowAmdSmi) {}

void AmdGpuDevice::initialize() {
  if (!card.hwmonPath.empty())
    hwmonPaths.erase(card.hwmonPath);

  if (allowAmdSmi && setupAmdSmi()) {
    addHwmonSensors(true);
    return;
  }

  name = sysfsName();
  setupSysfs();
  addHwmonSensors(false);
}

void AmdGpuDevice::read() {
  readAmdSmi();
  for (const auto &sensor : sensors) {
    sensor->updateValue();
  }
}

void AmdGpuDevice::resetReadings() {
  for (const auto &sensor : sensors) {
    sensor->resetReadings();
  }
}

nlohmann::json AmdGpuDevice::serialize() {
  nlohmann::json j;
  j["name"] = name;
  j["type"] = DeviceType::GPU;
  for (const auto &sensor : sensors) {
    j["sensors"].push_back(sensor->serialize());
  }
  return j;
}

// Returns the marketing name, falling back to the board's product name. Either
// query can succeed with an empty string, so treat empty as "not available".
std::string AmdGpuDevice::amdSmiName() const {
  const auto clean = [](const auto &buffer) {
    std::string value{buffer, strnlen(buffer, sizeof(buffer))};
    value = helpers::trim(value);
    return value == "N/A" ? std::string{} : value;
  };

  amdsmi_asic_info_t asic{};
  if (amdSmi->amdsmi_get_gpu_asic_info(amdSmiHandle, &asic) == AMDSMI_STATUS_SUCCESS) {
    if (std::string market = clean(asic.market_name); !market.empty())
      return market;
  }

  amdsmi_board_info_t board{};
  if (amdSmi->amdsmi_get_gpu_board_info(amdSmiHandle, &board) != AMDSMI_STATUS_SUCCESS)
    return {};
  return clean(board.product_name);
}

// Probes every metric once and only creates sensors for the ones the card
// answers
bool AmdGpuDevice::setupAmdSmi() {
  amdSmi = AmdSmiLibrary::acquire();
  if (amdSmi == nullptr)
    return false;

  if (!amdSmi->getHandleByPciAddress(card.pciAddress, amdSmiHandle)) {
    amdSmi.reset();
    return false;
  }

  name = amdSmiName();
  if (name.empty()) {
    SPDLOG_WARN("AMD SMI: failed to get device name for {}", card.pciAddress);
    name = sysfsName();
  }

  const auto addTemperature = [this](amdsmi_temperature_type_t type, const char *sensorName) {
    int64_t temp = 0;
    if (amdSmi->amdsmi_get_temp_metric(amdSmiHandle, type, AMDSMI_TEMP_CURRENT, &temp) !=
        AMDSMI_STATUS_SUCCESS)
      return static_cast<PushSource *>(nullptr);
    return Sensor::addPushSensor<ScaleTransform>(
        sensors, {.name = sensorName, .type = SensorType::TEMPERATURE, .rawDivider = 1}, name);
  };
  amdSmiSensors.temp_edge = addTemperature(AMDSMI_TEMPERATURE_TYPE_EDGE, "GPU core");
  amdSmiSensors.temp_junction = addTemperature(AMDSMI_TEMPERATURE_TYPE_HOTSPOT, "GPU hotspot");
  amdSmiSensors.temp_vram = addTemperature(AMDSMI_TEMPERATURE_TYPE_VRAM, "GPU memory");

  amdsmi_engine_usage_t usage{};
  if (amdSmi->amdsmi_get_gpu_activity(amdSmiHandle, &usage) == AMDSMI_STATUS_SUCCESS) {
    if (isAvailable(usage.gfx_activity)) {
      amdSmiSensors.gpuBusy = Sensor::addPushSensor<ScaleTransform>(
          sensors, {.name = "GPU utilization", .type = SensorType::UTILIZATION}, name);
    }
    if (isAvailable(usage.umc_activity)) {
      amdSmiSensors.memBusy = Sensor::addPushSensor<ScaleTransform>(
          sensors, {.name = "VRAM utilization", .type = SensorType::UTILIZATION}, name);
    }
  }

  const auto addClock = [this](amdsmi_clk_type_t type, const char *sensorName) {
    if (amdSmi->getCurrentClockMhz(amdSmiHandle, type) < 0)
      return static_cast<PushSource *>(nullptr);
    return Sensor::addPushSensor<ScaleTransform>(
        sensors, {.name = sensorName, .type = SensorType::FREQUENCY, .rawDivider = 1}, name);
  };
  amdSmiSensors.sclk = addClock(AMDSMI_CLK_TYPE_SYS, "GPU core");
  amdSmiSensors.socclk = addClock(AMDSMI_CLK_TYPE_SOC, "GPU SoC");
  amdSmiSensors.mclk = addClock(AMDSMI_CLK_TYPE_MEM, "GPU memory");

  amdsmi_power_info_t powerInfo{};
  if (amdSmi->amdsmi_get_power_info(amdSmiHandle, &powerInfo) == AMDSMI_STATUS_SUCCESS &&
      isAvailable(powerInfo.socket_power)) {
    amdSmiSensors.power = Sensor::addPushSensor<ScaleTransform>(sensors,
                                                                {
                                                                    .name = "GPU power draw",
                                                                    .type = SensorType::POWER,
                                                                    .rawDivider = 1, // watts
                                                                    .aggregateData = true,
                                                                    .isPrimary = true,
                                                                },
                                                                name);
  }

  amdsmi_power_cap_info_t capInfo{};
  if (amdSmi->amdsmi_get_power_cap_info(amdSmiHandle, 0, &capInfo) == AMDSMI_STATUS_SUCCESS) {
    amdSmiSensors.powerCap = Sensor::addPushSensor<ScaleTransform>(
        sensors, {.name = "GPU power cap", .type = SensorType::POWER}, name);
  }

  uint64_t vram = 0;
  if (amdSmi->amdsmi_get_gpu_memory_total(amdSmiHandle, AMDSMI_MEM_TYPE_VRAM, &vram) ==
      AMDSMI_STATUS_SUCCESS) {
    amdSmiSensors.vramTotal = Sensor::addPushSensor<ScaleTransform>(
        sensors, {.name = "GPU total memory", .type = SensorType::MEMORY}, name);
  }
  if (amdSmi->amdsmi_get_gpu_memory_usage(amdSmiHandle, AMDSMI_MEM_TYPE_VRAM, &vram) ==
      AMDSMI_STATUS_SUCCESS) {
    amdSmiSensors.vramUsed = Sensor::addPushSensor<ScaleTransform>(sensors,
                                                                   {
                                                                       .name = "GPU used memory",
                                                                       .type = SensorType::MEMORY,
                                                                       .rawDivider = 0,
                                                                       .aggregateData = true,
                                                                       .isPrimary = true,
                                                                   },
                                                                   name);
  }

  uint64_t tx = 0;
  uint64_t rx = 0;
  if (amdSmi->amdsmi_get_gpu_pci_throughput(amdSmiHandle, &tx, &rx, nullptr) ==
      AMDSMI_STATUS_SUCCESS) {
    amdSmiSensors.pcieTx = Sensor::addPushSensor<ScaleTransform>(
        sensors, {.name = "pcie_tx", .type = SensorType::THROUGHPUT}, name);
    amdSmiSensors.pcieRx = Sensor::addPushSensor<ScaleTransform>(
        sensors, {.name = "pcie_rx", .type = SensorType::THROUGHPUT}, name);
  }

  SPDLOG_INFO("using AMD SMI for {} ({})", name, card.pciAddress);
  return true;
}

void AmdGpuDevice::readAmdSmi() {
  if (amdSmi == nullptr)
    return;

  const auto readTemperature = [this](PushSource *sensor, amdsmi_temperature_type_t type) {
    int64_t temp = 0;
    if (sensor != nullptr && amdSmi->amdsmi_get_temp_metric(amdSmiHandle, type, AMDSMI_TEMP_CURRENT,
                                                            &temp) == AMDSMI_STATUS_SUCCESS)
      sensor->setValue(static_cast<double>(temp)); // degrees Celsius
  };
  readTemperature(amdSmiSensors.temp_edge, AMDSMI_TEMPERATURE_TYPE_EDGE);
  readTemperature(amdSmiSensors.temp_junction, AMDSMI_TEMPERATURE_TYPE_HOTSPOT);
  readTemperature(amdSmiSensors.temp_vram, AMDSMI_TEMPERATURE_TYPE_VRAM);

  if (amdSmiSensors.gpuBusy != nullptr || amdSmiSensors.memBusy != nullptr) {
    amdsmi_engine_usage_t usage{};
    if (amdSmi->amdsmi_get_gpu_activity(amdSmiHandle, &usage) == AMDSMI_STATUS_SUCCESS) {
      if (amdSmiSensors.gpuBusy != nullptr && isAvailable(usage.gfx_activity))
        amdSmiSensors.gpuBusy->setValue(usage.gfx_activity);
      if (amdSmiSensors.memBusy != nullptr && isAvailable(usage.umc_activity))
        amdSmiSensors.memBusy->setValue(usage.umc_activity);
    }
  }

  const auto readClock = [this](PushSource *sensor, amdsmi_clk_type_t type) {
    if (sensor == nullptr)
      return;
    const long long clock = amdSmi->getCurrentClockMhz(amdSmiHandle, type);
    if (clock >= 0)
      sensor->setValue(clock);
  };
  readClock(amdSmiSensors.sclk, AMDSMI_CLK_TYPE_SYS);
  readClock(amdSmiSensors.socclk, AMDSMI_CLK_TYPE_SOC);
  readClock(amdSmiSensors.mclk, AMDSMI_CLK_TYPE_MEM);

  if (amdSmiSensors.power != nullptr) {
    amdsmi_power_info_t powerInfo{};
    if (amdSmi->amdsmi_get_power_info(amdSmiHandle, &powerInfo) == AMDSMI_STATUS_SUCCESS &&
        isAvailable(powerInfo.socket_power))
      amdSmiSensors.power->setValue(static_cast<double>(powerInfo.socket_power)); // watts
  }

  if (amdSmiSensors.powerCap != nullptr) {
    amdsmi_power_cap_info_t capInfo{};
    if (amdSmi->amdsmi_get_power_cap_info(amdSmiHandle, 0, &capInfo) == AMDSMI_STATUS_SUCCESS)
      amdSmiSensors.powerCap->setValue(static_cast<double>(capInfo.power_cap)); // microwatts
  }

  if (amdSmiSensors.vramTotal != nullptr) {
    uint64_t total = 0;
    if (amdSmi->amdsmi_get_gpu_memory_total(amdSmiHandle, AMDSMI_MEM_TYPE_VRAM, &total) ==
        AMDSMI_STATUS_SUCCESS)
      amdSmiSensors.vramTotal->setValue(static_cast<double>(total));
  }

  if (amdSmiSensors.vramUsed != nullptr) {
    uint64_t used = 0;
    if (amdSmi->amdsmi_get_gpu_memory_usage(amdSmiHandle, AMDSMI_MEM_TYPE_VRAM, &used) ==
        AMDSMI_STATUS_SUCCESS)
      amdSmiSensors.vramUsed->setValue(static_cast<double>(used));
  }

  if (amdSmiSensors.pcieTx != nullptr) {
    uint64_t tx = 0;
    uint64_t rx = 0;
    if (amdSmi->amdsmi_get_gpu_pci_throughput(amdSmiHandle, &tx, &rx, nullptr) ==
        AMDSMI_STATUS_SUCCESS) {
      amdSmiSensors.pcieTx->setValue(static_cast<double>(tx));
      amdSmiSensors.pcieRx->setValue(static_cast<double>(rx));
    }
  }
}

// amdgpu exposes utilization and VRAM usage outside of hwmon, as plain
// integers under the DRM device directory
void AmdGpuDevice::setupSysfs() {
  addSysfsSensor(sensors, card.devicePath / "gpu_busy_percent", "GPU utilization",
                 SensorType::UTILIZATION, 1);
  addSysfsSensor(sensors, card.devicePath / "mem_busy_percent", "VRAM utilization",
                 SensorType::UTILIZATION, 1);
  addSysfsSensor(sensors, card.devicePath / "mem_info_vram_used", "GPU memory", SensorType::MEMORY,
                 1, true, true);
  addSysfsSensor(sensors, card.devicePath / "mem_info_vram_total", "GPU total memory",
                 SensorType::MEMORY, 1, false, false);

  if (sensors.empty() && card.hwmonPath.empty()) {
    SPDLOG_WARN("{}: no readable metrics found", card.devicePath.string());
    return;
  }
  SPDLOG_INFO("using amdgpu sysfs for {}", name);
}

void AmdGpuDevice::addHwmonSensors(bool onlyUncoveredMetrics) {
  if (card.hwmonPath.empty())
    return;

  auto availableSensors = SharedHwmonParser::parseHwmonDirectory(card.hwmonPath);

  if (onlyUncoveredMetrics) {
    for (auto it = availableSensors.begin(); it != availableSensors.end();) {
      const SensorType type = Sensor::deduceSensorType(it->first);
      const bool keep = type == SensorType::FAN_SPEED || type == SensorType::VOLTAGE;
      it = keep ? std::next(it) : availableSensors.erase(it);
    }
  }

  SharedHwmonParser::createSensors(card.hwmonPath, availableSensors, sensors, name);
}

void AmdGpuDevice::addSysfsSensor(helpers::SensorVec &sensors, const std::filesystem::path &path,
                                  const std::string &sensorName, SensorType type,
                                  unsigned int divider, bool aggregateData, bool isPrimary) {
  if (!std::filesystem::exists(path))
    return;

  Sensor::makeFileSensor<ScaleTransform>(sensors, path,
                                         {
                                             .name = sensorName,
                                             .type = type,
                                             .rawDivider = divider,
                                             .aggregateData = aggregateData,
                                             .isPrimary = isPrimary,
                                         },
                                         name);
}

std::string AmdGpuDevice::sysfsName() const {
  return std::format("AMD GPU ({:04x}:{:04x})", card.vendorId, card.deviceId);
}
