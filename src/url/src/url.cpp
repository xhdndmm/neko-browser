#include "neko/url/url.h"

#include "neko/base/encoding.h"
#include "neko/base/string_util.h"

#include <algorithm>
#include <string>
#include <string_view>

namespace neko::url {
namespace {

constexpr std::string_view kHexDigits = "0123456789ABCDEF";

bool IsAsciiAlpha(char c)
{
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool IsAsciiDigit(char c)
{
  return c >= '0' && c <= '9';
}

int HexValue(char c)
{
  if (IsAsciiDigit(c)) {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}

bool IsUnreserved(char c)
{
  return IsAsciiAlpha(c) || IsAsciiDigit(c) || c == '-' || c == '.' || c == '_' || c == '~';
}

// Characters allowed in a (non-bracketed) host.  Forbids whitespace, control
// characters and path delimiters; '%' is allowed for percent-encoded hosts.
// True when |c| is an ASCII control character (0x00-0x1F or 0x7F).  These
// must never appear raw in a URL's path/query: they are not valid in a
// request target and would let untrusted input inject bytes into the HTTP
// request line (CRLF injection).
bool IsControlChar(char c)
{
  const unsigned char u = static_cast<unsigned char>(c);
  return u < 0x20 || u == 0x7F;
}

bool IsValidHostChar(char c)
{
  return IsUnreserved(c) || c == '!' || c == '$' || c == '&' || c == '\'' || c == '(' || c == ')' ||
         c == '*' || c == '+' || c == ',' || c == ';' || c == '=' || c == '%';
}

// True when the host is an IPv6 literal (contains ':'), which must be
// bracketed when serialized.
bool IsBracketedHost(std::string_view host)
{
  return host.find(':') != std::string_view::npos;
}

bool IsSchemeChar(char c, bool first)
{
  if (first) {
    return IsAsciiAlpha(c);
  }
  return IsAsciiAlpha(c) || IsAsciiDigit(c) || c == '+' || c == '-' || c == '.';
}

// Parses a decimal port; returns false for empty or out-of-range input.
bool ParsePort(std::string_view text, std::optional<uint16_t>& out)
{
  if (text.empty()) {
    return false;
  }
  uint32_t value = 0;
  for (const char c : text) {
    if (!IsAsciiDigit(c)) {
      return false;
    }
    value = value * 10 + static_cast<uint32_t>(c - '0');
    if (value > 65535) {
      return false;
    }
  }
  out = static_cast<uint16_t>(value);
  return true;
}

void RemoveLastSegment(std::string& output)
{
  const size_t slash = output.rfind('/');
  if (slash == std::string::npos) {
    output.clear();
  } else {
    output.erase(slash);
  }
}

// RFC 3986 5.2.4 remove_dot_segments.
std::string RemoveDotSegments(std::string_view path)
{
  std::string input(path);
  std::string output;
  while (!input.empty()) {
    if (input.rfind("../", 0) == 0) {
      input.erase(0, 3);
    } else if (input.rfind("./", 0) == 0) {
      input.erase(0, 2);
    } else if (input.rfind("/./", 0) == 0) {
      input.erase(0, 2); // "/./" -> "/"
    } else if (input == "/.") {
      input = "/";
    } else if (input.rfind("/../", 0) == 0) {
      input.erase(0, 3); // "/../" -> "/"
      RemoveLastSegment(output);
    } else if (input == "/..") {
      input = "/";
      RemoveLastSegment(output);
    } else if (input == "." || input == "..") {
      input.clear();
    } else {
      // Move the first path segment (including a leading '/') to output.
      const size_t seg_end = input.find('/', 1);
      if (seg_end == std::string::npos) {
        output += input;
        input.clear();
      } else {
        output += input.substr(0, seg_end);
        input.erase(0, seg_end);
      }
    }
  }
  return output;
}

std::string SerializeHost(std::string_view host)
{
  if (IsBracketedHost(host)) {
    std::string out;
    out.push_back('[');
    out += host;
    out.push_back(']');
    return out;
  }
  return std::string(host);
}

} // namespace

// Parses the authority (userinfo@host:port) into |url|.
bool ParseAuthority(std::string_view authority, Url& url)
{
  if (std::any_of(authority.begin(), authority.end(), IsControlChar)) {
    return false;
  }
  std::string_view hostport = authority;

  const size_t at = authority.rfind('@');
  if (at != std::string_view::npos) {
    const std::string_view userinfo = authority.substr(0, at);
    hostport = authority.substr(at + 1);
    const size_t colon = userinfo.find(':');
    if (colon != std::string_view::npos) {
      url.username_ = std::string(userinfo.substr(0, colon));
      url.password_ = std::string(userinfo.substr(colon + 1));
    } else {
      url.username_ = std::string(userinfo);
    }
  }

  if (hostport.empty()) {
    return true; // Caller rejects empty hosts for special schemes.
  }

  if (hostport[0] == '[') {
    // IPv6 literal (kept verbatim; full validation is future work).
    const size_t close = hostport.find(']');
    if (close == std::string_view::npos) {
      return false;
    }
    url.host_ = std::string(hostport.substr(1, close - 1));
    const std::string_view rest = hostport.substr(close + 1);
    if (rest.empty()) {
      return true;
    }
    if (rest[0] != ':') {
      return false;
    }
    return ParsePort(rest.substr(1), url.port_);
  }

  const size_t colon = hostport.rfind(':');
  if (colon == std::string_view::npos) {
    url.host_ = base::ToLower(hostport);
  } else {
    url.host_ = base::ToLower(hostport.substr(0, colon));
    const std::string_view port = hostport.substr(colon + 1);
    if (!port.empty() && !ParsePort(port, url.port_)) {
      return false;
    }
  }
  for (const char c : url.host_) {
    if (!IsValidHostChar(c)) {
      return false;
    }
  }
  return true;
}

// Splits the remainder of a URL (after scheme or authority) into
// path / query / fragment.  Rejects control characters anywhere in the
// path/query portion.
base::Result<void> SplitPathQueryFragment(std::string_view rest, Url& url)
{
  for (const char c : rest) {
    if (IsControlChar(c)) {
      return base::Err(base::Error::Parse("URL contains a control character"));
    }
  }

  // Strip the client-only fragment first. A '?' in a fragment must never
  // become part of the HTTP request target, including on relative redirects.
  const auto hash = rest.find('#');
  if (hash != std::string_view::npos) {
    url.has_fragment_ = true;
    url.fragment_ = rest.substr(hash + 1);
    rest = rest.substr(0, hash);
  }
  const auto question = rest.find('?');
  if (question != std::string_view::npos) {
    url.has_query_ = true;
    url.query_ = rest.substr(question + 1);
    rest = rest.substr(0, question);
  }
  url.path_ = RemoveDotSegments(rest);
  if (url.has_authority_ && url.path_.empty())
    url.path_ = "/";
  return base::Ok();
}

base::Result<Url> ParseAbsoluteInternal(std::string_view input)
{
  const size_t colon = input.find(':');
  if (colon == std::string_view::npos) {
    return base::Err(base::Error::Parse("URL is missing a scheme"));
  }
  const std::string_view scheme = input.substr(0, colon);
  if (scheme.empty() || !IsSchemeChar(scheme[0], /*first=*/true)) {
    return base::Err(base::Error::Parse("URL scheme must start with a letter"));
  }
  for (const char c : scheme) {
    if (!IsSchemeChar(c, /*first=*/false)) {
      return base::Err(base::Error::Parse("URL scheme contains an invalid character"));
    }
  }

  Url url;
  url.scheme_ = base::ToLower(scheme);
  std::string_view rest = input.substr(colon + 1);

  if (rest.size() >= 2 && rest[0] == '/' && rest[1] == '/') {
    url.has_authority_ = true;
    rest = rest.substr(2);
    const size_t authority_end = rest.find_first_of("/?#");
    const std::string_view authority = rest.substr(0, authority_end);
    if (!ParseAuthority(authority, url)) {
      return base::Err(base::Error::Parse("invalid URL authority"));
    }
    if (IsSpecialScheme(url.scheme_) && url.host_.empty()) {
      return base::Err(base::Error::Parse("URL has an empty host"));
    }
    rest =
        (authority_end == std::string_view::npos) ? std::string_view{} : rest.substr(authority_end);
  } else if (IsSpecialScheme(url.scheme_)) {
    // Special schemes always use "//".
    return base::Err(base::Error::Parse("special scheme requires '//'"));
  }

  const base::Result<void> split = SplitPathQueryFragment(rest, url);
  if (!split) {
    return base::Err(split.error());
  }
  return url;
}

// Resolves an input that starts with "//" (network-path reference).
base::Result<Url> ResolveNetworkPath(std::string_view input, const Url& base)
{
  Url url;
  url.scheme_ = base.scheme();
  url.has_authority_ = true;
  std::string_view rest = input.substr(2);
  const size_t authority_end = rest.find_first_of("/?#");
  const std::string_view authority = rest.substr(0, authority_end);
  if (!ParseAuthority(authority, url)) {
    return base::Err(base::Error::Parse("invalid URL authority"));
  }
  if (IsSpecialScheme(url.scheme_) && url.host_.empty()) {
    return base::Err(base::Error::Parse("URL has an empty host"));
  }
  rest =
      (authority_end == std::string_view::npos) ? std::string_view{} : rest.substr(authority_end);
  const base::Result<void> split = SplitPathQueryFragment(rest, url);
  if (!split) {
    return base::Err(split.error());
  }
  return url;
}

std::string MergePaths(const Url& base, std::string_view relative)
{
  if (base.has_authority() && base.path().empty()) {
    return std::string("/") + std::string(relative);
  }
  const std::string& base_path = base.path();
  const size_t last_slash = base_path.rfind('/');
  if (last_slash == std::string::npos) {
    return std::string(relative);
  }
  return base_path.substr(0, last_slash + 1) + std::string(relative);
}

// RFC 3986 5.2.2 relative reference resolution.
base::Result<Url> ResolveRelative(std::string_view input, const Url& base)
{
  if (input.empty() || input.front() == '#') {
    if (std::any_of(input.begin(), input.end(), IsControlChar))
      return base::Err(base::Error::Parse("URL contains a control character"));
    Url result = base;
    result.has_fragment_ = !input.empty();
    result.fragment_ = input.empty() ? std::string_view{} : input.substr(1);
    return result;
  }

  Url result;
  result.scheme_ = base.scheme();
  result.has_authority_ = base.has_authority();
  result.username_ = base.username();
  result.password_ = base.password();
  result.host_ = base.host();
  result.port_ = base.port();

  std::string merged;
  if (input.front() != '/') {
    merged = input.front() == '?' ? base.path() + std::string(input) : MergePaths(base, input);
    input = merged;
  }
  const auto split = SplitPathQueryFragment(input, result);
  if (!split)
    return base::Err(split.error());
  return result;
}

base::Result<Url> Url::Parse(std::string_view input)
{
  return ParseAbsoluteInternal(input);
}

base::Result<Url> Url::Parse(std::string_view input, const Url& base)
{
  // Absolute references: a scheme appears before any of '/', '?', '#'.
  const size_t colon = input.find(':');
  const size_t delim = input.find_first_of("/?#");
  if (colon != std::string_view::npos && colon > 0 &&
      (delim == std::string_view::npos || colon < delim)) {
    bool scheme_ok = IsAsciiAlpha(input[0]);
    for (size_t i = 1; i < colon && scheme_ok; ++i) {
      scheme_ok = IsSchemeChar(input[i], /*first=*/false);
    }
    if (scheme_ok) {
      return ParseAbsoluteInternal(input);
    }
    // Otherwise the ':' is part of a relative path segment.
  }

  if (input.size() >= 2 && input[0] == '/' && input[1] == '/') {
    return ResolveNetworkPath(input, base);
  }
  return ResolveRelative(input, base);
}

uint16_t Url::effective_port() const
{
  if (port_.has_value()) {
    return port_.value();
  }
  return DefaultPortForScheme(scheme_);
}

std::string Url::Serialize(bool include_fragment) const
{
  std::string out = scheme_;
  out.push_back(':');
  if (has_authority_) {
    out += "//";
    if (!username_.empty() || !password_.empty()) {
      out += username_;
      if (!password_.empty()) {
        out.push_back(':');
        out += password_;
      }
      out.push_back('@');
    }
    out += SerializeHost(host_);
    if (port_.has_value() && port_.value() != DefaultPortForScheme(scheme_)) {
      out.push_back(':');
      out += std::to_string(port_.value());
    }
  }
  out += path_;
  if (has_query_) {
    out.push_back('?');
    out += query_;
  }
  if (include_fragment && has_fragment_) {
    out.push_back('#');
    out += fragment_;
  }
  return out;
}

std::string Url::Origin() const
{
  // HTML Standard 4.4.1.2 / the URL Standard: only schemes that use the
  // "//" authority syntax with a host have a tuple origin.  Everything else
  // -- data:, javascript:, file:, about: and the rest -- has an *opaque*
  // origin, which serializes as "null".
  //
  // This function used to unconditionally build "scheme://host", so a data:
  // URL reported the origin "data://" and a file: URL reported "file://".
  // Those are constant strings, which would have made every data: document
  // same-origin with every other data: document (and likewise for file:), the
  // moment the Same-Origin Policy was wired up to this value.
  if (!IsSpecialScheme(scheme_)) {
    return "null";
  }
  std::string out = scheme_;
  out += "://";
  out += SerializeHost(host_);
  const uint16_t default_port = DefaultPortForScheme(scheme_);
  if (port_.has_value() && port_.value() != default_port) {
    out.push_back(':');
    out += std::to_string(port_.value());
  }
  return out;
}

namespace {

std::string EncodeComponent(std::string_view input, bool form)
{
  std::string out;
  out.reserve(input.size());
  for (const char ch : input) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if (form && ch == ' ') {
      out.push_back('+');
    } else if (form ? (IsUnreserved(ch) && ch != '~') || ch == '*' : IsUnreserved(ch)) {
      out.push_back(ch);
    } else {
      out.push_back('%');
      out.push_back(kHexDigits[c >> 4]);
      out.push_back(kHexDigits[c & 0x0F]);
    }
  }
  return out;
}

} // namespace

namespace {

// URL §§1.3, 4.4. Component assignments use a parser state override: a
// delimiter in the value cannot turn part of it into a different field.
std::string EncodeWeb(std::string_view input, Url::Component part, bool special)
{
  using Part = Url::Component;
  std::string_view extra;
  switch (part) {
  case Part::kUsername:
  case Part::kPassword:
    extra = " \"#<>?^`{}/:;=@[\\]|";
    break;
  case Part::kPathname:
    extra = " \"#<>?^`{}";
    break;
  case Part::kSearch:
    extra = special ? " \"#<>'" : " \"#<>";
    break;
  case Part::kHash:
    extra = " \"<>`";
    break;
  default:
    break;
  }
  std::string encoded;
  encoded.reserve(input.size());
  for (const char ch : input) {
    const auto byte = static_cast<unsigned char>(ch);
    if (byte < 0x20 || byte > 0x7E || extra.find(ch) != std::string_view::npos) {
      encoded += '%';
      encoded += kHexDigits[byte >> 4];
      encoded += kHexDigits[byte & 15];
    } else {
      encoded += ch;
    }
  }
  return encoded;
}

} // namespace

void Url::NormalizeWebComponents()
{
  if (port_ && *port_ == DefaultPortForScheme(scheme_) && IsSpecialScheme(scheme_))
    port_.reset();
  username_ = EncodeWeb(username_, Component::kUsername, false);
  password_ = EncodeWeb(password_, Component::kPassword, false);
  if (has_authority_)
    path_ = EncodeWeb(path_, Component::kPathname, false);
  query_ = EncodeWeb(query_, Component::kSearch, IsSpecialScheme(scheme_));
  fragment_ = EncodeWeb(fragment_, Component::kHash, false);
}

std::string Url::GetComponent(Component part) const
{
  const bool port_visible =
      port_ && (!IsSpecialScheme(scheme_) || *port_ != DefaultPortForScheme(scheme_));
  switch (part) {
  case Component::kHref:
    return Serialize(true);
  case Component::kOrigin:
    return Origin();
  case Component::kProtocol:
    return scheme_ + ":";
  case Component::kUsername:
    return username_;
  case Component::kPassword:
    return password_;
  case Component::kHost:
    return SerializeHost(host_) + (port_visible ? ":" + std::to_string(*port_) : "");
  case Component::kHostname:
    return SerializeHost(host_);
  case Component::kPort:
    return port_visible ? std::to_string(*port_) : "";
  case Component::kPathname:
    return path_;
  case Component::kSearch:
    return query_.empty() ? "" : "?" + query_;
  case Component::kHash:
    return fragment_.empty() ? "" : "#" + fragment_;
  }
  return {};
}

bool Url::SetComponent(Component part, std::string_view value)
{
  const bool special = IsSpecialScheme(scheme_);
  switch (part) {
  case Component::kHref: {
    auto parsed = Parse(value);
    if (!parsed)
      return false;
    *this = std::move(parsed).value();
    NormalizeWebComponents();
    return true;
  }
  case Component::kOrigin:
    return false;
  case Component::kProtocol: {
    const auto scheme = value.substr(0, value.find(':'));
    if (scheme.empty() || !IsAsciiAlpha(scheme.front()) ||
        !std::all_of(scheme.begin(), scheme.end(), [](char c) { return IsSchemeChar(c, false); }))
      return false;
    const auto lower = base::ToLower(scheme);
    if (IsSpecialScheme(lower) != special || lower == "file" || scheme_ == "file")
      return false;
    scheme_ = lower;
    if (special && port_ && *port_ == DefaultPortForScheme(scheme_))
      port_.reset();
    return true;
  }
  case Component::kUsername:
  case Component::kPassword:
    if (host_.empty() || scheme_ == "file")
      return false;
    (part == Component::kUsername ? username_ : password_) = EncodeWeb(value, part, special);
    return true;
  case Component::kHost:
  case Component::kHostname: {
    if (!has_authority_ || value.find_first_of("@/?#\\") != std::string_view::npos)
      return false;
    Url parsed;
    if (!ParseAuthority(value, parsed) || parsed.host_.empty() ||
        (part == Component::kHostname && (parsed.port_ || value.ends_with(':'))))
      return false;
    host_ = std::move(parsed.host_);
    // A host with no port leaves an existing non-default port in place.
    if (parsed.port_) {
      port_ = parsed.port_;
      if (special && *port_ == DefaultPortForScheme(scheme_))
        port_.reset();
    }
    return true;
  }
  case Component::kPort: {
    if (host_.empty() || scheme_ == "file")
      return false;
    std::optional<std::uint16_t> number;
    if (!value.empty() && !ParsePort(value, number))
      return false;
    if (special && number && *number == DefaultPortForScheme(scheme_))
      number.reset();
    port_ = number;
    return true;
  }
  case Component::kPathname: {
    if (!has_authority_)
      return false;
    auto path = EncodeWeb(value, part, special);
    if (special)
      std::replace(path.begin(), path.end(), '\\', '/');
    if (!path.starts_with('/'))
      path.insert(path.begin(), '/');
    path_ = RemoveDotSegments(path);
    return true;
  }
  case Component::kSearch:
    has_query_ = !value.empty();
    if (value.starts_with('?'))
      value.remove_prefix(1);
    query_ = EncodeWeb(value, part, special);
    return true;
  case Component::kHash:
    has_fragment_ = !value.empty();
    if (value.starts_with('#'))
      value.remove_prefix(1);
    fragment_ = EncodeWeb(value, part, special);
    return true;
  }
  return false;
}

std::string PercentEncode(std::string_view input)
{
  return EncodeComponent(input, false);
}

std::string FormEncodeComponent(std::string_view input)
{
  return EncodeComponent(input, true);
}

std::string FormDecodeComponent(std::string_view input)
{
  std::string field(input);
  std::replace(field.begin(), field.end(), '+', ' ');
  return base::encoding::DecodeUtf8WithoutBom(PercentDecode(field));
}

std::string PercentDecode(std::string_view input)
{
  std::string out;
  out.reserve(input.size());
  for (size_t i = 0; i < input.size(); ++i) {
    if (input[i] == '%' && i + 2 < input.size()) {
      const int hi = HexValue(input[i + 1]);
      const int lo = HexValue(input[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    }
    out.push_back(input[i]);
  }
  return out;
}

uint16_t DefaultPortForScheme(std::string_view scheme)
{
  if (scheme == "http" || scheme == "ws") {
    return 80;
  }
  if (scheme == "https" || scheme == "wss") {
    return 443;
  }
  if (scheme == "ftp") {
    return 21;
  }
  return 0;
}

bool IsSpecialScheme(std::string_view scheme)
{
  return scheme == "http" || scheme == "https" || scheme == "ws" || scheme == "wss" ||
         scheme == "ftp";
}

} // namespace neko::url
