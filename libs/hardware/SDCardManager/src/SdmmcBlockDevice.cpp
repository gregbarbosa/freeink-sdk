#include "SdmmcBlockDevice.h"

#if FREEINK_SD_SDMMC

#include <Arduino.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "esp_heap_caps.h"
#include "sdmmc_cmd.h"

// Data clock. SDMMC_FREQ_DEFAULT is 20 MHz in esp-idf (sd_protocol_types.h); the OEM firmware
// runs the card at 40 MHz high speed (SDMMC_FREQ_HIGHSPEED, switched with CMD6 inside
// sdmmc_card_init). If a card or socket fails the sector-0 check at high speed, the last two
// mount attempts fall back to 20 MHz. Measured on the X4 Pro (SpeedInk SDBENCH): sequential
// reads 2.0 -> 3.5 MB/s, small-file create/write/close 13.8 -> 9.8 ms.
// PSRAM read cache size in KiB (0 disables). Allocation failure, or a board without PSRAM,
// leaves the cache off and every read goes to the card as before.
#ifndef FREEINK_SDMMC_CACHE_KB
#define FREEINK_SDMMC_CACHE_KB 1024
#endif

#ifndef FREEINK_SDMMC_FREQ_KHZ
#define FREEINK_SDMMC_FREQ_KHZ SDMMC_FREQ_HIGHSPEED
#endif

namespace freeink {

bool SdmmcBlockDevice::begin(const BoardConfig::SdmmcPins& pins) {
  _readError = false;
  _beginError = BeginError::Unknown;
  if (pins.busWidth == 0) return false;
  // The sleep path may hold the bus pads (Picco); a held pad ignores the slot setup.
  for (const int8_t pin : {pins.clk, pins.cmd, pins.d0, pins.d1, pins.d2, pins.d3}) {
    if (pin >= 0) gpio_hold_dis(static_cast<gpio_num_t>(pin));
  }

#if FREEINK_DEVICE_METALIO_EINK4
  if (BoardConfig::isMetalioEInk4()) {
    // Vendor InitializeSdCard(): DAT3/CD must stay high during CMD0 even in
    // 1-bit mode. GPIO46 has a reset pull-down and isn't touched by the slot
    // driver when d3 is NC. Keep it INPUT, never add it as an SDMMC output.
    gpio_hold_dis(static_cast<gpio_num_t>(metalio::SD_DAT3_GPIO));
    gpio_config_t dat3 = {};
    dat3.pin_bit_mask = uint64_t(1) << metalio::SD_DAT3_GPIO;
    dat3.mode = GPIO_MODE_INPUT;
    dat3.pull_up_en = GPIO_PULLUP_ENABLE;
    dat3.pull_down_en = GPIO_PULLDOWN_DISABLE;
    dat3.intr_type = GPIO_INTR_DISABLE;
    const esp_err_t err = gpio_config(&dat3);
    if (err != ESP_OK) {
      if (Serial) Serial.printf("[%lu] [SD] Metalio DAT3 pull-up failed: %s\n", millis(), esp_err_to_name(err));
      return false;
    }
    delay(1);
    if (Serial)
      Serial.printf("[%lu] [SD] Metalio DAT3/CD GPIO46=%d (expected 1)\n", millis(),
                    gpio_get_level(static_cast<gpio_num_t>(metalio::SD_DAT3_GPIO)));
  }
#endif

  // Host config matches the OEM (recovered from app1's mountSD via Ghidra): full
  // default capability flags (0x37) with the actual width selected via slot.width
  // only, and the data clock at 40 MHz. The read timeouts we chased earlier were a
  // mount-sequencing problem, not a clock-margin one — see the retry loop below.
  sdmmc_host_t host = SDMMC_HOST_DEFAULT();
  host.max_freq_khz = FREEINK_SDMMC_FREQ_KHZ;  // 40 MHz (SDMMC_FREQ_DEFAULT is 20 MHz)

  // Slot pin map. The ESP32-S3 routes SDMMC through the GPIO matrix, so the data
  // and clock/command lines are assignable (unlike the classic ESP32's fixed slot).
  sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
  slot.width = pins.busWidth;
  slot.clk = static_cast<gpio_num_t>(pins.clk);
  slot.cmd = static_cast<gpio_num_t>(pins.cmd);
  slot.d0 = static_cast<gpio_num_t>(pins.d0);
  slot.d1 = static_cast<gpio_num_t>(pins.d1);
  slot.d2 = static_cast<gpio_num_t>(pins.d2);
  slot.d3 = static_cast<gpio_num_t>(pins.d3);
  slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

  if (sdmmc_host_init() != ESP_OK) return false;
  if (sdmmc_host_init_slot(host.slot, &slot) != ESP_OK) {
    sdmmc_host_deinit();
    return false;
  }

  // NOTE: we used to force gpio_pullup_en() on CMD/DAT0 here (the slot's
  // INTERNAL_PULLUP flag doesn't always engage on GPIO-matrix SDMMC pins). It proved
  // redundant once the GPIO5 power-cycle below was in place — old-batch units mount
  // fine without it — and it deviated from the OEM (slot flag only), a suspected
  // cause of "no card in" on newer socket revisions. Removed.

  auto* card = static_cast<sdmmc_card_t*>(malloc(sizeof(sdmmc_card_t)));
  if (!card) {
    sdmmc_host_deinit();
    return false;
  }
  // SD power/enable pin (sd.powerEnable: GPIO5 on X4 Pro, GPIO6 on X4C).
  // OEM mountSD pulses it
  // HIGH→LOW before each attempt and runs the card with the pin held LOW; it is an
  // active-LOW enable that gates the card's data path, not a one-shot rail. Confirmed
  // on hardware: pulsing then holding LOW mounts reliably, whereas driving it HIGH
  // after init breaks every block read with 0x107.
  const int8_t sdPwr = BoardConfig::ACTIVE.sd.powerEnable;
  if (sdPwr >= 0) {
    gpio_hold_dis(static_cast<gpio_num_t>(sdPwr));
    pinMode(sdPwr, OUTPUT);
  }
  // Keep one DMA-capable bounce buffer for all block I/O. SdFat's own cache may
  // live in PSRAM / at an unaligned address, while native SDMMC requires an
  // internal-RAM DMA buffer. Limiting each transfer to eight sectors keeps the
  // buffer bounded at 4 KiB and avoids heap churn in the USB-MSC callbacks.
  _dmaBuffer =
      static_cast<uint8_t*>(heap_caps_malloc(kSectorSize * kMaxTransferSectors, MALLOC_CAP_DMA | MALLOC_CAP_8BIT));
  if (!_dmaBuffer) {
    free(card);
    sdmmc_host_deinit();
    return false;
  }

  // Retry the WHOLE mount — init AND a real sector-0 read — power-cycling the
  // configured gate before
  // each attempt, mirroring the OEM mountSD. Retrying only card_init leaves SdFat's
  // first (un-retried) block read to hit a still-marginal data path and fail with
  // 0x107; validating a real read here means _card is only published once genuine
  // block I/O works, and the gate is left in the exact LOW state that read succeeded under.
  esp_err_t mountErr = ESP_FAIL;
  bool lastFailureWasCardInit = false;
  for (int attempt = 0; attempt < 4; attempt++) {
    if (sdPwr >= 0 && BoardConfig::ACTIVE.sd.powerCycleOnMount) {
      digitalWrite(sdPwr, HIGH);
      delay(80);
      digitalWrite(sdPwr, LOW);  // run with the enable held LOW
      delay(120);
    } else if (sdPwr >= 0) {
      digitalWrite(sdPwr, BoardConfig::ACTIVE.sd.powerActiveHigh ? HIGH : LOW);  // keep the rail on
    }
    host.max_freq_khz =
        (attempt >= 2 && FREEINK_SDMMC_FREQ_KHZ > SDMMC_FREQ_DEFAULT) ? SDMMC_FREQ_DEFAULT : FREEINK_SDMMC_FREQ_KHZ;
    esp_err_t e = sdmmc_card_init(&host, card);
    if (e != ESP_OK && card->csd.capacity == 0) {
      mountErr = e;  // failed before CSD — nothing to read; power-cycle and retry
      lastFailureWasCardInit = true;
      continue;
    }
    // CSD is valid (capacity known); prove real block I/O before committing.
    e = sdmmc_read_sectors(card, _dmaBuffer, 0, 1);
    mountErr = e;
    lastFailureWasCardInit = false;
    if (e == ESP_OK) break;
  }
  if (mountErr != ESP_OK) {
    _beginError = lastFailureWasCardInit ? BeginError::CardNotDetected : BeginError::CardCommunicationFailure;
    if (Serial) Serial.printf("[%lu] [SD] SDMMC mount failed after retries: %s\n", millis(), esp_err_to_name(mountErr));
    heap_caps_free(_dmaBuffer);
    _dmaBuffer = nullptr;
    free(card);
    sdmmc_host_deinit();
    return false;
  }
  _card = card;
  cacheInit();
  if (Serial) Serial.printf("[%lu] [SD] SDMMC mounted at %d kHz\n", millis(), card->real_freq_khz);
  return true;
}

void SdmmcBlockDevice::end() {
  // Callers flush first (SDCardManager::shutdown and the raw handoff fail if they cannot);
  // a failure here can only be logged before the buffer is freed.
  if (!flushWrites() && Serial) {
    Serial.printf("[%lu] [SD] end(): %u pending sectors lost\n", millis(), static_cast<unsigned>(_wbCount));
  }
  cacheFree();
  if (_card) {
    free(_card);
    _card = nullptr;
    sdmmc_host_deinit();
  }
  if (_dmaBuffer) {
    heap_caps_free(_dmaBuffer);
    _dmaBuffer = nullptr;
  }
}

// esp-idf SDMMC uses DMA, which requires the transfer buffer to be in DMA-capable
// internal RAM and word-aligned. SdFat's cache buffers aren't guaranteed to be
// (PSRAM / arbitrary alignment), which makes sdmmc_read/write_sectors fail. Bounce
// through a DMA-capable buffer. (heap_caps_aligned_alloc via MALLOC_CAP_DMA.)
void SdmmcBlockDevice::cacheInit() {
  cacheFree();
  const size_t chunks = static_cast<size_t>(FREEINK_SDMMC_CACHE_KB) * 1024 / kCacheChunkBytes;
  if (chunks == 0) return;
  _cache = static_cast<uint8_t*>(heap_caps_malloc(chunks * kCacheChunkBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  _cacheTags = static_cast<uint32_t*>(malloc(chunks * sizeof(uint32_t)));
  if (!_cache || !_cacheTags) {
    cacheFree();
    if (Serial) Serial.printf("[%lu] [SD] SDMMC read cache off (no PSRAM)\n", millis());
    return;
  }
  for (size_t i = 0; i < chunks; i++) _cacheTags[i] = UINT32_MAX;
  _cacheChunks = chunks;
  // The hold buffer: 512 KB of data plus 7 KB of slot tables, all PSRAM (none of it is DMA'd;
  // flushWrites copies through _dmaBuffer). Falls back to the plain 64 KB buffer without a hold.
  constexpr uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
  for (const size_t cap : {kHoldBufSectors, kWriteBufSectors}) {
    _wbData = static_cast<uint8_t*>(heap_caps_malloc(cap * kSectorSize, caps));
    _wbSectors = static_cast<Sector_t*>(heap_caps_malloc(cap * sizeof(Sector_t), caps));
    _wbEpochs = static_cast<uint16_t*>(heap_caps_malloc(cap * sizeof(uint16_t), caps));
    _wbIndex = static_cast<uint16_t*>(heap_caps_malloc(kIndexSize * sizeof(uint16_t), caps));
    if (_wbData && _wbSectors && _wbEpochs && _wbIndex) {
      _wbCap = cap;
      break;
    }
    if (_wbData) heap_caps_free(_wbData);
    if (_wbSectors) heap_caps_free(_wbSectors);
    if (_wbEpochs) heap_caps_free(_wbEpochs);
    if (_wbIndex) heap_caps_free(_wbIndex);
    _wbData = nullptr;
    _wbSectors = nullptr;
    _wbEpochs = nullptr;
    _wbIndex = nullptr;
  }
  _wbCount = 0;
  _wbEpoch = 0;
  _wbHold = false;
  if (_wbIndex) memset(_wbIndex, 0xFF, kIndexSize * sizeof(uint16_t));
  _wbEnabled = _wbCap != 0;
}

void SdmmcBlockDevice::cacheFree() {
  if (_wbData) heap_caps_free(_wbData);
  if (_wbSectors) heap_caps_free(_wbSectors);
  if (_wbEpochs) heap_caps_free(_wbEpochs);
  if (_wbIndex) heap_caps_free(_wbIndex);
  _wbData = nullptr;
  _wbSectors = nullptr;
  _wbEpochs = nullptr;
  _wbIndex = nullptr;
  _wbCap = 0;
  _wbCount = 0;
  _wbHold = false;
  _wbEnabled = false;
  if (_cache) heap_caps_free(_cache);
  if (_cacheTags) free(_cacheTags);
  _cache = nullptr;
  _cacheTags = nullptr;
  _cacheChunks = 0;
}

bool SdmmcBlockDevice::readSectors(Sector_t sector, uint8_t* dst, size_t ns) {
  if (!_card || !_dmaBuffer || !dst || ns == 0) return false;
  if (!_cacheChunks) {
    if (!readUncached(sector, dst, ns)) return false;
    overlayPending(sector, dst, ns);
    return true;
  }
  const Sector_t total = sectorCount();
  while (ns > 0) {
    const uint32_t chunk = static_cast<uint32_t>(sector / kCacheChunkSectors);
    const size_t offset = static_cast<size_t>(sector % kCacheChunkSectors);
    const size_t count = (kCacheChunkSectors - offset) < ns ? (kCacheChunkSectors - offset) : ns;
    const size_t slot = chunk % _cacheChunks;
    uint8_t* line = _cache + slot * kCacheChunkBytes;
    if (_cacheTags[slot] != chunk) {
      const Sector_t first = static_cast<Sector_t>(chunk) * kCacheChunkSectors;
      if (first + kCacheChunkSectors > total) {  // last partial chunk
        if (!readUncached(sector, dst, ns)) return false;
        overlayPending(sector, dst, ns);
        return true;
      }
      _cacheTags[slot] = UINT32_MAX;
      if (sdmmc_read_sectors(static_cast<sdmmc_card_t*>(_card), _dmaBuffer, first, kCacheChunkSectors) != ESP_OK) {
        _readError = true;  // startupError() tells a failed read from an unmountable volume
        return false;
      }
      memcpy(line, _dmaBuffer, kCacheChunkBytes);
      overlayPending(first, line, kCacheChunkSectors);  // the card is behind the write buffer
      _cacheTags[slot] = chunk;
      _cacheMisses++;
    } else {
      _cacheHits++;
    }
    memcpy(dst, line + offset * kSectorSize, count * kSectorSize);
    sector += count;
    dst += count * kSectorSize;
    ns -= count;
  }
  return true;
}

bool SdmmcBlockDevice::readUncached(Sector_t sector, uint8_t* dst, size_t ns) {
  while (ns > 0) {
    const size_t count = ns > kMaxTransferSectors ? kMaxTransferSectors : ns;
    const size_t bytes = count * kSectorSize;
    if (sdmmc_read_sectors(static_cast<sdmmc_card_t*>(_card), _dmaBuffer, sector, count) != ESP_OK) {
      _readError = true;
      return false;
    }
    memcpy(dst, _dmaBuffer, bytes);
    sector += count;
    dst += bytes;
    ns -= count;
  }
  return true;
}

void SdmmcBlockDevice::updateCachedCopy(Sector_t sector, const uint8_t* src) {
  if (!_cacheChunks) return;
  const uint32_t chunk = static_cast<uint32_t>(sector / kCacheChunkSectors);
  const size_t slot = chunk % _cacheChunks;
  if (_cacheTags[slot] == chunk) {
    memcpy(_cache + slot * kCacheChunkBytes + (sector % kCacheChunkSectors) * kSectorSize, src, kSectorSize);
  }
}

int SdmmcBlockDevice::findSlot(Sector_t sector) const {
  size_t h = (static_cast<uint32_t>(sector) * 2654435761u) >> (32 - kIndexBits);
  while (_wbIndex[h] != kNoSlot) {
    if (_wbSectors[_wbIndex[h]] == sector) return _wbIndex[h];
    h = (h + 1) & (kIndexSize - 1);
  }
  return -1;
}

// Points `sector`'s index entry at `slot`, the newest copy (replaces an older slot's entry).
void SdmmcBlockDevice::indexPut(Sector_t sector, uint16_t slot) {
  size_t h = (static_cast<uint32_t>(sector) * 2654435761u) >> (32 - kIndexBits);
  while (_wbIndex[h] != kNoSlot && _wbSectors[_wbIndex[h]] != sector) h = (h + 1) & (kIndexSize - 1);
  _wbIndex[h] = slot;
}

void SdmmcBlockDevice::indexRebuild() {
  memset(_wbIndex, 0xFF, kIndexSize * sizeof(uint16_t));
  for (size_t i = 0; i < _wbCount; i++) indexPut(_wbSectors[i], static_cast<uint16_t>(i));
}

void SdmmcBlockDevice::overlayPending(Sector_t sector, uint8_t* dst, size_t ns) const {
  if (_wbCount == 0) return;
  for (size_t n = 0; n < ns; n++) {
    const int i = findSlot(sector + n);
    if (i >= 0) memcpy(dst + n * kSectorSize, _wbData + static_cast<size_t>(i) * kSectorSize, kSectorSize);
  }
}

bool SdmmcBlockDevice::writeSectors(Sector_t sector, const uint8_t* src, size_t ns) {
  if (!_card || !_dmaBuffer || !src || ns == 0) return false;
  if (!_wbEnabled) return writeThrough(sector, src, ns);
  for (size_t n = 0; n < ns; n++) {
    const Sector_t s = sector + n;
    const uint8_t* data = src + n * kSectorSize;
    const int found = findSlot(s);
    size_t i;
    if (found >= 0 && _wbEpochs[found] == _wbEpoch) {
      i = static_cast<size_t>(found);  // same epoch: update in place
    } else {
      const size_t cap = _wbHold ? _wbCap : (_wbCap < kWriteBufSectors ? _wbCap : kWriteBufSectors);
      if (_wbCount >= cap && !flushWrites()) return false;
      i = _wbCount++;
      _wbSectors[i] = s;
      _wbEpochs[i] = _wbEpoch;
      indexPut(s, static_cast<uint16_t>(i));
    }
    memcpy(_wbData + i * kSectorSize, data, kSectorSize);
    updateCachedCopy(s, data);
  }
  return true;
}

bool SdmmcBlockDevice::flushWrites() {
  if (_wbCount == 0) return true;
  if (!_card || !_dmaBuffer) return false;
  _wbFlushes++;
  // Arrival order, merging runs of consecutive sectors into one command (up to the bounce buffer).
  size_t i = 0;
  while (i < _wbCount) {
    size_t run = 1;
    while (i + run < _wbCount && run < kMaxTransferSectors && _wbSectors[i + run] == _wbSectors[i] + run) run++;
    memcpy(_dmaBuffer, _wbData + i * kSectorSize, run * kSectorSize);
    if (sdmmc_write_sectors(static_cast<sdmmc_card_t*>(_card), _dmaBuffer, _wbSectors[i], run) != ESP_OK) {
      // Keep the unwritten tail pending so a later sync can retry it.
      memmove(_wbSectors, _wbSectors + i, (_wbCount - i) * sizeof(Sector_t));
      memmove(_wbData, _wbData + i * kSectorSize, (_wbCount - i) * kSectorSize);
      memmove(_wbEpochs, _wbEpochs + i, (_wbCount - i) * sizeof(uint16_t));
      _wbCount -= i;
      indexRebuild();
      return false;
    }
    _wbCommands++;
    _wbSectorsWritten += run;
    i += run;
  }
  _wbCount = 0;
  _wbEpoch = 0;
  memset(_wbIndex, 0xFF, kIndexSize * sizeof(uint16_t));
  return true;
}

bool SdmmcBlockDevice::syncDevice() {
  if (!_wbHold) return flushWrites();
  // Close the epoch: later writes to a pending sector get a new slot, so the flush passes
  // through this sync point's card state.
  if (_wbCount && _wbEpochs[_wbCount - 1] == _wbEpoch) _wbEpoch++;
  return true;
}

bool SdmmcBlockDevice::setHold(bool on) {
  if (!on) {
    _wbHold = false;
    return flushWrites();
  }
  if (!_wbEnabled || _wbCap < kHoldBufSectors) return false;
  _wbHold = true;
  return true;
}

bool SdmmcBlockDevice::setWriteBehind(bool on) {
  if (!on) {
    _wbHold = false;
    if (!flushWrites()) {
      if (Serial) Serial.printf("[%lu] [SD] write-behind flush failed, %u sectors still pending\n", millis(),
                                static_cast<unsigned>(_wbCount));
      return false;
    }
  }
  _wbEnabled = on && _wbCap != 0;
  return true;
}

bool SdmmcBlockDevice::writeThrough(Sector_t sector, const uint8_t* src, size_t ns) {
  while (ns > 0) {
    const size_t count = ns > kMaxTransferSectors ? kMaxTransferSectors : ns;
    const size_t bytes = count * kSectorSize;
    memcpy(_dmaBuffer, src, bytes);
    if (sdmmc_write_sectors(static_cast<sdmmc_card_t*>(_card), _dmaBuffer, sector, count) != ESP_OK) {
      // The card may hold part of this write: drop the cached chunks it touches.
      for (size_t i = 0; i < count && _cacheChunks; i++) {
        const uint32_t chunk = static_cast<uint32_t>((sector + i) / kCacheChunkSectors);
        if (_cacheTags[chunk % _cacheChunks] == chunk) _cacheTags[chunk % _cacheChunks] = UINT32_MAX;
      }
      return false;
    }
    for (size_t i = 0; i < count && _cacheChunks; i++) {
      const Sector_t s = sector + i;
      const uint32_t chunk = static_cast<uint32_t>(s / kCacheChunkSectors);
      const size_t slot = chunk % _cacheChunks;
      if (_cacheTags[slot] == chunk) {
        memcpy(_cache + slot * kCacheChunkBytes + (s % kCacheChunkSectors) * kSectorSize, _dmaBuffer + i * kSectorSize,
               kSectorSize);
      }
    }
    sector += count;
    src += bytes;
    ns -= count;
  }
  return true;
}

void SdmmcBlockDevice::describe(char* out, size_t n) const {
  if (!out || n == 0) return;
  const auto* card = static_cast<const sdmmc_card_t*>(_card);
  if (!card) {
    snprintf(out, n, "none");
    return;
  }
  snprintf(out, n,
           "name=%.8s mfg=0x%02x oem=0x%04x rev=%u date=%u width=%u max_khz=%u real_khz=%d hs=%d sectors=%lu "
           "cache_kb=%u cache_hits=%lu cache_misses=%lu wb=%d wb_flushes=%lu wb_cmds=%lu wb_sectors=%lu",
           card->cid.name, card->cid.mfg_id, card->cid.oem_id, card->cid.revision, card->cid.date,
           1u << card->log_bus_width, static_cast<unsigned>(card->max_freq_khz), card->real_freq_khz,
           card->max_freq_khz >= SDMMC_FREQ_HIGHSPEED ? 1 : 0, static_cast<unsigned long>(card->csd.capacity),
           static_cast<unsigned>(_cacheChunks * kCacheChunkBytes / 1024), static_cast<unsigned long>(_cacheHits),
           static_cast<unsigned long>(_cacheMisses), _wbEnabled ? 1 : 0, static_cast<unsigned long>(_wbFlushes),
           static_cast<unsigned long>(_wbCommands), static_cast<unsigned long>(_wbSectorsWritten));
}

Sector_t SdmmcBlockDevice::sectorCount() {
  return _card ? static_cast<Sector_t>(static_cast<sdmmc_card_t*>(_card)->csd.capacity) : 0;
}

}  // namespace freeink

#endif  // FREEINK_SD_SDMMC
