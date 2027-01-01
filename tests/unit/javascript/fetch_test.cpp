// Public API contracts shared by Fetch and XMLHttpRequest.
#include "neko/dom/node.h"
#include "neko/javascript/dom_binding.h"

#include <future>
#include <gtest/gtest.h>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace neko::javascript {
namespace {

class FetchTest : public testing::Test
{
protected:
  using Headers = std::vector<std::pair<std::string, std::string>>;

  void SetUp() override
  {
    response.status = 200;
    response.body = "page data";
    PageApis apis;
    apis.location_href = [] { return "https://page.test/app/"; };
    apis.fetch = [this](const std::string&, const Headers&) {
      return base::Ok(FetchResponse(response));
    };
    apis.xhr_request = [this](const std::string&,
                              const std::string& verb,
                              const Headers& fields,
                              const std::string& data) {
      method = verb;
      headers = fields;
      body = data;
      return base::Ok(FetchResponse(response));
    };
    page = std::make_unique<DomBinder>(document, apis);
  }

  // Evaluation drains QuickJS jobs. Async XHR completion needs an event-loop turn.
  void Check(const std::string& source)
  {
    auto run = page->Evaluate("globalThis.result = 'pending'; (async () => {" + source +
                              "})().then(value => globalThis.result = String(value), "
                              "error => globalThis.result = 'error: ' + error);");
    ASSERT_TRUE(run.has_value()) << run.error().message();
    (void)page->RunPendingTimers();
    auto result = page->Evaluate("globalThis.result");
    ASSERT_TRUE(result.has_value()) << result.error().message();
    EXPECT_EQ(result.value().ToString().value_or("undefined"), "true") << source;
  }

  dom::Document document;
  FetchResponse response;
  std::string method;
  Headers headers;
  std::string body;
  std::unique_ptr<DomBinder> page;
};

TEST(StandaloneFetchTest, EmbedderCanResolveRelativeResourcesWithoutDocumentUrl)
{
  dom::Document document;
  PageApis apis;
  apis.fetch = [](const auto& url, const auto&) {
    EXPECT_EQ(url, "/resource");
    FetchResponse response;
    response.status = 200;
    response.headers = {{"set-cookie", "secret=abc"}, {"X-Name", "local"}};
    return base::Ok(std::move(response));
  };
  DomBinder page(document, apis);
  ASSERT_TRUE(page.Evaluate(R"JS(
    var result = false;
    fetch('/resource#hash').then(r => {
      result = r.url === '/resource' && r.status === 200 && !r.headers.has('set-cookie') &&
        r.headers.get('X-Name') === 'local';
    });
  )JS")
                  .has_value());
  auto result = page.Evaluate("result");
  ASSERT_TRUE(result.has_value());
  EXPECT_TRUE(result.value().ToBoolean().value_or(false));
}

TEST_F(FetchTest, XhrCompletionsRunPromiseJobsBeforeTheNextTask)
{
  const auto run = page->Evaluate(R"JS(
    const order = [];
    const timer = setTimeout(() => order.push('timer'), 0);
    const first = new XMLHttpRequest(), next = new XMLHttpRequest();
    first.open('GET', '/first');
    next.open('GET', '/second');
    first.onload = () => {
      order.push('first');
      Promise.resolve().then(() => {
        clearTimeout(timer);
        order.push('job');
      });
    };
    next.onload = () => order.push('second');
    first.send();
    next.send();
  )JS");
  ASSERT_TRUE(run.has_value()) << run.error().message();
  (void)page->RunPendingTimers();
  const auto result = page->Evaluate("order.join(',')");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result.value().ToString().value_or(""), "first,job,second");
}

TEST_F(FetchTest, XhrReopenedDuringAnotherCompletionWaitsForItsOwnTask)
{
  const auto run = page->Evaluate(R"JS(
    const first = new XMLHttpRequest(), next = new XMLHttpRequest();
    first.open('GET', '/first');
    next.open('GET', '/old');
    first.onload = () => {
      next.open('GET', '/replacement');
      next.send();
    };
    first.send();
    next.send();
  )JS");
  ASSERT_TRUE(run.has_value()) << run.error().message();
  EXPECT_EQ(page->RunPendingTimers(), 1);
  const auto state = page->Evaluate("next.readyState === 1 && next.responseURL === ''");
  ASSERT_TRUE(state.has_value());
  EXPECT_TRUE(state.value().ToBoolean().value_or(false));
  EXPECT_EQ(page->RunPendingTimers(), 1);
  const auto url = page->Evaluate("next.responseURL");
  ASSERT_TRUE(url.has_value());
  EXPECT_EQ(url.value().ToString().value_or(""), "https://page.test/replacement");
}

TEST_F(FetchTest, XhrOpenResetsPreviousResponseAndDefaultsToAsync)
{
  const auto run = page->Evaluate(R"JS(
    const request = new XMLHttpRequest();
    request.open('GET', '/first', false);
    request.send();
    const first = request.responseURL;
    request.open('GET', '/next');
    request.send();
    first.endsWith('/first') && !request.responseURL && !request.status &&
      !request.responseText && request.readyState === 1;
  )JS");
  ASSERT_TRUE(run.has_value()) << run.error().message();
  EXPECT_TRUE(run.value().ToBoolean().value_or(false));
  EXPECT_EQ(page->RunPendingTimers(), 1);
}

TEST_F(FetchTest, SameOriginResponseNeverExposesSetCookie)
{
  response.headers = {{"Set-Cookie", "session=one; HttpOnly"},
                      {"SET-COOKIE2", "test=two"},
                      {"X-Site", "a"},
                      {"x-site", "b"}};
  Check(R"JS(
    const r = await fetch('/resource');
    const x = new XMLHttpRequest();
    x.open('GET', '/resource', false);
    x.send();
    return r.status === 200 && !r.headers.has('Set-Cookie') && !r.headers.has('set-cookie2') &&
      r.headers.get('x-site') === 'a, b' && [...r.headers].length === 1 &&
      x.status === 200 && x.getResponseHeader('Set-Cookie') === null &&
      x.getResponseHeader('x-site') === 'a, b' && x.getAllResponseHeaders() === 'x-site: a, b\r\n';
  )JS");
}

TEST_F(FetchTest, CorsExposesOnlySafelistedAndGrantedResponseHeaders)
{
  response.headers = {{"Access-Control-Allow-Origin", "*"},
                      {"Access-Control-Expose-Headers", " X-ID , set-cookie"},
                      {"access-control-expose-headers", "x-rate"},
                      {"X-Internal", "private"},
                      {"Set-Cookie", "session=one; HttpOnly"},
                      {"X-Id", "1"},
                      {"x-rate", "2"},
                      {"Content-Length", "9"}};
  Check(R"JS(
    const url = 'https://api.test/data';
    const r = await fetch(url);
    const x = new XMLHttpRequest();
    x.open('GET', url);
    x.send();
    await new Promise(resolve => x.onload = x.onerror = resolve);
    return r.headers.get('x-id') === '1' && r.headers.get('X-Rate') === '2' &&
      r.headers.get('Content-Length') === '9' && [...r.headers].length === 3 &&
      x.getResponseHeader('X-Internal') === null && x.getResponseHeader('X-id') === '1' &&
      x.getAllResponseHeaders() === 'content-length: 9\r\nx-id: 1\r\nx-rate: 2\r\n';
  )JS");
}

TEST_F(FetchTest, CorsChecksFinalUrlAndRejectsAmbiguousGrants)
{
  response.final_url = "https://other.test/landing#local";
  constexpr auto denied = R"JS(
    const x = new XMLHttpRequest();
    x.open('GET', '/redirect', false);
    x.send();
    return x.status === 0 && x.responseText === '' && x.responseURL === '' &&
      await fetch('/redirect').then(() => false, () => true);
  )JS";
  Check(denied);
  response.headers = {{"Access-Control-Allow-Origin", "https://page.test"},
                      {"Access-Control-Allow-Origin", "*"}};
  Check(denied);
  response.headers = {{"Access-Control-Allow-Origin", "*"}, {"X-Internal", "private"}};
  Check(R"JS(
    const r = await fetch('/redirect');
    return r.url === 'https://other.test/landing' && r.status === 200 && !r.headers.has('X-Internal');
  )JS");
  response.final_url = "invalid url";
  Check(denied);
}

TEST_F(FetchTest, CredentialedCorsRequiresExactGrantsAndTreatsStarLiterally)
{
  response.headers = {{"access-control-allow-origin", "*"},
                      {"access-control-allow-credentials", "true"},
                      {"access-control-expose-headers", "*"},
                      {"X-Private", "secret"},
                      {"Set-Cookie", "session=one; HttpOnly"}};
  constexpr auto denied = R"JS(
    const x = new XMLHttpRequest();
    x.open('GET', 'https://api.test/private', false);
    x.withCredentials = true;
    x.send();
    return x.status === 0 && !x.responseText;
  )JS";
  Check(denied);
  Check(R"JS(
    const r = await fetch('https://api.test/public');
    return r.headers.get('X-Private') === 'secret' && !r.headers.has('set-cookie');
  )JS");
  response.headers[0].second = "https://page.test";
  response.headers[1].second = "True";
  Check(denied);
  response.headers[1].second = "true";
  Check(R"JS(
    const x = new XMLHttpRequest();
    x.open('GET', 'https://api.test/private', false);
    x.withCredentials = true;
    x.send();
    return x.status === 200 && x.responseText === 'page data' && x.getResponseHeader('x-private') === null;
  )JS");
}

TEST_F(FetchTest, CorsIgnoresMalformedExposeListAndFiltersLocalData)
{
  response.headers = {{"Access-Control-Allow-Origin", "*"},
                      {"Access-Control-Expose-Headers", "X-Id, not a token"},
                      {"X-Id", "1"},
                      {"Content-Type", "text/plain"}};
  Check(R"JS(
    const r = await fetch('https://api.test/');
    return !r.headers.has('X-Id') && r.headers.has('Content-Type');
  )JS");
  response.headers = {{"Content-Type", "text/plain"}};
  Check(R"JS(
    const r = await fetch('data:text/plain,page');
    return r.headers.get('content-type') === 'text/plain' && await r.text() === 'page data';
  )JS");
}

TEST_F(FetchTest, HeadersAcceptRecordsAndSequencesAndPreserveByteStrings)
{
  Check(R"JS(
    function *entries() {
      yield ['z', '\r\n \t café  \n'];
      yield ['Alpha', 'first'];
      yield ['aLphA', 'second'];
      yield ['Set-Cookie', 'a=1'];
      yield ['Set-Cookie', 'b=2'];
    }
    const h = new Headers(entries());
    const copy = new Headers(h);
    h.set('set-cookie', 'c=3');
    const record = new Headers({X: 5, A: '\x80\xff'});
    return copy.get('alpha') === 'first, second' && [...copy.keys()].join() === 'alpha,set-cookie,set-cookie,z' &&
      [...copy.values()].join('|') === 'first, second|a=1|b=2|café' &&
      copy.get('set-cookie') === 'a=1, b=2' && copy.getSetCookie().join() === 'a=1,b=2' &&
      h.getSetCookie().join() === 'c=3' && record.get('a') === '\x80\xff' &&
      [...record].map(pair => pair.join('=')).join() === 'a=\x80\xff,x=5';
  )JS");
}

TEST_F(FetchTest, HeadersIterationSeesLaterChangesAndKeepsReceiver)
{
  Check(R"JS(
    const h = new Headers({b:2, a:1});
    const it = h.entries();
    const list = [];
    h.forEach(function(value, key, object) {
      if (object !== h || this !== list) throw 'receiver';
      this.push([key,value]);
      if (key === 'a') {
        h.delete('B');
        h.append('c', 3);
      }
    }, list);
    return it[Symbol.iterator]() === it && h.entries === h[Symbol.iterator] &&
      JSON.stringify([...it]) === '[["a","1"],["c","3"]]' &&
      JSON.stringify(list) === JSON.stringify([...h]);
  )JS");
}

TEST_F(FetchTest, HeadersRejectInvalidInputBeforeMutatingAndPreserveExceptions)
{
  Check(R"JS(
    const h = new Headers();
    h.set('a', 'good');
    for (const f of [
      () => new Headers([['one']]), () => new Headers([['a','b','c']]),
      () => new Headers(17), () => new Headers({'Content Type':'v'}),
      () => h.append('x','a\nb'), () => h.append('x','中'), () => h.set('a','v\0b'),
      () => h.delete(''), () => h.has('a:b'), () => h.get('a\n'), () => h.set('a', '\ud800')
    ]) {
      try { f(); return false; } catch (e) { if (!(e instanceof TypeError)) return false; }
    }
    const reason = {};
    try { h.set('a', {toString(){ throw reason; }}); return false; }
    catch(e) { if (e !== reason) return false; }
    return [...h].length === 1 && h.get('a') === 'good';
  )JS");
}

TEST_F(FetchTest, NetworkHeadersAreImmutableAndIndependentOfGlobalConstructor)
{
  response.headers = {{"X-Bytes", std::string(1, static_cast<char>(0xff))}};
  Check(R"JS(
    const NativeHeaders = Headers;
    globalThis.Headers = null;
    const h = (await fetch('/resource')).headers;
    if (!(h instanceof NativeHeaders) || h.get('x-bytes') !== '\xff') return false;
    for (const f of [() => h.append('a','b'), () => h.set('x','y'), () => h.delete('x-bytes')]) {
      try { f(); return false; } catch(e) { if (!(e instanceof TypeError)) return false; }
    }
    const copy = new NativeHeaders(h);
    copy.set('x-bytes', 'ok');
    return h.get('x-bytes') === '\xff' && copy.get('x-bytes') === 'ok';
  )JS");
}

TEST_F(FetchTest, XhrResponseHeadersAreByteStringsInLegacySortOrder)
{
  response.headers = {{"x_", std::string(1, static_cast<char>(0xff))}, {"xY", "first"}};
  Check(R"JS(
    const x = new XMLHttpRequest();
    x.open('GET', '/bytes', false);
    x.send();
    return x.getResponseHeader('X_') === '\xff' &&
      x.getAllResponseHeaders() === 'xy: first\r\nx_: \xff\r\n';
  )JS");
}

TEST_F(FetchTest, XhrKeepsForbiddenRequestHeadersUnderBrowserControl)
{
  Check(R"JS(
    const x = new XMLHttpRequest();
    x.open('post', '/submit', false);
    for (const name of ['COOKIE', 'Origin', 'Host', 'Content-Length', 'Referer',
                         'Sec-Fetch-Site', 'pRoXy-Auth', 'Access-Control-Request-Method',
                         'Connection', 'Set-Cookie', 'transfer-encoding'])
      x.setRequestHeader(name, 'test');
    x.setRequestHeader('X-HTTP-Method-Override', 'POST, tRaCe');
    x.setRequestHeader('X-Test', ' \t one \r\n');
    x.setRequestHeader('x-test', 'two');
    x.setRequestHeader('Content-Type', 'text/plain');
    x.send('a\0b');
    return x.status === 200;
  )JS");
  EXPECT_EQ(method, "POST");
  EXPECT_EQ(body, std::string("a\0b", 3));
  EXPECT_EQ(headers,
            (Headers{{"X-Test", "one, two"},
                     {"Content-Type", "text/plain"},
                     {"origin", "https://page.test"}}));
}

TEST_F(FetchTest, XhrValidatesMethodsStateAndHeaderSyntax)
{
  Check(R"JS(
    const x = new XMLHttpRequest();
    const throws = (name, fn) => { try { fn(); return false; } catch(e) { return e.name === name; }};
    if (!throws('InvalidStateError', () => x.setRequestHeader('X','v')) ||
        !throws('InvalidStateError', () => x.send()) ||
        !throws('SyntaxError', () => x.open('GE T','/')) ||
        !['connect', 'Trace', 'TRACK'].every(m => throws('SecurityError', () => x.open(m, '/'))))
      return false;
    x.open('get', '/resource');
    if (!throws('SyntaxError', () => x.setRequestHeader('Bad Name', 'v')) ||
        !throws('SyntaxError', () => x.setRequestHeader('X', 'a\rb')) ||
        !throws('TypeError', () => x.setRequestHeader('X', '雪')))
      return false;
    x.send('ignored');
    return throws('InvalidStateError', () => x.setRequestHeader('X', 'late')) &&
      throws('InvalidStateError', () => x.withCredentials = true) &&
      throws('InvalidStateError', () => x.send());
  )JS");
  EXPECT_EQ(method, "GET");
  EXPECT_TRUE(headers.empty());
  EXPECT_TRUE(body.empty());
}

TEST(FetchPolicyTest, AsyncXhrChecksRedirectsWithoutWaitingForAnOlderRequest)
{
  dom::Document document;
  PageApis apis;
  apis.location_href = [] { return "https://page.test/"; };
  std::vector<std::packaged_task<base::Result<FetchResponse>()>> tasks;
  apis.submit_xhr = [&](auto task) { return tasks.emplace_back(std::move(task)).get_future(); };
  std::vector<std::string> requests;
  apis.request = [&](const FetchRequest& request) {
    requests.push_back(request.url);
    FetchResponse response;
    response.status = 200;
    response.body = request.url;
    if (request.url == "https://page.test/redirect") {
      response.status = 302;
      response.headers = {{"location", "https://other.test/private"}};
    }
    return base::Ok(std::move(response));
  };
  DomBinder page(document, apis);
  ASSERT_TRUE(page.Evaluate(R"JS(
    const first = new XMLHttpRequest(), next = new XMLHttpRequest();
    first.open('GET', '/slow');
    first.send();
    next.open('GET', '/redirect');
    next.send();
    next.onerror = () => {
      first.open('GET', '/replacement');
      first.send();
    };
  )JS")
                  .has_value());
  EXPECT_TRUE(requests.empty());
  ASSERT_EQ(tasks.size(), 2u);
  tasks[1]();
  EXPECT_EQ(page.RunPendingTimers(), 1);
  EXPECT_EQ(requests,
            (std::vector<std::string>{"https://page.test/redirect", "https://other.test/private"}));
  // No CORS grant on the second hop. The error handler reopened the slow XHR.
  ASSERT_EQ(tasks.size(), 3u);
  EXPECT_TRUE(page.Evaluate("next.status === 0 && next.responseText === ''")
                  .value()
                  .ToBoolean()
                  .value_or(false));
  tasks[0]();
  EXPECT_EQ(page.RunPendingTimers(), 0);
  tasks[2]();
  EXPECT_EQ(page.RunPendingTimers(), 1);
  EXPECT_EQ(page.Evaluate("first.responseText").value().ToString().value_or(""),
            "https://page.test/replacement");
}

TEST(FetchPolicyTest, RedirectsRecheckAccessAndUseOpaqueOriginAfterChangingCorsHosts)
{
  dom::Document document;
  PageApis apis;
  apis.location_href = [] { return "https://page.test/"; };
  std::vector<FetchRequest> requests;
  bool grant_first_hop = false;
  apis.request = [&](const FetchRequest& request) {
    requests.push_back(request);
    FetchResponse response;
    if (request.url == "https://api.test/start") {
      response.status = 302;
      response.headers = {{"Location", "https://cdn.test/content#bytes"}};
      if (grant_first_hop)
        response.headers.emplace_back("access-control-allow-origin", "https://page.test");
    } else {
      response.status = 200;
      response.headers = {{"Access-Control-Allow-Origin", "null"}};
      response.body = "ok";
    }
    return base::Ok(std::move(response));
  };
  DomBinder page(document, apis);
  const char* run = R"JS(
    var r = '';
    fetch('https://api.test/start').then(res => res.text()).then(
      text => r = text, () => r = 'denied');
  )JS";
  ASSERT_TRUE(page.Evaluate(run).has_value());
  ASSERT_EQ(requests.size(), 1u);
  EXPECT_EQ(page.Evaluate("r").value().ToString().value_or(""), "denied");
  grant_first_hop = true;
  ASSERT_TRUE(page.Evaluate(run).has_value());
  ASSERT_EQ(requests.size(), 3u);
  EXPECT_EQ(page.Evaluate("r").value().ToString().value_or(""), "ok");
  EXPECT_EQ(requests.back().url, "https://cdn.test/content");
  EXPECT_FALSE(requests.back().send_credentials);
  ASSERT_EQ(requests.back().headers.size(), 1u);
  EXPECT_EQ(requests.back().headers.front().first, "origin");
  EXPECT_EQ(requests.back().headers.front().second, "null");
}

TEST(FetchPolicyTest, RedirectDoesNotPostTwiceOrForwardBodyHeadersAfter303)
{
  dom::Document document;
  PageApis apis;
  apis.location_href = [] { return "https://page.test/"; };
  std::vector<FetchRequest> requests;
  apis.request = [&](const FetchRequest& request) {
    requests.push_back(request);
    FetchResponse response;
    response.status = requests.size() == 1 ? 303 : 200;
    response.headers = {{"location", "/result"}};
    return base::Ok(std::move(response));
  };
  DomBinder page(document, apis);
  ASSERT_TRUE(page.Evaluate(R"JS(
    const x = new XMLHttpRequest();
    x.open('POST', '/submit', false);
    x.send('value');
  )JS")
                  .has_value());
  ASSERT_EQ(requests.size(), 2u);
  EXPECT_EQ(requests.front().method, "POST");
  EXPECT_EQ(requests.front().body, "value");
  EXPECT_TRUE(requests.front().send_credentials);
  EXPECT_EQ(requests.back().url, "https://page.test/result");
  EXPECT_EQ(requests.back().method, "GET");
  EXPECT_TRUE(requests.back().body.empty());
  EXPECT_TRUE(requests.back().headers.empty());
}

TEST(FetchPolicyTest, InvalidDestinationsNeverReachTheTransport)
{
  dom::Document document;
  PageApis apis;
  apis.location_href = [] { return "https://page.test/"; };
  int sent = 0;
  apis.request = [&](const FetchRequest& request) {
    ++sent;
    EXPECT_EQ(request.url, "https://page.test/redirect");
    FetchResponse response;
    response.status = 302;
    response.headers = {{"location", "http://page.test/insecure"}};
    return base::Ok(std::move(response));
  };
  DomBinder page(document, apis);
  ASSERT_TRUE(page.Evaluate(R"JS(
    var count = 0;
    for (const url of ['file:///x', 'https://a:b@page.test/', '/redirect'])
      fetch(url).catch(() => count++);
  )JS")
                  .has_value());
  EXPECT_EQ(sent, 1);
  EXPECT_EQ(page.Evaluate("count").value().ToNumber().value_or(0), 3);
}

} // namespace
} // namespace neko::javascript
