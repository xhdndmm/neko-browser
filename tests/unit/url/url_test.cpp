#include "neko/url/url.h"

#include <gtest/gtest.h>
#include <string>
#include <string_view>

namespace neko::url {
namespace {

// data: URLs are opaque to the URL parser: they round-trip through
// Parse + Serialize unchanged, which is what the resource loaders rely on
// when they hand the URL to the network layer for local decoding.
TEST(UrlTest, DataUrlRoundTripsThroughParseAndSerialize)
{
  const std::string raw =
      "data:application/font-woff;charset=utf-8;base64,d09GRgABAAAAAAZgABAAAAAADAAA%20+Q==";
  const auto parsed = Url::Parse(raw);
  ASSERT_TRUE(parsed.has_value()) << parsed.error().message();
  EXPECT_EQ(parsed.value().scheme(), "data");
  EXPECT_EQ(parsed.value().Serialize(/*include_fragment=*/true), raw);
}

TEST(UrlTest, ParseSimpleHttp)
{
  const auto r = Url::Parse("http://example.com");
  ASSERT_TRUE(r.has_value());
  const Url& u = r.value();
  EXPECT_EQ(u.scheme(), "http");
  EXPECT_EQ(u.host(), "example.com");
  EXPECT_FALSE(u.port().has_value());
  EXPECT_EQ(u.path(), "/");
  EXPECT_EQ(u.effective_port(), 80);
  EXPECT_EQ(u.Serialize(), "http://example.com/");
  EXPECT_EQ(u.Origin(), "http://example.com");
}

TEST(UrlTest, ParseHttpsWithPath)
{
  const auto r = Url::Parse("https://example.com/a/b");
  ASSERT_TRUE(r.has_value());
  const Url& u = r.value();
  EXPECT_EQ(u.scheme(), "https");
  EXPECT_EQ(u.path(), "/a/b");
  EXPECT_EQ(u.effective_port(), 443);
}

TEST(UrlTest, ParsePort)
{
  const auto r = Url::Parse("https://example.com:8443/path");
  ASSERT_TRUE(r.has_value());
  const Url& u = r.value();
  ASSERT_TRUE(u.port().has_value());
  EXPECT_EQ(u.port().value(), 8443);
  EXPECT_EQ(u.Serialize(), "https://example.com:8443/path");
  EXPECT_EQ(u.Origin(), "https://example.com:8443");
}

TEST(UrlTest, EmptyPortIsNormalizedAway)
{
  const auto r = Url::Parse("https://example.com:/path");
  ASSERT_TRUE(r.has_value());
  EXPECT_FALSE(r.value().port().has_value());
  EXPECT_EQ(r.value().Serialize(), "https://example.com/path");
}

TEST(UrlTest, ComponentWritesKeepDelimitersInTheirOwnFields)
{
  auto parsed = Url::Parse("https://example.test:8443/path");
  ASSERT_TRUE(parsed.has_value());
  auto& value = parsed.value();
  using Part = Url::Component;
  EXPECT_TRUE(value.SetComponent(Part::kHost, "new.test"));
  EXPECT_EQ(value.GetComponent(Part::kHost), "new.test:8443");
  EXPECT_TRUE(value.SetComponent(Part::kPort, "443"));
  EXPECT_EQ(value.GetComponent(Part::kPort), "");
  EXPECT_FALSE(value.SetComponent(Part::kHostname, "a.test:22"));
  EXPECT_FALSE(value.SetComponent(Part::kHost, "user@other.test"));
  EXPECT_FALSE(value.SetComponent(Part::kProtocol, "data:"));
  EXPECT_TRUE(value.SetComponent(Part::kPathname, "a/../b #?"));
  EXPECT_TRUE(value.SetComponent(Part::kSearch, "??é#'"));
  EXPECT_TRUE(value.SetComponent(Part::kHash, "#a ?b#c"));
  EXPECT_EQ(value.Serialize(true), "https://new.test/b%20%23%3F??%C3%A9%23%27#a%20?b#c");
  EXPECT_EQ(value.Serialize(), "https://new.test/b%20%23%3F??%C3%A9%23%27");
  EXPECT_FALSE(value.SetComponent(Part::kHref, "relative"));
  EXPECT_EQ(value.GetComponent(Part::kOrigin), "https://new.test");
}

TEST(UrlTest, ParseQueryAndFragment)
{
  const auto r = Url::Parse("https://example.com/a/b?x=1#section");
  ASSERT_TRUE(r.has_value());
  const Url& u = r.value();
  EXPECT_EQ(u.path(), "/a/b");
  ASSERT_TRUE(u.has_query());
  EXPECT_EQ(u.query(), "x=1");
  ASSERT_TRUE(u.has_fragment());
  EXPECT_EQ(u.fragment(), "section");
  EXPECT_EQ(u.Serialize(), "https://example.com/a/b?x=1");
  EXPECT_EQ(u.Serialize(/*include_fragment=*/true), "https://example.com/a/b?x=1#section");
}

TEST(UrlTest, QueryDelimitersInsideFragmentsNeverEnterTheRequestTarget)
{
  const auto base = Url::Parse("https://example.test/a?before=1#old");
  ASSERT_TRUE(base.has_value());
  for (const char* input : {"https://example.test/item#tab?state=1",
                            "/item#tab?state=1",
                            "//example.test/item#tab?state=1"}) {
    auto page = Url::Parse(input, base.value());
    ASSERT_TRUE(page.has_value());
    EXPECT_FALSE(page.value().has_query());
    EXPECT_EQ(page.value().fragment(), "tab?state=1");
    EXPECT_EQ(page.value().Serialize(), "https://example.test/item");
    EXPECT_EQ(page.value().Serialize(true), "https://example.test/item#tab?state=1");
  }
  auto query = Url::Parse("?next=2#client?more", base.value());
  ASSERT_TRUE(query.has_value());
  EXPECT_EQ(query.value().query(), "next=2");
  EXPECT_EQ(query.value().fragment(), "client?more");
  EXPECT_EQ(query.value().Serialize(), "https://example.test/a?next=2");
  auto empty = Url::Parse("", base.value());
  ASSERT_TRUE(empty.has_value());
  EXPECT_EQ(empty.value().Serialize(true), "https://example.test/a?before=1");
}

TEST(UrlTest, RejectsControlCharactersInUserInfo)
{
  EXPECT_FALSE(Url::Parse("https://name\t@example.test/").has_value());
  EXPECT_FALSE(Url::Parse("https://user:pass\n@example.test/").has_value());
}

TEST(UrlTest, ParseUserInfo)
{
  const auto r = Url::Parse("https://user:password@example.com/");
  ASSERT_TRUE(r.has_value());
  const Url& u = r.value();
  EXPECT_EQ(u.username(), "user");
  EXPECT_EQ(u.password(), "password");
  EXPECT_EQ(u.host(), "example.com");
  EXPECT_EQ(u.Serialize(), "https://user:password@example.com/");
}

TEST(UrlTest, SchemeAndHostLowercased)
{
  const auto r = Url::Parse("HTTP://EXAMPLE.COM/Path");
  ASSERT_TRUE(r.has_value());
  const Url& u = r.value();
  EXPECT_EQ(u.scheme(), "http");
  EXPECT_EQ(u.host(), "example.com");
  // Path case is preserved.
  EXPECT_EQ(u.path(), "/Path");
}

TEST(UrlTest, DefaultPortOmittedInSerialization)
{
  const auto r = Url::Parse("http://example.com:80/");
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r.value().Serialize(), "http://example.com/");
}

TEST(UrlTest, DotSegmentsRemoved)
{
  const auto r = Url::Parse("http://example.com/a/b/../c/./d");
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r.value().path(), "/a/c/d");
}

TEST(UrlTest, TrailingDotDot)
{
  const auto r = Url::Parse("http://example.com/a/b/..");
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r.value().path(), "/a/");
}

TEST(UrlTest, RelativePathResolution)
{
  const auto base = Url::Parse("http://a.example/dir/page.html");
  ASSERT_TRUE(base.has_value());
  const Url& b = base.value();

  const auto r1 = Url::Parse("other.html", b);
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1.value().Serialize(), "http://a.example/dir/other.html");

  const auto r2 = Url::Parse("/top.html", b);
  ASSERT_TRUE(r2.has_value());
  EXPECT_EQ(r2.value().Serialize(), "http://a.example/top.html");

  const auto r3 = Url::Parse("../up.html", b);
  ASSERT_TRUE(r3.has_value());
  EXPECT_EQ(r3.value().Serialize(), "http://a.example/up.html");

  const auto r4 = Url::Parse("?q=2", b);
  ASSERT_TRUE(r4.has_value());
  EXPECT_EQ(r4.value().Serialize(), "http://a.example/dir/page.html?q=2");

  const auto r5 = Url::Parse("#frag", b);
  ASSERT_TRUE(r5.has_value());
  EXPECT_EQ(r5.value().Serialize(true), "http://a.example/dir/page.html#frag");

  const auto r6 = Url::Parse("", b);
  ASSERT_TRUE(r6.has_value());
  EXPECT_EQ(r6.value().Serialize(true), "http://a.example/dir/page.html");
}

TEST(UrlTest, NetworkPathResolution)
{
  const auto base = Url::Parse("https://a.example/dir/page.html");
  ASSERT_TRUE(base.has_value());
  const auto r = Url::Parse("//b.example/root", base.value());
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r.value().Serialize(), "https://b.example/root");
}

TEST(UrlTest, AbsoluteBeatsBase)
{
  const auto base = Url::Parse("http://a.example/x");
  ASSERT_TRUE(base.has_value());
  const auto r = Url::Parse("https://b.example/y", base.value());
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r.value().scheme(), "https");
  EXPECT_EQ(r.value().host(), "b.example");
}

TEST(UrlTest, Rfc3986ResolutionExamples)
{
  // RFC 3986 5.4.1 Normal Examples
  const auto base = Url::Parse("http://a/b/c/d;p?q");
  ASSERT_TRUE(base.has_value());
  const Url& b = base.value();

  struct Case
  {
    std::string_view ref;
    std::string_view expected;
  };
  constexpr Case kCases[] = {
      {"g", "http://a/b/c/g"},
      {"./g", "http://a/b/c/g"},
      {"g/", "http://a/b/c/g/"},
      {"/g", "http://a/g"},
      // WHATWG serializes empty paths with a trailing '/' for special
      // schemes (RFC 3986 prints "http://g" without it).
      {"//g", "http://g/"},
      {"?y", "http://a/b/c/d;p?y"},
      {"g?y", "http://a/b/c/g?y"},
      {"#s", "http://a/b/c/d;p?q#s"},
      {"g#s", "http://a/b/c/g#s"},
      {"g?y#s", "http://a/b/c/g?y#s"},
      {";x", "http://a/b/c/;x"},
      {"g;x", "http://a/b/c/g;x"},
      {"g;x?y#s", "http://a/b/c/g;x?y#s"},
      {"", "http://a/b/c/d;p?q"},
      {".", "http://a/b/c/"},
      {"./", "http://a/b/c/"},
      {"..", "http://a/b/"},
      {"../", "http://a/b/"},
      {"../g", "http://a/b/g"},
      {"../..", "http://a/"},
      {"../../", "http://a/"},
      {"../../g", "http://a/g"},
  };
  for (const Case& c : kCases) {
    const auto r = Url::Parse(c.ref, b);
    ASSERT_TRUE(r.has_value()) << "reference: " << c.ref;
    EXPECT_EQ(r.value().Serialize(true), c.expected) << "reference: " << c.ref;
  }
}

TEST(UrlTest, InvalidUrls)
{
  EXPECT_FALSE(Url::Parse("").has_value());
  EXPECT_FALSE(Url::Parse("example.com").has_value());              // no scheme
  EXPECT_FALSE(Url::Parse("1http://x.com").has_value());            // scheme must start with letter
  EXPECT_FALSE(Url::Parse("http://").has_value());                  // empty host
  EXPECT_FALSE(Url::Parse("http://example.com:abc").has_value());   // bad port
  EXPECT_FALSE(Url::Parse("http://example.com:99999").has_value()); // port overflow
  EXPECT_FALSE(Url::Parse("http://exa mple.com/").has_value());     // space in host
  EXPECT_FALSE(Url::Parse("http:/example.com").has_value());        // special scheme needs //
  EXPECT_FALSE(Url::Parse("http://[::1").has_value());              // unterminated IPv6
  // Control characters in path/query would let untrusted input inject bytes
  // into the HTTP request line; they must be rejected.
  EXPECT_FALSE(Url::Parse("http://example.com/\r\nX-Injected: 1").has_value());
  EXPECT_FALSE(Url::Parse("http://example.com/\n").has_value());
  EXPECT_FALSE(Url::Parse("http://example.com/?a=b\r\nc").has_value());
  // Relative resolution must reject control characters too.
  const auto base = Url::Parse("http://example.com/base/");
  ASSERT_TRUE(base.has_value());
  EXPECT_FALSE(Url::Parse("\r\n", base.value()).has_value());
  EXPECT_FALSE(Url::Parse("x\r\n", base.value()).has_value());
}

TEST(UrlTest, IPv6Host)
{
  const auto r = Url::Parse("http://[::1]:8080/x");
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r.value().host(), "::1");
  ASSERT_TRUE(r.value().port().has_value());
  EXPECT_EQ(r.value().port().value(), 8080);
  EXPECT_EQ(r.value().Serialize(), "http://[::1]:8080/x");
}

TEST(UrlTest, BracketedHostRejectsControlCharacters)
{
  // Regression (security): the bracketed IPv6 form bypassed the host-character
  // validation applied to every other authority, so "http://[a\r\nX-Injected: 1]/p"
  // parsed successfully and the raw CRLF was written straight into the Host
  // request header -- the exact injection the control-character rule exists to
  // prevent, reached through the one path that skipped it.
  const auto base = Url::Parse("http://base/");
  ASSERT_TRUE(base.has_value());
  EXPECT_FALSE(Url::Parse("http://[a\r\nX-Injected: 1]/p", base.value()).has_value());
  EXPECT_FALSE(Url::Parse("http://[a\nb]/p", base.value()).has_value());
  EXPECT_FALSE(Url::Parse("http://[a\rb]/p", base.value()).has_value());
  EXPECT_FALSE(Url::Parse(std::string("http://[a\x01") + "b]/p", base.value()).has_value());
  EXPECT_FALSE(Url::Parse(std::string("http://[a\x7f") + "b]/p", base.value()).has_value());
  // A well-formed IPv6 literal (and one with a zone-ish colon form) still works.
  EXPECT_TRUE(Url::Parse("http://[::1]/p", base.value()).has_value());
  EXPECT_TRUE(Url::Parse("http://[fe80::1]:8080/p", base.value()).has_value());
  EXPECT_TRUE(Url::Parse("http://[2001:db8::8a2e:370:7334]/p", base.value()).has_value());
}

TEST(UrlTest, NonSpecialScheme)
{
  const auto r = Url::Parse("mailto:user@example.com");
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r.value().scheme(), "mailto");
  EXPECT_FALSE(r.value().has_authority());
  EXPECT_EQ(r.value().path(), "user@example.com");
}

TEST(UrlTest, FormComponentsUsePlusAndPreserveEncodedPlus)
{
  EXPECT_EQ(FormEncodeComponent("a b+c~*_.-!"), "a+b%2Bc%7E*_.-%21");
  EXPECT_EQ(FormDecodeComponent("a+b%2Bc%7E*_.-%21"), "a b+c~*_.-!");
  EXPECT_EQ(FormDecodeComponent("%EF%BB%BF%F0%90%80X"), "\xEF\xBB\xBF\xEF\xBF\xBDX");
  EXPECT_EQ(FormDecodeComponent("%ff%2"), "\xEF\xBF\xBD%2");
}

TEST(UrlTest, PercentEncodeDecode)
{
  EXPECT_EQ(PercentEncode("a b/c"), "a%20b%2Fc");
  EXPECT_EQ(PercentEncode("AZaz09-._~"), "AZaz09-._~");
  EXPECT_EQ(PercentDecode("a%20b%2Fc"), "a b/c");
  EXPECT_EQ(PercentDecode("100%"), "100%"); // lone % kept
  EXPECT_EQ(PercentDecode("x%zz"), "x%zz"); // invalid hex kept
  EXPECT_EQ(PercentDecode(PercentEncode("héllo/世界")), "héllo/世界");
}

TEST(UrlTest, EffectivePort)
{
  EXPECT_EQ(DefaultPortForScheme("http"), 80);
  EXPECT_EQ(DefaultPortForScheme("https"), 443);
  EXPECT_EQ(DefaultPortForScheme("ftp"), 21);
  EXPECT_EQ(DefaultPortForScheme("ws"), 80);
  EXPECT_EQ(DefaultPortForScheme("wss"), 443);
  EXPECT_EQ(DefaultPortForScheme("custom"), 0);
}

TEST(UrlTest, OriginForDefaultAndCustomPort)
{
  const auto a = Url::Parse("http://example.com/path");
  ASSERT_TRUE(a.has_value());
  EXPECT_EQ(a.value().Origin(), "http://example.com");

  const auto b = Url::Parse("http://example.com:8080/path");
  ASSERT_TRUE(b.has_value());
  EXPECT_EQ(b.value().Origin(), "http://example.com:8080");
}

TEST(UrlTest, OriginForOpaqueOriginSchemesIsNull)
{
  // Regression (security): Url::Origin() unconditionally built
  // "scheme://host", so a data: URL reported the origin "data://" and a
  // file: URL reported "file://".  Those are constant strings, so every
  // data: document (and every file: document) would have been same-origin
  // with every other one the moment the Same-Origin Policy was wired to this
  // value -- and storage partitioning keys off the origin string too.
  // Per HTML 4.4.1.2 these schemes have an *opaque* origin, serialized "null".
  for (const char* u : {"data:text/html,x",
                        "data:;base64,AAAA",
                        "file:///etc/passwd",
                        "javascript:alert(1)",
                        "about:blank",
                        "blob:http://example.com/uuid",
                        "mailto:a@b.c",
                        "urn:isbn:1234"}) {
    const auto parsed = Url::Parse(u);
    ASSERT_TRUE(parsed.has_value()) << u;
    EXPECT_EQ(parsed.value().Origin(), "null") << u;
  }
  // Special schemes keep their tuple origin.
  for (const char* u : {"http://a.com/", "https://a.com/", "ws://a.com/", "wss://a.com/"}) {
    const auto parsed = Url::Parse(u);
    ASSERT_TRUE(parsed.has_value()) << u;
    EXPECT_NE(parsed.value().Origin(), "null") << u;
  }
  // The default port is elided rather than reported explicitly.
  const auto def = Url::Parse("http://example.com:80/");
  ASSERT_TRUE(def.has_value());
  EXPECT_EQ(def.value().Origin(), "http://example.com");
}

} // namespace
} // namespace neko::url
