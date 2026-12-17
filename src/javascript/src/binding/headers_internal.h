// Fetch header lists use one byte per Web IDL ByteString code unit.
#pragma once

#include "iterable.h"

namespace neko::javascript {

enum class HeaderGuard
{
  kNone,
  kResponse,
  kImmutable
};

std::optional<std::string> ToByteString(JSContext* ctx, JSValueConst value);
JSValue ByteStringValue(JSContext* ctx, std::string_view bytes);
bool NormalizeHeaderValue(std::string& value);
bool IsForbiddenMethod(std::string_view method);
std::string NormalizeMethod(std::string_view method);
bool IsForbiddenRequestHeader(std::string_view name, std::string_view value);
bool ReadHeadersInit(JSContext* ctx, JSValueConst init, HeaderGuard guard, StringPairs& entries);
JSValue MakeHeaders(JSContext* ctx, StringPairs entries, HeaderGuard guard);

} // namespace neko::javascript
