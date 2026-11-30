// SpeedInk: host test for SdmmcBlockDevice's held writes (setHold) against a fake card.
#include <cassert>
#include <cstdio>
#include <vector>

#define private public
#include "../../src/SdmmcBlockDevice.h"
#undef private
#include "driver/sdmmc_host.h"
#include <climits>
#include <cstdint>

using freeink::SdmmcBlockDevice;

static std::vector<uint8_t> sec(uint8_t v) { return std::vector<uint8_t>(512, v); }
static uint8_t cardByte(uint32_t s) {
  auto it = fakeCard::sectors.find(s);
  return it == fakeCard::sectors.end() ? 0 : it->second[0];
}
static void reset() {
  fakeCard::sectors.clear();
  fakeCard::log.clear();
  fakeCard::sectorOrder.clear();
  fakeCard::failAfterCmds = SIZE_MAX;
}
static void put(SdmmcBlockDevice& d, uint32_t s, uint8_t v) { assert(d.writeSector(s, sec(v).data())); }
static uint8_t get(SdmmcBlockDevice& d, uint32_t s) {
  uint8_t buf[512];
  assert(d.readSector(s, buf));
  return buf[0];
}

int main() {
  SdmmcBlockDevice d;
  BoardConfig::SdmmcPins pins;
  assert(d.begin(pins));
  assert(d._wbCap == SdmmcBlockDevice::kHoldBufSectors);

  // No hold: a sync writes the buffer, and a rewrite in one window is one slot.
  reset();
  put(d, 5, 1);
  put(d, 5, 2);
  assert(d.pendingSectors() == 1);
  assert(d.syncDevice());
  assert(d.pendingSectors() == 0 && cardByte(5) == 2 && fakeCard::sectorOrder.size() == 1);

  // Hold: syncs write nothing; reads see the newest pending copy.
  reset();
  assert(d.setHold(true) && d.held());
  put(d, 10, 0xA);
  assert(d.syncDevice());
  put(d, 10, 0xB);  // later epoch: a second slot
  put(d, 11, 0xC);
  put(d, 10, 0xD);  // same epoch as 0xB: updated in place
  assert(d.syncDevice());
  assert(fakeCard::log.empty());
  assert(d.pendingSectors() == 3);
  assert(get(d, 10) == 0xD && get(d, 11) == 0xC);
  // A read that misses the cache chunk still overlays the pending copies.
  uint8_t eight[8 * 512];
  assert(d.readSectors(8, eight, 8));
  assert(eight[2 * 512] == 0xD && eight[3 * 512] == 0xC);

  // Release: the card passes through each sync point's state, in order.
  assert(d.setHold(false) && !d.held());
  assert((fakeCard::sectorOrder == std::vector<uint32_t>{10, 10, 11}));
  assert(fakeCard::log[0].count == 1 && fakeCard::log[1].count == 2);  // 10,11 merged
  assert(cardByte(10) == 0xD && cardByte(11) == 0xC);
  assert(d.pendingSectors() == 0);

  // A sync with no write since the last one opens no empty epoch.
  reset();
  assert(d.setHold(true));
  put(d, 20, 1);
  assert(d.syncDevice() && d.syncDevice() && d.syncDevice());
  put(d, 20, 2);
  assert(d.pendingSectors() == 2 && d._wbEpoch == 1);
  assert(d.flush() && d.held() && cardByte(20) == 2);  // flush keeps the hold
  put(d, 21, 3);
  assert(fakeCard::sectorOrder.size() == 2 && d.pendingSectors() == 1);
  assert(d.setHold(false) && cardByte(21) == 3);

  // A full hold buffer flushes and keeps going.
  reset();
  assert(d.setHold(true));
  for (uint32_t i = 0; i < SdmmcBlockDevice::kHoldBufSectors + 5; i++) put(d, 100 + i, static_cast<uint8_t>(i));
  assert(d.pendingSectors() == 5);
  assert(fakeCard::sectorOrder.size() == SdmmcBlockDevice::kHoldBufSectors);
  assert(d.setHold(false));
  for (uint32_t i = 0; i < SdmmcBlockDevice::kHoldBufSectors + 5; i++) assert(cardByte(100 + i) == static_cast<uint8_t>(i));

  // A failed flush keeps the unwritten tail, in order, and the index still finds it.
  reset();
  assert(d.setHold(true));
  put(d, 30, 1);
  assert(d.syncDevice());
  put(d, 40, 2);
  assert(d.syncDevice());
  put(d, 30, 3);
  fakeCard::failAfterCmds = 1;
  assert(!d.setHold(false));
  assert(d.pendingSectors() == 2 && get(d, 30) == 3 && get(d, 40) == 2);
  fakeCard::failAfterCmds = SIZE_MAX;
  assert(d.flush());
  assert((fakeCard::sectorOrder == std::vector<uint32_t>{30, 40, 30}) && cardByte(30) == 3);

  // USB handoff turns the hold off and flushes.
  reset();
  assert(d.setHold(true));
  put(d, 50, 9);
  assert(d.setWriteBehind(false));
  assert(!d.held() && cardByte(50) == 9);
  assert(d.setWriteBehind(true));

  // A failed handoff flush keeps write-behind on, so reads and later writes stay coherent
  // with the pending sectors instead of writing through underneath them.
  reset();
  put(d, 60, 4);
  fakeCard::failAfterCmds = 0;
  assert(!d.setWriteBehind(false));
  assert(d.pendingSectors() == 1 && get(d, 60) == 4);
  put(d, 60, 5);
  assert(d.pendingSectors() == 1 && get(d, 60) == 5);
  fakeCard::failAfterCmds = SIZE_MAX;
  assert(d.setWriteBehind(false));
  assert(d.pendingSectors() == 0 && cardByte(60) == 5);
  assert(d.setWriteBehind(true));

  d.end();
  puts("SDMMC held-write tests passed (epochs, overlay, overflow, failed flush, USB handoff)");
  return 0;
}
