// Browser-facing policy for a sequence of synchronous HTTP exchanges.
#pragma once

#include "neko/javascript/dom_binding.h"

namespace neko::javascript {

enum class Credentials
{
  kSameOrigin,
  kInclude,
  kOmit
};
struct FetchOptions
{
  Credentials credentials = Credentials::kSameOrigin;
  bool module = false;
  bool xhr = false; // select the legacy embedder hook when needed
};

base::Result<FetchResponse>
PerformFetch(Impl& impl, FetchRequest request, FetchOptions options = {});

// Called on the runtime thread. Only the independent transport runs on the pool.
std::future<base::Result<FetchResponse>>
SubmitXhr(Impl& impl, FetchRequest request, FetchOptions options);

base::Result<FetchResponse>
LoadModuleScript(Impl& impl, const std::string& url, bool include_credentials = false);

} // namespace neko::javascript
