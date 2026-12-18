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

#include <cstdint>
#include <mutex>

// PSRAM sector read cache (see SdmmcBlockDevice.cpp). All three are build-time
// overridable; FREEINK_SDMMC_CACHE_KB=0 turns the cache (and read-ahead) off.
#ifndef FREEINK_SDMMC_CACHE_KB
#define FREEINK_SDMMC_CACHE_KB 256  // PSRAM, in 4 KiB lines
#endif
#ifndef FREEINK_SDMMC_READAHEAD_KB
#define FREEINK_SDMMC_READAHEAD_KB 4  // inkbrowser fork: was 16 (16 KB of scarce internal RAM, News sync failed with heap too low); <= 4 disables multi-line fills
#endif
#ifndef FREEINK_SDMMC_CACHE_STATS_MS
#define FREEINK_SDMMC_CACHE_STATS_MS 30000  // min gap between periodic stats lines; 0 = on demand only
#endif

namespace freeink {

class SdmmcBlockDevice : public FsBlockDeviceInterface {
 public:
  enum class BeginError : uint8_t { None, CardNotDetected, CardCommunicationFailure, Unknown };

  // Bring up the SDMMC host + slot from the board's pin map and initialise the
  // card. Returns false (and leaves the device unusable) on any failure.
  bool begin(const BoardConfig::SdmmcPins& pins);
  BeginError beginError() const { return _beginError; }
  void end() override;
  // Sticky: set by any failed card read (cached or not) until clearReadError().
  bool hadReadError() const { return _readError; }
  void clearReadError() { _readError = false; }

  bool isBusy() override { return false; }
  bool readSector(Sector_t sector, uint8_t* dst) override { return readSectors(sector, dst, 1); }
  // Reads go through the PSRAM read cache when it is allocated (else straight to the card).
  bool readSectors(Sector_t sector, uint8_t* dst, size_t ns) override;
  bool writeSector(Sector_t sector, const uint8_t* src) override { return writeSectors(sector, src, 1); }
  // Write-through: cached lines overlapping the range are dropped before the card is written.
  bool writeSectors(Sector_t sector, const uint8_t* src, size_t ns) override;
  Sector_t sectorCount() override;
  bool syncDevice() override { return true; }

  // Drop every cached line (keeps the allocation). Called when the volume is detached
  // for raw USB-MSC access; safe from any task.
  void dropCache();
  // Drop cached lines overlapping [sector, sector + ns), e.g. after an erase/trim issued
  // outside writeSectors().
  void invalidateRange(Sector_t sector, size_t ns);
  // One LOG_INF line with hit/miss counters (also printed periodically, see
  // FREEINK_SDMMC_CACHE_STATS_MS, but only while reads are happening).
  void logCacheStats();

 private:
  static constexpr size_t kSectorSize = 512;
  static constexpr size_t kMaxTransferSectors = 8;
  // One cache line = one bounce-buffer transfer: 8 sectors, 4 KiB, line-aligned on the card.
  static constexpr size_t kLineSectors = kMaxTransferSectors;
  static constexpr size_t kLineBytes = kLineSectors * kSectorSize;
  static constexpr uint32_t kEmptyTag = UINT32_MAX;

  struct CacheStats {
    uint32_t hits = 0;        // line lookups served from PSRAM
    uint32_t misses = 0;      // demand line fills
    uint32_t aheadLines = 0;  // extra lines fetched by read-ahead
    uint32_t cardReads = 0;   // card read commands issued for fills
    uint32_t invalidated = 0; // lines dropped by writes / invalidateRange
    uint32_t drops = 0;       // full cache drops (USB, errors, init)
    uint32_t readErrors = 0;
  };

  bool readUncachedLocked(Sector_t sector, uint8_t* dst, size_t ns);
  bool readCachedLocked(Sector_t sector, uint8_t* dst, size_t ns);
  int fillLinesLocked(uint32_t lineNo, size_t wantLines, Sector_t total);
  int findLineLocked(uint32_t lineNo) const;
  size_t victimLocked() const;
  void invalidateRangeLocked(Sector_t sector, size_t ns);
  void dropCacheLocked();
  void cacheInitLocked();
  void cacheFreeLocked();
  void logStats(const CacheStats& s, size_t lines, bool readError) const;

  // Guards the card, the DMA bounce buffers and all cache state. A leaf lock: nothing is
  // called while holding it except the esp-idf sdmmc driver, so it cannot deadlock with
  // HalStorage's StorageLock or UsbMassStorage's gIoMutex, which are taken outside it.
  std::mutex _ioMutex;
  uint8_t* _cache = nullptr;       // PSRAM, _cacheLines * kLineBytes
  uint32_t* _cacheTags = nullptr;  // card line number (sector / kLineSectors) per slot
  uint32_t* _cacheStamps = nullptr;  // LRU stamp per slot
  size_t _cacheLines = 0;          // 0 = cache off
  uint32_t _lruClock = 0;
  uint8_t* _raBuffer = nullptr;    // internal DMA buffer for multi-line fills
  size_t _raLines = 1;             // lines per fill command (1 = no read-ahead)
  uint32_t _lastFillEnd = kEmptyTag;  // last line of the previous fill, for sequential detection
  CacheStats _stats;
  uint32_t _statsLastMs = 0;
  uint32_t _statsLastLookups = 0;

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
