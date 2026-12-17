// Fetch response tainting, CORS checks and filtered headers.
// https://fetch.spec.whatwg.org/#concept-filtered-response
#include "neko/base/string_util.h"
#include "neko/network/http.h"
#include "neko/security/origin.h"

#include "binding_internal.h"
#include "headers_internal.h"

#include <algorithm>
#include <map>
#include <set>
#include <string_view>

namespace neko::javascript {
namespace {

security::Origin PageOrigin(std::string_view page_url)
{
  const auto page = url::Url::Parse(page_url);
  return page ? security::Origin::FromUrl(page.value()) : security::Origin::Opaque();
}

bool IsSafeResponseHeader(std::string_view name)
{
  return name == "cache-control" || name == "content-language" || name == "content-length" ||
         name == "content-type" || name == "expires" || name == "last-modified" || name == "pragma";
}

using Fields = std::map<std::string, std::string, std::less<>>;

// A malformed list grants no extra names. Multiple field lines have already
// been combined, so a second Allow-Origin cannot override the first.
std::set<std::string> ExposedNames(const Fields& fields)
{
  std::set<std::string> names;
  const auto it = fields.find("access-control-expose-headers");
  if (it == fields.end())
    return names;
  for (auto name : base::Split(it->second, ',')) {
    name = base::Trim(name);
    if (name.empty())
      continue;
    if (!network::IsValidHeaderFieldName(name))
      return {};
    names.insert(base::ToLower(name));
  }
  return names;
}

bool GrantsAccess(const Fields& fields, const security::Origin& origin, bool include_credentials)
{
  const auto allow = fields.find("access-control-allow-origin");
  if (allow == fields.end())
    return false;
  if (!include_credentials && allow->second == "*")
    return true;
  if (allow->second != origin.Serialize())
    return false;
  const auto credentials = fields.find("access-control-allow-credentials");
  return !include_credentials || (credentials != fields.end() && credentials->second == "true");
}

} // namespace

bool IsForbiddenMethod(std::string_view method)
{
  return base::AsciiEqualsIgnoreCase(method, "CONNECT") ||
         base::AsciiEqualsIgnoreCase(method, "TRACE") ||
         base::AsciiEqualsIgnoreCase(method, "TRACK");
}

std::string NormalizeMethod(std::string_view method)
{
  auto upper = base::ToUpper(method);
  if (upper == "DELETE" || upper == "GET" || upper == "HEAD" || upper == "OPTIONS" ||
      upper == "POST" || upper == "PUT")
    return upper;
  return std::string(method);
}

// https://fetch.spec.whatwg.org/#forbidden-request-header
bool IsForbiddenRequestHeader(std::string_view name, std::string_view value)
{
  static constexpr std::string_view forbidden[] = {"accept-charset",
                                                   "accept-encoding",
                                                   "access-control-request-headers",
                                                   "access-control-request-method",
                                                   "connection",
                                                   "content-length",
                                                   "cookie",
                                                   "cookie2",
                                                   "date",
                                                   "dnt",
                                                   "expect",
                                                   "host",
                                                   "keep-alive",
                                                   "origin",
                                                   "referer",
                                                   "set-cookie",
                                                   "te",
                                                   "trailer",
                                                   "transfer-encoding",
                                                   "upgrade",
                                                   "via"};
  const auto lower = base::ToLower(name);
  if (lower.starts_with("proxy-") || lower.starts_with("sec-") ||
      std::ranges::find(forbidden, lower) != std::end(forbidden))
    return true;
  if (lower == "x-http-method" || lower == "x-http-method-override" ||
      lower == "x-method-override") {
    for (auto part : base::Split(value, ',')) {
      if (IsForbiddenMethod(base::Trim(part)))
        return true;
    }
  }
  return false;
}

std::vector<std::pair<std::string, std::string>> CorsRequestHeaders(const std::string& page_url,
                                                                    const std::string& request_url,
                                                                    std::string_view method)
{
  const auto target = url::Url::Parse(request_url);
  const auto origin = PageOrigin(page_url);
  if (!page_url.empty() && target && target.value().scheme() != "data" &&
      ((method != "GET" && method != "HEAD") ||
       !origin.IsSameOrigin(security::Origin::FromUrl(target.value()))))
    return {{"origin", origin.Serialize()}};
  return {};
}

base::Result<void> FilterFetchResponse(const std::string& page_url,
                                       const std::string& request_url,
                                       FetchResponse& response,
                                       bool include_credentials)
{
  const auto requested = url::Url::Parse(request_url);
  const auto final = response.final_url.empty() ? requested : url::Url::Parse(response.final_url);
  const auto origin = PageOrigin(page_url);
  bool cors = false;
  if (requested && final) {
    const bool local = requested.value().scheme() == "data" && final.value().scheme() == "data";
    cors = !page_url.empty() && !local &&
           (!origin.IsSameOrigin(security::Origin::FromUrl(requested.value())) ||
            !origin.IsSameOrigin(security::Origin::FromUrl(final.value())));
    response.final_url = final.value().Serialize(/*include_fragment=*/false);
  } else if (page_url.empty() && response.final_url.empty()) {
    // A standalone embedder with no browsing context can resolve a relative
    // resource itself. There is no redirect, and basic filtering still applies.
    response.final_url = request_url;
  } else {
    return base::Err(base::Error::Network("Invalid response URL"));
  }
  Fields fields;
  for (const auto& [raw_name, raw_value] : response.headers) {
    if (!network::IsValidHeaderFieldName(raw_name) || !network::IsValidHeaderFieldValue(raw_value))
      return base::Err(base::Error::Network("Invalid response header"));
    const auto name = base::ToLower(raw_name);
    // Forbidden in both basic and CORS responses, even with an explicit grant.
    if (name == "set-cookie" || name == "set-cookie2")
      continue;
    auto [it, inserted] = fields.try_emplace(name);
    if (!inserted)
      it->second += ", ";
    it->second += base::Trim(raw_value);
  }

  if (cors && !GrantsAccess(fields, origin, include_credentials))
    return base::Err(base::Error::Network("CORS: response does not grant access to this origin"));

  const auto exposed = cors ? ExposedNames(fields) : std::set<std::string>{};
  const bool all = !cors || (!include_credentials && exposed.contains("*"));
  response.headers.clear();
  for (auto& [name, value] : fields) {
    if (all || IsSafeResponseHeader(name) || exposed.contains(name))
      response.headers.emplace_back(name, std::move(value));
  }
  return base::Ok();
}

} // namespace neko::javascript
