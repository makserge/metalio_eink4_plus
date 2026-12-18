#include "SdmmcBlockDevice.h"

#if FREEINK_SD_SDMMC

#include <Arduino.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "esp_heap_caps.h"
#include "sdmmc_cmd.h"

// inkbrowser fork: always the IDF logger. The firmware logger (Logging.h) lives in a library that is linked
// BEFORE this one, which gave "undefined reference to MySerialImpl::instance" at link time.
#include "esp_log.h"
#define LOG_INF ESP_LOGI

// PSRAM read cache. Adapted from gregbarbosa/freeink-sdk (MIT), branch speedink/v2.0,
// commits 7ca3648 "PSRAM sector read cache" and f0fad7a "flag cached read failures".
// Their write-behind buffer is deliberately NOT taken: writes here stay synchronous.
// Changes vs. the reference: LRU instead of direct-mapped, multi-line read-ahead into an
// internal DMA buffer, writes drop lines instead of patching them, full drop on errors and
// on raw USB-MSC hand-over, and a mutex inside the device.
//
// Geometry: lines of kLineSectors (8 x 512 B = 4 KiB), aligned to 4 KiB on the card, so a
// line fill is one CMD18 through the existing bounce buffer. A miss on the line right after
// the previous fill (sequential stream), or a request spanning several lines, fetches up to
// FREEINK_SDMMC_READAHEAD_KB of consecutive uncached lines in one command. Reference
// measurement (X4 Pro, ~1.4 ms per card command): book open 8.6 s -> 6.5 s. Not measured on
// this board.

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
  host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;  // 40 MHz (SDMMC_FREQ_DEFAULT is 20 MHz)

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
  std::lock_guard<std::mutex> lock(_ioMutex);
  _card = card;
  cacheInitLocked();  // a fresh mount always starts with an empty cache
  return true;
}

void SdmmcBlockDevice::end() {
  std::lock_guard<std::mutex> lock(_ioMutex);
  cacheFreeLocked();  // card gone (sleep, USB hand-back remount): nothing cached survives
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
bool SdmmcBlockDevice::readSectors(Sector_t sector, uint8_t* dst, size_t ns) {
  bool ok = false;
  bool logNow = false;
  CacheStats snap;
  size_t lines = 0;
  bool readError = false;
  {
    std::lock_guard<std::mutex> lock(_ioMutex);
    if (!_card || !_dmaBuffer || !dst || ns == 0) return false;
    if (_cacheLines == 0) return readUncachedLocked(sector, dst, ns);
    ok = readCachedLocked(sector, dst, ns);
    // Periodic stats: only while reads are happening, at most once per interval.
    const uint32_t lookups = _stats.hits + _stats.misses;
    const uint32_t now = millis();
    if (FREEINK_SDMMC_CACHE_STATS_MS > 0 && lookups != _statsLastLookups &&
        now - _statsLastMs >= static_cast<uint32_t>(FREEINK_SDMMC_CACHE_STATS_MS)) {
      _statsLastMs = now;
      _statsLastLookups = lookups;
      snap = _stats;
      lines = _cacheLines;
      readError = _readError;
      logNow = true;
    }
  }
  if (logNow) logStats(snap, lines, readError);  // outside the lock: logging may block on the UART
  return ok;
}

bool SdmmcBlockDevice::readUncachedLocked(Sector_t sector, uint8_t* dst, size_t ns) {
  while (ns > 0) {
    const size_t count = ns > kMaxTransferSectors ? kMaxTransferSectors : ns;
    const size_t bytes = count * kSectorSize;
    if (sdmmc_read_sectors(static_cast<sdmmc_card_t*>(_card), _dmaBuffer, sector, count) != ESP_OK) {
      _readError = true;
      _stats.readErrors++;
      dropCacheLocked();  // the card misbehaved: trust nothing cached from it either
      return false;
    }
    memcpy(dst, _dmaBuffer, bytes);
    sector += count;
    dst += bytes;
    ns -= count;
  }
  return true;
}

bool SdmmcBlockDevice::readCachedLocked(Sector_t sector, uint8_t* dst, size_t ns) {
  const Sector_t total = sectorCount();
  while (ns > 0) {
    const uint32_t lineNo = static_cast<uint32_t>(sector / kLineSectors);
    const size_t offset = static_cast<size_t>(sector % kLineSectors);
    const size_t count = (kLineSectors - offset) < ns ? (kLineSectors - offset) : ns;
    int slot = findLineLocked(lineNo);
    if (slot < 0) {
      const Sector_t first = static_cast<Sector_t>(lineNo) * kLineSectors;
      if (first + kLineSectors > total) {
        // Partial last line of the card: never cached, read the rest directly.
        return readUncachedLocked(sector, dst, ns);
      }
      const size_t wantLines = (offset + ns + kLineSectors - 1) / kLineSectors;
      slot = fillLinesLocked(lineNo, wantLines, total);
      if (slot < 0) return false;  // _readError set, cache dropped
      _stats.misses++;
    } else {
      _stats.hits++;
      _cacheStamps[slot] = ++_lruClock;
    }
    memcpy(dst, _cache + static_cast<size_t>(slot) * kLineBytes + offset * kSectorSize, count * kSectorSize);
    sector += count;
    dst += count * kSectorSize;
    ns -= count;
  }
  return true;
}

// Fetch lineNo and, for sequential access, the following uncached lines in one command.
// Returns the slot holding lineNo, or -1 on a card error (sticky flag set, cache dropped).
int SdmmcBlockDevice::fillLinesLocked(uint32_t lineNo, size_t wantLines, Sector_t total) {
  size_t target = wantLines;
  if (_lastFillEnd != kEmptyTag && lineNo == _lastFillEnd + 1) target = _raLines;  // sequential stream
  if (target > _raLines) target = _raLines;
  size_t n = 1;
  while (n < target && (static_cast<Sector_t>(lineNo + n) + 1) * kLineSectors <= total &&
         findLineLocked(lineNo + static_cast<uint32_t>(n)) < 0) {
    n++;
  }
  uint8_t* buf = n > 1 ? _raBuffer : _dmaBuffer;
  const Sector_t first = static_cast<Sector_t>(lineNo) * kLineSectors;
  _stats.cardReads++;
  if (sdmmc_read_sectors(static_cast<sdmmc_card_t*>(_card), buf, first, n * kLineSectors) != ESP_OK) {
    // Reference f0fad7a: a failed cache fill must set the sticky flag too, so
    // SDCardManager::begin() can report CardCommunicationFailure.
    _readError = true;
    _stats.readErrors++;
    dropCacheLocked();
    return -1;
  }
  int result = -1;
  for (size_t i = 0; i < n; i++) {
    const size_t v = victimLocked();  // never one of the lines just filled (fresh stamps)
    _cacheTags[v] = lineNo + static_cast<uint32_t>(i);
    _cacheStamps[v] = ++_lruClock;
    memcpy(_cache + v * kLineBytes, buf + i * kLineBytes, kLineBytes);
    if (i == 0) result = static_cast<int>(v);
  }
  _stats.aheadLines += static_cast<uint32_t>(n - 1);
  _lastFillEnd = lineNo + static_cast<uint32_t>(n - 1);
  return result;
}

int SdmmcBlockDevice::findLineLocked(uint32_t lineNo) const {
  for (size_t i = 0; i < _cacheLines; i++) {
    if (_cacheTags[i] == lineNo) return static_cast<int>(i);
  }
  return -1;
}

size_t SdmmcBlockDevice::victimLocked() const {
  size_t best = 0;
  for (size_t i = 0; i < _cacheLines; i++) {
    if (_cacheTags[i] == kEmptyTag) return i;
    // Wrap-safe "older than": compare ages relative to the clock.
    if (_lruClock - _cacheStamps[i] > _lruClock - _cacheStamps[best]) best = i;
  }
  return best;
}

void SdmmcBlockDevice::invalidateRangeLocked(Sector_t sector, size_t ns) {
  if (_cacheLines == 0 || ns == 0) return;
  const uint32_t firstLine = static_cast<uint32_t>(sector / kLineSectors);
  const uint32_t lastLine = static_cast<uint32_t>((sector + ns - 1) / kLineSectors);
  for (size_t i = 0; i < _cacheLines; i++) {
    if (_cacheTags[i] != kEmptyTag && _cacheTags[i] >= firstLine && _cacheTags[i] <= lastLine) {
      _cacheTags[i] = kEmptyTag;
      _stats.invalidated++;
    }
  }
  if (_lastFillEnd != kEmptyTag && _lastFillEnd >= firstLine && _lastFillEnd <= lastLine) _lastFillEnd = kEmptyTag;
}

void SdmmcBlockDevice::dropCacheLocked() {
  for (size_t i = 0; i < _cacheLines; i++) _cacheTags[i] = kEmptyTag;
  _lastFillEnd = kEmptyTag;
  if (_cacheLines) _stats.drops++;
}

void SdmmcBlockDevice::dropCache() {
  std::lock_guard<std::mutex> lock(_ioMutex);
  dropCacheLocked();
}

void SdmmcBlockDevice::invalidateRange(Sector_t sector, size_t ns) {
  std::lock_guard<std::mutex> lock(_ioMutex);
  invalidateRangeLocked(sector, ns);
}

void SdmmcBlockDevice::cacheInitLocked() {
  cacheFreeLocked();
  _stats = CacheStats();
  _statsLastMs = millis();
  _statsLastLookups = 0;
  const size_t lines = static_cast<size_t>(FREEINK_SDMMC_CACHE_KB) * 1024 / kLineBytes;
  if (lines < 2) return;  // configured off
  _cache = static_cast<uint8_t*>(heap_caps_malloc(lines * kLineBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  _cacheTags = static_cast<uint32_t*>(malloc(lines * sizeof(uint32_t)));
  _cacheStamps = static_cast<uint32_t*>(malloc(lines * sizeof(uint32_t)));
  if (!_cache || !_cacheTags || !_cacheStamps) {
    cacheFreeLocked();  // degrade: every read goes to the card as before
    LOG_INF("SD", "SDMMC read cache off (no PSRAM for %u KiB)", static_cast<unsigned>(FREEINK_SDMMC_CACHE_KB));
    return;
  }
  for (size_t i = 0; i < lines; i++) {
    _cacheTags[i] = kEmptyTag;
    _cacheStamps[i] = 0;
  }
  _cacheLines = lines;
  // Read-ahead needs a bigger DMA-capable bounce buffer in internal RAM; without it the
  // cache still works one 4 KiB line per command.
  size_t raLines = static_cast<size_t>(FREEINK_SDMMC_READAHEAD_KB) * 1024 / kLineBytes;
  if (raLines > lines / 2) raLines = lines / 2;
  if (raLines > 1) {
    _raBuffer = static_cast<uint8_t*>(heap_caps_malloc(raLines * kLineBytes, MALLOC_CAP_DMA | MALLOC_CAP_8BIT));
    _raLines = _raBuffer ? raLines : 1;
  }
  LOG_INF("SD", "SDMMC read cache %u KiB PSRAM (%u x 4 KiB lines, LRU), read-ahead %u KiB",
          static_cast<unsigned>(lines * kLineBytes / 1024), static_cast<unsigned>(lines),
          static_cast<unsigned>(_raLines > 1 ? _raLines * kLineBytes / 1024 : 0));
}

void SdmmcBlockDevice::cacheFreeLocked() {
  if (_cache) heap_caps_free(_cache);
  if (_cacheTags) free(_cacheTags);
  if (_cacheStamps) free(_cacheStamps);
  if (_raBuffer) heap_caps_free(_raBuffer);
  _cache = nullptr;
  _cacheTags = nullptr;
  _cacheStamps = nullptr;
  _raBuffer = nullptr;
  _cacheLines = 0;
  _raLines = 1;
  _lastFillEnd = kEmptyTag;
  _lruClock = 0;
}

void SdmmcBlockDevice::logCacheStats() {
  CacheStats snap;
  size_t lines;
  bool readError;
  {
    std::lock_guard<std::mutex> lock(_ioMutex);
    snap = _stats;
    lines = _cacheLines;
    readError = _readError;
    _statsLastMs = millis();
    _statsLastLookups = _stats.hits + _stats.misses;
  }
  logStats(snap, lines, readError);
}

void SdmmcBlockDevice::logStats(const CacheStats& s, size_t lines, bool readError) const {
  const uint32_t lookups = s.hits + s.misses;
  const unsigned pct = lookups ? static_cast<unsigned>((static_cast<uint64_t>(s.hits) * 100) / lookups) : 0;
  LOG_INF("SD",
          "SDMMC cache %u KiB: hits=%lu misses=%lu (%u%% hit) ahead_lines=%lu card_reads=%lu inval=%lu drops=%lu "
          "read_errors=%lu sticky_err=%d",
          static_cast<unsigned>(lines * kLineBytes / 1024), static_cast<unsigned long>(s.hits),
          static_cast<unsigned long>(s.misses), pct, static_cast<unsigned long>(s.aheadLines),
          static_cast<unsigned long>(s.cardReads), static_cast<unsigned long>(s.invalidated),
          static_cast<unsigned long>(s.drops), static_cast<unsigned long>(s.readErrors), readError ? 1 : 0);
}

bool SdmmcBlockDevice::writeSectors(Sector_t sector, const uint8_t* src, size_t ns) {
  std::lock_guard<std::mutex> lock(_ioMutex);
  if (!_card || !_dmaBuffer || !src || ns == 0) return false;
  // Write-through, invalidate first: if the write fails halfway the card may hold either
  // version, and no cached line can claim to know which.
  invalidateRangeLocked(sector, ns);
  while (ns > 0) {
    const size_t count = ns > kMaxTransferSectors ? kMaxTransferSectors : ns;
    const size_t bytes = count * kSectorSize;
    memcpy(_dmaBuffer, src, bytes);
    if (sdmmc_write_sectors(static_cast<sdmmc_card_t*>(_card), _dmaBuffer, sector, count) != ESP_OK) {
      dropCacheLocked();  // card in an unknown state (removed / bus error)
      return false;
    }
    sector += count;
    src += bytes;
    ns -= count;
  }
  return true;
}

Sector_t SdmmcBlockDevice::sectorCount() {
  return _card ? static_cast<Sector_t>(static_cast<sdmmc_card_t*>(_card)->csd.capacity) : 0;
}

}  // namespace freeink

#endif  // FREEINK_SD_SDMMC
