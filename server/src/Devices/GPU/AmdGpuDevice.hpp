#pragma once
#include <cstdint>
#include <filesystem>
#include <memory>
#include <nlohmann/json_fwd.hpp>
#include <set>

#include "Devices/Device.hpp"
#include "GpuDetector.hpp"
#include "Libraries/AmdSmiLibrary.hpp"
#include "Sensor/Source.hpp"
#include "helpers.hpp"

class AmdGpuDevice : public Device {
public:
  // hwmonPaths is the set Runner hands out; the card's own hwmon directory is
  // removed from it so it doesn't show up again as a GeneralDevice
  AmdGpuDevice(GpuCardInfo card, std::set<std::filesystem::path> &hwmonPaths);
  // allowAmdSmi = false forces the sysfs backend, used by the tests
  AmdGpuDevice(GpuCardInfo card, std::set<std::filesystem::path> &hwmonPaths, bool allowAmdSmi);

  void initialize() override;
  void read() override;
  void resetReadings() override;
  nlohmann::json serialize() override;

private:
  // AMD SMI reports everything through library calls, so each metric gets a
  // SourcePush; a null pointer means the card doesn't support that metric
  struct AmdSmiSensors {
    PushSource *temp_edge = nullptr;
    PushSource *temp_junction = nullptr;
    PushSource *temp_vram = nullptr;
    PushSource *gpuBusy = nullptr;
    PushSource *memBusy = nullptr;
    PushSource *sclk = nullptr;
    PushSource *socclk = nullptr;
    PushSource *mclk = nullptr;
    PushSource *power = nullptr;
    PushSource *powerCap = nullptr;
    PushSource *vramTotal = nullptr;
    PushSource *vramUsed = nullptr;
    PushSource *pcieTx = nullptr;
    PushSource *pcieRx = nullptr;
  };

  const GpuCardInfo card;
  std::set<std::filesystem::path> &hwmonPaths;
  const bool allowAmdSmi;

  std::shared_ptr<AmdSmiLibrary> amdSmi;
  amdsmi_processor_handle amdSmiHandle = nullptr;
  AmdSmiSensors amdSmiSensors;

  bool setupAmdSmi();
  [[nodiscard]] std::string amdSmiName() const;
  void setupSysfs();
  void readAmdSmi();

  // adds the card's hwmon sensors; when onlyUncoveredMetrics is set, only the
  // readings AMD SMI doesn't provide (fan speed, voltage) are added
  void addHwmonSensors(bool onlyUncoveredMetrics);
  void addSysfsSensor(helpers::SensorVec &sensors, const std::filesystem::path &path,
                      const std::string &sensorName, SensorType type, unsigned int divider,
                      bool aggregateData = true, bool isPrimary = false);
  [[nodiscard]] std::string sysfsName() const;
};
