// Platform Web API binding tests: TextEncoder/TextDecoder, atob/btoa,
// queueMicrotask, structuredClone, reportError and CSS (escape/supports).
// They exercise the real engine subsystems (UTF-8 strings, the WHATWG encoding
// decoders, the microtask pump and the console sink), not stubs.

#include "neko/dom/query.h"
#include "neko/html/parser.h"
#include "neko/javascript/dom_binding.h"

#include <gtest/gtest.h>
#include <memory>
#include <string>
#include <vector>

namespace neko::javascript {
namespace {

class PlatformApiTest : public ::testing::Test
{
protected:
  void SetUp() override
  {
    document_ =
        html::Parser(R"(<!doctype html><html><body><p id="text">hi</p></body></html>)").Parse();
    PageApis apis;
    apis.location_href = []() { return "https://www.example.com/"; };
    binder_ = std::make_unique<DomBinder>(*document_, apis);
    binder_->SetConsoleSink([this](std::string_view level, std::string_view text) {
      console_.push_back(std::string(level) + ": " + std::string(text));
    });
  }

  std::string EvalString(const std::string& code)
  {
    auto result = binder_->Evaluate(code);
    if (!result.has_value()) {
      return "<error: " + result.error().message() + ">";
    }
    auto text = result.value().ToString();
    return text.has_value() ? text.value() : "<tostring-error>";
  }

  double EvalNumber(const std::string& code)
  {
    auto result = binder_->Evaluate(code);
    if (!result.has_value()) {
      return -1e9;
    }
    auto number = result.value().ToNumber();
    return number.has_value() ? number.value() : -1e9;
  }

  bool EvalBool(const std::string& code)
  {
    auto result = binder_->Evaluate(code);
    if (!result.has_value()) {
      return false;
    }
    auto boolean = result.value().ToBoolean();
    return boolean.has_value() && boolean.value();
  }

  std::unique_ptr<dom::Document> document_;
  std::unique_ptr<DomBinder> binder_;
  std::vector<std::string> console_;
};

TEST_F(PlatformApiTest, TextEncoderProducesUtf8)
{
  EXPECT_EQ(EvalString("new TextEncoder().encoding"), "utf-8");
  // "é" is two UTF-8 bytes, "中" is three: the view reports them as bytes.
  EXPECT_EQ(EvalNumber("new TextEncoder().encode('é').length"), 2.0);
  EXPECT_EQ(EvalNumber("new TextEncoder().encode('中').length"), 3.0);
  EXPECT_EQ(EvalNumber("new TextEncoder().encode('é')[0]"), 0xc3);
  EXPECT_EQ(EvalNumber("new TextEncoder().encode('é')[1]"), 0xa9);
  EXPECT_EQ(EvalNumber("new TextEncoder().encode('abc').length"), 3.0);
  EXPECT_EQ(EvalNumber("new TextEncoder().encode('').length"), 0.0);
  // encodeInto writes into a caller-provided array and reports the progress.
  EXPECT_TRUE(EvalBool("(function(){"
                       "  var dest = new Uint8Array(4);"
                       "  var result = new TextEncoder().encodeInto('abcdef', dest);"
                       "  return result.written === 4 && result.read === 4"
                       "      && dest[0] === 97 && dest[3] === 100;"
                       "})()"));
}

TEST_F(PlatformApiTest, TextDecoderDecodesWithTheEngineDecoders)
{
  EXPECT_EQ(EvalString("new TextDecoder().decode(new Uint8Array([104, 105]))"), "hi");
  EXPECT_EQ(EvalString("new TextDecoder('utf-8').decode(new Uint8Array([]))"), "");
  // A non-UTF-8 label uses the engine's WHATWG decoder for that encoding.
  // The canonical name is reported (browsers map gbk onto gb18030).
  EXPECT_EQ(EvalString("new TextDecoder('gbk').encoding"), "gb18030");
  EXPECT_EQ(EvalString("new TextDecoder('gbk').decode(new Uint8Array([196, 227]))"), "你");
  EXPECT_EQ(EvalString("new TextDecoder('iso-8859-2').encoding"), "iso-8859-2");
  // An ArrayBuffer (not just a view) is accepted.
  EXPECT_EQ(EvalString("(function() {"
                       "  var buffer = new Uint8Array([111, 107]).buffer;"
                       "  return new TextDecoder().decode(buffer);"
                       "})()"),
            "ok");
  // Unknown labels throw a RangeError, like browsers.
  EXPECT_TRUE(EvalBool("(function(){ try { new TextDecoder('no-such-encoding'); }"
                       " catch (e) { return e.name === 'RangeError'; } return false; })()"));
}

TEST_F(PlatformApiTest, AtobAndBtoaRoundTrip)
{
  EXPECT_EQ(EvalString("btoa('hello')"), "aGVsbG8=");
  EXPECT_EQ(EvalString("btoa('')"), "");
  EXPECT_EQ(EvalString("atob('aGVsbG8=')"), "hello");
  EXPECT_EQ(EvalString("atob(btoa('a\\u00ffb'))"), "a\u00ffb");
  // Padding is optional and whitespace is skipped, as in browsers.
  EXPECT_EQ(EvalString("atob('aGVsbG8')"), "hello");
  EXPECT_EQ(EvalString("atob('aGVs bG8=')"), "hello");
  // Invalid input throws; non-Latin-1 text cannot be encoded.
  EXPECT_TRUE(EvalBool("(function(){ try { atob('!!!!'); }"
                       " catch (e) { return e.name === 'TypeError'; } return false; })()"));
  EXPECT_TRUE(EvalBool("(function(){ try { btoa('中'); }"
                       " catch (e) { return e.name === 'TypeError'; } return false; })()"));
}

TEST_F(PlatformApiTest, QueueMicrotaskRunsAfterTheCurrentScript)
{
  // The pump drains the job queue at the end of Evaluate(), so the synchronous
  // part of the same evaluation runs first and the callback afterwards.
  EXPECT_EQ(EvalString("var order = [];"
                       "queueMicrotask(function () { order.push('micro'); });"
                       "order.push('sync');"
                       "order.join(',')"),
            "sync");
  EXPECT_EQ(EvalString("order.join(',')"), "sync,micro");

  // A throwing microtask is reported to the console instead of breaking the
  // pump: a following microtask still runs.
  console_.clear();
  EXPECT_EQ(EvalString("var after = [];"
                       "queueMicrotask(function () { throw new Error('boom'); });"
                       "queueMicrotask(function () { after.push('still here'); });"
                       "''"),
            "");
  EXPECT_EQ(EvalString("after.join(',')"), "still here");
  ASSERT_FALSE(console_.empty());
  EXPECT_NE(console_.back().find("boom"), std::string::npos);
}

TEST_F(PlatformApiTest, StructuredCloneReleasesThePartialCloneWhenCloningFails)
{
  // Regression: a failing property clone (uncloneable value or a throwing
  // getter) used to abandon the partially built clone object, leaking one
  // object per call for the whole runtime lifetime.  QuickJS reports that at
  // runtime teardown ("gc_obj_list is empty" assertion), which this fixture
  // triggers after every test.
  EXPECT_TRUE(EvalBool("(function(){"
                       "  try { structuredClone({ a: function(){} }); return false; }"
                       "  catch (e) { return e.name === 'DataCloneError'; }"
                       "})()"));
  EXPECT_TRUE(EvalBool("(function(){"
                       "  try { structuredClone({ get a() { throw new Error('boom'); } });"
                       "        return false; }"
                       "  catch (e) { return e.message === 'boom'; }"
                       "})()"));
  // Nested failures release the whole in-progress graph, not just the root.
  EXPECT_TRUE(EvalBool("(function(){"
                       "  try { structuredClone({ ok: {}, bad: { deep: new WeakMap() } });"
                       "        return false; }"
                       "  catch (e) { return e.name === 'DataCloneError'; }"
                       "})()"));
  // And successful clones still work afterwards (no dangling state).
  EXPECT_TRUE(EvalBool("(function(){"
                       "  var copy = structuredClone({ a: [1, 2] });"
                       "  return copy.a.length === 2 && copy.a[1] === 2;"
                       "})()"));
}

TEST_F(PlatformApiTest, StructuredClonePreservesViewsAndAliasesWithoutReadingConstructors)
{
  EXPECT_EQ(EvalString(R"JS((() => {
    const buffer = new ArrayBuffer(24);
    const values = new Uint32Array(buffer, 4, 3);
    const view = new DataView(buffer, 8, 8);
    values[1] = 42;
    Object.defineProperty(values, 'constructor', {get(){ throw new Error("unreachable"); }});
    const copy = structuredClone({values, view, buffer, again: values, count: 1234567890123456789n});
    copy.values[0] = 7;
    return [copy.values instanceof Uint32Array, copy.values.length, copy.values.byteOffset,
            copy.values[1], copy.values === copy.again, copy.values.buffer === copy.buffer,
            copy.view instanceof DataView, copy.view.buffer === copy.buffer,
            copy.view.byteOffset, copy.view.byteLength, copy.buffer !== buffer,
            values[0], copy.count].join('|');
  })())JS"),
            "true|3|4|42|true|true|true|true|8|8|true|0|1234567890123456789");
}

TEST_F(PlatformApiTest, StructuredCloneUsesOwnEnumerableStringsAndOrdinaryPrototypes)
{
  EXPECT_TRUE(EvalBool(R"JS((() => {
    const data = Object.create({ignored: true});
    const sparse = new Array(8);
    sparse[2] = data;
    Object.defineProperty(data, 'constructor', {get(){throw 'not enumerable';}});
    Object.defineProperty(data, '__proto__', {value:'text', enumerable:true});
    data[Symbol('ignored')] = Symbol();
    let reads = 0;
    Object.defineProperty(data, 'first', {enumerable:true, get(){reads++; delete data.last; return sparse;}});
    data.last = 1;
    const copy = structuredClone(data);
    return Object.getPrototypeOf(copy) === Object.prototype && !('ignored' in copy) &&
      reads === 1 && !Object.hasOwn(copy,'last') && copy.__proto__ === 'text' &&
      copy.first.length === 8 && !(0 in copy.first) && copy.first[2] === copy;
  })())JS"));
}

TEST_F(PlatformApiTest, StructuredCloneRejectsUnserializableValuesAndExcessiveDepth)
{
  EXPECT_EQ(EvalString(R"JS((() => {
    const errors = [];
    let root = {};
    for(let i = 0; i < 350; ++i) root = {child:root};
    for (const value of [Symbol('x'), () => 1, new WeakSet(), new Proxy({}, {}),
                         document.body, Promise.resolve(1), root]) {
      try { structuredClone({value}); } catch(e) { errors.push(e.name); }
    }
    return [errors.length,errors.every(e => e === 'DataCloneError'),structuredClone({n:3}).n].join('|');
  })())JS"),
            "7|true|3");
}

TEST_F(PlatformApiTest, StructuredClonePreservesMapSetCyclesAndSnapshotsEntriesBeforeGetters)
{
  EXPECT_TRUE(EvalBool(R"JS((() => {
    const key = {name:'item'};
    const table = new Map();
    const values = new Set([key,table]);
    table.set(key,values);
    table.set(table, {get mutate(){table.clear();return true;}});
    table.set('last',key);
    const copy = structuredClone({table,values,key});
    return copy.table instanceof Map && copy.values instanceof Set && copy.table.size === 3 &&
      copy.table.get(copy.key) === copy.values && copy.table.get(copy.table).mutate &&
      copy.values.has(copy.key) && copy.values.has(copy.table) && !copy.values.has(key) &&
      copy.table.get('last') === copy.key && table.size === 0;
  })())JS"));
}

TEST_F(PlatformApiTest, StructuredCloneUsesIntrinsicCollectionAndRegExpOperations)
{
  EXPECT_EQ(EvalString(R"JS((() => {
    const map = new Map([[1,2]]);
    const re = /[a-c]+\/x/gi;
    re.lastIndex = 3;
    Object.defineProperty(re, 'source', {get(){throw new Error('source');}});
    Object.defineProperty(re, 'global', {get(){throw new Error('global');}});
    Map.prototype.forEach = Map.prototype.set = () => {throw new Error('method');};
    const copy = structuredClone({re,map,other:re});
    return [copy.map.get(1), copy.re instanceof RegExp, copy.re.flags, copy.re.lastIndex,
            copy.re !== re, copy.re === copy.other,copy.re.test('AB/x')].join('|');
  })())JS"),
            "2|true|gi|0|true|true|true");
}

TEST_F(PlatformApiTest, StructuredCloneTransfersBuffersOnceAndKeepsViewIdentity)
{
  EXPECT_EQ(EvalString(R"JS((() => {
    const bytes = new Uint8Array([1,2,3]);
    const buffer = bytes.buffer;
    const unused = new ArrayBuffer(4);
    const copy = structuredClone({buffer, bytes, get update(){bytes[1] = 9; return true;}},
      {transfer:new Set([buffer,unused])});
    let error = '';
    try { structuredClone(buffer); } catch(e) { error = e.name; }
    return [buffer.byteLength, bytes.length, unused.byteLength, copy.bytes.buffer === copy.buffer,
      copy.bytes.join(','), copy.update, error].join('|');
  })())JS"),
            "0|0|0|true|1,9,3|true|DataCloneError");
}

TEST_F(PlatformApiTest, StructuredCloneTransferFailuresLeaveSourceBuffersAttached)
{
  EXPECT_EQ(EvalString(R"JS((() => {
    const buffer = new ArrayBuffer(6);
    const errors = [];
    for (const transfer of [[buffer,buffer], [buffer,{}], [new Uint8Array(buffer)], [null]]) {
      try { structuredClone(buffer,{transfer}); } catch(e){ errors.push(e.name); }
    }
    try { structuredClone({buffer,fn:()=>1},{transfer:[buffer]}); } catch(e){errors.push(e.name);}
    try { structuredClone({get stop(){throw new Error('stop');}},{transfer:[buffer]}); }
    catch(e){errors.push(e.message);}
    return errors.concat(buffer.byteLength).join('|');
  })())JS"),
            "DataCloneError|DataCloneError|DataCloneError|TypeError|DataCloneError|stop|6");
}

TEST_F(PlatformApiTest, StructuredCloneDeepCopiesValues)
{
  // Nested objects/arrays are independent copies.
  EXPECT_TRUE(EvalBool("(function(){"
                       "  var original = { a: 1, nested: { list: [1, 2, 3] }, s: 'x' };"
                       "  var copy = structuredClone(original);"
                       "  copy.nested.list.push(4);"
                       "  copy.a = 2;"
                       "  return original.a === 1 && original.nested.list.length === 3"
                       "      && copy.a === 2 && copy.nested.list.length === 4;"
                       "})()"));
  // Cycles are preserved (the clone is a graph, not an infinite walk).
  EXPECT_TRUE(EvalBool("(function(){"
                       "  var node = { name: 'n' };"
                       "  node.self = node;"
                       "  var copy = structuredClone(node);"
                       "  return copy !== node && copy.self === copy && copy.name === 'n';"
                       "})()"));
  // Dates clone by value; typed arrays clone into the same class.
  EXPECT_TRUE(EvalBool("(function(){"
                       "  var date = new Date(1234567890);"
                       "  var cloned_date = structuredClone(date);"
                       "  var bytes = new Uint8Array([1, 2, 3]);"
                       "  var cloned_bytes = structuredClone(bytes);"
                       "  cloned_bytes[0] = 9;"
                       "  return cloned_date instanceof Date"
                       "      && cloned_date.getTime() === date.getTime()"
                       "      && cloned_bytes instanceof Uint8Array"
                       "      && cloned_bytes.length === 3 && cloned_bytes[1] === 2"
                       "      && bytes[0] === 1;"
                       "})()"));
  // Non-cloneable values throw a DataCloneError.
  EXPECT_TRUE(EvalBool("(function(){ try { structuredClone(function () {}); }"
                       " catch (e) { return e.name === 'DataCloneError'; } return false; })()"));
  EXPECT_TRUE(EvalBool("(function(){ try { structuredClone(new Map([[1, Symbol()]])); }"
                       " catch (e) { return e.name === 'DataCloneError'; } return false; })()"));
}

TEST_F(PlatformApiTest, ReportErrorLogsAndFiresTheErrorEvent)
{
  console_.clear();
  EXPECT_EQ(EvalString("window.__errors = 0;"
                       "window.addEventListener('error', function () { window.__errors++; });"
                       "reportError(new Error('reported failure'));"
                       "String(window.__errors)"),
            "1");
  ASSERT_FALSE(console_.empty());
  bool logged = false;
  for (const std::string& line : console_) {
    if (line.find("reported failure") != std::string::npos) {
      logged = true;
    }
  }
  EXPECT_TRUE(logged) << "console did not receive the reported error";
}

TEST_F(PlatformApiTest, CssEscapeAndSupports)
{
  EXPECT_EQ(EvalString("CSS.escape('a b')"), "a\\ b");
  EXPECT_EQ(EvalString("CSS.escape('simple-id')"), "simple-id");
  // A leading digit is escaped with its code point (CSSOM serialization).
  EXPECT_EQ(EvalString("CSS.escape('1abc')"), "\\31 abc");
  EXPECT_EQ(EvalString("CSS.escape('')"), "");
  EXPECT_TRUE(EvalBool("CSS.supports('display', 'flex')"));
  EXPECT_TRUE(EvalBool("CSS.supports('width', '10px')"));
  EXPECT_TRUE(EvalBool("CSS.supports('color', '#ff0000')"));
  // The single-string form is not implemented: it reports false, never a guess.
  EXPECT_FALSE(EvalBool("CSS.supports('display: flex')"));
  // A value the engine's own parser rejects is not "supported".
  EXPECT_FALSE(EvalBool("CSS.supports('width', '}')"));
}

// DOM-side platform additions: getAttributeNames (document order) and
// scrollIntoView (a real scroll request through the browser layer).
TEST(PlatformDomApiTest, GetAttributeNamesAndScrollIntoView)
{
  std::unique_ptr<dom::Document> document =
      html::Parser("<html><body><p id=p data-x=1 hidden>text</p></body></html>").Parse();
  std::vector<std::pair<double, double>> scroll_requests;
  PageApis apis;
  apis.location_href = []() { return "https://www.example.com/"; };
  apis.scroll_to = [&scroll_requests](double x, double y) { scroll_requests.emplace_back(x, y); };
  apis.element_geometry = [](const dom::Element& element) -> std::optional<ElementGeometry> {
    const auto id = element.GetAttribute("id");
    if (!id.has_value() || id.value() != "p") {
      return std::nullopt;
    }
    ElementGeometry geometry;
    geometry.x = 5;
    geometry.y = 120;
    geometry.width = 100;
    geometry.height = 20;
    return geometry;
  };
  DomBinder binder(*document, apis);

  const auto evaluate = [&binder](const std::string& code) { return binder.Evaluate(code); };
  auto names = evaluate("document.getElementById('p').getAttributeNames().join(',')");
  ASSERT_TRUE(names.has_value()) << names.error().message();
  auto joined = names.value().ToString();
  ASSERT_TRUE(joined.has_value());
  EXPECT_EQ(joined.value(), "id,data-x,hidden");

  auto scrolled = evaluate("document.getElementById('p').scrollIntoView()");
  ASSERT_TRUE(scrolled.has_value()) << scrolled.error().message();
  ASSERT_EQ(scroll_requests.size(), 1u);
  EXPECT_DOUBLE_EQ(scroll_requests[0].first, 0.0);
  EXPECT_DOUBLE_EQ(scroll_requests[0].second, 120.0);

  // An element without a laid-out box does not request a scroll.
  auto missing = evaluate("document.body.scrollIntoView(); 0");
  EXPECT_TRUE(missing.has_value());
  EXPECT_EQ(scroll_requests.size(), 1u);
}

} // namespace
} // namespace neko::javascript
