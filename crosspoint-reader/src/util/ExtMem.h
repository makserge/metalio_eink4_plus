#pragma once
#include <cstddef>

// inkbrowser fork: heap_caps_malloc_extmem_enable() limits. main.cpp setup() sets kBootThreshold once at boot.
namespace extmem {
// malloc/new requests of this size and more prefer PSRAM (the prebuilt sdkconfig default is 4096).
constexpr size_t kBootThreshold = 512;
// Never go below this: EPDiy's static_line_buffer (304 B) is read in an ISR and must stay in internal RAM.
constexpr size_t kMinSafeThreshold = 320;
static_assert(kBootThreshold >= kMinSafeThreshold, "boot threshold below the internal-RAM floor");
}  // namespace extmem
