// Unit tests for neko::storage (field codec + cookie / history / bookmark
// stores).  All stores round-trip through their on-disk format.

#include "neko/base/status.h"
#include "neko/storage/bookmark_store.h"
#include "neko/storage/cookie_store.h"
#include "neko/storage/field_codec.h"
#include "neko/storage/file_util.h"
#include "neko/storage/history_store.h"
#include "neko/storage/local_storage.h"
#include "neko/storage/password_store.h"
#include "neko/storage/preferences.h"
#include "neko/storage/session_storage.h"
#include "neko/url/url.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#else
#include <process.h>
#endif

namespace neko::storage {
namespace {

// Temp directory names must be unique per process.  MSVC exposes the process
// id as _getpid (<process.h>), POSIX as getpid (<unistd.h>).
long CurrentProcessId()
{
#ifdef _WIN32
  return static_cast<long>(::_getpid());
#else
  return static_cast<long>(::getpid());
#endif
}

using testing::Eq;

// ---------------------------------------------------------------------------
// Temp profile fixture
// ---------------------------------------------------------------------------

class TempProfile
{
public:
  TempProfile()
  {
    dir_ =
        std::filesystem::temp_directory_path() /
        ("neko-storage-test-" + std::to_string(CurrentProcessId()) + "-" + std::to_string(++seq_));
    std::filesystem::create_directories(dir_);
  }
  ~TempProfile()
  {
    std::filesystem::remove_all(dir_);
  }

  const std::string path() const
  {
    return dir_.string();
  }

private:
  static int seq_;
  std::filesystem::path dir_;
};

int TempProfile::seq_ = 0;

url::Url MakeUrl(const std::string& s)
{
  auto u = url::Url::Parse(s);
  EXPECT_TRUE(u.has_value()) << s;
  return std::move(u).value();
}

// ---------------------------------------------------------------------------
// FieldCodec
// ---------------------------------------------------------------------------

TEST(FieldCodecTest, RoundTripsPlainText)
{
  EXPECT_THAT(EncodeField("hello world"), Eq("hello%20world"));
  auto decoded = DecodeField("hello%20world");
  ASSERT_TRUE(decoded.has_value());
  EXPECT_THAT(decoded.value(), Eq("hello world"));
}

TEST(FieldCodecTest, RoundTripsHostileBytes)
{
  const std::string input = "a\tb\nc\rd%20e\x01f g=h&i?j";
  EXPECT_THAT(DecodeField(EncodeField(input)).value(), Eq(input));
}

TEST(FieldCodecTest, UnreservedCharactersAreKept)
{
  EXPECT_THAT(EncodeField("ABCabc012._~-"), Eq("ABCabc012._~-"));
}

TEST(FieldCodecTest, RejectsMalformedEscapes)
{
  EXPECT_FALSE(DecodeField("abc%").has_value());
  EXPECT_FALSE(DecodeField("abc%2").has_value());
  EXPECT_FALSE(DecodeField("abc%zz").has_value());
}

// ---------------------------------------------------------------------------
// CookieStore
// ---------------------------------------------------------------------------

TEST(CookieStoreTest, ParsesSetCookieAttributes)
{
  TempProfile tp;
  CookieStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());

  const int64_t now = 1'700'000'000;
  // https: a Secure cookie may only be created over a secure connection
  // (RFC 6265bis §5.6), and this test's subject is attribute parsing.
  const auto url = MakeUrl("https://example.com/path/page.html");
  ASSERT_TRUE(
      store.SetCookieFromHeader(url,
                                "sid=abc123; Path=/path; Expires=Sun, 06 Nov 2033 08:49:37 GMT; "
                                "Secure; HttpOnly; SameSite=Lax",
                                now));

  ASSERT_EQ(store.size(), 1u);
  const auto all = store.All();
  const Cookie& c = all[0];
  EXPECT_THAT(c.name, Eq("sid"));
  EXPECT_THAT(c.value, Eq("abc123"));
  EXPECT_THAT(c.domain, Eq("example.com"));
  EXPECT_TRUE(c.host_only);
  EXPECT_THAT(c.path, Eq("/path"));
  EXPECT_TRUE(c.secure);
  EXPECT_TRUE(c.http_only);
  EXPECT_THAT(c.same_site, Eq("lax"));
  EXPECT_GT(c.expiry, now);
}

TEST(CookieStoreTest, DomainAttributeSetsSharedDomain)
{
  TempProfile tp;
  CookieStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  const int64_t now = 1'700'000'000;

  ASSERT_TRUE(store.SetCookieFromHeader(
      MakeUrl("http://www.example.com/"), "theme=dark; Domain=example.com", now));
  ASSERT_EQ(store.size(), 1u);
  EXPECT_THAT(store.All()[0].domain, Eq("example.com"));
  EXPECT_FALSE(store.All()[0].host_only);

  // Leading dot is ignored.
  ASSERT_TRUE(store.SetCookieFromHeader(
      MakeUrl("http://www.example.com/"), "a=1; Domain=.example.com", now));
  EXPECT_THAT(store.All()[1].domain, Eq("example.com"));
}

TEST(CookieStoreTest, RejectsForeignDomainAttribute)
{
  TempProfile tp;
  CookieStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  const int64_t now = 1'700'000'000;

  EXPECT_FALSE(store.SetCookieFromHeader(
      MakeUrl("http://www.example.com/"), "evil=1; Domain=attacker.com", now));
  EXPECT_TRUE(store.empty());
}

// RFC 6265 5.3 step 6: a Domain= naming a public suffix is ignored -- it
// would scope the cookie to more sites than its setter controls (Domain=com
// would ride on every .com response).  Public suffixes include the
// PSL PRIVATE section (blogspot.com).
TEST(CookieStoreTest, RejectsPublicSuffixDomainAttribute)
{
  TempProfile tp;
  CookieStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  const int64_t now = 1'700'000'000;

  EXPECT_FALSE(
      store.SetCookieFromHeader(MakeUrl("http://www.example.com/"), "a=1; Domain=com", now));
  EXPECT_FALSE(
      store.SetCookieFromHeader(MakeUrl("http://www.example.co.uk/"), "b=1; Domain=co.uk", now));
  EXPECT_FALSE(store.SetCookieFromHeader(
      MakeUrl("http://foo.blogspot.com/"), "c=1; Domain=blogspot.com", now));
  EXPECT_TRUE(store.empty());

  // The identical-host case degrades to a host-only cookie instead of
  // rejecting (the spec's compatibility allowance).
  EXPECT_TRUE(store.SetCookieFromHeader(MakeUrl("http://com/"), "d=1; Domain=com", now));
  EXPECT_EQ(store.CookiesFor(MakeUrl("http://com/"), now).size(), 1u);
  // Host-only: it must not ride on other .com sites.
  EXPECT_TRUE(store.CookiesFor(MakeUrl("http://x.com/"), now).empty());
}

// RFC 6265bis: SameSite=None opts a cookie into cross-site sending, so it
// is only honored on Secure cookies; None without Secure is ignored.
// RFC 6265bis §5.6 storage model: a Secure cookie may only be created over
// a secure connection; localhost counts as secure, plain http does not.
TEST(CookieStoreTest, SecureCookiesRequireASecureOrigin)
{
  TempProfile tp;
  CookieStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  const int64_t now = 1'700'000'000;

  EXPECT_FALSE(store.SetCookieFromHeader(MakeUrl("http://example.com/"), "a=1; Secure", now));
  EXPECT_TRUE(store.SetCookieFromHeader(MakeUrl("https://example.com/"), "a=1; Secure", now));
  // Potentially trustworthy localhost origins are secure.
  EXPECT_TRUE(store.SetCookieFromHeader(MakeUrl("http://localhost:8000/"), "b=1; Secure", now));
}

// RFC 6265bis §4.1.3 cookie-name prefixes.
TEST(CookieStoreTest, CookieNamePrefixes)
{
  TempProfile tp;
  CookieStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  const int64_t now = 1'700'000'000;
  const auto https = MakeUrl("https://www.example.com/");

  // __Secure- requires Secure.
  EXPECT_FALSE(store.SetCookieFromHeader(https, "__Secure-a=1", now));
  EXPECT_TRUE(store.SetCookieFromHeader(https, "__Secure-a=1; Secure", now));

  // __Host- requires Secure + host-only + Path=/.
  EXPECT_FALSE(store.SetCookieFromHeader(https, "__Host-b=1; Secure", now));
  EXPECT_FALSE(store.SetCookieFromHeader(https, "__Host-b=1; Secure; Path=/x", now));
  EXPECT_FALSE(
      store.SetCookieFromHeader(https, "__Host-b=1; Secure; Path=/; Domain=example.com", now));
  EXPECT_TRUE(store.SetCookieFromHeader(https, "__Host-b=1; Secure; Path=/", now));
}

// RFC 6265bis §5.6: a non-Secure cookie must not overlay an existing Secure
// one (cookie fixation); a Secure cookie over https may still be replaced.
TEST(CookieStoreTest, InsecureCookieCannotOverlayASecureOne)
{
  TempProfile tp;
  CookieStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  const int64_t now = 1'700'000'000;

  ASSERT_TRUE(store.SetCookieFromHeader(
      MakeUrl("https://example.com/"), "sid=good; Secure; Path=/login", now));
  // A plaintext setter cannot shadow it for the same path...
  EXPECT_FALSE(
      store.SetCookieFromHeader(MakeUrl("http://example.com/"), "sid=evil; Path=/login", now));
  // ...but an unrelated path is a different cookie.
  EXPECT_TRUE(
      store.SetCookieFromHeader(MakeUrl("http://example.com/"), "sid=other; Path=/other", now));
  EXPECT_THAT(store.CookieHeaderFor(MakeUrl("https://example.com/login"), now),
              ::testing::HasSubstr("sid=good"));
}

// RFC 6265bis §5.4.2: the SameSite attribute gates sending.  An unspecified
// attribute behaves as Lax (the modern default).
TEST(CookieStoreTest, SameSiteGatesCrossSiteSending)
{
  TempProfile tp;
  CookieStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  const int64_t now = 1'700'000'000;
  const auto target = MakeUrl("https://shop.example.com/cart");

  ASSERT_TRUE(store.SetCookieFromHeader(target, "lax=1; SameSite=Lax", now));
  ASSERT_TRUE(store.SetCookieFromHeader(target, "strict=1; SameSite=Strict", now));
  ASSERT_TRUE(store.SetCookieFromHeader(target, "none=1; SameSite=None; Secure", now));
  ASSERT_TRUE(store.SetCookieFromHeader(target, "bare=1", now));

  // Same-site request: everything rides.
  const CookieSameSiteContext same_site;
  EXPECT_THAT(store.CookieHeaderFor(target, now, same_site), ::testing::HasSubstr("strict=1"));

  // Cross-site top-level navigation: Lax (and the Lax default) ride, Strict
  // and nothing else.
  const CookieSameSiteContext nav{/*cross_site=*/true, /*top_level_navigation=*/true};
  const std::string nav_header = store.CookieHeaderFor(target, now, nav);
  EXPECT_THAT(nav_header, ::testing::HasSubstr("lax=1"));
  EXPECT_THAT(nav_header, ::testing::HasSubstr("bare=1"));
  EXPECT_THAT(nav_header, ::testing::HasSubstr("none=1"));
  EXPECT_THAT(nav_header, ::testing::Not(::testing::HasSubstr("strict=1")));

  // Cross-site subresource: only None.
  const CookieSameSiteContext subresource{/*cross_site=*/true, /*top_level_navigation=*/false};
  const std::string sub_header = store.CookieHeaderFor(target, now, subresource);
  EXPECT_THAT(sub_header, ::testing::HasSubstr("none=1"));
  EXPECT_THAT(sub_header, ::testing::Not(::testing::HasSubstr("lax=1")));
  EXPECT_THAT(sub_header, ::testing::Not(::testing::HasSubstr("bare=1")));
  EXPECT_THAT(sub_header, ::testing::Not(::testing::HasSubstr("strict=1")));
}

TEST(CookieStoreTest, RejectsSameSiteNoneWithoutSecure)
{
  TempProfile tp;
  CookieStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  const int64_t now = 1'700'000'000;

  EXPECT_FALSE(
      store.SetCookieFromHeader(MakeUrl("http://www.example.com/"), "a=1; SameSite=None", now));
  EXPECT_FALSE(
      store.SetCookieFromHeader(MakeUrl("https://www.example.com/"), "b=1; SameSite=None", now));
  EXPECT_TRUE(store.empty());
  // With Secure it is a normal cookie (still not sent over http).
  EXPECT_TRUE(store.SetCookieFromHeader(
      MakeUrl("https://www.example.com/"), "c=1; SameSite=None; Secure", now));
  EXPECT_EQ(store.CookiesFor(MakeUrl("https://www.example.com/"), now).size(), 1u);
  EXPECT_TRUE(store.CookiesFor(MakeUrl("http://www.example.com/"), now).empty());
}

// RFC 6265 §6.1 capacity: cookies bigger than 4096 bytes (name + value)
// are ignored, and the jar stays bounded (evicting the oldest).
TEST(CookieStoreTest, EnforcesCapacityLimits)
{
  TempProfile tp;
  CookieStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  const int64_t now = 1'700'000'000;

  // 4096 bytes total is the guaranteed capacity: accepted.
  const std::string at_limit(4096 - 1, 'a'); // name "k" + value = 4096
  EXPECT_TRUE(store.SetCookieFromHeader(MakeUrl("http://www.example.com/"), "k=" + at_limit, now));
  // One byte more is ignored.
  const std::string over_limit(4096, 'a');
  EXPECT_FALSE(
      store.SetCookieFromHeader(MakeUrl("http://www.example.com/"), "k=" + over_limit, now));

  // The count bound evicts the oldest cookie once exceeded.
  CookieStore small(tp.path());
  ASSERT_TRUE(small.Load().has_value());
  for (int i = 0; i < 3100; ++i) {
    ASSERT_TRUE(small.SetCookieFromHeader(
        MakeUrl("http://www.example.com/"), "c" + std::to_string(i) + "=v", now + i));
  }
  const std::string header = small.CookieHeaderFor(MakeUrl("http://www.example.com/"), now + 4000);
  EXPECT_EQ(header.find("c0=v"), std::string::npos); // oldest evicted
  EXPECT_NE(header.find("c3099=v"), std::string::npos);
}

TEST(CookieStoreTest, RejectsNameWithSeparators)
{
  TempProfile tp;
  CookieStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  const int64_t now = 1'700'000'000;

  EXPECT_FALSE(store.SetCookieFromHeader(MakeUrl("http://example.com/"), "bad name=x", now));
  EXPECT_FALSE(store.SetCookieFromHeader(MakeUrl("http://example.com/"), "=novalue", now));
  EXPECT_TRUE(store.empty());
}

TEST(CookieStoreTest, ValueWithControlCharactersIsRejected)
{
  // Regression (security): only the cookie *name* used to be validated, so a
  // value carrying CR/LF was stored verbatim.  CookieHeaderFor() concatenates
  // values raw and the HTTP layer wrote them straight to the socket, so
  // `document.cookie = "a=b\r\nX-Injected: 1"` gave any page a request-header
  // injection / request-splitting primitive.  RFC 6265 section 5.2 requires
  // cookie-octets only, so these must be rejected at set time.
  TempProfile tp;
  CookieStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  const int64_t now = 1'700'000'000;
  const auto origin = MakeUrl("http://example.com/");

  // An *embedded* CR/LF is what enabled the injection, and it is rejected.
  EXPECT_FALSE(store.SetCookieFromHeader(origin, "inj=a\r\nX-Injected: 1", now));
  EXPECT_FALSE(store.SetCookieFromHeader(origin, "inj=a\nX-Injected: 1", now));
  EXPECT_FALSE(store.SetCookieFromHeader(origin, std::string("inj=a\x01") + '\x7f', now));
  // RFC 6265 cookie-octet excludes DQUOTE, comma, semicolon and backslash too.
  EXPECT_FALSE(store.SetCookieFromHeader(origin, "inj=a\"b", now));
  EXPECT_FALSE(store.SetCookieFromHeader(origin, "inj=a,b", now));
  EXPECT_FALSE(store.SetCookieFromHeader(origin, "inj=a\\b", now));
  // An inner space is not a cookie-octet; surrounding whitespace is trimmed.
  EXPECT_FALSE(store.SetCookieFromHeader(origin, "inj=a b", now));
  EXPECT_TRUE(store.empty());

  // A *trailing* CR/LF is stripped as surrounding whitespace, so the stored
  // value is the safe "a" -- nothing reaches the header but a cookie-octet.
  ASSERT_TRUE(store.SetCookieFromHeader(origin, "trail=a\r", now));
  EXPECT_THAT(store.All()[0].value, Eq("a"));
  EXPECT_THAT(store.CookieHeaderFor(origin, now), Eq("trail=a"));

  // Sanity check that ordinary values still round-trip through the header.
  ASSERT_TRUE(store.SetCookieFromHeader(origin, "sid=abc123", now));
  EXPECT_THAT(store.CookieHeaderFor(origin, now), ::testing::HasSubstr("sid=abc123"));
  // ...and that a value which merely *contains* '=' is still fine.
  ASSERT_TRUE(store.SetCookieFromHeader(origin, "tok=a=b=c", now));
  EXPECT_THAT(store.CookieHeaderFor(origin, now), ::testing::HasSubstr("tok=a=b=c"));
}

TEST(CookieStoreTest, DefaultPathIsDirectoryOfRequest)
{
  TempProfile tp;
  CookieStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  const int64_t now = 1'700'000'000;

  ASSERT_TRUE(store.SetCookieFromHeader(MakeUrl("http://example.com/a/b/c.html"), "x=1", now));
  EXPECT_THAT(store.All()[0].path, Eq("/a/b"));

  ASSERT_TRUE(store.SetCookieFromHeader(MakeUrl("http://example.com/"), "y=2", now));
  EXPECT_THAT(store.All()[1].path, Eq("/"));
}

TEST(CookieStoreTest, MaxAgeOverridesExpires)
{
  TempProfile tp;
  CookieStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  const int64_t now = 1'700'000'000;

  ASSERT_TRUE(
      store.SetCookieFromHeader(MakeUrl("http://example.com/"),
                                "short=1; Expires=Sun, 06 Nov 2033 08:49:37 GMT; Max-Age=60",
                                now));
  EXPECT_THAT(store.All()[0].expiry, Eq(now + 60));
}

TEST(CookieStoreTest, MaxAgeZeroDeletesExistingCookie)
{
  TempProfile tp;
  CookieStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  const int64_t now = 1'700'000'000;

  ASSERT_TRUE(store.SetCookieFromHeader(MakeUrl("http://example.com/"), "sid=abc", now));
  ASSERT_EQ(store.size(), 1u);
  ASSERT_TRUE(store.SetCookieFromHeader(MakeUrl("http://example.com/"), "sid=; Max-Age=0", now));
  EXPECT_TRUE(store.empty());
}

TEST(CookieStoreTest, ExpiredCookieIsNotStored)
{
  TempProfile tp;
  CookieStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  const int64_t now = 1'700'000'000;

  ASSERT_TRUE(store.SetCookieFromHeader(
      MakeUrl("http://example.com/"), "old=1; Expires=Wed, 01 Jan 1990 00:00:00 GMT", now));
  EXPECT_TRUE(store.empty());
}

TEST(CookieStoreTest, OversizedExpiresYearDoesNotOverflow)
{
  // A Set-Cookie Expires with an enormous year must not overflow the int
  // accumulation (UB).  The date is invalid, so the cookie is accepted with
  // a non-positive (invalid) expiry instead of a wrapped value.
  TempProfile tp;
  CookieStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  const int64_t now = 1'700'000'000;

  ASSERT_TRUE(
      store.SetCookieFromHeader(MakeUrl("http://example.com/"),
                                "evil=1; Expires=Sun, 06 Nov 99999999999999999999 08:49:37 GMT",
                                now));
  const auto cookies = store.All();
  ASSERT_EQ(cookies.size(), 1u);
  // Invalid date: expiry is not a wrapped huge/positive value.
  EXPECT_LE(cookies[0].expiry, 0);
}

TEST(CookieStoreTest, DomainMatchingSelectsSubdomains)
{
  TempProfile tp;
  CookieStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  const int64_t now = 1'700'000'000;

  ASSERT_TRUE(store.SetCookieFromHeader(
      MakeUrl("http://example.com/"), "shared=1; Domain=example.com", now));
  ASSERT_TRUE(store.SetCookieFromHeader(MakeUrl("http://www.example.com/"), "hostonly=1", now));

  // Domain cookie is sent to a subdomain; host-only cookie is not.
  const auto sub = MakeUrl("http://sub.example.com/page");
  const auto host_header = store.CookieHeaderFor(sub, now);
  EXPECT_THAT(host_header, Eq("shared=1"));

  // Both are sent to the exact host.
  const auto exact = MakeUrl("http://www.example.com/page");
  EXPECT_THAT(store.CookieHeaderFor(exact, now), testing::HasSubstr("shared=1"));
  EXPECT_THAT(store.CookieHeaderFor(exact, now), testing::HasSubstr("hostonly=1"));
}

TEST(CookieStoreTest, PathMatching)
{
  TempProfile tp;
  CookieStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  const int64_t now = 1'700'000'000;

  ASSERT_TRUE(store.SetCookieFromHeader(MakeUrl("http://example.com/a/b"), "p=1; Path=/a", now));
  EXPECT_THAT(store.CookieHeaderFor(MakeUrl("http://example.com/a/b/c"), now), Eq("p=1"));
  // /ab does not match Path=/a (segment boundary required).
  EXPECT_THAT(store.CookieHeaderFor(MakeUrl("http://example.com/ab"), now), Eq(""));
  EXPECT_THAT(store.CookieHeaderFor(MakeUrl("http://example.com/"), now), Eq(""));
}

TEST(CookieStoreTest, SecureCookiesNotSentOverHttp)
{
  TempProfile tp;
  CookieStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  const int64_t now = 1'700'000'000;

  // Created over https (a Secure cookie cannot be set over http at all).
  ASSERT_TRUE(store.SetCookieFromHeader(MakeUrl("https://example.com/"), "s=1; Secure", now));
  EXPECT_THAT(store.CookieHeaderFor(MakeUrl("http://example.com/"), now), Eq(""));
}

TEST(CookieStoreTest, DocumentCookieExcludesHttpOnlyCookies)
{
  TempProfile profile;
  CookieStore store(profile.path());
  const auto url = url::Url::Parse("https://example.com/path");
  ASSERT_TRUE(url.has_value());
  ASSERT_TRUE(store.SetCookieFromHeader(url.value(), "visible=yes; Path=/", 100));
  ASSERT_TRUE(store.SetCookieFromHeader(url.value(), "secret=no; HttpOnly; Path=/", 100));

  EXPECT_EQ(store.DocumentCookieFor(url.value(), 101), "visible=yes");
  EXPECT_NE(store.CookieHeaderFor(url.value(), 101).find("secret=no"), std::string::npos);
}

TEST(CookieStoreTest, ExpiredCookiesAreNotSent)
{
  TempProfile tp;
  CookieStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  const int64_t now = 1'700'000'000;

  ASSERT_TRUE(store.SetCookieFromHeader(MakeUrl("http://example.com/"), "old=1; Max-Age=5", now));
  EXPECT_THAT(store.CookieHeaderFor(MakeUrl("http://example.com/"), now), Eq("old=1"));
  EXPECT_THAT(store.CookieHeaderFor(MakeUrl("http://example.com/"), now + 60), Eq(""));
  store.PurgeExpired(now + 60);
  EXPECT_TRUE(store.empty());
}

TEST(CookieStoreTest, SameNameReplaces)
{
  TempProfile tp;
  CookieStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  const int64_t now = 1'700'000'000;

  ASSERT_TRUE(store.SetCookieFromHeader(MakeUrl("http://example.com/"), "sid=old", now));
  ASSERT_TRUE(store.SetCookieFromHeader(MakeUrl("http://example.com/"), "sid=new", now));
  ASSERT_EQ(store.size(), 1u);
  EXPECT_THAT(store.All()[0].value, Eq("new"));
}

TEST(CookieStoreTest, DeleteCookie)
{
  TempProfile tp;
  CookieStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  const int64_t now = 1'700'000'000;

  ASSERT_TRUE(store.SetCookieFromHeader(MakeUrl("http://example.com/"), "a=1", now));
  ASSERT_TRUE(store.SetCookieFromHeader(MakeUrl("http://example.com/"), "b=2", now));
  EXPECT_TRUE(store.DeleteCookie("a", "example.com", "/"));
  EXPECT_EQ(store.size(), 1u);
  EXPECT_FALSE(store.DeleteCookie("a", "example.com", "/"));
}

TEST(CookieStoreTest, SaveLoadRoundTrip)
{
  TempProfile tp;
  {
    CookieStore store(tp.path());
    ASSERT_TRUE(store.Load().has_value());
    const int64_t now = 1'700'000'000;
    ASSERT_TRUE(store.SetCookieFromHeader(
        MakeUrl("http://example.com/"), "name=value%20with%20spaces; Path=/x; Max-Age=3600", now));
    ASSERT_TRUE(store.SetCookieFromHeader(MakeUrl("http://example.com/"), "session=only", now));
    const auto save_res = store.Save();
    ASSERT_TRUE(save_res.has_value()) << (save_res.has_value() ? "" : save_res.error().message());
  }
  {
    CookieStore store(tp.path());
    ASSERT_TRUE(store.Load().has_value());
    ASSERT_EQ(store.size(), 1u); // session cookie is not persisted
    EXPECT_THAT(store.All()[0].name, Eq("name"));
    // Cookie values are opaque: percent sequences are kept verbatim.
    EXPECT_THAT(store.All()[0].value, Eq("value%20with%20spaces"));
    EXPECT_THAT(store.All()[0].path, Eq("/x"));
  }
}

TEST(CookieStoreTest, MissingFileIsEmptyProfile)
{
  TempProfile tp;
  CookieStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  EXPECT_TRUE(store.empty());
}

// ---------------------------------------------------------------------------
// HistoryStore
// ---------------------------------------------------------------------------

TEST(HistoryStoreTest, RecordsAndDeduplicatesVisits)
{
  TempProfile tp;
  HistoryStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());

  store.RecordVisit("http://example.com/", "Example", 100);
  store.RecordVisit("http://example.com/about", "About", 200);
  store.RecordVisit("http://example.com/", "Example", 300);

  EXPECT_EQ(store.size(), 2u);
  const auto all = store.All();
  ASSERT_EQ(all.size(), 2u);
  EXPECT_THAT(all[0].url, Eq("http://example.com/")); // most recent first
  EXPECT_EQ(all[0].visit_count, 2);
  EXPECT_EQ(all[0].last_visit, 300);
}

TEST(HistoryStoreTest, SearchMatchesUrlAndTitle)
{
  TempProfile tp;
  HistoryStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  store.RecordVisit("http://example.com/", "Neko Home", 100);
  store.RecordVisit("http://news.example.com/", "Daily News", 200);

  EXPECT_EQ(store.Search("neko").size(), 1u);
  EXPECT_EQ(store.Search("news").size(), 1u);
  EXPECT_EQ(store.Search("EXAMPLE").size(), 2u);
  EXPECT_TRUE(store.Search("zzz").empty());
}

TEST(HistoryStoreTest, RemoveAndClear)
{
  TempProfile tp;
  HistoryStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  store.RecordVisit("http://example.com/", "x", 100);
  EXPECT_TRUE(store.Remove("http://example.com/"));
  EXPECT_TRUE(store.empty());
  store.RecordVisit("http://example.com/", "x", 100);
  store.Clear();
  EXPECT_TRUE(store.empty());
}

TEST(HistoryStoreTest, SaveLoadRoundTrip)
{
  TempProfile tp;
  {
    HistoryStore store(tp.path());
    ASSERT_TRUE(store.Load().has_value());
    store.RecordVisit("http://example.com/", "Title with\ttabs and\nnewlines", 42);
    store.RecordVisit("http://example.com/a", "A", 7);
    const auto save_res = store.Save();
    ASSERT_TRUE(save_res.has_value()) << (save_res.has_value() ? "" : save_res.error().message());
  }
  {
    HistoryStore store(tp.path());
    ASSERT_TRUE(store.Load().has_value());
    ASSERT_EQ(store.size(), 2u);
    EXPECT_THAT(store.All()[0].title, Eq("Title with\ttabs and\nnewlines"));
    EXPECT_EQ(store.All()[0].last_visit, 42); // most recent first
    EXPECT_THAT(store.All()[1].title, Eq("A"));
    EXPECT_EQ(store.All()[1].last_visit, 7);
  }
}

// ---------------------------------------------------------------------------
// BookmarkStore
// ---------------------------------------------------------------------------

TEST(BookmarkStoreTest, AddRemoveUpdateList)
{
  TempProfile tp;
  BookmarkStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());

  auto id1 = store.Add("http://example.com/", "Example", "", 100);
  ASSERT_TRUE(id1.has_value());
  auto id2 = store.Add("http://example.com/dev", "Dev", "Work", 200);
  ASSERT_TRUE(id2.has_value());

  ASSERT_EQ(store.size(), 2u);
  EXPECT_EQ(store.InFolder("Work").size(), 1u);
  EXPECT_EQ(store.InFolder("").size(), 1u);

  EXPECT_TRUE(store.UpdateTitle(id1.value(), "Renamed"));
  EXPECT_THAT(store.All()[0].title, Eq("Renamed"));

  EXPECT_TRUE(store.Remove(id1.value()));
  EXPECT_EQ(store.size(), 1u);
  EXPECT_FALSE(store.Remove(id1.value()));
}

TEST(BookmarkStoreTest, RejectsEmptyUrl)
{
  TempProfile tp;
  BookmarkStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  auto r = store.Add("", "t", "", 0);
  EXPECT_FALSE(r.has_value());
}

TEST(BookmarkStoreTest, SaveLoadRoundTrip)
{
  TempProfile tp;
  {
    BookmarkStore store(tp.path());
    ASSERT_TRUE(store.Load().has_value());
    auto id = store.Add("http://example.com/", "a title\twith tab", "Folder", 123);
    ASSERT_TRUE(id.has_value());
    const auto save_res = store.Save();
    ASSERT_TRUE(save_res.has_value()) << (save_res.has_value() ? "" : save_res.error().message());
  }
  {
    BookmarkStore store(tp.path());
    ASSERT_TRUE(store.Load().has_value());
    ASSERT_EQ(store.size(), 1u);
    EXPECT_THAT(store.All()[0].title, Eq("a title\twith tab"));
    EXPECT_THAT(store.All()[0].folder, Eq("Folder"));
    EXPECT_EQ(store.All()[0].created, 123);
  }
}

// ---------------------------------------------------------------------------
// LocalStorage
// ---------------------------------------------------------------------------

TEST(LocalStorageTest, SetGetRemove)
{
  TempProfile tp;
  LocalStorage store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  EXPECT_TRUE(store.empty());

  store.SetItem("https://example.com/", "theme", "dark");
  store.SetItem("https://example.com/", "lang", "zh-CN");
  ASSERT_EQ(store.size(), 2u);

  EXPECT_THAT(store.GetItem("https://example.com/", "theme").value(), Eq("dark"));
  EXPECT_THAT(store.GetItem("https://example.com/", "lang").value(), Eq("zh-CN"));
  EXPECT_FALSE(store.GetItem("https://example.com/", "missing").has_value());

  // Empty-string values are stored and retrievable.
  store.SetItem("https://example.com/", "empty", "");
  EXPECT_THAT(store.GetItem("https://example.com/", "empty").value(), Eq(""));

  EXPECT_TRUE(store.RemoveItem("https://example.com/", "lang"));
  EXPECT_FALSE(store.GetItem("https://example.com/", "lang").has_value());
  EXPECT_FALSE(store.RemoveItem("https://example.com/", "lang"));
  EXPECT_EQ(store.size(), 2u);
}

TEST(LocalStorageTest, SetReplacesValue)
{
  TempProfile tp;
  LocalStorage store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  store.SetItem("https://example.com/", "key", "one");
  store.SetItem("https://example.com/", "key", "two");
  ASSERT_EQ(store.size(), 1u);
  EXPECT_THAT(store.GetItem("https://example.com/", "key").value(), Eq("two"));
}

TEST(LocalStorageTest, OriginsAreIsolated)
{
  TempProfile tp;
  LocalStorage store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  store.SetItem("https://a.example/", "k", "va");
  store.SetItem("https://b.example/", "k", "vb");
  EXPECT_THAT(store.GetItem("https://a.example/", "k").value(), Eq("va"));
  EXPECT_THAT(store.GetItem("https://b.example/", "k").value(), Eq("vb"));
  EXPECT_EQ(store.size(), 2u);

  store.Clear("https://a.example/");
  EXPECT_FALSE(store.GetItem("https://a.example/", "k").has_value());
  EXPECT_THAT(store.GetItem("https://b.example/", "k").value(), Eq("vb"));
  EXPECT_EQ(store.size(), 1u);
}

TEST(LocalStorageTest, AllReturnsInsertionOrder)
{
  TempProfile tp;
  LocalStorage store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  store.SetItem("https://example.com/", "b", "2");
  store.SetItem("https://example.com/", "a", "1");
  store.SetItem("https://other.example/", "c", "3");

  const auto pairs = store.All("https://example.com/");
  ASSERT_EQ(pairs.size(), 2u);
  EXPECT_THAT(pairs[0].first, Eq("b"));
  EXPECT_THAT(pairs[1].first, Eq("a"));
  EXPECT_EQ(store.All("https://other.example/").size(), 1u);
  EXPECT_TRUE(store.All("https://none.example/").empty());
}

TEST(LocalStorageTest, SaveLoadRoundTrip)
{
  TempProfile tp;
  {
    LocalStorage store(tp.path());
    ASSERT_TRUE(store.Load().has_value());
    store.SetItem("https://example.com/", "theme", "dark");
    // Values may contain tabs, newlines and other hostile bytes.
    store.SetItem("https://example.com/", "note", "a\tb\nc\x01d");
    const auto save_res = store.Save();
    ASSERT_TRUE(save_res.has_value()) << (save_res.has_value() ? "" : save_res.error().message());
  }
  {
    LocalStorage store(tp.path());
    ASSERT_TRUE(store.Load().has_value());
    ASSERT_EQ(store.size(), 2u);
    EXPECT_THAT(store.GetItem("https://example.com/", "theme").value(), Eq("dark"));
    EXPECT_THAT(store.GetItem("https://example.com/", "note").value(), Eq("a\tb\nc\x01d"));
  }
}

TEST(LocalStorageTest, MissingFileIsEmptyStore)
{
  TempProfile tp;
  LocalStorage store(tp.path());
  EXPECT_TRUE(store.Load().has_value());
  EXPECT_TRUE(store.empty());
}

// ---------------------------------------------------------------------------
// FileUtil
// ---------------------------------------------------------------------------

TEST(FileUtilTest, AtomicWriteCreatesParents)
{
  TempProfile tp;
  const std::string path = tp.path() + "/deep/nested/store.txt";
  ASSERT_TRUE(WriteFileAtomic(path, "hello").has_value());
  auto data = ReadFile(path);
  ASSERT_TRUE(data.has_value());
  EXPECT_THAT(data.value(), Eq("hello"));
}

TEST(FileUtilTest, WriteReplacesExistingContent)
{
  TempProfile tp;
  const std::string path = tp.path() + "/f.txt";
  ASSERT_TRUE(WriteFileAtomic(path, "one").has_value());
  ASSERT_TRUE(WriteFileAtomic(path, "two").has_value());
  EXPECT_THAT(ReadFile(path).value(), Eq("two"));
}

// ---------------------------------------------------------------------------
// PreferencesStore
// ---------------------------------------------------------------------------

TEST(PreferencesStoreTest, RoundTripsValuesAndPreservesUnknownKeys)
{
  TempProfile tp;
  {
    PreferencesStore prefs(tp.path());
    ASSERT_TRUE(prefs.Load().has_value());
    EXPECT_THAT(prefs.Get("missing", "fallback"), Eq("fallback"));
    prefs.Set("search_engine", "duckduckgo");
    prefs.Set("home_page", "https://example.com/a=b\nc%20"); // '='、换行、'%' 都要能存活
    ASSERT_TRUE(prefs.Save().has_value());
  }
  {
    PreferencesStore prefs(tp.path());
    ASSERT_TRUE(prefs.Load().has_value());
    EXPECT_THAT(prefs.Get("search_engine"), Eq("duckduckgo"));
    EXPECT_THAT(prefs.Get("home_page"), Eq("https://example.com/a=b\nc%20"));
    EXPECT_TRUE(prefs.Has("home_page"));
    EXPECT_TRUE(prefs.Unset("home_page"));
    EXPECT_FALSE(prefs.Has("home_page"));
    ASSERT_TRUE(prefs.Save().has_value());
  }
  {
    PreferencesStore prefs(tp.path());
    ASSERT_TRUE(prefs.Load().has_value());
    EXPECT_FALSE(prefs.Has("home_page"));
    EXPECT_THAT(prefs.Get("search_engine"), Eq("duckduckgo"));
    EXPECT_EQ(prefs.All().size(), 1u);
  }
}

TEST(PreferencesStoreTest, UpdatingKeyKeepsPositionAndValue)
{
  TempProfile tp;
  PreferencesStore prefs(tp.path());
  ASSERT_TRUE(prefs.Load().has_value());
  prefs.Set("engine", "one");
  prefs.Set("other", "kept");
  prefs.Set("engine", "two");
  ASSERT_TRUE(prefs.Save().has_value());
  ASSERT_TRUE(prefs.Load().has_value());
  EXPECT_THAT(prefs.Get("engine"), Eq("two"));
  EXPECT_EQ(prefs.All().size(), 2u);
  EXPECT_THAT(prefs.All()[0].first, Eq("engine"));
}

TEST(ProfileDatabaseTest, PersistentDataIsStoredInSqlite)
{
  TempProfile tp;
  {
    PreferencesStore prefs(tp.path());
    ASSERT_TRUE(prefs.Load().has_value());
    prefs.Set("k", "v");
    ASSERT_TRUE(prefs.Save().has_value());
  }
  const std::string path = tp.path() + "/profile.db";
  auto raw = ReadFile(path);
  ASSERT_TRUE(raw.has_value());
  ASSERT_GE(raw.value().size(), 16u);
  EXPECT_THAT(raw.value().substr(0, 16), Eq(std::string("SQLite format 3\0", 16)));
}

#ifndef _WIN32
TEST(FileUtilTest, AtomicWriteDoesNotFollowSymlink)
{
  // An attacker who can write to the profile directory must not be able to
  // redirect the atomic write to an arbitrary file via a symlink placed at
  // the predictable temp name.  The write uses O_EXCL on an unpredictable
  // name, so it either writes to its own temp file or fails; the target
  // file's contents are untouched.
  TempProfile tp;
  const std::string dir = tp.path();
  const std::string victim = dir + "/victim.txt";
  ASSERT_TRUE(WriteFileAtomic(victim, "original").has_value());
  // Place a symlink at a plausible temp name pointing at another file.
  const std::string target = dir + "/target.txt";
  ASSERT_TRUE(WriteFileAtomic(target, "keep").has_value());
  // Try a temp-name symlink pointing at |target| (the classic attack).
  const std::string tmp_name = target + ".tmp";
  [[maybe_unused]] const int symlink_rc = ::symlink(victim.c_str(), tmp_name.c_str());
  ASSERT_TRUE(WriteFileAtomic(target, "overwritten").has_value());
  ::unlink(tmp_name.c_str());
  // |victim| must still hold its original contents.
  EXPECT_THAT(ReadFile(victim).value(), Eq("original"));
}
#endif

// ---------------------------------------------------------------------------
// PasswordStore
// ---------------------------------------------------------------------------

TEST(PasswordStoreTest, RoundTripsAndFiltersByOrigin)
{
  TempProfile tp;
  {
    PasswordStore store(tp.path());
    ASSERT_TRUE(store.Load().has_value());
    store.Add("https://example.com", "alice", "s3cret");
    store.Add("https://example.com", "bob", "hunter2");
    store.Add("https://other.example", "alice", "different");
    const auto saved = store.Save();
    ASSERT_TRUE(saved.has_value()) << (saved.has_value() ? "" : saved.error().message());
    EXPECT_EQ(store.size(), 3u);
  }
  {
    PasswordStore store(tp.path());
    ASSERT_TRUE(store.Load().has_value());
    EXPECT_EQ(store.size(), 3u);
    const auto all = store.All();
    ASSERT_EQ(all.size(), 3u);
    // Sorted by (origin, username); the password survives the round trip.
    EXPECT_THAT(all[0].origin, Eq("https://example.com"));
    EXPECT_THAT(all[0].username, Eq("alice"));
    EXPECT_THAT(all[0].password, Eq("s3cret"));
    EXPECT_THAT(all[1].username, Eq("bob"));
    const auto for_example = store.ForOrigin("https://example.com");
    ASSERT_EQ(for_example.size(), 2u);
    EXPECT_TRUE(store.ForOrigin("https://unknown.example").empty());
  }
}

TEST(PasswordStoreTest, FileNeverContainsPlaintextAndKeyIsPrivate)
{
  TempProfile tp;
  PasswordStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  store.Add("https://example.com", "alice", "s3cret-password");
  const auto saved = store.Save();
  ASSERT_TRUE(saved.has_value()) << (saved.has_value() ? "" : saved.error().message());

  // The SQLite database must not leak any of the plaintext fields; the
  // encrypted container is stored as a BLOB in the password_blob table.
  const auto raw = ReadFile(tp.path() + "/profile.db");
  ASSERT_TRUE(raw.has_value());
  const std::string& bytes = raw.value();
  EXPECT_EQ(bytes.substr(0, 16), std::string("SQLite format 3\0", 16));
  EXPECT_EQ(bytes.find("alice"), std::string::npos);
  EXPECT_EQ(bytes.find("s3cret-password"), std::string::npos);
  EXPECT_EQ(bytes.find("example.com"), std::string::npos);

  const auto key = ReadFile(tp.path() + "/login_key.bin");
  ASSERT_TRUE(key.has_value());
  EXPECT_EQ(key.value().size(), 32u);
#ifndef _WIN32
  struct stat st = {};
  ASSERT_EQ(::stat((tp.path() + "/login_key.bin").c_str(), &st), 0);
  EXPECT_EQ(static_cast<unsigned>(st.st_mode) & 0777u, 0600u);
#endif
}

TEST(PasswordStoreTest, WrongKeyFailsLoadAndRefusesToOverwrite)
{
  TempProfile tp;
  std::string original_key;
  {
    PasswordStore store(tp.path());
    ASSERT_TRUE(store.Load().has_value());
    store.Add("https://example.com", "alice", "s3cret");
    const auto saved = store.Save();
    ASSERT_TRUE(saved.has_value()) << (saved.has_value() ? "" : saved.error().message());
    const auto key = ReadFile(tp.path() + "/login_key.bin");
    ASSERT_TRUE(key.has_value());
    original_key = key.value();
  }

  // Replace the key with a different one: the GCM tag check must fail instead
  // of returning garbage, and Save() must refuse to destroy the old data.
  ASSERT_TRUE(WriteFileAtomic(tp.path() + "/login_key.bin", std::string(32, '\xAA')).has_value());
  {
    PasswordStore store(tp.path());
    const auto loaded = store.Load();
    EXPECT_FALSE(loaded.has_value());
    EXPECT_TRUE(store.All().empty());
    store.Add("https://example.com", "mallory", "hijack");
    EXPECT_FALSE(store.Save().has_value());
  }

  // Restoring the original key recovers the data: nothing was overwritten.
  ASSERT_TRUE(WriteFileAtomic(tp.path() + "/login_key.bin", original_key).has_value());
  PasswordStore recovered(tp.path());
  ASSERT_TRUE(recovered.Load().has_value());
  const auto all = recovered.All();
  ASSERT_EQ(all.size(), 1u);
  EXPECT_THAT(all[0].username, Eq("alice"));
  EXPECT_THAT(all[0].password, Eq("s3cret"));
}

TEST(PasswordStoreTest, ReplacesSameKeyRemovesAndClears)
{
  TempProfile tp;
  PasswordStore store(tp.path());
  ASSERT_TRUE(store.Load().has_value());
  store.Add("https://example.com", "alice", "old");
  store.Add("https://example.com", "alice", "new");
  store.Add("https://example.com", "bob", "bobpw");
  EXPECT_EQ(store.size(), 2u);
  EXPECT_THAT(store.ForOrigin("https://example.com")[0].password, Eq("new"));

  EXPECT_FALSE(store.Remove("https://example.com", "nobody"));
  EXPECT_TRUE(store.Remove("https://example.com", "alice"));
  EXPECT_EQ(store.size(), 1u);
  store.Clear();
  EXPECT_TRUE(store.All().empty());

  // Saving an empty store round-trips to an empty store.
  const auto saved = store.Save();
  ASSERT_TRUE(saved.has_value()) << (saved.has_value() ? "" : saved.error().message());
  PasswordStore reloaded(tp.path());
  ASSERT_TRUE(reloaded.Load().has_value());
  EXPECT_TRUE(reloaded.All().empty());
}

// ---------------------------------------------------------------------------
// SessionStorage (in-memory, tab-scoped; WHATWG HTML 7.1)
// ---------------------------------------------------------------------------

TEST(SessionStorageTest, SetGetRemoveClear)
{
  SessionStorage store;
  EXPECT_TRUE(store.empty());

  store.SetItem("https://example.com/", "k", "v");
  store.SetItem("https://example.com/", "k", "replaced");
  ASSERT_EQ(store.size(), 1u);
  EXPECT_THAT(store.GetItem("https://example.com/", "k").value(), Eq("replaced"));

  EXPECT_TRUE(store.RemoveItem("https://example.com/", "k"));
  EXPECT_FALSE(store.RemoveItem("https://example.com/", "k"));
  EXPECT_FALSE(store.GetItem("https://example.com/", "k").has_value());
  EXPECT_TRUE(store.empty());
}

TEST(SessionStorageTest, OriginsAreIsolated)
{
  SessionStorage store;
  store.SetItem("https://a.example/", "k", "va");
  store.SetItem("https://b.example/", "k", "vb");
  EXPECT_THAT(store.GetItem("https://a.example/", "k").value(), Eq("va"));
  EXPECT_THAT(store.GetItem("https://b.example/", "k").value(), Eq("vb"));
  EXPECT_EQ(store.size(), 2u);

  store.Clear("https://a.example/");
  EXPECT_FALSE(store.GetItem("https://a.example/", "k").has_value());
  EXPECT_THAT(store.GetItem("https://b.example/", "k").value(), Eq("vb"));

  store.ClearAll();
  EXPECT_TRUE(store.empty());
}

TEST(SessionStorageTest, AllReturnsInsertionOrder)
{
  SessionStorage store;
  store.SetItem("https://example.com/", "b", "2");
  store.SetItem("https://example.com/", "a", "1");
  store.SetItem("https://other.example/", "c", "3");

  const auto pairs = store.All("https://example.com/");
  ASSERT_EQ(pairs.size(), 2u);
  EXPECT_THAT(pairs[0].first, Eq("b"));
  EXPECT_THAT(pairs[1].first, Eq("a"));
  EXPECT_TRUE(store.All("https://none.example/").empty());
}

} // namespace
} // namespace neko::storage
