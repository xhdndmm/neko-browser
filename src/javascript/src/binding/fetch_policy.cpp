// Fetch response tainting, CORS checks and filtered headers.
// https://fetch.spec.whatwg.org/#concept-filtered-response
#include "neko/base/encoding.h"
#include "neko/base/string_util.h"
#include "neko/network/http.h"
#include "neko/security/origin.h"

#include "binding_internal.h"
#include "fetch_internal.h"
#include "headers_internal.h"

#include <algorithm>
#include <charconv>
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

namespace {

bool IsHttp(const url::Url& target)
{
  return target.scheme() == "http" || target.scheme() == "https";
}

bool HasCredentials(const url::Url& target)
{
  return !target.username().empty() || !target.password().empty();
}

bool SingleRange(std::string_view value)
{
  if (!value.starts_with("bytes="))
    return false;
  value.remove_prefix(6);
  const auto* end = value.data() + value.size();
  std::uint64_t start = 0;
  const auto first = std::from_chars(value.data(), end, start);
  if (first.ec != std::errc{} || first.ptr == end || *first.ptr != '-')
    return false;
  if (first.ptr + 1 == end)
    return true;
  std::uint64_t stop = 0;
  const auto last = std::from_chars(first.ptr + 1, end, stop);
  return last.ec == std::errc{} && last.ptr == end && start <= stop;
}

// https://fetch.spec.whatwg.org/#cors-safelisted-request-header
bool IsSimpleHeader(std::string_view name, std::string_view value)
{
  if (value.size() > 128)
    return false;
  const auto lower = base::ToLower(name);
  if (lower == "range")
    return SingleRange(value);
  if (lower == "accept-language" || lower == "content-language")
    return value.find_first_not_of(
               "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz *,-.;=") ==
           std::string_view::npos;
  if (value.find_first_of("\"():<>?@[\\]{}") != std::string_view::npos)
    return false;
  if (lower == "accept")
    return true;
  if (lower != "content-type" || value.find(',') != std::string_view::npos)
    return false;
  const auto mime = base::ToLower(base::Trim(value.substr(0, value.find(';'))));
  return mime == "application/x-www-form-urlencoded" || mime == "multipart/form-data" ||
         mime == "text/plain";
}

base::Result<FetchResponse> LegacyExchange(Impl& impl, const FetchRequest& request, bool xhr)
{
  // Preserve the two original, more limited standalone embedder hooks.
  if (!xhr && impl.apis.fetch && request.method == "GET")
    return impl.apis.fetch(request.url, request.headers);
  if (impl.apis.xhr_request)
    return impl.apis.xhr_request(request.url, request.method, request.headers, request.body);
  return base::Err(base::Error::Network("No transport for this request"));
}

base::Result<void> FilterFetchResponse(FetchResponse& response,
                                       const security::Origin& origin,
                                       bool cors,
                                       bool include_credentials)
{
  response.cors = cors;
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

bool IsRedirect(int status)
{
  return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

void RewriteRequest(FetchRequest& request, int status, bool changes_origin)
{
  const bool discard_body = ((status == 301 || status == 302) && request.method == "POST") ||
                            (status == 303 && request.method != "GET" && request.method != "HEAD");
  if (discard_body) {
    request.method = "GET";
    request.body.clear();
  }
  std::erase_if(request.headers, [&](const auto& field) {
    const auto name = base::ToLower(field.first);
    if (changes_origin && name == "authorization")
      return true;
    return discard_body && (name == "content-type" || name == "content-encoding" ||
                            name == "content-language" || name == "content-location");
  });
}

// Borrowed only for the duration of a single fetch, including its redirects.
struct FetchContext
{
  std::string_view document_url;
  bool has_location;
  const decltype(PageApis::request)& exchange;
  bool legacy = false;
};

base::Result<FetchResponse>
FetchWithPolicy(const FetchContext& context, FetchRequest request, FetchOptions options)
{
  const bool standalone = !context.has_location && context.document_url.empty();
  auto origin = PageOrigin(context.document_url);
  const bool include = options.credentials == Credentials::kInclude;
  bool cors = false;
  auto target = url::Url::Parse(request.url);
  if (!target && !standalone)
    return base::Err(base::Error::Network("Invalid request URL"));
  for (const auto& [name, value] : request.headers) {
    if (!network::IsValidHeaderFieldName(name) || !network::IsValidHeaderFieldValue(value) ||
        IsForbiddenRequestHeader(name, value))
      return base::Err(base::Error::Network("Invalid request header"));
  }

  for (int hop = 0;; ++hop) {
    const bool http = target && IsHttp(target.value());
    if (target && ((!http && target.value().scheme() != "data") || HasCredentials(target.value())))
      return base::Err(base::Error::Network("Unsupported request URL"));
    if (target)
      request.url = target.value().Serialize();
    cors = cors ||
           (!standalone && http && !origin.IsSameOrigin(security::Origin::FromUrl(target.value())));
    request.send_credentials =
        http && (include || (!cors && options.credentials == Credentials::kSameOrigin));

    // Never send an unsafe method or author header without a successful
    // preflight. The browser-supplied Origin is outside the author list.
    if (cors &&
        ((request.method != "GET" && request.method != "HEAD" && request.method != "POST") ||
         std::ranges::any_of(request.headers,
                             [](const auto& h) { return !IsSimpleHeader(h.first, h.second); })))
      return base::Err(base::Error::NotImplemented("CORS preflight required"));

    const bool send_origin =
        !standalone && http && (cors || (request.method != "GET" && request.method != "HEAD"));
    if (send_origin)
      request.headers.emplace_back("origin", origin.Serialize());
    auto result = context.exchange(request);
    if (send_origin)
      request.headers.pop_back();
    if (!result)
      return result;
    auto& response = result.value();
    response.redirected = hop > 0;
    if (response.final_url.empty()) {
      response.final_url = request.url;
    } else {
      auto final = url::Url::Parse(response.final_url);
      if (!final || HasCredentials(final.value()) ||
          (!IsHttp(final.value()) &&
           !(target && target.value().scheme() == "data" && final.value().scheme() == "data")))
        return base::Err(base::Error::Network("Invalid response URL"));
      response.final_url = final.value().Serialize();
      // Only the old transport hooks can report an already-followed redirect.
      if (response.final_url != request.url) {
        if (!context.legacy)
          return base::Err(base::Error::Network("Unexpected transport redirect"));
        response.redirected = true;
        cors =
            cors || (!standalone && !origin.IsSameOrigin(security::Origin::FromUrl(final.value())));
        target = std::move(final);
      }
    }

    std::optional<std::string> location;
    if (IsRedirect(response.status)) {
      for (const auto& [name, value] : response.headers) {
        if (!base::AsciiEqualsIgnoreCase(name, "location"))
          continue;
        if (location)
          return base::Err(base::Error::Network("Ambiguous redirect location"));
        location = value;
      }
    }
    const auto access = FilterFetchResponse(response, origin, cors, include);
    if (!access)
      return base::Err(access.error());
    if (!location) {
      if (options.module && target)
        response.final_url = target.value().Serialize(/*include_fragment=*/true);
      return result;
    }
    if (!target || hop >= 20)
      return base::Err(base::Error::Network("Invalid redirect chain"));
    auto next = url::Url::Parse(*location, target.value());
    if (!next || !IsHttp(next.value()) || HasCredentials(next.value()) ||
        (target.value().scheme() == "https" && next.value().scheme() == "http"))
      return base::Err(base::Error::Network("Invalid redirect destination"));
    if (target.value().has_fragment() && !next.value().has_fragment())
      next.value().SetComponent(url::Url::Component::kHash, "#" + target.value().fragment());
    const bool changes_origin = !security::Origin::FromUrl(target.value())
                                     .IsSameOrigin(security::Origin::FromUrl(next.value()));
    // Once a CORS request changes origins, its origin serializes as null.
    if (cors && changes_origin)
      origin = security::Origin::Opaque();
    RewriteRequest(request, response.status, changes_origin);
    target = std::move(next);
  }
}

} // namespace

base::Result<FetchResponse> PerformFetch(Impl& impl, FetchRequest request, FetchOptions options)
{
  const bool has_location = static_cast<bool>(impl.apis.location_href);
  if (impl.apis.request) {
    return FetchWithPolicy(
        {impl.document_url, has_location, impl.apis.request}, std::move(request), options);
  }
  const decltype(PageApis::request) legacy = [&](const FetchRequest& req) {
    return LegacyExchange(impl, req, options.xhr);
  };
  return FetchWithPolicy(
      {impl.document_url, has_location, legacy, true}, std::move(request), options);
}

std::future<base::Result<FetchResponse>>
SubmitXhr(Impl& impl, FetchRequest request, FetchOptions options)
{
  return impl.apis.submit_xhr([document_url = impl.document_url,
                               has_location = static_cast<bool>(impl.apis.location_href),
                               exchange = impl.apis.request,
                               request = std::move(request),
                               options]() mutable {
    return FetchWithPolicy({document_url, has_location, exchange}, std::move(request), options);
  });
}

bool IsJavaScriptMimeTypeEssence(std::string_view value)
{
  // https://mimesniff.spec.whatwg.org/#javascript-mime-type
  static constexpr std::string_view types[] = {"application/ecmascript",
                                               "application/javascript",
                                               "application/x-ecmascript",
                                               "application/x-javascript",
                                               "text/ecmascript",
                                               "text/javascript",
                                               "text/javascript1.0",
                                               "text/javascript1.1",
                                               "text/javascript1.2",
                                               "text/javascript1.3",
                                               "text/javascript1.4",
                                               "text/javascript1.5",
                                               "text/jscript",
                                               "text/livescript",
                                               "text/x-ecmascript",
                                               "text/x-javascript"};
  return std::ranges::any_of(
      types, [value](auto type) { return base::AsciiEqualsIgnoreCase(value, type); });
}

base::Result<FetchResponse>
LoadModuleScript(Impl& impl, const std::string& url, bool include_credentials)
{
  FetchRequest request;
  request.url = url;
  FetchOptions options;
  options.module = true;
  if (include_credentials)
    options.credentials = Credentials::kInclude;
  auto result = PerformFetch(impl, std::move(request), options);
  if (!result)
    return result;
  auto& response = result.value();
  if (response.status < 200 || response.status >= 300 || response.status == 204 ||
      response.status == 205)
    return base::Err(base::Error::Javascript("HTTP " + std::to_string(response.status) + " " +
                                             response.status_text));
  const auto field =
      std::ranges::find(response.headers, "content-type", &StringPairs::value_type::first);
  if (field == response.headers.end() ||
      !IsJavaScriptMimeTypeEssence(
          base::Trim(std::string_view(field->second).substr(0, field->second.find(';')))))
    return base::Err(base::Error::Javascript("Expected a JavaScript module MIME type"));
  // HTML fetch-a-single-module-script always uses UTF-8, regardless of charset.
  std::string_view bytes = response.body;
  if (bytes.starts_with("\xef\xbb\xbf"))
    bytes.remove_prefix(3);
  response.body = base::encoding::DecodeUtf8WithoutBom(bytes);
  return result;
}

} // namespace neko::javascript
