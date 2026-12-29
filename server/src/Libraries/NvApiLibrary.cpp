#include "NvApiLibrary.hpp"

#include <array>
#include <charconv>
#include <cstdint>
#include <memory>
#include <optional>
#include <spdlog/spdlog.h>
#include <string>

#ifndef HWMON_NO_DLOPEN
#include <dlfcn.h>
#endif

namespace {

constexpr std::uint32_t QUERY_INITIALIZE = 0x0150e828;
constexpr std::uint32_t QUERY_UNLOAD = 0xd22bdd7e;
constexpr std::uint32_t QUERY_ENUM_PHYSICAL_GPUS = 0xe5ac921f;
constexpr std::uint32_t QUERY_GET_BUS_ID = 0x1be0b8e5;
constexpr std::uint32_t QUERY_THERMALS = 0x65fe3aad; // undocumented
constexpr std::uint32_t QUERY_VOLTAGE = 0x465f9bcf; // undocumented
constexpr unsigned int MAX_PHYSICAL_GPUS = 64;

// indices into NvApiThermals::values, found by reverse engineering
constexpr std::size_t THERMAL_HOTSPOT = 9;
constexpr std::size_t THERMAL_VRAM = 15;

using EnumGpusFn = NvApiStatus (*)(NvPhysicalGpuHandle *, std::uint32_t *);
using GetBusIdFn = NvApiStatus (*)(NvPhysicalGpuHandle, std::uint32_t *);
using ThermalsFn = NvApiStatus (*)(NvPhysicalGpuHandle, NvApiThermals *);
using VoltageFn = NvApiStatus (*)(NvPhysicalGpuHandle, NvApiVoltage *);
using VoidFn = NvApiStatus (*)();

std::weak_ptr<NvApiLibrary> instance;

NvApiThermals makeRequest(std::int32_t mask) {
  NvApiThermals request{};
  request.version = static_cast<std::uint32_t>(sizeof(NvApiThermals) | (2U << 16));
  request.mask = mask;
  return request;
}

} // namespace

std::shared_ptr<NvApiLibrary> NvApiLibrary::acquire() {
  if (auto existing = instance.lock())
    return existing;

#ifdef HWMON_NO_DLOPEN
  SPDLOG_DEBUG("NvAPI: dynamic loading disabled in this build");
  return nullptr;
#else
  auto library = std::shared_ptr<NvApiLibrary>(new NvApiLibrary());
  if (!library->load())
    return nullptr;

  instance = library;
  return library;
#endif
}

NvApiLibrary::~NvApiLibrary() {
#ifndef HWMON_NO_DLOPEN
  if (initialized) {
    if (auto *unload = reinterpret_cast<VoidFn>(queryInterface(QUERY_UNLOAD)))
      unload();
  }
  if (dlHandle != nullptr)
    dlclose(dlHandle);
#endif
}

#ifdef HWMON_NO_DLOPEN

bool NvApiLibrary::load() {
  return false;
}

#else

bool NvApiLibrary::load() {
  dlHandle = dlopen("libnvidia-api.so.1", RTLD_LAZY);
  if (dlHandle == nullptr) {
    SPDLOG_INFO("NvAPI: failed to load libnvidia-api.so.1, extra NVIDIA temperatures disabled: {}",
                dlerror());
    return false;
  }

  nvapiQueryInterface =
      reinterpret_cast<decltype(nvapiQueryInterface)>(dlsym(dlHandle, "nvapi_QueryInterface"));
  if (nvapiQueryInterface == nullptr) {
    SPDLOG_WARN("NvAPI: nvapi_QueryInterface not found");
    return false;
  }

  auto *initialize = reinterpret_cast<VoidFn>(queryInterface(QUERY_INITIALIZE));
  if (initialize == nullptr)
    return false;
  if (const NvApiStatus status = initialize(); status != 0) {
    SPDLOG_DEBUG("NvAPI: initialize failed with status {}", status);
    return false;
  }
  initialized = true;
  return true;
}

#endif // HWMON_NO_DLOPEN

void *NvApiLibrary::queryInterface(std::uint32_t id) const {
  if (nvapiQueryInterface == nullptr)
    return nullptr;
  void *fn = nvapiQueryInterface(id);
  if (fn == nullptr)
    SPDLOG_DEBUG("NvAPI: no interface for id {:#x}", id);
  return fn;
}

std::optional<std::uint32_t> NvApiLibrary::busFromPciAddress(const std::string &pciAddress) {
  // domain:bus:device.function, the bus is the second field
  const auto first = pciAddress.find(':');
  if (first == std::string::npos)
    return std::nullopt;
  const auto second = pciAddress.find(':', first + 1);
  if (second == std::string::npos)
    return std::nullopt;

  const char *begin = pciAddress.data() + first + 1;
  const char *end = pciAddress.data() + second;
  std::uint32_t bus = 0;
  const auto [ptr, ec] = std::from_chars(begin, end, bus, 16);
  if (ec != std::errc{} || ptr != end)
    return std::nullopt;
  return bus;
}

std::optional<int> NvApiLibrary::decodeTemperature(std::int32_t raw) {
  const int celsius = raw / 256;
  if (celsius <= 0 || celsius >= 255)
    return std::nullopt;
  return celsius;
}

std::optional<double> NvApiLibrary::decodeVoltage(std::uint32_t microvolts) {
  if (microvolts == 0)
    return std::nullopt;
  return static_cast<double>(microvolts) / 1'000'000.0;
}

NvApiTemperatures NvApiLibrary::decodeThermals(const NvApiThermals &thermals) {
  return {.hotspot = decodeTemperature(thermals.values[THERMAL_HOTSPOT]),
          .vram = decodeTemperature(thermals.values[THERMAL_VRAM])};
}

bool NvApiLibrary::findGpu(const std::string &pciAddress, NvApiGpu &gpu) {
  const auto bus = busFromPciAddress(pciAddress);
  auto *enumGpus = reinterpret_cast<EnumGpusFn>(queryInterface(QUERY_ENUM_PHYSICAL_GPUS));
  auto *getBusId = reinterpret_cast<GetBusIdFn>(queryInterface(QUERY_GET_BUS_ID));
  if (!bus || enumGpus == nullptr || getBusId == nullptr)
    return false;

  std::array<NvPhysicalGpuHandle, MAX_PHYSICAL_GPUS> handles{};
  std::uint32_t count = 0;
  if (enumGpus(handles.data(), &count) != 0)
    return false;

  for (std::uint32_t i = 0; i < count && i < handles.size(); ++i) {
    std::uint32_t id = 0;
    if (getBusId(handles[i], &id) != 0 || id != *bus)
      continue;

    std::int32_t mask = 0;
    if (!calculateThermalsMask(handles[i], mask))
      return false;
    gpu = {.handle = handles[i], .thermalsMask = mask};
    return true;
  }
  return false;
}

// The call fails once the mask asks for a sensor slot the card doesn't have,
// so the largest accepted contiguous mask is the one to use.
bool NvApiLibrary::calculateThermalsMask(NvPhysicalGpuHandle handle, std::int32_t &mask) const {
  auto *thermals = reinterpret_cast<ThermalsFn>(queryInterface(QUERY_THERMALS));
  if (thermals == nullptr)
    return false;

  NvApiThermals request = makeRequest(1);
  if (thermals(handle, &request) != 0)
    return false;

  for (int bit = 0; bit < 31; ++bit) {
    request.mask = static_cast<std::int32_t>(1U << bit);
    if (thermals(handle, &request) != 0) {
      mask = request.mask - 1;
      return true;
    }
  }
  return false;
}

std::optional<NvApiTemperatures> NvApiLibrary::readTemperatures(const NvApiGpu &gpu) {
  auto *thermals = reinterpret_cast<ThermalsFn>(queryInterface(QUERY_THERMALS));
  if (thermals == nullptr)
    return std::nullopt;

  NvApiThermals request = makeRequest(gpu.thermalsMask);
  if (thermals(gpu.handle, &request) != 0)
    return std::nullopt;
  return decodeThermals(request);
}

std::optional<double> NvApiLibrary::readCoreVoltage(const NvApiGpu &gpu) {
  auto *voltage = reinterpret_cast<VoltageFn>(queryInterface(QUERY_VOLTAGE));
  if (voltage == nullptr)
    return std::nullopt;

  NvApiVoltage request{};
  request.version = static_cast<std::uint32_t>(sizeof(NvApiVoltage) | (1U << 16));
  if (voltage(gpu.handle, &request) != 0)
    return std::nullopt;
  return decodeVoltage(request.valueMicrovolts);
}
