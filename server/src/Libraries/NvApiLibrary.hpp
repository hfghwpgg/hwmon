#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

// Minimal NvAPI binding for temperatures NVML doesn't expose (hotspot, VRAM).
// Everything goes through the undocumented thermals call that LACT also uses;
// the library (libnvidia-api.so.1) is resolved with dlopen at runtime.
using NvApiStatus = int;
using NvPhysicalGpuHandle = void *;

// layout of the undocumented thermals request, version = sizeof | (2 << 16)
struct NvApiThermals {
  std::uint32_t version;
  std::int32_t mask;
  std::array<std::int32_t, 40> values;
};

// layout of the undocumented voltage request, version = sizeof | (1 << 16)
struct NvApiVoltage {
  std::uint32_t version;
  std::uint32_t flags;
  std::array<std::uint32_t, 8> padding1;
  std::uint32_t valueMicrovolts;
  std::array<std::uint32_t, 8> padding2;
};

struct NvApiGpu {
  NvPhysicalGpuHandle handle = nullptr;
  std::int32_t thermalsMask = 0;
};

struct NvApiTemperatures {
  std::optional<int> hotspot;
  std::optional<int> vram;
};

class NvApiLibrary {
public:
  // returns nullptr when libnvidia-api is unavailable or fails to initialize
  static std::shared_ptr<NvApiLibrary> acquire();

  NvApiLibrary(const NvApiLibrary &) = delete;
  NvApiLibrary &operator=(const NvApiLibrary &) = delete;
  ~NvApiLibrary();

  // NvAPI identifies cards by PCI bus number only
  bool findGpu(const std::string &pciAddress, NvApiGpu &gpu);
  std::optional<NvApiTemperatures> readTemperatures(const NvApiGpu &gpu);
  // core voltage in volts, nullopt when the card doesn't report one
  std::optional<double> readCoreVoltage(const NvApiGpu &gpu);

  // "0000:06:00.0" -> 6
  static std::optional<std::uint32_t> busFromPciAddress(const std::string &pciAddress);
  // raw values are 8.8 fixed point; out-of-range values mean "no sensor"
  static std::optional<int> decodeTemperature(std::int32_t raw);
  // zero means the driver has no reading (e.g. idle or unsupported)
  static std::optional<double> decodeVoltage(std::uint32_t microvolts);
  static NvApiTemperatures decodeThermals(const NvApiThermals &thermals);

private:
  NvApiLibrary() = default;

  bool load();
  void *queryInterface(std::uint32_t id) const;
  bool calculateThermalsMask(NvPhysicalGpuHandle handle, std::int32_t &mask) const;

  void *dlHandle = nullptr;
  void *(*nvapiQueryInterface)(std::uint32_t) = nullptr;
  bool initialized = false;
};
