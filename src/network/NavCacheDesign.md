# NavCache design

Goal: Back in the web browser, RSS reader and OPDS browser never refetches, re-parses or re-lays-out.
Code: `NavCache.h/.cpp` (cache), `NavCacheBlob.h` (payload serializer helpers). Nothing compiled or
measured yet.

## Data layout
- Key = namespace (web|rss|opds) + key string (normally the absolute URL, max 1024 B).
  `keyHash()` = 64-bit FNV-1a; the full key is stored and compared, so hash collisions are harmless.
- L1 slot (PSRAM table, max 32, default 15): key+payload in ONE PSRAM block, ViewState (32 B POD:
  page, scroll, cursor, selected, aux[4]), ETag/Last-Modified, fetchedAt, ttl, pinned/dirty flags,
  optional snapshot.
- Snapshot = the 1-bit framebuffer (`GfxRenderer::getFrameBuffer()/getBufferSize()`, 48 000 B for
  800x480), PackBits-RLE compressed (raw copy if RLE is not smaller). Text pages compress well
  (mostly 0xFF runs, est. 5-15 KB, unmeasured). Restore decodes straight into the framebuffer and
  checks size + width/height first. Snapshots stay in L1 only (never on SD).
- L2 file `/cache/nav/<ns>/<16 hex hash>.bin`: 212-byte header (magic "NAVC", version, ns, hash,
  write seq, ttl, fetchedAt, payload size, FNV-32 payload checksum, key length, ViewState, ETag,
  Last-Modified), then key, then payload. Written as `.tmp` then `replaceFile()` (atomic enough
  for FAT); bad/foreign/.tmp files are deleted by the startup scan.

## Eviction
- L1: LRU by access tick. Limits: entry count, pool bytes (payload+snapshots, default 5 MB),
  snapshot count (default 4; the oldest snapshot is dropped first, the entry stays). Pinned entries
  are skipped (max half the slots). A payload above `maxPayloadBytes` (1 MB) is not cached.
- Dirty evicted entry -> SD queue; clean one (loaded from SD, unchanged) is just freed.
  `updateView()` marks dirty, so the last position reaches SD.
- L2: LRU by write sequence (an L2 hit is promoted into L1; when it is written again it gets a new
  seq). Caps: total bytes (32 MB) and file count (300). If L2 evicts a file whose key sits clean in
  L1, that slot is marked dirty so it is rewritten on its own eviction.

## Threading
- One FreeRTOS mutex guards all state. Never held during SD reads; held during the short
  cancel-check + rename of a spill and during index updates.
- Worker task `NavCacheIO`: core 0 (UI/render task is on core 1), priority 1, 4 KB stack in
  internal RAM (the codebase has no PSRAM stacks). Jobs via a FreeRTOS queue (16 x 24 B): Scan
  (once at init: builds the SD index in the background), Spill, Remove, ClearNs, Prefetch, Barrier,
  Stop. All SD mutations happen on the worker (fallback: synchronous when the queue is full).
- get(): L1 -> pending spill list (still in PSRAM) -> L2 (synchronous read on the caller thread,
  file marked "busy" so the worker will not delete it meanwhile) -> promoted into L1.
- invalidate(): drops L1, cancels pending writes, tombstones the key (L2 reads miss) and queues the
  file removal. clearNamespace(): same for a whole namespace (flag until the worker is done).
- Prefetch: worker warms L1 from SD; on a miss it calls the registered hook (on the worker, keep it
  short; never fetch the network inside it).

## Memory budget
- Internal RAM: worker stack 4 KB + TCB ~0.4 KB + queue ~0.5 KB + mutex/semaphores ~0.3 KB,
  plus a transient `HalFile::Impl` per SD access. About 5 KB total while initialized.
- PSRAM: slot table + state ~10 KB, L2 index (l2MaxFiles+33) x 24 B ~8 KB, L1 pool <= 5 MB,
  spill queue <= 2 MB (`spillMaxBytes`), plus one transient copy per get() (the Entry owns it).
  Worst case ~7.1 MB with defaults; lower `l1PoolBytes`/`spillMaxBytes` to fit beside fonts.

## Failure modes
- No PSRAM or no RAM for mutex/queue: init() returns false; every call is a no-op miss.
- No SD / mkdir fails / worker cannot start: L1 only, logged once.
- PSRAM allocation fails in put(): put returns false (caller just does not cache).
- Spill queue or budget full: the dirty entry is dropped (`spillDrops` counter), never blocks.
- SD write error: .tmp removed, entry dropped; corrupt/short/foreign file: read = miss.
- Clock not set (no NTP): fetchedAt = 0; L1 ages use esp_timer; SD entries then count as stale
  (caller revalidates with ETag/Last-Modified).
- deinit() with a stuck SD: worker not stopped -> memory deliberately left allocated (logged).
- Power loss mid-write: only a .tmp is lost; the old .bin stays valid.
