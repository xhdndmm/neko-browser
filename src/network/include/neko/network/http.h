#pragma once

#include "neko/base/status.h"
#include "neko/network/tls_socket.h"
#include "neko/url/url.h"

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace neko::network {

struct HttpHeader
{
  std::string name; // lowercased
  std::string value;
};

// RFC 9110 field-name (token) and field-value checks shared by HTTP and
// the Fetch/XHR boundary. Inputs are bytes, not Unicode text.
bool IsValidHeaderFieldName(std::string_view name);
bool IsValidHeaderFieldValue(std::string_view value);

// A parsed HTTP/1.1 response.
struct HttpResponse
{
  int status_code = 0;
  std::string reason;
  std::vector<HttpHeader> headers;
  std::string body;

  // The URL the response was received from (the request URL, or the final
  // hop's URL after following redirects).  Set by HttpGet so callers can
  // resolve relative references against the real document URL.
  std::string final_url;

  // First header value matching |name| (case-insensitive), or empty.
  std::string GetHeader(std::string_view name) const;
};

// Parses a raw HTTP/1.1 response (status line, headers, body).  Handles
// Content-Length and chunked Transfer-Encoding.
base::Result<HttpResponse> ParseHttpResponse(std::string_view raw);

// Provides per-request extra headers (e.g. a Cookie header computed by the
// browser layer).  Re-invoked for every redirect hop so cookies stay scoped
// to the actual request host.
using HeaderProvider = std::function<std::vector<HttpHeader>(const url::Url&)>;

// Decodes a data: URL (RFC 2397) into a 200 response.  The metadata before the
// comma is the media type (default "text/plain;charset=US-ASCII"), a trailing
// ";base64" parameter marks a base64 payload (any case) and the data part is
// percent-decoded either way.  Loading a data: URL never touches the network:
// HttpGet routes them here so every resource loader keeps one entry point.
// Malformed URLs and payloads return InvalidArgument / Parse errors.
base::Result<HttpResponse> DecodeDataUrl(std::string_view url);

// Follows this many redirect hops before returning the 3xx response itself.
inline constexpr int kDefaultRedirectLimit = 5;

// Sends a GET request and returns the final response, following redirects
// (301/302/303/307/308) up to |redirect_limit| times.  |extra_headers| is
// consulted for each hop.  http:// and https:// are supported; https://
// verifies the server certificate (see TlsSocket), using |tls_options|
// (e.g. an extra trust anchor for tests).  Response bodies are decoded per
// Content-Encoding (gzip / deflate).  data: URLs are decoded locally (see
// DecodeDataUrl).  Any other scheme returns a NOT IMPLEMENTED error.
//
// Connections are pooled and reused per origin (see http_client.h); pass an
// own HttpClient instead when an isolated pool is needed.
base::Result<HttpResponse> HttpGet(const url::Url& url,
                                   int redirect_limit = kDefaultRedirectLimit,
                                   const HeaderProvider& extra_headers = {},
                                   const TlsOptions& tls_options = {});

// Sends a POST request with |body| and |content_type|, following redirects
// with the same rules as HttpClient::Post.  Used by form submission
// (application/x-www-form-urlencoded).
base::Result<HttpResponse>
HttpPost(const url::Url& url,
         std::string_view body,
         std::string_view content_type = "application/x-www-form-urlencoded",
         int redirect_limit = kDefaultRedirectLimit,
         const HeaderProvider& extra_headers = {},
         const TlsOptions& tls_options = {});

} // namespace neko::network
