#include "neko/base/version.h"

namespace neko::base {

std::string_view GetVersionString()
{
  return NEKO_VERSION_STRING;
}
std::string_view GetVersionTriple()
{
  return NEKO_VERSION_STRING;
}
std::string_view GetProjectName()
{
  return NEKO_PROJECT_NAME;
}

std::string_view GetUserAgent()
{
  // Chrome-shaped UA per OS.  Servers (Baidu/Bilibili especially) branch on
  // the UA: a bare "... NekoBrowser/x.y.z" token gets reduced/bot content,
  // while the full Chromium form gets the desktop page.  The frozen version
  // must stay consistent with navigator.userAgentData brands (the JS layer
  // emits the same triple) and with navigator.platform/vendor.  See version.h.
#if defined(_WIN32)
  return "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, "
         "like Gecko) Chrome/131.0.0.0 Safari/537.36";
#elif defined(__APPLE__)
  return "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 (KHTML, "
         "like Gecko) Chrome/131.0.0.0 Safari/537.36";
#else
  return "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) "
         "Chrome/131.0.0.0 Safari/537.36";
#endif
}

} // namespace neko::base
