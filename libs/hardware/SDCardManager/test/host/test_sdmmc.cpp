#include <SDCardManager.h>
#include <driver/gpio.h>

#include <cassert>
#include <cstdio>

#include "../../src/SdmmcBlockDevice.h"

namespace {
unsigned deviceEnds = 0;
bool deviceFlushFails = false;
unsigned holdReleases = 0;
bool failDeviceBegin = false;
freeink::SdmmcBlockDevice::BeginError deviceBeginError = freeink::SdmmcBlockDevice::BeginError::Unknown;
}  // namespace

// Only the physical ESP-IDF transport is faked. Compile the production SDMMC
// manager's mount, sync, shutdown and detach paths against the actual API.
namespace freeink {
bool SdmmcBlockDevice::begin(const BoardConfig::SdmmcPins&) {
  if (failDeviceBegin) {
    _beginError = deviceBeginError;
    return false;
  }
  _beginError = BeginError::None;
  _readError = false;
  _card = this;
  _dmaBuffer = nullptr;
  return true;
}
void SdmmcBlockDevice::end() {
  _card = nullptr;
  _dmaBuffer = nullptr;
  ++deviceEnds;
}
bool SdmmcBlockDevice::readSectors(Sector_t, uint8_t*, size_t) {
  if (fakeSd::blockReadFails) {
    _readError = true;
    return false;
  }
  return true;
}
bool SdmmcBlockDevice::writeSectors(Sector_t, const uint8_t*, size_t) { return false; }
// SpeedInk write-behind: nothing is buffered in this stub.
// Write-behind stub: a "pending" flush fails while deviceFlushFails is set.
bool SdmmcBlockDevice::flushWrites() { return !deviceFlushFails; }
bool SdmmcBlockDevice::setWriteBehind(bool on) { return on || flushWrites(); }
bool SdmmcBlockDevice::syncDevice() { return true; }  // a held sync does not reach the card
bool SdmmcBlockDevice::setHold(bool on) {
  if (on) return false;
  ++holdReleases;
  return flushWrites();
}
Sector_t SdmmcBlockDevice::sectorCount() { return _card && !_dmaBuffer ? 1024 : 0; }
}  // namespace freeink

int main() {
  auto& manager = SDCardManager::getInstance();
  assert(manager.shutdown());  // never-mounted shutdown is harmless
  failDeviceBegin = true;
  deviceBeginError = freeink::SdmmcBlockDevice::BeginError::CardNotDetected;
  assert(!manager.begin());
  assert(manager.startupError() == SDCardManager::StartupError::CardNotDetected);
  failDeviceBegin = false;
  assert(manager.begin());
  assert(manager.startupError() == SDCardManager::StartupError::None);
  const auto startupDeviceEnds = deviceEnds;
  for (int fault = 0; fault < 3; ++fault) {
    fakeSd::rootOpenFails = fault == 0;
    fakeSd::rootSyncFails = fault == 1;
    fakeSd::rootCloseFails = fault == 2;
    const auto closes = fakeSd::closes;
    assert(!manager.syncFilesystem());
    assert(fakeSd::closes == closes + (fault == 0 ? 0 : 1));
    assert(!manager.shutdown());
    assert(manager.detachFilesystemForRawAccess() == nullptr);
    assert(manager.ready());
    assert(fakeSd::volumeEnds == 0 && deviceEnds == startupDeviceEnds && floatedPins == 0);
  }
  fakeSd::rootOpenFails = fakeSd::rootSyncFails = fakeSd::rootCloseFails = false;
  // Held writes that cannot reach the card keep the card mounted: shutdown and the raw
  // handoff fail instead of dropping them in end().
  deviceFlushFails = true;
  assert(!manager.shutdown());
  assert(manager.detachFilesystemForRawAccess() == nullptr);
  assert(manager.ready());
  assert(fakeSd::volumeEnds == 0 && deviceEnds == startupDeviceEnds && floatedPins == 0);
  deviceFlushFails = false;
  const auto releases = holdReleases;
  assert(manager.shutdown());
  assert(holdReleases == releases + 1);
  assert(!manager.ready());
  assert(fakeSd::volumeEnds == 1 && deviceEnds == startupDeviceEnds + 1 && floatedPins == 6);
  assert(manager.shutdown());
  assert(deviceEnds == startupDeviceEnds + 1);

  fakeSd::volumeBeginFails = true;
  fakeSd::blockReadFails = false;
  assert(!manager.begin());
  assert(manager.startupError() == SDCardManager::StartupError::VolumeMountFailed);

  fakeSd::blockReadFails = true;
  assert(!manager.begin());
  assert(manager.startupError() == SDCardManager::StartupError::CardCommunicationFailure);
  fakeSd::volumeBeginFails = false;
  fakeSd::blockReadFails = false;
  assert(manager.begin());
  assert(manager.startupError() == SDCardManager::StartupError::None);
  const auto stopped = deviceEnds;
  assert(manager.detachFilesystemForRawAccess() != nullptr);
  assert(!manager.ready() && fakeSd::volumeEnds == 2);
  assert(deviceEnds == stopped);  // raw owner keeps its transport alive
  std::puts("SDMMC checked shutdown and raw-handoff tests passed");
}
