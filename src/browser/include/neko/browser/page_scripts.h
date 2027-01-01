#pragma once

#include "neko/base/thread_pool.h"
#include "neko/browser/form_submission.h"
#include "neko/browser/perf_report.h"
#include "neko/browser/request_context.h"
#include "neko/javascript/dom_binding.h"
#include "neko/javascript/script_engine.h"
#include "neko/network/http.h"
#include "neko/renderer/page.h"
#include "neko/storage/cookie_store.h"
#include "neko/storage/indexed_db.h"
#include "neko/storage/local_storage.h"
#include "neko/storage/session_storage.h"
#include "neko/url/url.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace neko::browser {

// In-process script transport. Author and credential policy have already
// been checked for this URL. Never forward these headers across redirects.
base::Result<network::HttpResponse>
FetchScriptHop(const url::Url& url, const RequestContext& context, std::string_view cookie_header);

// Fetches an external script by URL.  Production uses the network stack with
// the page's cookies; tests inject a fake.  Also called by pool prefetch tasks.
using ScriptFetcher = std::function<base::Result<network::HttpResponse>(
    const url::Url& url, const RequestContext& context)>;

// Optional GUI scheduling for classic script downloads. When enabled, this
// worker-owned state must have a stable address for the binder's lifetime.
// A pool job calls notify() after publishing a response. It must only enqueue
// work on the document owner. There, call resume() under the Page lock until
// it returns true, then discard it. Release it before replacing the document.
// A synchronous caller leaves this out. Timing collection is synchronous.
struct ScriptContinuation
{
  std::function<void()> notify;
  std::function<bool()> resume;
  // Insertion-ordered, worker-only. Elements stay alive in the binder's
  // document or retained node list. The pool never receives their pointers.
  std::deque<std::function<bool(javascript::DomBinder&)>> dynamic;
};

// Optional browser services exposed to the page's scripts (Phase 8 M3):
// per-origin localStorage, window.indexedDB and the JS fetch() API.
struct PageScriptServices
{
  // When non-null, window.localStorage is installed, scoped to |origin|.
  storage::LocalStorage* local_storage = nullptr;
  // Tab-scoped session storage (window.sessionStorage).  Null keeps the
  // binder's document-lifetime fallback (headless one-shot loads).
  storage::SessionStorage* session_storage = nullptr;
  // When non-null, window.indexedDB is installed, scoped to |origin|.
  storage::IndexedDbStore* indexed_db = nullptr;
  storage::CookieStore* cookies = nullptr;
  std::string origin;

  // Script-visible session history (window.history), backed by the controller's
  // tab.  |script_history|/|script_history_index| point
  // into the live tab state (worker thread) when non-null.  The controller
  // initializes them to the loaded URL before running scripts.
  std::vector<std::string>* script_history = nullptr;
  std::size_t* script_history_index = nullptr;
  // Optional JSON seed and mirror for embedders. The browser keeps the
  // structured state in the binder and leaves this null.
  std::string* script_history_state = nullptr;

  // Scroll bridging.  |scroll_offset_y| points to the tab's current vertical
  // scroll offset (the GUI reports it; window.scrollY reads it live);
  // |set_scroll_request| records a script-requested scroll (the controller
  // bumps a latch the GUI consumes to move its scroll bar).
  float* scroll_offset_y = nullptr;
  std::function<void(int, float)> set_scroll_request;

  // Focus control (WHATWG HTML §6.6): Element.focus()/blur(),
  // document.activeElement and document.hasFocus() are served by the browser's
  // focus controller, which owns the focused element.  See the matching
  // PageApis callbacks for the exact contract (focus_element only updates the
  // state and returns whether the element is now focused; the binder runs the
  // UI Events sequence itself).  All of them are optional: a binder without
  // them has no browsing context to focus in.
  std::function<bool(dom::Element&)> focus_element;
  std::function<bool(dom::Element&)> blur_element;
  std::function<dom::Element*()> active_element;
  std::function<bool()> has_focus;
};

// Where the script phase spent its time.  The two costs are very different --
// blocked on the network versus running script -- and after the parallel
// prefetch landed they interleave (script 1 runs while scripts 2..N download),
// so a single "scripts" number cannot say which one to work on.  Module scripts
// fetch their imports through the runtime, so their I/O is counted in neither.
// Where the script phase spent its time.  The costs are very different -- blocked
// on the network versus running script -- and after the parallel prefetch landed
// they interleave (script 1 runs while scripts 2..N download), so a single
// "scripts" number cannot say which one to work on.
//
// Segment calibration (what each number does and does not cover):
//   * fetch_ms/fetches: classic external bodies only.  A prefetch hit counts the
//     wait it actually was, which is the point of the segment.
//   * modules_wait_ms is the part of the module segment the JS thread spent blocked
//     in apis.request: the module loader's imports *and* any page fetch()/XHR call made
//     from that code.  Both block the JS thread on the network, which is the cost;
//     naming it after module sources only would have been wrong, and measurement
//     showed why (a modern bundle has one computed import("...") and no static
//     ones, so a speculative scan finds nothing to prefetch -- see
//     docs/development/perf-baselines.md).
//   * modules_eval_ms is the rest: compiling and running.
//   * modules_ms is the whole module segment (wait + eval).
//   * sync_fetch_calls counts every apis.request call in the script phase, i.e. the
//     requests that were serialized with JS execution.
struct ScriptTimings
{
  long long fetch_ms = 0;
  long long exec_ms = 0;
  long long modules_ms = 0;
  long long modules_wait_ms = 0; // ...of which: blocked in apis.request (imports + page fetch)
  long long modules_eval_ms = 0; // ...of which: compile + run
  long long events_ms = 0;
  long long restyle_ms = 0;
  // Counts: deterministic, unlike the times, so a test can assert that each
  // segment was actually measured (and a future CI gate can count, not time).
  std::size_t fetches = 0;
  std::size_t evaluations = 0;
  std::size_t modules = 0;
  // Every apis.request call during the script phase (module imports and the page's
  // own fetch()/XHR): the requests that were serialized with JS execution.
  std::size_t sync_fetch_calls = 0;
  std::size_t event_dispatches = 0;
  std::size_t restyles = 0;
};

// Folds one measured pump turn (duration plus what it ran) into |stats|.  Shared
// by the CLI pump loop and the GUI's PumpScriptTimers, which calls
// RunPendingTimers directly -- the two paths must not drift apart in how a turn
// is recorded.
void AddPumpTurn(PumpStats& stats,
                 long long turn_ms,
                 const javascript::DomBinder::TurnBreakdown& turn);

// Folds a measurement into a load report field by field.  A free function so a
// test can pin the mapping: inlined in main.cpp a swapped pair would go unnoticed
// by every test.
void ApplyScriptTimings(const ScriptTimings& timings, LoadPhases& phases);

// A navigation requested by a page script through window.location (href
// assignment, assign(), replace(), or reload()).  After RunPageScripts
// returns, the caller should act on this instead of publishing the current
// document (a redirect page navigates away).
struct ScriptRequestedNavigation
{
  // Absolute URL to navigate to (empty when none was requested).
  std::string url;
  // When true, reload the current page instead of navigating to |url|.
  bool is_reload = false;
};

// A form submission requested by page script through HTMLFormElement.submit()
// or requestSubmit().  Like ScriptRequestedNavigation, the request is recorded
// for the browser layer to act on after the synchronous script run: form
// submission must never re-enter navigation from inside JavaScript (the page
// may be replaced).  The pointed-to elements belong to the page's document;
// the browser re-checks that they are still connected before submitting.
struct ScriptRequestedFormSubmission
{
  dom::Element* form = nullptr;
  dom::Element* submitter = nullptr;
  // True for requestSubmit(): fire the cancelable submit event and run
  // interactive constraint validation.  False for submit(): no event, no
  // validation, no submitter (WHATWG HTML §4.10.22.3).
  bool request_submit = false;
  // WHATWG HTML §4.10: for submit() the entry list is constructed at the
  // moment of the call — only the navigation is queued afterwards.  The
  // snapshot below is taken by the form_submit callback (which holds the DOM
  // lock), so a timer that clears a field after submit() still submits the
  // call-time values.  Empty for requestSubmit(), whose entry list is
  // constructed at drain time (after validation and the submit event).
  std::optional<PreparedFormSubmission> prepared_snapshot;
  // The form document's identity at snapshot time (Page::DocumentVersion()).
  // A drain observed from a different document — the page navigated between
  // the call and the drain — drops the queued submission instead of running
  // it against stale controls ("not fully active" per HTML §4.10.22.3).
  std::uint64_t document_version = 0;
};

// Executes the page's <script> elements (inline text or external src=) through
// a fresh JavaScript runtime with DOM bindings, then re-applies the style
// cascade so DOM mutations made by the scripts are reflected.
//
// Script loading follows the classic model (WHATWG HTML §4.12.1):
//   * classic scripts (no async/defer) are fetched and executed in document
//     order, blocking — later scripts wait;
//   * defer scripts are executed after all classic scripts, in document order
//     (parsing is already complete when this runs, which matches the spec's
//     "run after parsing" phase);
//   * async scripts are fetched and executed after the classic+defer phases,
//     in document order — a documented approximation: in a synchronous engine
//     they never preempt the pipeline, so they cannot run before a later
//     classic script that is ready earlier.
// module scripts (`<script type="module">`) run in the defer phase (or the
// async phase with the async attribute), evaluated as ES modules under their
// absolute URL: inline modules use the document URL, external modules their
// resolved src.  Static imports resolve through the runtime's module loader
// (same network path, with cookies).  Dynamic import() works in both classic
// and module scripts — classic bodies evaluate under the document URL so
// relative specifiers resolve against the page; the returned promise settles
// on the next microtask pump.  Bare import specifiers and import maps are
// not supported yet (documented limitations).
//
// Dynamically inserted scripts (WHATWG HTML §4.12.1 "prepare the script
// element") are prepared by the DOM binder (see PageApis::
// execute_script_element) and executed by this file's callback:
//   * a <script> that becomes connected through a DOM API (appendChild,
//     insertBefore, replaceChild, insertAdjacentElement, append/prepend, or a
//     detached subtree that is appended) runs exactly once; re-insertion and
//     moves do not run it again.  A script inside a detached tree does not run
//     until that tree is connected;
//   * inline bodies execute in the global scope, external bodies are fetched
//     through the same script transport as parse-time external scripts
//     (cookies/redirects/no-cors request context); HTTP status >= 400 is a
//     fetch failure;
//   * document.currentScript is set for the body's duration and the previous
//     value is restored (dynamic scripts may run re-entrantly inside another
//     script); it is null while a dynamically inserted module evaluates;
//   * load fires on success and error on fetch/eval failure (non-bubbling).
//     External script completions run on a later turn, so listeners installed
//     just after insertion observe them. Inline completions remain synchronous;
//   * with GUI scheduling, external classic scripts download concurrently
//     and execute on the worker in insertion order. Synchronous callers and
//     inline scripts still run during insertion. The async attribute does
//     not reorder dynamic scripts yet.
//   * scripts created by innerHTML/insertAdjacentHTML fragment parsing are
//     flagged "already started" and never execute, even if moved into the
//     document later.  Parser-created scripts are executed only by the load
//     passes above, never by the insertion hook;
//   * dynamically inserted module scripts are evaluated as modules under
//     their absolute URL (inline modules use the document URL); an import map
//     inserted after load is ignored (DEFERRED: dynamic import maps).
//
// A failing script (parse/runtime/fetch) logs an error through |sink| (when
// provided) and does not stop the remaining scripts.
//
// When a script requests a navigation (window.location), it is recorded in
// |out_navigation| (last request wins); the runtime keeps the shared handle
// alive, so the storage must be shared ownership (a stack local would dangle
// once the caller returns while the page keeps running).  A scripted form submission
// (form.submit()/requestSubmit()) is recorded in |out_form_submission| instead;
// the caller runs the submission algorithm after this function returns.  Both
// are recorded rather than acted on so RunPageScripts never recurses into the
// network stack mid-script.
//
// Returns the live runtime handle so the caller can keep it for the page's
// lifetime and pump timers / dispatch events (see javascript::DomBinder), or
// nullptr when the page has no scripts (or the runtime failed to start).
std::shared_ptr<javascript::DomBinder>
RunPageScripts(renderer::Page& page,
               const std::string& base_url,
               ScriptFetcher fetch,
               javascript::ScriptEngine::ConsoleSink sink,
               base::ThreadPool& pool,
               const PageScriptServices& services = {},
               std::shared_ptr<ScriptRequestedNavigation> out_navigation = nullptr,
               ScriptTimings* timings = nullptr,
               ScriptRequestedFormSubmission* out_form_submission = nullptr,
               ScriptContinuation* continuation = nullptr);

// Drives |binder|'s event loop until it goes quiet, so deferred work actually
// runs before the page is observed.  Returns the number of pump iterations.
//
// In the GUI the loop is pumped by a periodic timer, so a freshly loaded page
// gets its callbacks as soon as the event loop turns.  Headless callers
// (--screenshot / --dump-dom) have no event loop of their own and used to
// capture the page in its "synchronous script only" state: no setTimeout,
// setInterval or requestAnimationFrame callback had run, and that is where
// most of a real page's content lives (framework hydration, lazy chunks,
// deferred rendering).
//
// Waiting is bounded twice over so a page cannot stall a capture: by
// |max_iterations| pump turns, and by a quiet budget -- a timer scheduled
// further out than kPumpQuietBudget is treated as "settled" rather than waited
// for.  Runaway timer chains therefore terminate on the iteration cap.
//
// |pump_stats|, when given, accumulates how long each pump turn took *and what
// that turn ran* (due timers, promise continuations, XHR deliveries, rAF,
// MessagePort and WebSocket events).  The turn is the unit a user perceives as a
// long task, and the breakdown is what makes a long turn actionable.  Waiting
// time between turns is deliberately excluded: it is idle, not work.
inline constexpr int kDefaultPumpIterations = 1000;
// How far ahead a lone pending timer is worth waiting for.  Real pages arm
// fallback timers seconds out (bilibili's player bootstrap: insertScript
// after 2500 ms unless Player_Initialized fires first); a 250 ms budget
// abandoned them, so the player script was never even fetched.  The total
// budget below still bounds the whole settle pass.
inline constexpr int kPumpQuietBudgetMs = 3000;
// Wall-clock cap for one settle pass.  A page that keeps scheduling timers
// (carousels, polling, a setInterval(0) animation loop -- baidu.com does this)
// would otherwise run every iteration and block the caller for minutes: the
// iteration cap bounds the work per turn, not the waiting between turns.
inline constexpr int kPumpTotalBudgetMs = 10000;
// Early-settle rule: once the pass has run for at least this long, a run of
// kSettleIdleTurns turns that executed callbacks *without* changing the DOM is
// treated as polling and ends the pass.  Without it a page with a
// setInterval(0) ticker (baidu.com runs one) always burns the whole 2 s budget:
// every turn "runs something", so the existing loop never sees a quiet turn,
// and the DOM has been final for a second.  rAF turns reset the counter because
// an animation may well be producing pixels without touching the DOM.
inline constexpr int kPumpSettleMinMs = 400;
inline constexpr int kPumpSettleIdleTurns = 3;
// Wall-clock budget for one interactive pump turn's requestAnimationFrame
// callbacks (0 = unlimited).  The GUI pump runs one turn per 50 ms tick, and on
// an animation-heavy page that turn ran the whole rAF queue: bilibili.com
// measured 75 callbacks / 1873 ms in a single turn, during which every queued
// scroll or click waited (scroll p50 94 ms, max 2180 ms).  Eight milliseconds is
// about what a frame of a 60 Hz budget leaves for script; the remaining
// callbacks run on the following turns, in order.  The one-shot settle pass
// (PumpScriptTimersUntilQuiet) keeps its unlimited budget: it is not
// interactive.
inline constexpr int kInteractiveTurnBudgetMs = 8;

// |settle_min| / |settle_idle_turns| control the early-settle rule described
// above; the defaults are the production values, and tests pass smaller ones so
// the iteration count they assert is deterministic.
int PumpScriptTimersUntilQuiet(
    javascript::DomBinder& binder,
    int max_iterations = kDefaultPumpIterations,
    PumpStats* pump_stats = nullptr,
    std::chrono::milliseconds total_budget = std::chrono::milliseconds(kPumpTotalBudgetMs),
    std::chrono::milliseconds settle_min = std::chrono::milliseconds(kPumpSettleMinMs),
    int settle_idle_turns = kPumpSettleIdleTurns);

} // namespace neko::browser
