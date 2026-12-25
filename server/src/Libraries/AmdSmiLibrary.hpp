#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// AMD SMI defines, structs & typedefs, copied from amdsmi.h so that no ROCm
// headers are needed at build time; the library is resolved with dlopen.
#define AMDSMI_MAX_STRING_LENGTH 256
#define AMDSMI_MAX_NUM_FREQUENCIES 33
#define AMDSMI_STATUS_SUCCESS 0
#define AMDSMI_INIT_AMD_GPUS (1 << 1)
#define AMDSMI_MEM_TYPE_VRAM 0
#define AMDSMI_TEMP_CURRENT 0
#define AMDSMI_TEMPERATURE_TYPE_EDGE 0
#define AMDSMI_TEMPERATURE_TYPE_HOTSPOT 1
#define AMDSMI_TEMPERATURE_TYPE_VRAM 2
#define AMDSMI_CLK_TYPE_SYS 0
#define AMDSMI_CLK_TYPE_SOC 3
#define AMDSMI_CLK_TYPE_MEM 4

using amdsmi_status_t = int;
using amdsmi_temperature_type_t = int;
using amdsmi_temperature_metric_t = int;
using amdsmi_clk_type_t = int;
using amdsmi_memory_type_t = int;
using amdsmi_socket_handle = void *;
using amdsmi_processor_handle = void *;

struct amdsmi_version_t {
  uint32_t major, minor, release;
  const char *build;
};

union amdsmi_bdf_t {
  struct {
    uint64_t function_number : 3;
    uint64_t device_number : 5;
    uint64_t bus_number : 8;
    uint64_t domain_number : 48;
  } bdf;
  uint64_t as_uint;
};

struct amdsmi_asic_info_t {
  char market_name[AMDSMI_MAX_STRING_LENGTH];
  uint32_t vendor_id;
  char vendor_name[AMDSMI_MAX_STRING_LENGTH];
  uint32_t subvendor_id;
  uint64_t device_id;
  uint32_t rev_id;
  char asic_serial[AMDSMI_MAX_STRING_LENGTH];
  uint32_t oam_id;
  uint32_t num_of_compute_units;
  uint64_t target_graphics_version;
  uint32_t subsystem_id;
  uint64_t flags;
  uint32_t physical_acc_id;
  uint32_t chip_rev_id;
  uint32_t external_rev_id;
  uint32_t reserved[15];
};

struct amdsmi_board_info_t {
  char model_number[AMDSMI_MAX_STRING_LENGTH];
  char product_serial[AMDSMI_MAX_STRING_LENGTH];
  char fru_id[AMDSMI_MAX_STRING_LENGTH];
  char product_name[AMDSMI_MAX_STRING_LENGTH];
  char manufacturer_name[AMDSMI_MAX_STRING_LENGTH];
  uint64_t reserved[64];
};

struct amdsmi_engine_usage_t {
  uint32_t gfx_activity, umc_activity, mm_activity;
  uint32_t reserved[13];
};

struct amdsmi_power_info_t {
  uint64_t socket_power; // watts
  uint32_t current_socket_power, average_socket_power;
  uint64_t gfx_voltage, soc_voltage, mem_voltage;
  uint32_t power_limit, ubb_power;
  uint64_t reserved[18];
};

struct amdsmi_power_cap_info_t {
  uint64_t power_cap; // microwatts
  uint64_t default_power_cap, dpm_cap, min_power_cap, max_power_cap;
  uint64_t reserved[3];
};

struct amdsmi_frequencies_t {
  bool has_deep_sleep;
  uint32_t num_supported, current;
  uint64_t frequency[AMDSMI_MAX_NUM_FREQUENCIES];
};

class AmdSmiLibrary {
public:
  // returns nullptr when libamd_smi is unavailable or reports no devices;
  // the library stays loaded as long as any caller holds the handle
  static std::shared_ptr<AmdSmiLibrary> acquire();

  AmdSmiLibrary(const AmdSmiLibrary &) = delete;
  AmdSmiLibrary &operator=(const AmdSmiLibrary &) = delete;
  ~AmdSmiLibrary();

  // AMD SMI enumerates devices in its own order, so cards are matched by PCI
  // address
  bool getHandleByPciAddress(const std::string &pciAddress, amdsmi_processor_handle &handle);

  // returns the current frequency in MHz, or -1 when unsupported
  long long getCurrentClockMhz(amdsmi_processor_handle handle, amdsmi_clk_type_t clockType);

  //? Function pointers
  amdsmi_status_t (*amdsmi_init)(uint64_t) = nullptr;
  amdsmi_status_t (*amdsmi_shut_down)() = nullptr;
  amdsmi_status_t (*amdsmi_get_lib_version)(amdsmi_version_t *) = nullptr;
  amdsmi_status_t (*amdsmi_get_socket_handles)(uint32_t *, amdsmi_socket_handle *) = nullptr;
  amdsmi_status_t (*amdsmi_get_processor_handles)(amdsmi_socket_handle, uint32_t *,
                                                  amdsmi_processor_handle *) = nullptr;
  amdsmi_status_t (*amdsmi_get_gpu_device_bdf)(amdsmi_processor_handle, amdsmi_bdf_t *) = nullptr;
  amdsmi_status_t (*amdsmi_get_gpu_asic_info)(amdsmi_processor_handle,
                                              amdsmi_asic_info_t *) = nullptr;
  amdsmi_status_t (*amdsmi_get_gpu_board_info)(amdsmi_processor_handle,
                                               amdsmi_board_info_t *) = nullptr;
  amdsmi_status_t (*amdsmi_get_temp_metric)(amdsmi_processor_handle, amdsmi_temperature_type_t,
                                            amdsmi_temperature_metric_t, int64_t *) = nullptr;
  amdsmi_status_t (*amdsmi_get_gpu_activity)(amdsmi_processor_handle,
                                             amdsmi_engine_usage_t *) = nullptr;
  amdsmi_status_t (*amdsmi_get_clk_freq)(amdsmi_processor_handle, amdsmi_clk_type_t,
                                         amdsmi_frequencies_t *) = nullptr;
  amdsmi_status_t (*amdsmi_get_power_info)(amdsmi_processor_handle,
                                           amdsmi_power_info_t *) = nullptr;
  amdsmi_status_t (*amdsmi_get_power_cap_info)(amdsmi_processor_handle, uint32_t,
                                               amdsmi_power_cap_info_t *) = nullptr;
  amdsmi_status_t (*amdsmi_get_gpu_memory_total)(amdsmi_processor_handle, amdsmi_memory_type_t,
                                                 uint64_t *) = nullptr;
  amdsmi_status_t (*amdsmi_get_gpu_memory_usage)(amdsmi_processor_handle, amdsmi_memory_type_t,
                                                 uint64_t *) = nullptr;
  amdsmi_status_t (*amdsmi_get_gpu_pci_throughput)(amdsmi_processor_handle, uint64_t *, uint64_t *,
                                                   uint64_t *) = nullptr;

private:
  AmdSmiLibrary() = default;

  bool load();
  bool enumerateDevices();

  void *dlHandle = nullptr;
  bool initialized = false;
  std::vector<amdsmi_processor_handle> devices;
};
