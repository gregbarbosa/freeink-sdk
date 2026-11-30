#pragma once
// Host stub for test_sdmmc_hold: only what SdmmcBlockDevice.cpp reads.
#include <cstdint>
#define FREEINK_SD_SDMMC 1
#define USE_BLOCK_DEVICE_INTERFACE 1
#define FREEINK_DEVICE_METALIO_EINK4 0
namespace BoardConfig {
struct SdmmcPins {
  int8_t clk = 1, cmd = 2, d0 = 3, d1 = -1, d2 = -1, d3 = -1;
  uint8_t busWidth = 1;
};
struct Profile {
  SdmmcPins sdmmc;
  struct {
    int8_t powerEnable = -1;
    bool powerCycleOnMount = false, powerActiveHigh = true;
  } sd;
};
inline Profile ACTIVE;
}  // namespace BoardConfig
