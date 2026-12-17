#pragma once

#include <mutex>
#include <quickjs.h>

namespace neko::javascript {

// quickjs-ng v0.16.1 allocates IDs per runtime and leaves a nonzero
// destination unchanged. Our class definitions and finalizers, however,
// refer to one immutable ID per native type across all page runtimes.
// A runtime that initializes a type for the first time may have skipped
// every earlier allocation. Advance its cursor past the IDs already issued
// by other pages. All native classes in this module use this function.
//
// Called while holding the per-type registration lock. This shared lock
// covers only first assignment. Registration itself stays per runtime and
// must still use JS_IsRegisteredClass, even for a reused runtime address.
inline void EnsureNativeClassId(JSRuntime* runtime, JSClassID& id)
{
  if (id != 0)
    return;
  static std::mutex allocation_mutex;
  static JSClassID last_issued = 0;
  std::lock_guard lock(allocation_mutex);
  JSClassID candidate = 0;
  do {
    candidate = 0;
    JS_NewClassID(runtime, &candidate);
  } while (candidate <= last_issued || JS_IsRegisteredClass(runtime, candidate));
  last_issued = candidate;
  id = candidate;
}

} // namespace neko::javascript
