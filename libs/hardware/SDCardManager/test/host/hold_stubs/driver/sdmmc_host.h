#pragma once
// Fake card for test_sdmmc_hold: sectors in a map, every write command logged in order.
#include <cstdint>
#include <cstring>
#include <map>
#include <vector>
using esp_err_t = int;
constexpr esp_err_t ESP_OK = 0, ESP_FAIL = -1;
inline const char* esp_err_to_name(esp_err_t) { return "err"; }
constexpr int SDMMC_FREQ_DEFAULT = 20000, SDMMC_FREQ_HIGHSPEED = 40000;
constexpr unsigned SDMMC_SLOT_FLAG_INTERNAL_PULLUP = 1;
struct sdmmc_cid_t {
  char name[8];
  int mfg_id, oem_id, revision, date;
};
struct sdmmc_csd_t {
  uint32_t capacity;
};
struct sdmmc_card_t {
  sdmmc_cid_t cid;
  sdmmc_csd_t csd;
  int log_bus_width, max_freq_khz, real_freq_khz;
};
struct sdmmc_host_t {
  int slot;
  int max_freq_khz;
};
struct sdmmc_slot_config_t {
  int width, clk, cmd, d0, d1, d2, d3;
  unsigned flags;
};
#define SDMMC_HOST_DEFAULT() sdmmc_host_t{1, 20000}
#define SDMMC_SLOT_CONFIG_DEFAULT() sdmmc_slot_config_t{}
inline esp_err_t sdmmc_host_init() { return ESP_OK; }
inline esp_err_t sdmmc_host_init_slot(int, const sdmmc_slot_config_t*) { return ESP_OK; }
inline esp_err_t sdmmc_host_deinit() { return ESP_OK; }
namespace fakeCard {
inline std::map<uint32_t, std::vector<uint8_t>> sectors;
struct Cmd {
  uint32_t first;
  size_t count;
};
inline std::vector<Cmd> log;
inline std::vector<uint32_t> sectorOrder;  // every sector written, in card order
inline size_t failAfterCmds = SIZE_MAX;
}  // namespace fakeCard
inline esp_err_t sdmmc_card_init(const sdmmc_host_t*, sdmmc_card_t* card) {
  card->csd.capacity = 4096;
  return ESP_OK;
}
inline esp_err_t sdmmc_read_sectors(sdmmc_card_t*, void* dst, uint32_t first, size_t n) {
  for (size_t i = 0; i < n; i++) {
    auto it = fakeCard::sectors.find(first + i);
    if (it == fakeCard::sectors.end())
      memset(static_cast<uint8_t*>(dst) + i * 512, 0, 512);
    else
      memcpy(static_cast<uint8_t*>(dst) + i * 512, it->second.data(), 512);
  }
  return ESP_OK;
}
inline esp_err_t sdmmc_write_sectors(sdmmc_card_t*, const void* src, uint32_t first, size_t n) {
  if (fakeCard::log.size() >= fakeCard::failAfterCmds) return ESP_FAIL;
  fakeCard::log.push_back({first, n});
  for (size_t i = 0; i < n; i++) {
    const auto* p = static_cast<const uint8_t*>(src) + i * 512;
    fakeCard::sectors[first + i].assign(p, p + 512);
    fakeCard::sectorOrder.push_back(first + i);
  }
  return ESP_OK;
}
