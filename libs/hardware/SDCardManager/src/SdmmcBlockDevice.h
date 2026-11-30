#pragma once

// FreeInk SDK — native ESP-IDF SDMMC block device for SdFat.
//
// SdFat has no ESP32 SDIO/SDMMC driver, so boards wired for 4-bit SDMMC (e.g.
// Silkscreen) can't use its SPI card path. This adapter implements SdFat's
// FsBlockDeviceInterface on top of the ESP-IDF `sdmmc` host + `sdmmc_cmd` sector
// API, so a plain FsVolume mounts on it and hands back ordinary FsFile objects —
// the public SDCardManager API (and CrossPoint's HalFile, which stores FsFile by
// value) keeps working unchanged. Only compiled when FREEINK_SD_SDMMC is set.
//
// Hardware-validated in 1-bit mode on the Xteink X4 Pro (ESP32-S3, SSD1677 build);
// also matches the Silkscreen board's 4-bit native-SDMMC FsFile path. The X4 Pro mount
// needs an active-LOW power-enable power-cycle per attempt (see SdmmcBlockDevice.cpp).

#include <BoardConfig.h>

#if FREEINK_SD_SDMMC

// Needs SdFat built with -DUSE_BLOCK_DEVICE_INTERFACE=1 so FsBlockDevice resolves
// to the generic FsBlockDeviceInterface (set in the Silkscreen build env).
#include <SdFat.h>  // FsBlockDeviceInterface, Sector_t

namespace freeink {

class SdmmcBlockDevice : public FsBlockDeviceInterface {
 public:
  enum class BeginError : uint8_t { None, CardNotDetected, CardCommunicationFailure, Unknown };

  // Bring up the SDMMC host + slot from the board's pin map and initialise the
  // card. Returns false (and leaves the device unusable) on any failure.
  bool begin(const BoardConfig::SdmmcPins& pins);
  BeginError beginError() const { return _beginError; }
  void end() override;
  bool hadReadError() const { return _readError; }
  void clearReadError() { _readError = false; }

  bool isBusy() override { return false; }
  bool readSector(Sector_t sector, uint8_t* dst) override { return readSectors(sector, dst, 1); }
  // Reads go through an optional PSRAM block cache (see kCacheChunkSectors).
  bool readSectors(Sector_t sector, uint8_t* dst, size_t ns) override;
  bool writeSector(Sector_t sector, const uint8_t* src) override { return writeSectors(sector, src, 1); }
  bool writeSectors(Sector_t sector, const uint8_t* src, size_t ns) override;
  Sector_t sectorCount() override;
  // Writes are held in a PSRAM buffer and written in merged multi-sector commands when SdFat
  // syncs (every file sync and close calls syncDevice), when the buffer fills, or at end().
  // While writes are held (setHold), a sync only closes an epoch and returns true.
  bool syncDevice() override;
  // Raw block access (USB-MSC) has no sync points: turn the write buffer off before handing the
  // card over. begin() turns it back on. Turning it off ends any hold and flushes; if that flush
  // fails, write-behind stays on (reads keep seeing the pending sectors) and this returns false.
  bool setWriteBehind(bool on);
  // SpeedInk: hold every write in PSRAM across syncs, so a burst of small files costs no card
  // commands until the caller releases it (setHold(false) flushes). Each sync point starts a new
  // epoch: a sector written again in a later epoch gets a new slot instead of an in-place update,
  // and the flush writes the slots in arrival order. A power cut during the flush so leaves the
  // card in the state of some earlier sync point, as without the hold. A power cut before the
  // flush loses every write since setHold(true). Returns false if the hold buffer is missing.
  bool setHold(bool on);
  bool held() const { return _wbHold; }
  size_t pendingSectors() const { return _wbCount; }
  bool flush() { return flushWrites(); }
  // One-line card and bus description (CID name, manufacturer, bus width, clock) for logs.
  void describe(char* out, size_t n) const;

 private:
  static constexpr size_t kSectorSize = 512;
  static constexpr size_t kMaxTransferSectors = 8;
  // Read cache: aligned chunks of kCacheChunkSectors, direct-mapped by chunk number. A miss
  // reads the whole chunk in one card command: on the X4 Pro a command costs ~1.4 ms of card
  // latency and 4 KB more transfer costs ~0.4 ms at 40 MHz, so nearby sectors (FAT, directory,
  // the rest of a file) come almost free. Writes go to the card first, then update a cached
  // copy, so the cache never holds data the card does not.
  static constexpr size_t kCacheChunkSectors = kMaxTransferSectors;
  static constexpr size_t kCacheChunkBytes = kSectorSize * kCacheChunkSectors;

  bool readUncached(Sector_t sector, uint8_t* dst, size_t ns);
  bool writeThrough(Sector_t sector, const uint8_t* src, size_t ns);
  bool flushWrites();
  void overlayPending(Sector_t sector, uint8_t* dst, size_t ns) const;
  void updateCachedCopy(Sector_t sector, const uint8_t* src);
  void cacheInit();
  void cacheFree();

  uint8_t* _cache = nullptr;        // PSRAM, _cacheChunks * kCacheChunkBytes
  uint32_t* _cacheTags = nullptr;   // chunk number per slot; UINT32_MAX = empty
  size_t _cacheChunks = 0;
  uint32_t _cacheHits = 0;
  uint32_t _cacheMisses = 0;

  // Write buffer, in arrival order. A sector written again in the same epoch is updated in place.
  // Without a hold the buffer flushes at kWriteBufSectors; a hold may use all kHoldBufSectors.
  static constexpr size_t kWriteBufSectors = 128;   // 64 KB
  static constexpr size_t kHoldBufSectors = 1024;  // 512 KB of PSRAM, allocated once at mount
  static constexpr size_t kIndexBits = 11;          // 2048 index entries: at most half full
  static constexpr size_t kIndexSize = size_t{1} << kIndexBits;
  static constexpr uint16_t kNoSlot = 0xFFFF;
  int findSlot(Sector_t sector) const;  // newest slot that holds `sector`, or -1
  void indexPut(Sector_t sector, uint16_t slot);
  void indexRebuild();
  uint8_t* _wbData = nullptr;
  Sector_t* _wbSectors = nullptr;  // PSRAM, one per slot
  uint16_t* _wbEpochs = nullptr;   // PSRAM, epoch of each slot
  uint16_t* _wbIndex = nullptr;    // PSRAM, sector hash -> newest slot
  size_t _wbCap = 0;               // slots allocated
  size_t _wbCount = 0;
  uint16_t _wbEpoch = 0;
  bool _wbHold = false;
  bool _wbEnabled = false;
  uint32_t _wbFlushes = 0;
  uint32_t _wbCommands = 0;
  uint32_t _wbSectorsWritten = 0;

  // esp-idf's sdmmc_card_t is a typedef of an anonymous struct, so it can't be
  // forward-declared here (a `struct sdmmc_card_t;` tag is a different, conflicting
  // type). Hold it opaquely and cast in the .cpp, where the esp-idf header is included.
  void* _card = nullptr;
  uint8_t* _dmaBuffer = nullptr;
  bool _readError = false;
  BeginError _beginError = BeginError::Unknown;
};

}  // namespace freeink

#endif  // FREEINK_SD_SDMMC
