#pragma once
#include <cstddef>

// inkbrowser fork: removes a saved OPDS server together with what was stored for it.
namespace OpdsCleanup {

// Deletes the server entry, its saved sign-in (unless another entry uses the same address and user) and the
// whole OPDS catalog and cover cache (cache files do not name their server). Downloaded books stay.
// Can take several seconds with many covers; call it on the loop task. False = the entry could not be
// deleted and nothing else was touched; a cache problem is only logged.
bool removeServer(size_t index);

}  // namespace OpdsCleanup
