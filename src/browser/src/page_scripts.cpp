// neko::browser::RunPageScripts — executes a page's <script> elements
// (inline text or external src=) with DOM bindings (Phase 8 M2 + external
// script loading).  Called on the worker thread right after HTML parsing,
// before the page is published to the UI.
//
// Loading model (see page_scripts.h): classic scripts fetch+run in document
// order (blocking), defer scripts run after all classics in document order,
// and async scripts run after the classic+defer phases in document order
// (a documented approximation of the spec's non-blocking async model).

#include "neko/browser/page_scripts.h"

#include "neko/base/encoding.h"
#include "neko/base/logging.h"
#include "neko/base/string_util.h"
#include "neko/css/stylesheet.h"
#include "neko/javascript/import_map.h"
#include "neko/media/video.h"
#include "neko/security/site.h"
#include "neko/style/computed_style.h"
#include "neko/url/url.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <ctime>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace neko::browser {
namespace {

bool HasHttpOnlyAttribute(std::string_view assignment)
{
  while (!assignment.empty()) {
    const std::size_t separator = assignment.find(';');
    std::string_view attribute = assignment.substr(0, separator);
    while (!attribute.empty() && (attribute.front() == ' ' || attribute.front() == '\t')) {
      attribute.remove_prefix(1);
    }
    while (!attribute.empty() && (attribute.back() == ' ' || attribute.back() == '\t')) {
      attribute.remove_suffix(1);
    }
    if (base::AsciiEqualsIgnoreCase(attribute, "httponly")) {
      return true;
    }
    if (separator == std::string_view::npos) {
      break;
    }
    assignment.remove_prefix(separator + 1);
  }
  return false;
}

// Serializes an element's computed style as property -> resolved value
// (kebab-case keys, px strings) for window.getComputedStyle().  Covers the
// box model, fonts, text and layout-relevant properties the engine computes;
// values are human-readable (StyleEngine's ToString forms).
std::map<std::string, std::string> SerializeComputedStyle(const style::ComputedStyle& s)
{
  std::map<std::string, std::string> out;
  const auto size = [](const std::optional<style::SizeSpec>& spec) {
    return spec.has_value() ? style::ToString(spec.value()) : std::string("auto");
  };
  const auto size4 = [](const style::SizeSpec& a,
                        const style::SizeSpec& b,
                        const style::SizeSpec& c,
                        const style::SizeSpec& d) {
    return style::ToString(a) + " " + style::ToString(b) + " " + style::ToString(c) + " " +
           style::ToString(d);
  };
  out["display"] = std::string(style::ToString(s.display));
  out["position"] = std::string(style::ToString(s.position));
  out["float"] = s.floating == style::Float::kLeft    ? "left"
                 : s.floating == style::Float::kRight ? "right"
                                                      : "none";
  out["width"] = size(s.width);
  out["height"] = size(s.height);
  out["min-width"] = size(s.min_width);
  out["max-width"] = size(s.max_width);
  out["min-height"] = size(s.min_height);
  out["max-height"] = size(s.max_height);
  out["margin"] = size4(s.margin_top, s.margin_right, s.margin_bottom, s.margin_left);
  out["padding"] = size4(s.padding_top, s.padding_right, s.padding_bottom, s.padding_left);
  out["border-top-width"] = style::ToString(s.border_top);
  out["border-right-width"] = style::ToString(s.border_right);
  out["border-bottom-width"] = style::ToString(s.border_bottom);
  out["border-left-width"] = style::ToString(s.border_left);
  out["font-size"] = style::ToString(
      style::SizeSpec{static_cast<float>(s.font_size), false, false, {}, false, false, false, {}});
  out["font-family"] = s.font_family;
  out["font-weight"] = std::to_string(s.font_weight);
  out["line-height"] = std::to_string(s.line_height);
  out["text-align"] = std::string(style::ToString(s.text_align));
  out["color"] =
      s.color.has_value() ? style::ToString(s.color.value()) : std::string("rgb(0, 0, 0)");
  out["background-color"] = s.background_color.has_value()
                                ? style::ToString(s.background_color.value())
                                : std::string("rgba(0, 0, 0, 0)");
  out["overflow"] = s.overflow == style::Overflow::kHidden   ? "hidden"
                    : s.overflow == style::Overflow::kAuto   ? "auto"
                    : s.overflow == style::Overflow::kScroll ? "scroll"
                                                             : "visible";
  out["white-space"] = s.white_space == style::WhiteSpace::kNowrap    ? "nowrap"
                       : s.white_space == style::WhiteSpace::kPre     ? "pre"
                       : s.white_space == style::WhiteSpace::kPreWrap ? "pre-wrap"
                       : s.white_space == style::WhiteSpace::kPreLine ? "pre-line"
                                                                      : "normal";
  out["flex-direction"] = std::string(style::ToString(s.flex_direction));
  out["flex-wrap"] = s.flex_wrap == style::FlexWrap::kWrap          ? "wrap"
                     : s.flex_wrap == style::FlexWrap::kWrapReverse ? "wrap-reverse"
                                                                    : "nowrap";
  out["flex-grow"] = std::to_string(s.flex_grow);
  out["flex-shrink"] = std::to_string(s.flex_shrink);
  out["order"] = std::to_string(s.order);
  return out;
}

// HTML §4.12.1.2 "script's character encoding" for an external classic
// script: the element's charset="" attribute labels the body; without it the
// body is decoded with the document's encoding.  Legacy pages still rely on
// this (www.sina.com.cn ships GBK-encoded scripts as `charset="gbk"`; before
// this the bytes were fed to QuickJS as UTF-8 and the script failed with
// "SyntaxError: invalid UTF-8 sequence").  Module scripts never use this:
// JavaScript modules are always UTF-8.
std::string DecodeExternalScript(const dom::Element& script,
                                 std::string_view body,
                                 base::encoding::Charset document_charset)
{
  const std::optional<std::string_view> declared = script.GetAttribute("charset");
  if (declared.has_value() && !declared->empty()) {
    if (const std::optional<base::encoding::Charset> label =
            base::encoding::CharsetFromLabel(*declared);
        label.has_value()) {
      return base::encoding::DecodeToUtf8(body, label.value());
    }
  }
  return base::encoding::DecodeToUtf8(body, document_charset);
}

// Collects <script> elements in document order (pre-order traversal), so
// scripts run in the order the author wrote them (head before body).
void CollectScripts(const dom::Node& root, std::vector<dom::Element*>& out)
{
  for (dom::Node* child : root.ChildNodes()) {
    if (child->node_type() != dom::NodeType::kElement) {
      continue;
    }
    auto* element = static_cast<dom::Element*>(child);
    if (element->tag_name() == "script") {
      out.push_back(element);
    }
    CollectScripts(*element, out);
  }
}

// True for <script type="module"> (type matching is ASCII case-insensitive
// with surrounding whitespace ignored, per the HTML script-element rules).
bool IsModuleScript(const dom::Element& script)
{
  const std::optional<std::string_view> type = script.GetAttribute("type");
  if (!type.has_value()) {
    return false;
  }
  return base::AsciiEqualsIgnoreCase(base::Trim(type.value()), "module");
}

// True for <script type="importmap">: configuration consumed before any
// script runs, never executed as code.
bool IsImportMapScript(const dom::Element& script)
{
  const std::optional<std::string_view> type = script.GetAttribute("type");
  if (!type.has_value()) {
    return false;
  }
  return base::AsciiEqualsIgnoreCase(base::Trim(type.value()), "importmap");
}

// WHATWG HTML §4.12.1: a script element with a type attribute whose value is
// not a JavaScript MIME type is a data block (e.g. application/json) and
// must never execute.  Real pages ship JSON/template islands this way; the
// engine used to parse them as classic scripts and log SyntaxErrors.
bool IsExecutableScriptType(const dom::Element& script)
{
  const std::optional<std::string_view> type = script.GetAttribute("type");
  if (!type.has_value()) {
    return true; // no type attribute: classic JavaScript
  }
  const std::string_view t = base::Trim(type.value());
  if (t.empty() || base::AsciiEqualsIgnoreCase(t, "module") ||
      base::AsciiEqualsIgnoreCase(t, "importmap")) {
    return true; // handled by the module/import-map paths
  }
  static constexpr std::string_view kJsTypes[] = {
      "text/javascript",
      "application/javascript",
      "application/x-javascript",
      "application/ecmascript",
      "text/ecmascript",
      "text/jscript",
      "text/livescript",
      "text/javascript1.x",
  };
  for (std::string_view js : kJsTypes) {
    if (base::AsciiEqualsIgnoreCase(t, js)) {
      return true;
    }
  }
  return false;
}

// True when any element carries an event handler content attribute (onclick,
// oninput, ...).  These compile on dispatch without any <script> element, so
// their presence (not just <script> presence) requires the script runtime.
bool HasEventHandlerContentAttributes(const dom::Node& root)
{
  for (const dom::Node* child : root.ChildNodes()) {
    if (child->node_type() == dom::NodeType::kElement) {
      for (const auto& attribute : static_cast<const dom::Element&>(*child).attributes()) {
        if (attribute.name.size() > 2 && attribute.name.rfind("on", 0) == 0) {
          return true;
        }
      }
    }
    if (HasEventHandlerContentAttributes(*child)) {
      return true;
    }
  }
  return false;
}

} // namespace

std::shared_ptr<javascript::DomBinder>
RunPageScripts(renderer::Page& page,
               const std::string& base_url,
               ScriptFetcher fetch,
               javascript::ScriptEngine::ConsoleSink sink,
               base::ThreadPool& pool,
               const PageScriptServices& services,
               std::shared_ptr<ScriptRequestedNavigation> out_navigation,
               ScriptTimings* timings,
               ScriptRequestedFormSubmission* out_form_submission)
{
  dom::Document* document = page.document();
  if (document == nullptr) {
    return nullptr;
  }
  // The document's own site: every request this page's scripts initiate
  // (fetch, XHR, module loads, subresource passes) has this document as its
  // initiator, which the SameSite cookie filter is defined on (RFC 6265bis
  // §5.4.2).
  std::string page_site;
  if (const base::Result<url::Url> page_url = url::Url::Parse(base_url); page_url.has_value()) {
    page_site = security::SiteForCookies(page_url.value());
  }
  std::vector<dom::Element*> scripts;
  CollectScripts(*document, scripts);
  // External classic scripts without a charset="" attribute inherit the
  // document's encoding (HTML §4.12.1.2).
  const base::encoding::Charset document_charset = page.document_charset();
  // Data blocks (<script type="application/json"> and friends) are
  // configuration, not code: drop them before any pass sees them.
  scripts.erase(
      std::remove_if(scripts.begin(),
                     scripts.end(),
                     [](dom::Element* script) { return !IsExecutableScriptType(*script); }),
      scripts.end());
  // Event handler content attributes (onclick, oninput, ...) compile and run
  // without any <script> element (HTML §8.1.5): a page of pure on*
  // attributes still needs the script runtime, or every handler silently
  // does nothing (kaom.net triage: oninput was dead on a script-less test
  // page).
  if (scripts.empty() && !HasEventHandlerContentAttributes(*document)) {
    return nullptr;
  }

  // Keep a local copy of the sink for script-error reporting; the binder's
  // engine takes its own copy for console.log etc.
  javascript::ScriptEngine::ConsoleSink error_sink = sink;

  // Phase 8 M3: wire the browser services (localStorage + fetch) into the
  // page's runtime when the caller provided them.
  // Script-phase measurement: the sites below accumulate raw nanoseconds and
  // counts here, and the already-converted values are published once at the end
  // (see ScriptTimings in the header for what each segment does and does not
  // cover).
  struct ScriptAccumulator
  {
    long long fetch_ns = 0;
    std::size_t fetches = 0;
    long long exec_ns = 0;
    std::size_t evaluations = 0;
    long long modules_ns = 0;
    long long sync_fetch_ns = 0;
    std::size_t sync_fetch_calls = 0;
    std::size_t modules = 0;
    long long events_ns = 0;
    std::size_t event_dispatches = 0;
    long long restyle_ns = 0;
    std::size_t restyles = 0;
    static long long ToMs(long long ns)
    {
      return ns / 1000000;
    }
  };
  // The page's own fetch()/XHR calls reach apis.fetch *after* RunPageScripts
  // returns (the binder outlives it), so anything that lambda touches must be
  // shared-owned: capturing a stack local by reference left a dangling reference,
  // and post-load fetches wrote into a dead frame (undefined behaviour).  |acc|
  // keeps its name and usage; the lambda holds |acc_owner|.
  auto acc_owner = std::make_shared<ScriptAccumulator>();
  ScriptAccumulator& acc = *acc_owner;
  const auto elapsed_ns = [](std::chrono::steady_clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() -
                                                                start)
        .count();
  };
  javascript::PageApis apis;
  if (services.local_storage != nullptr) {
    storage::LocalStorage* store = services.local_storage;
    const std::string origin = services.origin;
    apis.storage_get = [store, origin](std::string_view key) {
      return store->GetItem(origin, key);
    };
    apis.storage_set = [store, origin](std::string_view key, std::string_view value) {
      store->SetItem(origin, key, value);
    };
    apis.storage_remove = [store, origin](std::string_view key) {
      return store->RemoveItem(origin, key);
    };
    apis.storage_clear = [store, origin]() { store->Clear(origin); };
    apis.storage_keys = [store, origin]() {
      std::vector<std::string> keys;
      for (const auto& entry : store->All(origin)) {
        keys.push_back(entry.first);
      }
      return keys;
    };
  }
  if (services.session_storage != nullptr) {
    // window.sessionStorage is tab-scoped: the browser passes the tab's store
    // so values survive navigations within the tab (and vanish with it).
    storage::SessionStorage* store = services.session_storage;
    const std::string origin = services.origin;
    apis.session_storage_get = [store, origin](std::string_view key) {
      return store->GetItem(origin, key);
    };
    apis.session_storage_set = [store, origin](std::string_view key, std::string_view value) {
      store->SetItem(origin, key, value);
    };
    apis.session_storage_remove = [store, origin](std::string_view key) {
      return store->RemoveItem(origin, key);
    };
    apis.session_storage_clear = [store, origin]() { store->Clear(origin); };
    apis.session_storage_keys = [store, origin]() {
      std::vector<std::string> keys;
      for (const auto& entry : store->All(origin)) {
        keys.push_back(entry.first);
      }
      return keys;
    };
  }
  if (services.cookies != nullptr) {
    storage::CookieStore* cookies = services.cookies;
    const base::Result<url::Url> document_url = url::Url::Parse(base_url);
    if (document_url.has_value()) {
      const url::Url current_url = document_url.value();
      apis.cookie_get = [cookies, current_url]() {
        return cookies->DocumentCookieFor(current_url, static_cast<int64_t>(std::time(nullptr)));
      };
      apis.cookie_set = [cookies, current_url](std::string_view assignment) {
        if (HasHttpOnlyAttribute(assignment)) {
          return;
        }
        (void)cookies->SetCookieFromHeader(
            current_url, assignment, static_cast<int64_t>(std::time(nullptr)));
      };
    }
  }
  // window.indexedDB: drive the per-origin IndexedDB store through the same
  // callback pattern as localStorage.
  if (services.indexed_db != nullptr) {
    storage::IndexedDbStore* idb = services.indexed_db;
    const std::string origin = services.origin;
    apis.idb_current_version = [idb, origin](std::string_view db) {
      return idb->CurrentVersion(origin, db);
    };
    apis.idb_create_db = [idb, origin](std::string_view db) {
      return idb->CreateDatabase(origin, db);
    };
    apis.idb_set_version = [idb, origin](std::string_view db, int64_t version) {
      return idb->SetVersion(origin, db, version);
    };
    apis.idb_delete_db = [idb, origin](std::string_view db) {
      return idb->DeleteDatabase(origin, db);
    };
    apis.idb_store_names = [idb, origin](std::string_view db) {
      const base::Result<std::vector<storage::IndexedDbStore::ObjectStoreMeta>> metas =
          idb->ObjectStores(origin, db);
      if (!metas.has_value()) {
        return base::Result<std::vector<javascript::IdbStoreMeta>>(metas.error());
      }
      std::vector<javascript::IdbStoreMeta> out;
      out.reserve(metas.value().size());
      for (const auto& meta : metas.value()) {
        javascript::IdbStoreMeta item;
        item.name = meta.name;
        item.key_path = meta.key_path;
        item.auto_increment = meta.auto_increment;
        out.push_back(std::move(item));
      }
      return base::Result<std::vector<javascript::IdbStoreMeta>>(std::move(out));
    };
    apis.idb_create_store = [idb, origin](std::string_view db,
                                          std::string_view store,
                                          std::string_view key_path,
                                          bool auto_increment) {
      return idb->CreateObjectStore(origin, db, store, key_path, auto_increment);
    };
    apis.idb_delete_store = [idb, origin](std::string_view db, std::string_view store) {
      return idb->DeleteObjectStore(origin, db, store);
    };
    apis.idb_add = [idb, origin](std::string_view db,
                                 std::string_view store,
                                 std::optional<std::string> key,
                                 std::string value) {
      return idb->Add(origin, db, store, std::move(key), std::move(value));
    };
    apis.idb_put = [idb, origin](std::string_view db,
                                 std::string_view store,
                                 std::optional<std::string> key,
                                 std::string value) {
      return idb->Put(origin, db, store, std::move(key), std::move(value));
    };
    apis.idb_get = [idb, origin](std::string_view db, std::string_view store, std::string key) {
      return idb->Get(origin, db, store, std::move(key));
    };
    apis.idb_delete = [idb, origin](std::string_view db, std::string_view store, std::string key) {
      return idb->Delete(origin, db, store, std::move(key));
    };
    apis.idb_clear = [idb, origin](std::string_view db, std::string_view store) {
      return idb->Clear(origin, db, store);
    };
    apis.idb_count = [idb, origin](std::string_view db, std::string_view store) {
      return idb->Count(origin, db, store);
    };
    apis.idb_get_all = [idb, origin](std::string_view db, std::string_view store) {
      return idb->GetAll(origin, db, store);
    };
  }
  // Resolve relative URLs against the page's base URL.  Used by fetch() and
  // window.location assignments.
  const base::Result<url::Url> base = url::Url::Parse(base_url);
  apis.resolve_url = [base](const std::string& raw) -> std::string {
    const base::Result<url::Url> parsed =
        base.has_value() ? url::Url::Parse(raw, base.value()) : url::Url::Parse(raw);
    return parsed.has_value() ? parsed.value().Serialize() : std::string();
  };
  // XMLHttpRequest transport: same network path as external scripts (GET
  // through the page fetcher, cookies included).  Non-GET methods are
  // rejected until the transport grows method/body support.
  if (fetch != nullptr) {
    apis.xhr_request =
        [fetch, page_site](const std::string& url,
                           const std::string& method,
                           const std::vector<std::pair<std::string, std::string>>& request_headers,
                           const std::string& body) -> base::Result<javascript::FetchResponse> {
      if (method != "GET" || !body.empty()) {
        return base::Err(base::Error::InvalidArgument(
            "XMLHttpRequest: only GET is supported by the current transport"));
      }
      const base::Result<url::Url> parsed = url::Url::Parse(url);
      if (!parsed.has_value()) {
        return base::Err(base::Error::InvalidArgument("invalid URL"));
      }
      // Request headers (the binder's Origin among them) now reach the wire.
      RequestContext context;
      context.extra_headers = request_headers;
      context.initiator_site = page_site;
      const base::Result<network::HttpResponse> response = fetch(parsed.value(), context);
      if (!response.has_value()) {
        return base::Err(response.error());
      }
      javascript::FetchResponse out;
      out.status = response.value().status_code;
      out.status_text = response.value().reason;
      out.final_url = response.value().final_url;
      out.headers.reserve(response.value().headers.size());
      for (const network::HttpHeader& header : response.value().headers) {
        out.headers.emplace_back(header.name, header.value);
      }
      out.body = response.value().body;
      return base::Ok(std::move(out));
    };
  }
  if (fetch != nullptr) {
    // Fetch through the same network path used for external scripts.  This is
    // also the module loader's transport (Impl wires apis.fetch into
    // ScriptEngine::SetModuleFetcher), and QuickJS calls it *synchronously* from
    // inside EvaluateModule -- so this timer is what separates "waiting for
    // module sources" from "compiling and running them" (see ScriptTimings).
    apis.fetch = [fetch, page_site, elapsed_ns, acc_owner](
                     const std::string& url,
                     const std::vector<std::pair<std::string, std::string>>& extra_headers)
        -> base::Result<javascript::FetchResponse> {
      const base::Result<url::Url> parsed = url::Url::Parse(url);
      if (!parsed.has_value()) {
        return base::Err(base::Error::InvalidArgument("invalid URL"));
      }
      // Every caller lands here -- the module loader during evaluation and the
      // page's own fetch() calls -- and each blocks the JS thread on the network.
      ++acc_owner->sync_fetch_calls;
      const auto fetch_start = std::chrono::steady_clock::now();
      RequestContext context;
      context.extra_headers = extra_headers;
      context.initiator_site = page_site;
      const base::Result<network::HttpResponse> response = fetch(parsed.value(), context);
      acc_owner->sync_fetch_ns += elapsed_ns(fetch_start);
      if (!response.has_value()) {
        return base::Err(response.error());
      }
      javascript::FetchResponse out;
      out.status = response.value().status_code;
      out.status_text = response.value().reason;
      out.final_url = response.value().final_url;
      out.headers.reserve(response.value().headers.size());
      for (const network::HttpHeader& header : response.value().headers) {
        out.headers.emplace_back(header.name, header.value);
      }
      out.body = response.value().body;
      return base::Ok(std::move(out));
    };
  }
  // window.location: expose the current document URL and record script
  // navigation requests (last one wins) for the caller to act on after the
  // script run.  Relative targets resolve against the page base URL.
  if (out_navigation != nullptr) {
    apis.location_href = [base_url]() { return base_url; };
    apis.navigate = [out_navigation](const std::string& url) { out_navigation->url = url; };
    apis.reload = [out_navigation]() { out_navigation->is_reload = true; };
  } else {
    apis.location_href = [base_url]() { return base_url; };
  }
  // form.submit()/requestSubmit(): record the request for the browser layer,
  // which runs the submission algorithm after the script run (it must not
  // navigate mid-script).  The storage lives in the tab, whose address is
  // stable for the page's lifetime (timers may submit later).
  if (out_form_submission != nullptr) {
    // WHATWG HTML §4.10: a scripted submit() constructs its entry list at the
    // call.  The snapshot is taken here, while the callback runs under the
    // caller's DOM lock and the DOM is in the exact state the script left.
    // Drain-time preparation would let an interleaved timer (e.g. baidu.com's
    // submit-then-clear pattern) change what gets submitted.  |page| outlives
    // this binder (the tab owns both); DocumentVersion() is safe to read
    // without the DOM lock and bumps on every document replacement.
    renderer::Page* const form_page = &page;
    apis.form_submit = [out_form_submission, form_page, base_url](
                           dom::Element& form, dom::Element* submitter, bool request_submit) {
      out_form_submission->form = &form;
      out_form_submission->submitter = submitter;
      out_form_submission->request_submit = request_submit;
      out_form_submission->prepared_snapshot.reset();
      out_form_submission->document_version = 0;
      if (!request_submit) {
        PreparedFormSubmission snapshot;
        if (PrepareFormSubmissionData(base_url, form, submitter, &snapshot)) {
          out_form_submission->prepared_snapshot = std::move(snapshot);
          out_form_submission->document_version = form_page->DocumentVersion();
        }
      }
    };
  }

  // Dynamically inserted <script> elements (WHATWG HTML §4.12.1 "prepare the
  // script element").  The DOM binder calls this when a script becomes
  // connected through a DOM API; it has already applied the "already started"
  // rule and never calls this for parser-created scripts or for scripts
  // produced by innerHTML/insertAdjacentHTML fragment parsing.
  //
  // Execution is synchronous, during the insertion call: the engine's network
  // fetch is synchronous anyway, and running the body before appendChild
  // returns keeps document.currentScript correct and preserves insertion order
  // for the classic "async=false loader appends scripts sequentially" pattern.
  // The spec's async-by-default rule for dynamically inserted classic scripts
  // is therefore approximated (documented deviation, see page_scripts.h).
  //
  // The callbacks outlive RunPageScripts (scripts inserted by timers/event
  // handlers run after it returns), so capture copies only -- never the local
  // lambdas or |services|.
  apis.execute_script_element = [base_url, page_site, fetch, error_sink, document_charset](
                                    javascript::DomBinder& binder, dom::Element& script) {
    // Data blocks (application/json, ...) and import maps are configuration,
    // not code.  Import maps added after load are deferred (see docs).
    if (!IsExecutableScriptType(script) || IsImportMapScript(script)) {
      return;
    }
    const bool is_module = IsModuleScript(script);
    std::string filename = base_url;
    std::string source;
    if (script.HasAttribute("src")) {
      const std::string src = std::string(script.GetAttribute("src").value_or(""));
      const base::Result<url::Url> document_base = url::Url::Parse(base_url);
      const base::Result<url::Url> target = document_base.has_value()
                                                ? url::Url::Parse(src, document_base.value())
                                                : url::Url::Parse(src);
      const auto fail = [&](const std::string& message) {
        NEKO_LOG_WARNING(message);
        if (error_sink) {
          error_sink("error", message);
        }
        binder.DispatchNonBubblingEvent(script, "error");
      };
      if (!target.has_value()) {
        fail("script: cannot resolve src \"" + src + "\"");
        return;
      }
      const std::string absolute = target.value().Serialize();
      if (!fetch) {
        fail("script: fetch failed for " + absolute + ": no script fetcher");
        return;
      }
      // Same transport as parse-time external scripts: the page's cookies and
      // request context, no extra headers (classic scripts are no-cors).
      RequestContext internal_context;
      internal_context.initiator_site = page_site;
      const base::Result<network::HttpResponse> response = fetch(target.value(), internal_context);
      if (!response.has_value()) {
        fail("script: fetch failed for " + absolute + ": " + response.error().message());
        return;
      }
      if (response.value().status_code >= 400) {
        fail("script: HTTP " + std::to_string(response.value().status_code) + " for " + absolute);
        return;
      }
      if (is_module) {
        // JavaScript modules are always UTF-8 (no charset attribute).
        source = response.value().body;
      } else {
        source = DecodeExternalScript(script, response.value().body, document_charset);
      }
      filename = absolute;
    } else {
      source = script.TextContent();
    }

    if (is_module) {
      // Module scripts evaluate under their absolute URL (import.meta.url and
      // relative imports resolve against it).  document.currentScript is null
      // during module evaluation, even when the insertion happened inside a
      // classic script (spec).
      dom::Element* previous = binder.CurrentScript();
      binder.SetCurrentScript(nullptr);
      const base::Result<javascript::ScriptValue> result = binder.EvaluateModule(source, filename);
      if (!result.has_value()) {
        NEKO_LOG_WARNING("dynamic module script error: " + result.error().message());
        if (error_sink) {
          error_sink("error", "Uncaught [" + filename + "] " + result.error().message());
        }
        binder.DispatchNonBubblingEvent(script, "error");
        binder.SetCurrentScript(previous);
        return;
      }
      binder.DispatchNonBubblingEvent(script, "load");
      binder.SetCurrentScript(previous);
      return;
    }

    // Classic script: set document.currentScript for the duration of the body
    // and restore the previous value, because a dynamically inserted script
    // can run re-entrantly inside another classic script.  The load/error
    // events fire with currentScript null (no classic script body is running
    // then), as in a browser where they are separate tasks.
    dom::Element* previous = binder.CurrentScript();
    binder.SetCurrentScript(&script);
    const base::Result<javascript::ScriptValue> result = binder.Evaluate(source, filename);
    binder.SetCurrentScript(nullptr);
    if (!result.has_value()) {
      NEKO_LOG_WARNING("dynamic script error [" + filename + "]: " + result.error().message());
      if (error_sink) {
        error_sink("error", "Uncaught [" + filename + "] " + result.error().message());
      }
      binder.DispatchNonBubblingEvent(script, "error");
      binder.SetCurrentScript(previous);
      return;
    }
    binder.DispatchNonBubblingEvent(script, "load");
    binder.SetCurrentScript(previous);
  };

  // window.history: script-visible session history.  The controller passes
  // pointers to the live tab state (worker thread).  back()/go() demand a
  // navigation to the target entry, recorded in out_navigation for the caller
  // to act on after the run (a full reload; no SPA no-reload traversal).
  if (services.script_history != nullptr && services.script_history_index != nullptr &&
      services.script_history_state != nullptr) {
    auto* history = services.script_history;
    auto* history_index = services.script_history_index;
    auto* history_state = services.script_history_state;
    apis.history_push = [history, history_index](const std::string& url) {
      history->resize(*history_index + 1); // drop any forward entries
      history->push_back(url);
      ++(*history_index);
    };
    apis.history_replace = [history, history_index](const std::string& url) {
      if (*history_index < history->size()) {
        (*history)[*history_index] = url;
      }
    };
    apis.history_length = [history]() { return static_cast<int64_t>(history->size()); };
    apis.history_go = [history, history_index, out_navigation](int delta) {
      const int64_t target = static_cast<int64_t>(*history_index) + delta;
      if (target >= 0 && target < static_cast<int64_t>(history->size()) &&
          out_navigation != nullptr) {
        out_navigation->url = (*history)[static_cast<std::size_t>(target)];
      }
    };
    apis.history_state_get = [history_state]() { return *history_state; };
    apis.history_state_set = [history_state](const std::string& state) { *history_state = state; };
  }

  // Copy the callback state out of the RunPageScripts parameter object.  The
  // binder persists after this function returns, so capturing |services| by
  // reference leaves a dangling reference; delayed scripts (timers/events)
  // then crash when they read scroll state or request a scroll.
  const float* scroll_offset_y = services.scroll_offset_y;
  const std::function<void(int, float)> set_scroll_request = services.set_scroll_request;
  apis.scroll_offset = [scroll_offset_y]() -> std::pair<double, double> {
    const double y = scroll_offset_y != nullptr ? static_cast<double>(*scroll_offset_y) : 0.0;
    return {0.0, y};
  };
  apis.scroll_to = [set_scroll_request](double /*x*/, double y) {
    if (set_scroll_request) {
      set_scroll_request(0, static_cast<float>(y));
    }
  };

  // Focus control (HTML §6.6): the browser layer owns the focused element, so
  // script focus()/blur() and document.activeElement/hasFocus() are served by
  // callbacks from its focus controller.  Copy them; the binder outlives this
  // function, like the scroll callbacks above.
  apis.focus_element = services.focus_element;
  apis.blur_element = services.blur_element;
  apis.active_element = services.active_element;
  apis.has_focus = services.has_focus;

  // window.innerWidth/innerHeight/devicePixelRatio: the renderer's layout
  // viewport in CSS pixels (so it follows window resizes and the page zoom) and
  // a device pixel ratio of 1 (the engine rasterizes at CSS-pixel scale).
  apis.viewport_size = [&page]() -> std::pair<int, int> {
    return {static_cast<int>(page.viewport_css_width() + 0.5F),
            static_cast<int>(page.viewport_css_height() + 0.5F)};
  };
  apis.device_pixel_ratio = []() { return 1.0; };

  // window.getComputedStyle(element): serialize the element's computed style
  // from the page's style engine (the engine keeps per-element styles after
  // ApplyStyles, which RunPageScripts re-runs after DOM mutations).
  apis.computed_style = [&page](const dom::Element* element) -> std::map<std::string, std::string> {
    style::ComputedStyle style;
    std::string tag_name;
    if (!page.TryGetComputedStyle(element, style, tag_name)) {
      return {};
    }
    return SerializeComputedStyle(style);
  };

  // Element layout geometry (getBoundingClientRect / offsetWidth etc): the
  // union of the element's laid-out border box and inline fragments.
  apis.element_geometry =
      [&page](const dom::Element& element) -> std::optional<javascript::ElementGeometry> {
    const std::optional<renderer::ElementGeometry> g = page.ElementBoxGeometry(element);
    if (!g.has_value()) {
      return std::nullopt;
    }
    javascript::ElementGeometry out;
    out.x = static_cast<double>(g->x);
    out.y = static_cast<double>(g->y);
    out.width = static_cast<double>(g->width);
    out.height = static_cast<double>(g->height);
    out.client_width = static_cast<double>(g->client_width);
    out.client_height = static_cast<double>(g->client_height);
    out.border_top = static_cast<double>(g->border_top);
    out.border_left = static_cast<double>(g->border_left);
    return out;
  };

  // HTMLMediaElement (<video>) controls: drive the renderer's playback state
  // directly (frames advance on the same tick as script timers/GIFs).
  apis.video_play = [&page](const dom::Element& element) { page.PlayVideo(element); };
  apis.video_pause = [&page](const dom::Element& element) { page.PauseVideo(element); };
  apis.video_seek = [&page](const dom::Element& element, double seconds) {
    page.SeekVideo(element, seconds);
  };
  apis.video_duration = [&page](const dom::Element& element) {
    return page.VideoDuration(element);
  };
  apis.video_current_time = [&page](const dom::Element& element) {
    return page.VideoCurrentTime(element);
  };
  apis.video_paused = [&page](const dom::Element& element) {
    return !page.IsVideoPlaying(element);
  };
  // MSE: segments arrive one appendBuffer at a time.  Accumulate per object
  // URL and (re)decode the buffered prefix with the same budgeted FFmpeg
  // pipeline as <video src> fetches; the decoded strip replaces the
  // element's frames so the player paints and its readyState advances.
  // A fragmented MP4 needs init+media segments concatenated to demux --
  // the accumulator provides exactly that byte stream.
  apis.mse_append = [&page](const std::string& object_url, std::string_view data) -> bool {
    static thread_local std::map<std::string, std::string> buffers;
    static thread_local std::map<std::string, const dom::Element*> bound;
    // Find the media element currently bound to this object URL.
    const dom::Element* target = nullptr;
    if (const dom::Document* doc = page.document()) {
      std::function<void(const dom::Node&)> walk = [&](const dom::Node& node) {
        if (target != nullptr) {
          return;
        }
        if (node.node_type() == dom::NodeType::kElement) {
          const auto& element = static_cast<const dom::Element&>(node);
          if ((element.tag_name() == "video" || element.tag_name() == "audio") &&
              object_url.rfind("blob:", 0) != 0) {
            // fallthrough (non-blob srcs never reach MSE)
          }
          if ((element.tag_name() == "video") &&
              element.GetAttribute("src") == object_url) {
            target = &element;
            return;
          }
          if ((element.tag_name() == "audio") && element.GetAttribute("src") == object_url) {
            target = &element;
            return;
          }
        }
        for (const dom::Node* child : node.ChildNodes()) {
          walk(*child);
        }
      };
      walk(*doc);
    }
    if (target == nullptr) {
      const auto cached = bound.find(object_url);
      if (cached != bound.end()) {
        target = cached->second;
      }
    }
    if (target == nullptr || !page.ContainsElement(target)) {
      return false;
    }
    bound[object_url] = target;
    std::string& buffer = buffers[object_url];
    buffer.append(data);
    if (buffer.size() > 64u * 1024u * 1024u) {
      buffer.erase(0, buffer.size() - 64u * 1024u * 1024u);
    }
    auto clip = media::DecodeVideo(buffer, 240, 32LL * 1024 * 1024);
    if (!clip || clip.value().frames.empty()) {
      // Init segment alone (or a mid-stream fragment) has no frames yet.
      return true;
    }
    auto frames = std::make_shared<std::vector<image::Image>>();
    frames->reserve(clip.value().frames.size());
    for (media::VideoFrame& frame : clip.value().frames) {
      frames->push_back(std::move(frame.image));
    }
    renderer::Page::VideoStrip strip;
    strip.frames = std::move(frames);
    strip.frame_rate = clip.value().frame_rate;
    strip.loop = false;
    const image::Image first_frame = (*strip.frames)[0];
    page.SetElementVideo(target, first_frame, std::move(strip), false);
    return true;
  };
  apis.canvas_fill_rect = [&page](const dom::Element& element,
                                  double x,
                                  double y,
                                  double width,
                                  double height,
                                  std::array<std::uint8_t, 4> color) {
    page.FillCanvasRect(element, x, y, width, height, color);
  };

  // document.styleSheets (CSSOM subset): the page's author sheets — inline
  // <style> elements (document order) then external <link rel=stylesheet>
  // sheets (also document order).  Inline sheets are re-appliable via
  // insertRule/deleteRule; external sheets are read-only.  The style engine's
  // author_sheets_/external_sheets_ vectors are stable members, so the
  // references captured below observe later re-applications.
  {
    const auto* page_document = page.document();
    const std::size_t author_count = page.styles().author_sheets().size();
    std::vector<std::string> external_hrefs;
    {
      std::function<void(const dom::Node&)> collect = [&](const dom::Node& n) {
        for (dom::Node* c : n.ChildNodes()) {
          if (c->node_type() == dom::NodeType::kElement) {
            auto* el = static_cast<dom::Element*>(c);
            if (el->tag_name() == "link") {
              const auto rel = el->GetAttribute("rel");
              if (rel.has_value() && *rel == "stylesheet") {
                const auto href = el->GetAttribute("href");
                if (href.has_value()) {
                  const base::Result<url::Url> target = base.has_value()
                                                            ? url::Url::Parse(*href, base.value())
                                                            : url::Url::Parse(*href);
                  external_hrefs.push_back(target.has_value() ? target.value().Serialize()
                                                              : std::string(*href));
                }
              }
            }
            collect(*el);
          }
        }
      };
      if (page_document != nullptr) {
        collect(*page_document);
      }
    }
    auto collect_styles = [page_document](std::vector<dom::Element*>& out) {
      std::function<void(const dom::Node&)> walk = [&](const dom::Node& n) {
        for (dom::Node* c : n.ChildNodes()) {
          if (c->node_type() == dom::NodeType::kElement) {
            auto* el = static_cast<dom::Element*>(c);
            if (el->tag_name() == "style") {
              out.push_back(el);
            }
            walk(*el);
          }
        }
      };
      if (page_document != nullptr) {
        walk(*page_document);
      }
    };
    apis.stylesheet_count = [&page, author_count]() {
      return author_count + page.styles().external_sheets().size();
    };
    // Copy the href list into the long-lived callback.  The local vector above
    // belongs to RunPageScripts; capturing it by reference leaves a dangling
    // reference as soon as this setup block exits.
    apis.stylesheet_href = [author_count,
                            external_hrefs = std::move(external_hrefs)](std::size_t index) {
      if (index < author_count) {
        return std::string();
      }
      const std::size_t external = index - author_count;
      return external < external_hrefs.size() ? external_hrefs[external] : std::string();
    };
    apis.stylesheet_text = [&page, author_count](std::size_t index) {
      if (index < author_count) {
        const auto& author = page.styles().author_sheets();
        return index < author.size() ? css::SerializeStyleSheet(author[index]) : std::string();
      }
      const auto& external = page.styles().external_sheets();
      const std::size_t ext = index - author_count;
      return ext < external.size() ? css::SerializeStyleSheet(external[ext]) : std::string();
    };
    apis.stylesheet_replace = [&page, author_count, collect_styles](
                                  std::size_t index,
                                  const std::string& text) -> std::optional<std::string> {
      if (index >= author_count) {
        return std::string("external stylesheets are read-only");
      }
      std::vector<dom::Element*> styles;
      collect_styles(styles);
      if (index >= styles.size()) {
        return std::string("stylesheet index out of range");
      }
      // Keep the actual <style> element's text in sync so the change persists
      // across later ApplyStyles passes (the engine cache compares text).
      dom::Element* style = styles[index];
      while (style->first_child() != nullptr) {
        (void)style->RemoveChild(style->first_child());
      }
      style->AppendChild(std::make_unique<dom::Text>(text));
      page.SetAuthorSheetText(index, text);
      return std::nullopt;
    };
  }

  auto binder = std::make_shared<javascript::DomBinder>(*document, apis);

  binder->SetConsoleSink(std::move(sink));

  // Runs one classic script body (inline text or fetched external file);
  // failures are logged and do not stop the remaining scripts.  |script|
  // identifies the executing element for document.currentScript (WHATWG HTML
  // §4.12.1): set while the body runs and cleared right after, so the getter
  // is only non-null during the script's synchronous execution.  Classic
  // bodies evaluate under the document URL: dynamic import() inside them
  // resolves relative specifiers against the page, like a browser.
  auto report_error = [&](const std::string& message) {
    NEKO_LOG_WARNING("page script error: " + message);
    if (error_sink) {
      error_sink("error", message);
    }
  };

  // Import maps (HTML §4.12.11): the first <script type="importmap"> in
  // document order applies; later ones are ignored with a warning (the spec
  // treats more than one as an error).  Malformed maps are reported and
  // skipped — bare specifiers then fail at import time, which is easier to
  // diagnose than silently remapping.  The map is captured by value; values
  // resolve against the document URL inside ResolveImportMap.
  bool import_map_installed = false;
  for (dom::Element* script : scripts) {
    if (!IsImportMapScript(*script)) {
      continue;
    }
    if (import_map_installed) {
      NEKO_LOG_WARNING("page_scripts: ignoring second <script type=\"importmap\">");
      continue;
    }
    const base::Result<javascript::ImportMap> parsed =
        javascript::ParseImportMap(script->TextContent());
    if (!parsed.has_value()) {
      report_error("import map: " + parsed.error().message());
      continue;
    }
    import_map_installed = true;
    const javascript::ImportMap map = parsed.value();
    const std::string document_base = base_url;
    binder->SetModuleSpecifierResolver(
        [map, document_base](const std::string& importer,
                             const std::string& specifier) -> std::optional<std::string> {
          return javascript::ResolveImportMap(map, importer, document_base, specifier);
        });
  }
  // Import map declarations are configuration, not executable code: drop
  // them before the execution passes.
  scripts.erase(std::remove_if(scripts.begin(),
                               scripts.end(),
                               [](dom::Element* script) { return IsImportMapScript(*script); }),
                scripts.end());
  auto run_source = [&](dom::Element* script, std::string_view source, std::string_view filename) {
    binder->SetCurrentScript(script);
    const auto exec_start = std::chrono::steady_clock::now();
    const auto result = binder->Evaluate(source, filename);
    ++acc.evaluations;
    acc.exec_ns += elapsed_ns(exec_start);
    binder->SetCurrentScript(nullptr);
    if (!result.has_value()) {
      const std::string message = result.error().message();
      report_error("Uncaught [" + std::string(filename) + "] " + message);

      const std::string marker = "(" + std::string(filename) + ":";
      const std::size_t marker_start = message.rfind(marker);
      if (marker_start != std::string::npos) {
        const std::size_t line_start = marker_start + marker.size();
        const std::size_t line_end = message.find(':', line_start);
        if (line_end != std::string::npos) {
          try {
            const std::size_t line_number =
                std::stoul(message.substr(line_start, line_end - line_start));
            std::size_t current_line = 1;
            std::size_t source_start = 0;
            while (current_line < line_number && source_start < source.size()) {
              const std::size_t newline = source.find('\n', source_start);
              if (newline == std::string_view::npos)
                break;
              source_start = newline + 1;
              ++current_line;
            }
            if (current_line == line_number) {
              const std::size_t source_end = source.find('\n', source_start);
              const std::string source_line(source.substr(source_start,
                                                          source_end == std::string_view::npos
                                                              ? source.size() - source_start
                                                              : source_end - source_start));
              NEKO_LOG_WARNING("page script source [" + std::string(filename) + ":" +
                               std::to_string(line_number) + "]: " + source_line);
            }
          } catch (const std::exception&) {
          }
        }
      }
    }
  };

  // ---- Parallel prefetch of external script bodies ----------------------
  // A browser's preload scanner fetches every script resource while the
  // parser is still running, and only *execution* stays in document order.
  // Fetching each body at execution time instead serialised the whole page's
  // scripts: on bilibili.com that was seven full round trips back to back
  // (~4 s of the load), the second-largest cost after connection setup
  // (ADR 0022).  URL resolution and inline bodies are read here, on the
  // calling thread, because the DOM is worker-confined (ADR 0020); only the
  // network work goes to |pool|.
  std::unordered_map<std::string, std::shared_future<base::Result<network::HttpResponse>>>
      prefetched;
  {
    std::vector<std::string> urls; // unique, in document order
    for (dom::Element* script : scripts) {
      if (IsModuleScript(*script) || !script->HasAttribute("src")) {
        continue; // module bodies load through the ES module loader
      }
      const std::optional<std::string_view> src = script->GetAttribute("src");
      if (!src.has_value()) {
        continue;
      }
      const base::Result<url::Url> target =
          base.has_value() ? url::Url::Parse(*src, base.value()) : url::Url::Parse(*src);
      if (!target.has_value()) {
        continue; // reported with the same message at execution time
      }
      const std::string absolute = target.value().Serialize();
      if (prefetched.count(absolute) != 0) {
        continue; // two tags naming one resource fetch it once
      }
      prefetched.emplace(absolute, std::shared_future<base::Result<network::HttpResponse>>());
      urls.push_back(absolute);
    }
    for (const std::string& absolute : urls) {
      // The parser resolves relative specifiers against the same base at
      // execution time, so the absolute URL is a stable key.
      prefetched[absolute] =
          pool.Submit([&fetch, absolute, page_site]() -> base::Result<network::HttpResponse> {
                const base::Result<url::Url> target = url::Url::Parse(absolute);
                if (!target.has_value()) {
                  return base::Err(target.error());
                }
                RequestContext internal_context;
                internal_context.initiator_site = page_site;
                return fetch(target.value(), internal_context);
              })
              .share();
    }
  }

  // Returns the executable source of one <script>, or nullopt when the
  // element must be skipped (empty, or its external fetch failed).
  auto script_source = [&](dom::Element* script) -> std::optional<std::string> {
    if (script->HasAttribute("src")) {
      const std::optional<std::string_view> src = script->GetAttribute("src");
      base::Result<url::Url> target =
          base.has_value() ? url::Url::Parse(*src, base.value()) : url::Url::Parse(*src);
      if (!target.has_value()) {
        const std::string message = "script: cannot resolve src \"" + std::string(*src) + "\"";
        NEKO_LOG_WARNING(message);
        if (error_sink) {
          error_sink("error", message);
        }
        return std::nullopt;
      }
      const std::string absolute = target.value().Serialize();
      const auto prefetched_entry = prefetched.find(absolute);
      const bool prefetched_ready =
          prefetched_entry != prefetched.end() && prefetched_entry->second.valid();
      const auto fetch_start = std::chrono::steady_clock::now();
      const base::Result<network::HttpResponse> response =
          prefetched_ready ? prefetched_entry->second.get()
                           : fetch(target.value(), /*extra_headers=*/{});
      ++acc.fetches;
      acc.fetch_ns += elapsed_ns(fetch_start);
      if (!response) {
        const std::string message =
            "script: fetch failed for " + absolute + ": " + response.error().message();
        NEKO_LOG_WARNING(message);
        if (error_sink) {
          error_sink("error", message);
        }
        return std::nullopt;
      }
      return DecodeExternalScript(*script, response.value().body, document_charset);
    }
    const std::string source = script->TextContent();
    return source.empty() ? std::nullopt : std::optional<std::string>(source);
  };

  auto script_filename = [&](dom::Element* script) {
    if (!script->HasAttribute("src")) {
      return base_url;
    }
    const std::optional<std::string_view> src = script->GetAttribute("src");
    if (!src.has_value()) {
      return base_url;
    }
    const base::Result<url::Url> target =
        base.has_value() ? url::Url::Parse(*src, base.value()) : url::Url::Parse(*src);
    return target.has_value() ? target.value().Serialize() : base_url;
  };

  // Module scripts (<script type="module">).  The module is evaluated under
  // its absolute URL so relative import specifiers resolve correctly:
  // inline modules use the document URL, external modules their own src.
  // document.currentScript stays null during module evaluation (spec).
  // Entry-module dedup: two elements with the same src evaluate once (the
  // module map caches it; a second JS_Eval under the same name would be a
  // recompile, not the spec's single evaluation).
  std::set<std::string> loaded_module_urls;
  auto run_module_source = [&](std::string_view source, const std::string& url) {
    const auto module_start = std::chrono::steady_clock::now();
    const auto result = binder->EvaluateModule(source, url);
    ++acc.modules;
    acc.modules_ns += elapsed_ns(module_start);
    if (!result.has_value()) {
      report_error("Uncaught [" + url + "] " + result.error().message());
    }
  };
  auto run_module_script = [&](dom::Element* script) {
    if (script->HasAttribute("src")) {
      const std::optional<std::string_view> src = script->GetAttribute("src");
      const base::Result<url::Url> target =
          base.has_value() ? url::Url::Parse(*src, base.value()) : url::Url::Parse(*src);
      if (!target.has_value()) {
        report_error("module script: cannot resolve src \"" + std::string(*src) + "\"");
        return;
      }
      const std::string module_url = target.value().Serialize();
      if (!loaded_module_urls.insert(module_url).second) {
        return; // same-URL entry already evaluated
      }
      // The entry fetch is part of the module segment, and is one of the
      // synchronous fetches; |fetches| counts classic script bodies only.
      ++acc.sync_fetch_calls;
      const auto module_fetch_start = std::chrono::steady_clock::now();
      RequestContext internal_context;
      internal_context.initiator_site = page_site;
      const auto response = fetch(target.value(), internal_context);
      const long long entry_fetch_ns = elapsed_ns(module_fetch_start);
      acc.modules_ns += entry_fetch_ns;
      acc.sync_fetch_ns += entry_fetch_ns;
      if (!response.has_value()) {
        report_error("module script: fetch failed for " + module_url + ": " +
                     response.error().message());
        return;
      }
      run_module_source(response.value().body, module_url);
      return;
    }
    const std::string source = script->TextContent();
    if (!source.empty()) {
      run_module_source(source, base_url);
    }
  };

  // Pass 1: classic scripts (no async, no defer) in document order.  Module
  // scripts never run here — they are deferred by default (see passes 2/3).
  for (dom::Element* script : scripts) {
    if (script->HasAttribute("async") || script->HasAttribute("defer") || IsModuleScript(*script)) {
      continue;
    }
    const std::optional<std::string> source = script_source(script);
    if (source.has_value()) {
      run_source(script, source.value(), script_filename(script));
    }
  }
  // Pass 2: defer scripts and non-async module scripts in document order
  // (they run after parsing, which has already completed — same observable
  // phase as classic here, but after every classic script regardless of
  // source position).
  for (dom::Element* script : scripts) {
    const bool deferred_classic =
        script->HasAttribute("defer") && !script->HasAttribute("async") && !IsModuleScript(*script);
    const bool module_deferred = IsModuleScript(*script) && !script->HasAttribute("async");
    if (!deferred_classic && !module_deferred) {
      continue;
    }
    if (IsModuleScript(*script)) {
      run_module_script(script);
    } else {
      const std::optional<std::string> source = script_source(script);
      if (source.has_value()) {
        run_source(script, source.value(), script_filename(script));
      }
    }
  }
  // Pass 3: async scripts (classic and module) in document order
  // (approximation of the spec's run-when-ready model).
  for (dom::Element* script : scripts) {
    if (!script->HasAttribute("async")) {
      continue;
    }
    if (IsModuleScript(*script)) {
      run_module_script(script);
    } else {
      const std::optional<std::string> source = script_source(script);
      if (source.has_value()) {
        run_source(script, source.value(), script_filename(script));
      }
    }
  }

  // Fire the document lifecycle events now that every script has run:
  // parsing is complete, so DOMContentLoaded then load fire on the document
  // (window-level listeners were registered on the document, so they run
  // too).  Approximation: real browsers fire load only after all subresources
  // finish, which this synchronous model has no signal for.
  {
    // Page handlers run here too, and a framework's hydration is typically
    // attached to one of these two events -- it is script work, not layout.
    const auto events_start = std::chrono::steady_clock::now();
    binder->DispatchDocumentEvent("DOMContentLoaded");
    // Counted per dispatch (two per load), because that is what the number means:
    // a page with no listeners still dispatches both.
    ++acc.event_dispatches;
    binder->DispatchDocumentEvent("load");
    ++acc.event_dispatches;
    acc.events_ns += elapsed_ns(events_start);
  }

  // Scripts may have mutated the DOM; re-run the cascade so layout reflects
  // the new state.  On a large document this is not cheap, and it is part of the
  // script phase's wall time.
  {
    const auto restyle_start = std::chrono::steady_clock::now();
    page.ReapplyStyles();
    ++acc.restyles;
    acc.restyle_ns += elapsed_ns(restyle_start);
  }
  if (timings != nullptr) {
    timings->fetch_ms = ScriptAccumulator::ToMs(acc.fetch_ns);
    timings->exec_ms = ScriptAccumulator::ToMs(acc.exec_ns);
    timings->modules_ms = ScriptAccumulator::ToMs(acc.modules_ns);
    timings->modules_wait_ms = ScriptAccumulator::ToMs(acc.sync_fetch_ns);
    // The rest of the module segment is compile + run; clamped because the
    // fetch timer starts inside the segment it is subtracted from.
    timings->modules_eval_ms =
        std::max<long long>(0, timings->modules_ms - timings->modules_wait_ms);
    timings->events_ms = ScriptAccumulator::ToMs(acc.events_ns);
    timings->restyle_ms = ScriptAccumulator::ToMs(acc.restyle_ns);
    timings->fetches = acc.fetches;
    timings->evaluations = acc.evaluations;
    timings->modules = acc.modules;
    timings->sync_fetch_calls = acc.sync_fetch_calls;
    timings->event_dispatches = acc.event_dispatches;
    timings->restyles = acc.restyles;
  }
  return binder;
}

void AddPumpTurn(PumpStats& stats,
                 long long turn_ms,
                 const javascript::DomBinder::TurnBreakdown& turn)
{
  stats.turns.Record(turn_ms);
  PumpBreakdown& into = stats.breakdown;
  into.timers_ms += turn.timers_ms;
  into.timers += turn.timers;
  into.jobs_ms += turn.jobs_ms;
  into.job_rounds += turn.job_rounds;
  into.xhr_ms += turn.xhr_ms;
  into.xhr += turn.xhr;
  into.raf_ms += turn.raf_ms;
  into.raf += turn.raf;
  into.ports_ms += turn.ports_ms;
  into.ports += turn.ports;
  into.websockets_ms += turn.websockets_ms;
  into.websockets += turn.websockets;
}

void ApplyScriptTimings(const ScriptTimings& timings, LoadPhases& phases)
{
  phases.scripts_fetch = timings.fetch_ms;
  phases.scripts_exec = timings.exec_ms;
  phases.scripts_modules = timings.modules_ms;
  phases.scripts_modules_wait = timings.modules_wait_ms;
  phases.scripts_modules_eval = timings.modules_eval_ms;
  phases.sync_fetch_calls = timings.sync_fetch_calls;
  phases.scripts_events = timings.events_ms;
  phases.scripts_restyle = timings.restyle_ms;
}

int PumpScriptTimersUntilQuiet(javascript::DomBinder& binder,
                               int max_iterations,
                               PumpStats* pump_stats,
                               std::chrono::milliseconds total_budget,
                               std::chrono::milliseconds settle_min,
                               int settle_idle_turns)
{
  constexpr auto kQuietBudget = std::chrono::milliseconds(kPumpQuietBudgetMs);
  const auto kSettleMin = settle_min;
  const auto pump_start = std::chrono::steady_clock::now();
  // Mutation version last observed, and how many work-producing turns have run
  // since the DOM last changed (see kPumpSettleIdleTurns).
  std::uint64_t last_mutation = binder.DomMutationVersion();
  int idle_turns = 0;
  int iterations = 0;
  for (; iterations < max_iterations; ++iterations) {
    // A page can keep rescheduling work forever; the iteration cap alone does
    // not bound wall-clock time because every turn may sleep up to the quiet
    // budget.  Stop once the settle pass has used its total budget.
    if (std::chrono::steady_clock::now() - pump_start >= total_budget) {
      break;
    }
    // Time one turn: this is where due timers run and queued XHR completions
    // are delivered, i.e. where a page's script work actually executes.
    // The binder fills a TurnBreakdown for this one turn; the browser-side
    // PumpBreakdown mirrors it so reporting stays in this layer.
    javascript::DomBinder::TurnBreakdown turn;
    const auto turn_start = std::chrono::steady_clock::now();
    const int ran = binder.RunPendingTimers(pump_stats != nullptr ? &turn : nullptr);
    if (pump_stats != nullptr) {
      AddPumpTurn(*pump_stats,
                  std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - turn_start)
                      .count(),
                  turn);
    }
    if (ran > 0) {
      // Early settle: a page that keeps running callbacks without changing the
      // DOM is polling, not loading.  Measure progress by the mutation counter
      // (non-consuming, so the caller still sees the dirty flags).  The minimum
      // duration keeps a timer chain that only starts producing content after a
      // few hundred milliseconds safe.
      const std::uint64_t mutation = binder.DomMutationVersion();
      if (mutation != last_mutation) {
        last_mutation = mutation;
        idle_turns = 0;
      } else if (turn.raf == 0) {
        ++idle_turns;
      } else {
        idle_turns = 0; // a frame ran: assume it may be changing pixels
      }
      // A pending timer within the quiet budget is still loading (e.g. a
      // bootstrap fallback at +2500 ms): do not settle past it just because
      // polling callbacks are not touching the DOM.
      const auto pending_next = binder.NextOneShotTimerDeadline();
      const bool awaiting_timer =
          pending_next.has_value() && *pending_next - std::chrono::steady_clock::now() <= kQuietBudget;
      if (!awaiting_timer && idle_turns >= settle_idle_turns &&
          std::chrono::steady_clock::now() - pump_start >= kSettleMin) {
        break;
      }
      continue; // ran something; go round again
    }
    // Nothing was due.  Stop unless a timer is scheduled close enough to now
    // to be worth waiting for.
    const std::optional<std::chrono::steady_clock::time_point> next = binder.NextTimerDeadline();
    if (!next.has_value()) {
      break; // nothing scheduled: the loop is quiet
    }
    const auto now = std::chrono::steady_clock::now();
    if (*next <= now) {
      continue; // due this instant; the next turn will run it
    }
    if (*next - now > kQuietBudget) {
      break; // too far out to wait: the page is treated as settled
    }
    std::this_thread::sleep_until(std::min(*next, now + kQuietBudget));
  }
  return iterations;
}

} // namespace neko::browser
