#include "AmdSmiLibrary.hpp"

#include <array>
#include <cstdint>
#include <format>
#include <memory>
#include <spdlog/spdlog.h>
#include <string>

#ifndef HWMON_NO_DLOPEN
#include <dlfcn.h>
#endif

namespace {
std::weak_ptr<AmdSmiLibrary> instance;
} // namespace

std::shared_ptr<AmdSmiLibrary> AmdSmiLibrary::acquire() {
  if (auto existing = instance.lock())
    return existing;

#ifdef HWMON_NO_DLOPEN
  SPDLOG_DEBUG("AMD SMI: dynamic loading disabled in this build");
  return nullptr;
#else
  auto library = std::shared_ptr<AmdSmiLibrary>(new AmdSmiLibrary());
  if (!library->load())
    return nullptr;

  instance = library;
  return library;
#endif
}

AmdSmiLibrary::~AmdSmiLibrary() {
#ifndef HWMON_NO_DLOPEN
  if (initialized && amdsmi_shut_down() != AMDSMI_STATUS_SUCCESS)
    SPDLOG_WARN("AMD SMI: failed to shut down");
  if (dlHandle != nullptr)
    dlclose(dlHandle);
#endif
}

#ifdef HWMON_NO_DLOPEN

bool AmdSmiLibrary::load() {
  return false;
}

#else

bool AmdSmiLibrary::load() {
  // the structs in the header follow the ABI of these major versions
  const std::array libAlts = {
      "/opt/rocm/lib/libamd_smi.so",
      "libamd_smi.so",
      "libamd_smi.so.27",
      "libamd_smi.so.26",
  };

  for (const auto &lib : libAlts) {
    dlHandle = dlopen(lib, RTLD_LAZY);
    if (dlHandle != nullptr)
      break;
  }
  if (dlHandle == nullptr) {
    SPDLOG_INFO("AMD SMI: failed to load libamd_smi.so, AMD GPUs will use sysfs: {}", dlerror());
    return false;
  }

  auto loadSymbol = [this](const char *symbolName) -> void * {
    void *symbol = dlsym(dlHandle, symbolName);
    const char *error = dlerror();
    if (error != nullptr) {
      SPDLOG_ERROR("AMD SMI: couldn't find function {}: {}", symbolName, error);
      return nullptr;
    }
    return symbol;
  };

#define LOAD_SYM(NAME)                                                                             \
  if ((NAME = reinterpret_cast<decltype(NAME)>(loadSymbol(#NAME))) == nullptr)                     \
  return false

  LOAD_SYM(amdsmi_init);
  LOAD_SYM(amdsmi_shut_down);
  LOAD_SYM(amdsmi_get_lib_version);
  LOAD_SYM(amdsmi_get_socket_handles);
  LOAD_SYM(amdsmi_get_processor_handles);
  LOAD_SYM(amdsmi_get_gpu_device_bdf);
  LOAD_SYM(amdsmi_get_gpu_asic_info);
  LOAD_SYM(amdsmi_get_gpu_board_info);
  LOAD_SYM(amdsmi_get_temp_metric);
  LOAD_SYM(amdsmi_get_gpu_activity);
  LOAD_SYM(amdsmi_get_clk_freq);
  LOAD_SYM(amdsmi_get_power_info);
  LOAD_SYM(amdsmi_get_power_cap_info);
  LOAD_SYM(amdsmi_get_gpu_memory_total);
  LOAD_SYM(amdsmi_get_gpu_memory_usage);
  LOAD_SYM(amdsmi_get_gpu_pci_throughput);

#undef LOAD_SYM

  if (amdsmi_init(AMDSMI_INIT_AMD_GPUS) != AMDSMI_STATUS_SUCCESS) {
    SPDLOG_DEBUG("AMD SMI: failed to initialize");
    return false;
  }
  initialized = true;

  amdsmi_version_t version{};
  if (amdsmi_get_lib_version(&version) != AMDSMI_STATUS_SUCCESS) {
    SPDLOG_WARN("AMD SMI: failed to get version");
    return false;
  }
  if (version.major < 26) {
    SPDLOG_WARN("AMD SMI: library version {}.{} is too old, 26 or newer is required", version.major,
                version.minor);
    return false;
  }

  if (!enumerateDevices()) {
    SPDLOG_DEBUG("AMD SMI: no devices reported");
    return false;
  }

  SPDLOG_INFO("AMD SMI: initialized (v{}.{}), {} device(s)", version.major, version.minor,
              devices.size());
  return true;
}

#endif // HWMON_NO_DLOPEN

bool AmdSmiLibrary::enumerateDevices() {
  uint32_t socketCount = 0;
  if (amdsmi_get_socket_handles(&socketCount, nullptr) != AMDSMI_STATUS_SUCCESS)
    return false;
  std::vector<amdsmi_socket_handle> sockets(socketCount);
  if (amdsmi_get_socket_handles(&socketCount, sockets.data()) != AMDSMI_STATUS_SUCCESS)
    return false;
  sockets.resize(socketCount);

  for (const auto socket : sockets) {
    uint32_t count = 0;
    if (amdsmi_get_processor_handles(socket, &count, nullptr) != AMDSMI_STATUS_SUCCESS)
      continue;
    const size_t offset = devices.size();
    devices.resize(offset + count);
    if (amdsmi_get_processor_handles(socket, &count, devices.data() + offset) !=
        AMDSMI_STATUS_SUCCESS)
      count = 0;
    devices.resize(offset + count);
  }

  return !devices.empty();
}

bool AmdSmiLibrary::getHandleByPciAddress(const std::string &pciAddress,
                                          amdsmi_processor_handle &handle) {
  for (const auto device : devices) {
    amdsmi_bdf_t id{};
    if (amdsmi_get_gpu_device_bdf(device, &id) != AMDSMI_STATUS_SUCCESS)
      continue;

    const auto candidate = std::format(
        "{:04x}:{:02x}:{:02x}.{:x}", uint64_t{id.bdf.domain_number}, uint64_t{id.bdf.bus_number},
        uint64_t{id.bdf.device_number}, uint64_t{id.bdf.function_number});
    if (candidate == pciAddress) {
      handle = device;
      return true;
    }
  }

  SPDLOG_DEBUG("AMD SMI: no device matches PCI address {}", pciAddress);
  return false;
}

long long AmdSmiLibrary::getCurrentClockMhz(amdsmi_processor_handle handle,
                                            amdsmi_clk_type_t clockType) {
  // current is (uint32_t)-1 while the clock domain is power gated, so
  // bound-check before indexing
  amdsmi_frequencies_t frequencies{};
  if (amdsmi_get_clk_freq(handle, clockType, &frequencies) != AMDSMI_STATUS_SUCCESS)
    return -1;
  if (frequencies.current >= frequencies.num_supported ||
      frequencies.num_supported > AMDSMI_MAX_NUM_FREQUENCIES)
    return -1;
  return static_cast<long long>(frequencies.frequency[frequencies.current] / 1'000'000);
}
