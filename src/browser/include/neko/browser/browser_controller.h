#pragma once

#include "neko/base/status.h"
#include "neko/browser/download_manager.h"
#include "neko/browser/form_submission.h"
#include "neko/browser/network_session.h"
#include "neko/browser/page_scripts.h"
#include "neko/browser/perf_report.h"
#include "neko/browser/renderer_session.h"
#include "neko/browser/request_context.h"
#include "neko/image/image.h"
#include "neko/javascript/dom_binding.h"
#include "neko/media/audio.h"
#include "neko/media/media_source.h"
#include "neko/pdf/pdf.h"
#include "neko/renderer/page.h"
#include "neko/storage/bookmark_store.h"
#include "neko/storage/cookie_store.h"
#include "neko/storage/history_store.h"
#include "neko/storage/indexed_db.h"
#include "neko/storage/local_storage.h"
#include "neko/storage/password_store.h"
#include "neko/storage/preferences.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neko::base {
class ThreadPool;
}

namespace neko::browser {

// What kind of content a tab is currently showing.
enum class ContentType
{
  kHtml,  // rendered through the engine pipeline
  kImage, // decoded image (PNG/JPEG)
  kPdf,   // extracted PDF text
  kAudio, // decoded WAV (metadata/samples; no playback yet)
  kText,  // plain text
  kOther, // opaque binary
  kError, // navigation/fetch error
};

std::string_view ToString(ContentType type);

// A saved login as shown in the settings panel: displayable fields only, the
// password never leaves the store.
struct SavedLogin
{
  std::string origin;
  std::string username;
};

// One tab: its navigation history and the current page state.
//
// Threading: every member except |id| is written ONLY on the worker thread
// and read by the GUI exclusively through the TabSnapshot copies produced by
// BrowserController::Snapshot*.  Navigation publishes a freshly built
// |page| (and payloads) under the controller mutex; the GUI keeps the shared
// handles alive, so closing or navigating a tab never invalidates what the
// GUI is currently rendering.
struct Tab
{
  int id = 0;
  std::string url;
  std::string title;
  bool loading = false;
  // Shown in the address bar while the committed document keeps its own URL.
  std::string pending_url;
  std::uint64_t navigation_generation = 0; // worker only, invalidates late responses

  ContentType content_type = ContentType::kHtml;
  // kHtml. A handle pins the Page, not its live DOM. The worker can already
  // be running scripts while the GUI displays the immutable first frame.
  std::shared_ptr<renderer::Page> page;
  std::shared_ptr<image::Image> image;     // kImage (the displayed frame)
  std::shared_ptr<pdf::PdfDocument> pdf;   // kPdf
  std::shared_ptr<media::AudioData> audio; // kAudio
  std::shared_ptr<std::string> raw_text;   // kText / kOther
  std::shared_ptr<std::string> error;      // kError

  // window.sessionStorage for this tab (WHATWG HTML 7.1 "session storage"):
  // in-memory, partitioned by origin, survives navigations within the tab and
  // dies with it.  Worker thread only.
  storage::SessionStorage session_storage;

  // Coalescing state for SchedulePendingImageFetch.  Shared with the in-flight
  // pool task so the task can clear/refire it even when the tab is gone
  // (reachable from the GUI or a worker swap).  Worker thread only, except
  // the atomics: the pool task raises them and the worker's pump applies them
  // (the pool task never touches the Tab itself — a Tab field written from a
  // pool thread raced the worker's DOM-lock-protected writes, TSan).
  struct ImageFetchState
  {
    std::atomic<bool> in_flight{false};
    std::atomic<bool> again{false};
    // A pass finished: the GUI owes a repaint (new pixels were attached).
    std::atomic<bool> wake_frame{false};
    // A source was claimed while a pass ran: one more pass is due.
    std::atomic<bool> reschedule{false};
  };
  std::shared_ptr<ImageFetchState> image_fetch_state;

  // Direct navigation to an animated GIF: the full frame set plus the playback
  // position, advanced on the same frame clock as page animations
  // (PumpScriptTimers).  |image| above always holds the frame to display, and
  // |image_frame| counts changes so the GUI can tell a repaint is due.  Worker
  // thread only.  A still GIF (or any other image) leaves |gif_animation| null.
  std::shared_ptr<image::GifAnimation> gif_animation;
  double gif_start_ms = 0;
  std::size_t gif_frame = 0;
  std::size_t gif_loops = 0;
  bool gif_finished = false;
  bool gif_started = false;
  uint64_t image_frame = 0;

  // Back/forward stack; worker-thread only (not exposed to the GUI).
  std::vector<std::string> history;
  int history_index = -1;

  // The element with keyboard focus (worker-thread only).  Points into the
  // current document; cleared on navigation (the document is replaced).
  dom::Element* focused_element = nullptr;

  // Elements whose autofocus attribute has already been processed for the
  // current document (HTML §6.6.1 autofocus: a candidate is focused at most
  // once).  Cleared when a navigation replaces the document.  Worker thread
  // only.
  std::vector<const dom::Element*> autofocus_processed;

  // Script-visible session history (window.history): the URLs the page pushed,
  // and the current index. The binder owns the structured state. Worker
  // thread only; reset to the loaded URL on each navigation.  Distinct from the
  // browser back/forward |history| stack, which the UI drives.
  std::vector<std::string> script_history;
  std::size_t script_history_index = 0;

  // Scroll bridging state (worker thread).  |scroll_offset_y| is the page's
  // current vertical scroll offset (the GUI reports it via SetTabScrollOffset).  // A
  // script-requested scroll sets |pending_scroll_y| and bumps |scroll_request_id|; the GUI's
  // Refresh() latches the id and applies the requested offset to its scroll bar.  The horizontal
  // scrollbar is disabled, so x is always 0.
  float scroll_offset_y = 0;
  // A scroll changed the offset since the last pump: the document-level "scroll"
  // event and the IntersectionObserver refresh are owed to the page and run in
  // the next pump turn (see SetTabScrollOffset).
  bool scroll_event_pending = false;
  uint64_t scroll_request_id = 0;
  float pending_scroll_y = 0;

  // User page zoom for this tab (Ctrl+=/Ctrl+-); 1.0 = 100%.  Worker thread
  // only; the GUI reads it through TabSnapshot::zoom.
  float zoom = 1.0F;

  // Find-in-page state (Ctrl+F).  |find_query| is the active query ("" = no
  // find session), |find_matches| the in-process match list (renderer-mode tabs
  // leave it empty: their child owns the list), |find_index| the 0-based
  // current match (-1 when none) and |find_match| its rectangle in device
  // pixels.  |find_match_count| mirrors the count for both modes.  Cleared on
  // navigation (the document is replaced).  Guarded by the controller mutex.
  std::string find_query;
  std::vector<renderer::FindMatch> find_matches;
  int find_index = -1;
  renderer::FindMatch find_match;
  int find_match_count = 0;

  // The element the pointer currently hovers over (worker-thread only, used to
  // fire mouseover/mouseout).  Points into the current document.  A page
  // script can remove that node at any time, so this pointer may become stale
  // between pumps; ResolveHover() re-resolves it from |hover_x|/|hover_y|
  // before any deferred use.
  dom::Element* hovered_element = nullptr;
  // Last pointer position reported by the GUI (document coordinates).  Kept so
  // the hovered element can be re-resolved after a script mutates the DOM.
  // Worker thread only.
  float hover_x = 0;
  float hover_y = 0;
  bool has_hover = false;

  // Live JavaScript runtime for the current HTML page (Phase 8 M2): holds the
  // DOM bindings, timers and event listeners of the page's scripts.  Worker
  // thread only — never exposed to the GUI.  Null for non-HTML content or
  // pages without scripts.
  std::shared_ptr<javascript::DomBinder> script_runtime;
  // Owner-thread only. Invalidate before replacing the page or runtime.
  ScriptContinuation pending_scripts;

  // A navigation requested by the page's script (window.location assignment,
  // assign()/replace()/reload()).  Owned by the tab — whose address is stable
  // — because the runtime's navigation callback holds a pointer to it: timers
  // may request a navigation long after the load finished, so the storage must
  // outlive RunPageScripts (a stack local used to dangle here).  PumpScriptTimers
  // and LoadBytes act on the request and clear it.  Worker thread only.
  ScriptRequestedNavigation pending_script_navigation;

  // A form submission requested by form.submit()/requestSubmit().  The
  // runtime's callback writes it (it points into the live document); the
  // browser layer acts on it after the script run and clears it.  Worker
  // thread only.
  ScriptRequestedFormSubmission pending_form_submission;

  // The security origin of the current page (scheme+host+port, e.g.
  // "https://example.com"), used by the Same-Origin Policy.  "null" for
  // non-URL content and pages whose URL has no origin.  Worker thread only.
  std::string origin;

  // A login form submission captured by the password manager, waiting for the
  // user's save/dismiss decision (SavePendingCredential /
  // DismissPendingCredential).  Written on the worker thread; the GUI reads a
  // displayable summary through the snapshot (under the controller mutex).
  std::optional<PendingCredential> pending_credential;

  bool CanGoBack() const
  {
    return history_index > 0;
  }
  bool CanGoForward() const
  {
    return history_index >= 0 && history_index + 1 < static_cast<int>(history.size());
  }

  // ---- Renderer-process mode (ADR 0016 M2) --------------------------------
  // The live renderer child serving this tab's HTML document.  Bound to the
  // site in |session_origin|; replaced when the tab navigates to another site
  // or after a crash.  Worker thread only.
  std::shared_ptr<RendererSession> session;
  std::string session_origin;
  // The most recent frame the child produced for this tab (viewport-sized
  // RGBA8888), shared with the GUI through TabSnapshot.
  std::shared_ptr<const RemoteFrame> remote_frame;
  // Content height reported by the child (drives the GUI's scroll bar) and
  // the geometry the frame was rasterized for.
  float remote_content_height = 0;
  // The window viewport the GUI reported for this tab (device pixels), in both
  // execution modes: the child lays the page out for it, and in-process pages
  // are re-laid out and fire a `resize` event when it changes.  0 = not
  // reported yet (the controller's default applies).
  int viewport_width = 0;
  int viewport_height = 0;
  // Display device pixel ratio the frame is rasterized at (1.0 = classic).
  float device_scale = 1.0f;
  float remote_frame_scroll_y = 0;
  // Hyperlink under the pointer as reported by the child (drives the GUI's
  // pointing-hand cursor; the browser process has no DOM in this mode).
  std::string remote_hover_link;
  // The scroll bar moved since the last frame: pull a fresh one (throttled).
  bool remote_scroll_dirty = false;
  int64_t remote_last_frame_ms = 0;

  // ---- In-process frame (ADR 0020) ---------------------------------------
  // The worker rasterizes the viewport into an immutable frame that the GUI
  // draws; the GUI never reads |page| (the DOM is owned by the worker thread).
  // Produced by ProduceFrame() on the worker thread.  |remote| above stays
  // true only when the frame came from a child process.
  std::shared_ptr<const RemoteFrame> frame;
  // Scroll offset (whole device px) |frame| was produced at, and whether the
  // page had running CSS/JS animations at that point.  A scroll-only change
  // reuses the pixels (blit + exposed band) only when both still hold.
  int frame_scroll_rows = 0;
  bool frame_animations_active = false;
  float frame_content_height = 0;
  std::string frame_hover_link;
  // Caret overlay geometry (device px, document coordinates) while a control
  // has focus; |has_caret| false hides it.
  bool has_caret = false;
  float caret_x = 0;
  float caret_y = 0;
  float caret_height = 0;
  // Set when the frame must be rebuilt (viewport/scroll/content change).
  bool frame_dirty = true;
  std::uint64_t frame_layout_version = 0;
};

// A consistent copy of everything the GUI needs to render one tab.  Produced
// under the controller mutex; the snapshot owns its payload through shared
// handles, so it stays valid even if the tab is closed or navigates
// afterwards.  |id| is -1 when no such tab exists.
struct TabSnapshot
{
  int id = -1;
  std::string url;
  std::string title;
  bool loading = false;
  std::string pending_url;
  ContentType content_type = ContentType::kHtml;
  // Security origin of the current page ("null" when it has none).
  std::string origin;

  std::shared_ptr<renderer::Page> page; // kHtml
  std::shared_ptr<image::Image> image;  // kImage: the frame to display
  // Bumped whenever a directly navigated animated GIF switches frames, so the
  // GUI knows its cached image is stale (0 for every other content type).
  uint64_t image_frame = 0;
  std::shared_ptr<pdf::PdfDocument> pdf;   // kPdf
  std::shared_ptr<media::AudioData> audio; // kAudio
  std::shared_ptr<std::string> raw_text;   // kText / kOther
  std::shared_ptr<std::string> error;      // kError

  // Scroll bridging latch: the worker bumps scroll_request_id when a page
  // script requests a scroll; the GUI applies the corresponding
  // pending_scroll_y to its scroll bar when it observes a changed id.
  uint64_t scroll_request_id = 0;
  float pending_scroll_y = 0;

  // ---- Renderer-process mode (ADR 0016 M2) -------------------------------
  // True when this tab's HTML is rendered by a child process.  The GUI then
  // paints |remote_frame| instead of rasterizing |page| (which is null) and
  // takes the scroll range from |remote_content_height|.
  bool remote = false;
  std::shared_ptr<const RemoteFrame> remote_frame;
  float remote_content_height = 0;
  // Hyperlink under the pointer ("" = none), reported by the child.
  std::string remote_hover_link;

  // ---- In-process frame (ADR 0020) ---------------------------------------
  // The rendered viewport for HTML tabs, produced on the worker thread.  The
  // GUI draws this (never the live |page|).  |frame| is set in BOTH execution
  // modes; |remote| distinguishes a child-process frame from an in-process one.
  std::shared_ptr<const RemoteFrame> frame;
  float frame_content_height = 0;
  std::string frame_hover_link;
  bool has_caret = false;
  float caret_x = 0;
  float caret_y = 0;
  float caret_height = 0;
  // User zoom factor driving the CSS-pixel mapping (1.0 = 100%).
  float zoom = 1.0F;

  // Find-in-page state for the tab (Ctrl+F).  |find_match_count| is the number
  // of matches, |find_current_index| the 0-based current one (-1 when none) and
  // |find_current_match| its rectangle in device pixels (document coordinates,
  // so the GUI subtracts its scroll offset when drawing the highlight).
  std::string find_query;
  int find_match_count = 0;
  int find_current_index = -1;
  renderer::FindMatch find_current_match;

  // Password manager: the page submitted a login form that is not saved yet.
  // Only a displayable summary travels in the snapshot; the credential itself
  // is consumed through SavePendingCredential/DismissPendingCredential.
  bool has_pending_credential = false;
  std::string pending_credential_origin;
  std::string pending_credential_username;
};

// A network request record for DevTools.
struct NetworkLogEntry
{
  std::string method = "GET";
  std::string url;
  int status = 0;
  int64_t bytes = 0;
  double elapsed_ms = 0;
  std::string error; // non-empty when the request failed
  int64_t timestamp = 0;
};

// What a document point hit-tests to, for the page context menu.  |link_url|
// is the absolute target of the nearest enclosing <a href>; |image_url| the
// absolute source when the point sits on an <img>.  Empty = none.
struct PointInfo
{
  std::string link_url;
  std::string image_url;
};

// A console/DevTools message.
struct ConsoleEntry
{
  std::string level; // "info" | "warning" | "error"
  std::string message;
  int64_t timestamp = 0;
};

// Renderer-process mode options (ADR 0016 M2).  When enabled, HTML documents
// are rendered by a renderer child process ("isolated rendering mode"): the
// browser fetches the document with its cookies, ships the bytes to the
// child, forwards user input, and displays the frames the child returns.
// Crash isolation: a dying child surfaces as an error page and the next
// navigation spawns a fresh session.
struct RendererOptions
{
  bool enabled = false;
  // Executable that serves --renderer-session.  Empty resolves the CLI binary
  // next to the running executable.
  std::string executable;
};

// Network-process mode (ADR 0016 M3a).  When enabled, the browser fetches
// documents through a network child (DNS/TCP/TLS/HTTP/1.1 run in its address
// space); cookies stay browser-side and the child asks for each hop's cookie
// header.  A dead child fails the fetch and is respawned on the next one.
struct NetworkOptions
{
  bool enabled = false;
  // Executable that serves --network-child.  Empty resolves the CLI binary
  // next to the running executable.
  std::string executable;
};

// The browser zoom ladder (Chrome-like steps between renderer::kMinUserZoom and
// renderer::kMaxUserZoom).  Returns the next factor above |current| when
// |direction| > 0, the next one below for |direction| < 0, or |current| when
// already at the end.  A |current| that sits between two steps snaps to the
// neighbour in the requested direction.
float NextZoomFactor(float current, int direction);

// The browser application layer: owns tabs, navigation, and the profile
// stores, and exposes a DevTools view of what the engine is doing.  The UI
// (Qt, CLI) talks only to this controller, never to engine internals.
//
// Threading: page state is mutated on one worker. The tab list can also be
// updated from the GUI under mutex_ without touching page contents. The GUI
// thread never touches the controller's internals directly; it reads
// consistent copies through the Snapshot* accessors, which lock |mutex_|
// briefly.  The lock is never held across network fetches or HTML parsing,
// so GUI reads never block on slow navigation.
class BrowserController
{
public:
  // Injectable fetch function (tests use a fake; production defaults to
  // network::HttpGet).  |cookie_header| is the computed "Cookie: ..." value
  // (may be empty) for the request host; |context| carries the extra headers
  // (the CORS Origin) and the initiator provenance the SameSite cookie filter
  // needs (see request_context.h).
  using FetchFn = std::function<base::Result<network::HttpResponse>(
      const url::Url&, std::string_view cookie_header, const RequestContext& context)>;

  // Renderer-process mode (ADR 0016 M2): see RendererOptions.  Network-process
  // mode (ADR 0016 M3a): see NetworkOptions.

  explicit BrowserController(std::string profile_dir,
                             FetchFn fetch = {},
                             RendererOptions renderer = RendererOptions(),
                             NetworkOptions network = NetworkOptions());
  ~BrowserController();

  BrowserController(const BrowserController&) = delete;
  BrowserController& operator=(const BrowserController&) = delete;

  // Install before starting the worker. Runs on its thread after publishing
  // an immutable first frame, while the document is still being initialized.
  // The observer must only enqueue a notification, never reenter the page.
  void SetFirstPaintCallback(std::function<void(int)> notify)
  {
    first_paint_callback_ = std::move(notify);
  }

  // -------------------------------------------------------------------------
  // Tabs. Creation without navigation, selection and detachment are safe
  // from the GUI. Only the worker navigates and destroys retired tabs.
  // -------------------------------------------------------------------------
  int NewTab(const std::string& url = "", bool activate = true);
  void CloseTab(int id);
  void ActivateTab(int id);
  int CreateBlankTab(bool activate);
  // Remove from snapshots immediately. A running task can still have a
  // borrowed Tab*, so only reclaim detached tabs between worker tasks.
  void DetachTab(int id);
  void ReclaimDetachedTabs();

  // Dispatches a user click at document coordinates (doc_x, doc_y) on
  // |tab_id|: runs the page's cancelable "click" event on the hit element
  // (full capture->bubble), then — when the event was not canceled — performs
  // the default action (navigate an <a href> hyperlink).  Runs on the worker
  // thread (the page's script runtime is thread-confined).  Returns true when
  // the click was consumed (navigation started or preventDefault).
  bool DispatchPointerClick(int tab_id, float doc_x, float doc_y);
  bool DispatchPointerClickInner(int tab_id, float doc_x, float doc_y);

  // Fires mouseout on the previously hovered element and mouseover on the
  // element at |doc_x|,|doc_y| when the hovered element changed (worker thread,
  // hit-testing against the current layout).  The UI posts positions; used for
  // page-side hover reporting (tooltips, hover menus).
  void DispatchHover(int tab_id, float doc_x, float doc_y);

  // Fires mouseout on the hovered element and clears it (pointer left the
  // view).
  void DispatchHoverClear(int tab_id);

  // Dispatches a cancelable wheel event (vertical scroll delta in px) to the
  // tab's focused element (falling back to <body>) on the worker thread.
  // Returns true when NOT canceled.
  bool DispatchWheel(int tab_id, double delta_y);

  // Dispatches a cancelable keyboard event (keydown/keyup) to the tab's
  // focused element (falling back to <body>/document) on the worker thread.
  // Returns true when NOT canceled.
  bool
  DispatchKeyboard(int tab_id, std::string_view type, std::string_view key, std::string_view code);

  // Submits |form| on |tab_id| (worker thread) with an optional |submitter|
  // submit button.  Runs the WHATWG HTML §4.10.22.3 sequence: interactive
  // constraint validation (unless the form is novalidate or the submitter has
  // formnovalidate), the cancelable "submit" event, then the entry list
  // (html::ConstructEntryList) encoded by the effective enctype
  // (submitter formenctype > form enctype).  A method="post" form sends the
  // body with the matching Content-Type; GET appends the urlencoded entry list
  // to the action URL's query.  The effective method and target come from the
  // submitter's formmethod/formtarget when present, else the form's
  // method/target.  _blank opens a new tab; _parent/_top and named targets fall
  // back to the current tab (no frame tree yet).
  void SubmitForm(int tab_id, dom::Element* form, dom::Element* submitter = nullptr);

  // Worker/test thread only: raw handles into the live tab list.  The GUI
  // must use SnapshotTabs()/SnapshotActiveTab() instead.
  int active_tab() const;
  Tab* ActiveTab();
  // Only for callers with exclusive access (no concurrent GUI).
  const std::vector<std::unique_ptr<Tab>>& tabs() const
  {
    return tabs_;
  }
  Tab* FindTab(int id);

  // -------------------------------------------------------------------------
  // GUI snapshots (thread-safe; lock internally)
  // -------------------------------------------------------------------------
  std::vector<TabSnapshot> SnapshotTabs() const;
  TabSnapshot SnapshotTab(int id) const;
  TabSnapshot SnapshotActiveTab() const;
  std::vector<storage::HistoryEntry> SnapshotHistory() const;
  std::vector<storage::Bookmark> SnapshotBookmarks() const;
  std::vector<Download> SnapshotDownloads() const;
  size_t SnapshotCookieCount() const;
  std::vector<storage::Cookie> SnapshotCookies() const;
  std::vector<NetworkLogEntry> SnapshotNetworkLog() const;

  // Worker-side measurements for --perf-report: pump turn durations and frame
  // production (see perf_report.h).  Guarded by its own mutex so it never
  // interacts with |mutex_| lock ordering; safe to call from the GUI thread.
  RuntimeStats SnapshotRuntimeStats() const;

  // Opt-in per-turn requestAnimationFrame budget for the pump this controller
  // runs (see javascript::DomBinder).  0 leaves the engine default.  A
  // measurement knob: the GUI steady-state harness sets it to A/B the budget on
  // the interactive path.
  void SetRafPerTurnLimit(std::size_t limit);
  // Wall-clock budget for one interactive pump turn's rAF callbacks (ms,
  // 0 = unlimited; default kInteractiveTurnBudgetMs).  See
  // javascript::DomBinder::SetTurnBudgetMs.
  void SetTurnBudgetMs(int budget_ms);
  std::vector<ConsoleEntry> SnapshotConsoleLog() const;

  // What sits under a document point, for the page context menu.  Empty
  // strings mean "none".  Thread-safe (like the Snapshot* reads); works only
  // for in-process HTML tabs -- in renderer-process mode the DOM lives in the
  // child, so both fields come back empty.
  PointInfo QueryPoint(int tab_id, float doc_x, float doc_y) const;

  // -------------------------------------------------------------------------
  // Preferences (home page, search engine, bookmark-bar visibility, ...)
  // -------------------------------------------------------------------------
  // One preference value; thread-safe, safe during navigation.  See
  // preferences_keys.h for the well-known keys.
  std::string GetPreference(std::string_view key, std::string_view fallback = {}) const;
  // All preferences as (key, value) pairs for the settings UI.  Thread-safe.
  std::vector<std::pair<std::string, std::string>> SnapshotPreferences() const;
  // Worker thread: sets |key| and persists the store atomically.
  void SetPreference(std::string_view key, std::string_view value);

  // -------------------------------------------------------------------------
  // Password manager
  // -------------------------------------------------------------------------
  // Saved logins for the settings panel (displayable summary only).
  // Thread-safe, like the Snapshot* reads.
  std::vector<SavedLogin> SavedLogins() const;
  // Worker thread: deletes one saved login and persists the store.
  bool RemoveSavedLogin(const std::string& origin, const std::string& username);
  // Worker thread: stores the tab's pending credential (a submitted login
  // form) and clears the pending state.
  void SavePendingCredential(int tab_id);
  // Worker thread: drops the tab's pending credential without saving it.
  void DismissPendingCredential(int tab_id);

  // -------------------------------------------------------------------------
  // Navigation
  // -------------------------------------------------------------------------
  // Navigates the active tab.  |input| may be an absolute URL, a bare
  // hostname (http:// is prefixed) or a local file path.
  base::Result<void> NavigateActive(const std::string& input);
  // With a dispatcher, fetch top-level HTTP(S) GETs on the resource pool.
  // The dispatcher must enqueue completions on this controller's worker,
  // survive outstanding pool jobs and discard completions during shutdown.
  // Without one, navigation (including script-initiated chains) is synchronous.
  using PostToWorker = std::function<void(std::function<void()>)>;
  base::Result<void> Navigate(int tab_id, const std::string& input, PostToWorker post = {});
  void Back(std::optional<int> tab_id = std::nullopt);
  void Forward(std::optional<int> tab_id = std::nullopt);
  void Reload(std::optional<int> tab_id = std::nullopt);

  // Loads already-fetched document bytes into |tab_id| through the normal
  // content routing (HTML → engine pipeline with page scripts; images / PDF /
  // audio / text → their viewers) using |final_url| as the document URL.
  // Used by the renderer session host — where the browser process fetches and
  // the renderer child parses/renders — and by tests that load bytes directly.
  // Returns the document error when the load failed (parse error, ...).
  base::Result<void> LoadDocument(int tab_id,
                                  std::string_view bytes,
                                  std::string_view content_type,
                                  const std::string& final_url);

  // Runs the active tab's pending script timers (setTimeout/setInterval) and
  // re-applies the page styles so DOM mutations made by timers are reflected.
  // Worker thread only (thread-confined like the JS runtime).
  void PumpScriptTimers();

  // Drives the active tab's event loop until it goes quiet, so that deferred
  // work actually runs before the page is measured.
  //
  // The GUI pumps the loop from a 50 ms QTimer, so in the browser the timers
  // of a freshly loaded page fire as soon as the event loop turns.  The
  // headless entry points (--screenshot / --dump-dom) have no such loop, so
  // they used to observe the page in its "synchronous script only" state:
  // every setTimeout / setInterval / requestAnimationFrame callback was never
  // invoked, which is where the overwhelming majority of a real page's content
  // lives (framework hydration, lazy chunks, deferred rendering).
  //
  // This pumps the loop, bounded by |max_iterations| and by a virtual clock
  // advance, then returns.  Deliberately *not* a real sleep: the loop is
  // synchronous, so advancing the virtual clock is what makes due timers fire.
  // Worker thread only.  Holds the page DOM lock for the pump (the callbacks
  // run page scripts and mutate the document, which the pool's subresource
  // work reads under the same lock — ADR 0020).
  //
  // Returns the number of pump iterations performed.
  int PumpScriptTimersUntilQuiet(int max_iterations = 1000);

  // Re-reads the active document's <title> into the cached Tab title.  The
  // navigation commit captured the title once; scripts keep changing
  // document.title afterwards (async XHR handlers, timers), and the tab strip
  // / history must follow like in a real browser.  Worker thread only; the
  // caller holds the page DOM lock, this takes the controller mutex for the
  // cached field.
  void RefreshTabTitle(Tab& tab);

  // Reflects a script's DOM mutations at an interaction gate: the scoped
  // restyle for attribute-only batches (layout follows only when a computed
  // style actually changed), the full ApplyStyles path for conservative ones,
  // plus the document.title re-read (handlers change titles too).  Returns
  // whether any style-relevant mutation was pending.
  bool ReflectScriptStyleMutations(Tab& tab);

  // Worker-thread scroll bridging.  |SetTabScrollOffset| records the page's
  // current vertical scroll offset (the GUI reports it from its scroll bar);
  // |SetTabScrollRequest| records a script-requested scroll (window.scrollTo /
  // element.scrollTop assignment) and bumps the request latch the GUI consumes
  // on its next refresh.
  void SetTabScrollOffset(int tab_id, float y);
  void SetTabScrollRequest(int tab_id, float y);

  // Renderer mode: records the viewport the child should lay the page out for
  // (the GUI reports its viewport size) and pulls a fresh frame when it
  // changed.
  // |device_scale| is the display's device pixel ratio: the frame is rasterized
  // at width*device_scale pixels so a HiDPI window shows native-resolution text
  // instead of an upscaled frame (see Page::SetDeviceScaleFactor).  Layout stays
  // in CSS pixels.  Renderer-process tabs ignore it (the child renders at 1x).
  void SetTabViewport(int tab_id, int width, int height, float device_scale = 1.0f);

  // ---- Page zoom (Ctrl+= / Ctrl+- / Ctrl+0) -------------------------------
  // Per-tab user zoom, applied to the renderer's CSS-pixel mapping in both
  // execution modes (in-process page or renderer child).  The factor is clamped
  // to [renderer::kMinUserZoom, renderer::kMaxUserZoom]; a navigation keeps the
  // tab's zoom (browser behavior).  Returns the applied factor, or 1.0 for an
  // unknown tab.  NOT IMPLEMENTED: persistence across restarts and per-origin
  // zoom memory (the profile has no preference store yet).
  float SetTabZoom(int tab_id, float factor);
  // Steps one entry up/down the browser zoom ladder (see NextZoomFactor).
  float ZoomInTab(int tab_id);
  float ZoomOutTab(int tab_id);
  float ResetTabZoom(int tab_id);
  float TabZoom(int tab_id) const;

  // ---- Find in page (Ctrl+F) ---------------------------------------------
  // |FindInTab| runs |query| over the tab's laid-out text when |direction| is 0
  // (an empty query clears the state), or steps the match list for +1/-1
  // (wrapping around).  The page scrolls so the current match is visible, and
  // the match list is re-run after each navigation (a reloaded page cannot be
  // searched against a stale list — the state is cleared on navigation).
  // Returns the number of matches.  The current match is exposed through the
  // tab snapshot (device pixels, document coordinates).  NOT IMPLEMENTED:
  // matching across text-run boundaries (a phrase split by a line break or an
  // inline element) and Unicode case folding beyond ASCII.
  int FindInTab(int tab_id, std::string_view query, int direction = 0);
  void ClearFindInTab(int tab_id);

  // Returns the content-type of the active tab.
  ContentType active_content_type() const;

  // -------------------------------------------------------------------------
  // Profile stores (worker thread only; GUI reads via Snapshot*)
  // -------------------------------------------------------------------------
  storage::CookieStore& cookies()
  {
    return cookies_;
  }
  storage::HistoryStore& history()
  {
    return history_;
  }
  storage::BookmarkStore& bookmarks()
  {
    return bookmarks_;
  }
  storage::LocalStorage& local_storage()
  {
    return local_storage_;
  }
  storage::IndexedDbStore& indexed_db()
  {
    return indexed_db_;
  }
  DownloadManager& downloads()
  {
    return downloads_;
  }

  // Worker-thread store operations (lock internally).
  base::Result<Download> StartDownload(const url::Url& url, std::string_view cookie_header);
  // Removes every download record that is no longer running (worker thread or
  // any thread; the manager is internally synchronized).
  size_t ClearFinishedDownloads();
  // The directory downloads are written to (constant for the profile's life).
  const std::string& download_dir() const
  {
    return downloads_.download_dir();
  }
  void RemoveBookmark(const std::string& url);
  // History management (worker thread).
  void RemoveHistoryEntry(const std::string& url);
  void ClearHistory();
  void ClearAllStorage();
  std::string CookieHeader(const url::Url& url,
                           int64_t now,
                           const storage::CookieSameSiteContext& same_site = {}) const;

  base::Result<void> Save();
  base::Result<void> Load();

  // Adds a bookmark for the active tab.
  base::Result<std::string> BookmarkActive(const std::string& folder = "");
  base::Result<std::string> BookmarkTab(int tab_id, const std::string& folder = "");

  // -------------------------------------------------------------------------
  // DevTools data (GUI reads via Snapshot*)
  // -------------------------------------------------------------------------
  const std::vector<NetworkLogEntry>& network_log() const
  {
    return network_log_;
  }
  void ClearNetworkLog();
  const std::vector<ConsoleEntry>& console_log() const
  {
    return console_log_;
  }
  void LogConsole(std::string_view level, std::string_view message);
  std::string DumpDom() const;        // active tab
  std::string DumpNetworkLog() const; // text form

  // Resolves user input to a navigable URL string (used by tests).
  std::string ResolveInput(const std::string& input) const;

  const std::string& profile_dir() const
  {
    return profile_dir_;
  }

  // The controller's shared worker pool: parallel subresource fetching
  // (stylesheets, scripts, images, web fonts).  Thread-safe; outlives the
  // controller.  Frame productions do NOT use it (see raster_pool_).
  base::ThreadPool& pool()
  {
    return *pool_;
  }

private:
  struct DocumentFetch
  {
    NetworkLogEntry entry;
    base::Result<network::HttpResponse> response;
  };
  DocumentFetch FetchDocument(const url::Url& url, const RequestContext& context);
  void LoadResponse(Tab& tab, DocumentFetch fetched, PostToWorker post = {});
  void FinishHtml(Tab& tab,
                  std::shared_ptr<renderer::Page> page,
                  const std::string& final_url,
                  const FetchFn& fetch_subresource,
                  const ScriptFetcher& fetch_script,
                  PostToWorker post);
  void BeginDocument(Tab& tab, const std::string& target, bool loading = false);
  // The search URL for |query|: the custom search_engine_template preference
  // when set, otherwise the configured built-in engine's template.
  std::string SearchUrlFor(std::string_view query) const;
  void LoadBytes(Tab& tab,
                 std::string_view bytes,
                 std::string_view content_type,
                 const std::string& final_url,
                 PostToWorker post = {});
  void LoadLocalPath(Tab& tab, const std::string& path);
  void RecordVisit(const std::string& url, const std::string& title);
  void NavigateToUrl(Tab& tab,
                     const std::string& url_string,
                     std::string method = "GET",
                     std::string body = {},
                     std::string content_type = {});
  // Pushes |target| onto the tab's history stack (truncating forward entries,
  // deduplicating a reload) and loads it with |method|/|body|.  Public
  // Navigate() is the GET wrapper.
  base::Result<void> NavigateWithRequestBody(int tab_id,
                                             const std::string& target,
                                             std::string method,
                                             std::string body,
                                             std::string content_type);

  // Renderer-process mode internals (worker thread only).
  // Ships |bytes| to the tab's renderer session (spawning one for |origin|
  // when needed), applies the resulting status and stores the first frame.
  void LoadHtmlInRenderer(Tab& tab,
                          std::string_view bytes,
                          std::string_view content_type,
                          const std::string& final_url,
                          const std::string& origin);
  // Applies a status reply: URL/title/scroll latches, redirect re-navigation
  // and (when the child flagged a change) a frame pull.  Returns false when
  // the session failed and the caller must stop using |tab|.
  bool ApplyRendererUpdate(Tab& tab, const RendererUpdate& update);
  // Pulls a viewport frame from the tab's session and publishes it (throttled
  // for scroll-driven pulls).
  void PullRemoteFrame(Tab& tab, bool force);
  // Tears the tab's session down and reports |error| as the tab's content.
  void MarkSessionFailed(Tab& tab, std::string_view message);

  // ---- In-process frame production (ADR 0020) ----------------------------
  // Rasterizes |tab|'s viewport into an immutable frame (worker thread only)
  // and refreshes the content height / hover link / caret geometry that go
  // with it.  Called from the worker after any DOM/layout/scroll/viewport
  // change; the GUI only ever reads the result through TabSnapshot.
  void ProduceFrame(Tab& tab);
  // The raster/relayout work behind ProduceFrame, split out so the public one
  // can time it and record the frame (--perf-report; see RecordFrameProduced).
  void ProduceFrameBody(Tab& tab);
  // Re-resolves |tab.hovered_element| from the last pointer position (worker
  // thread).  A page script can remove the previously hovered node, so the
  // stored raw pointer may dangle; callers re-resolve before any deferred use
  // (frame production, mouseout dispatch).
  void ResolveHover(Tab& tab);

  // ---- Late subresource passes (worker thread) ---------------------------
  // Schedules a pool pass that fetches image sources a page assigned after
  // the initial load pass (lazy loading, src swaps, scripted background-image
  // changes) and attaches them to their elements.  Claimed sources make the
  // pass a cheap no-op when nothing changed; concurrent schedules are
  // coalesced per tab, with one re-run when a change lands mid-pass.
  void SchedulePendingImageFetch(Tab& tab);

  // Applies the signals a finished pool-side late-image pass raised
  // (Tab::ImageFetchState's wake_frame/reschedule atomics).  Worker thread
  // only: the pass must not touch Tab state, so the repaint mark and the
  // follow-up pass are applied here, from the worker's pump.
  void ApplyDeferredImageFetchSignals(Tab& tab);

  // Dispatches the image "load"/"error" events the fetch layer queued on the
  // tab's page (browsers fire these from their network stack; our fetcher
  // runs on pool threads, so the events are marshalled through the page and
  // delivered here on the script thread).  Returns the number of events
  // dispatched.  Worker thread only.
  std::size_t FirePendingImageEvents(Tab& tab);

  // ---- Form submission (worker thread) -----------------------------------
  // Runs the submission algorithm for the request in |page| (|document_url|
  // is the form document's URL; the request carries the form, submitter and
  // whether it was scripted).  A form.submit()/requestSubmit() issued by
  // script during this submission supersedes it (the spec's planned-navigation
  // "last wins"), so the newest request is run instead.  Returns true when a
  // navigation was started.
  bool RunFormSubmission(Tab& tab,
                         renderer::Page& page,
                         const std::string& document_url,
                         const ScriptRequestedFormSubmission& request);
  // Applies a prepared submission: publishes the pending credential and
  // navigates the current tab (or a new tab for target=_blank).  Must be
  // called without the DOM lock held.  Returns true when the current tab's
  // document was replaced.
  bool ApplyFormSubmission(Tab& tab, PreparedFormSubmission submission);
  // Executes the tab's pending scripted form submission, if any.  Called after
  // every script run that can submit (load, pointer/keyboard default actions,
  // timer pump).  Worker thread only.
  void DrainPendingFormSubmission(Tab& tab);

  // ---- Password manager (worker thread) ---------------------------------
  // Fills the first password form of |page| with the saved credential for
  // |origin| (no-op without a saved login, for origin-less documents, or when
  // the field already has a value).
  void AutofillLoginForms(renderer::Page& page, const std::string& origin);

  std::string profile_dir_;
  FetchFn fetch_;
  std::function<void(int)> first_paint_callback_;
  RendererOptions renderer_;
  // Resolved path of the renderer executable (empty when resolution failed).
  std::string renderer_executable_;
  NetworkOptions network_;
  // One untagged IPC stream for the worker and parallel subresource pool.
  // Hold this lock from session acquisition through the final reply, including
  // cookie queries. Never hold the snapshot mutex across these blocking calls.
  std::mutex network_mutex_;
  NetworkSession* EnsureNetworkSession(); // requires network_mutex_

  // Live network child (ADR 0016 M3a).  Null until the first fetch (or after
  // a failure); respawned lazily by EnsureNetworkSession().
  std::shared_ptr<NetworkSession> network_session_;

  // Guards every member the GUI can observe through the Snapshot* accessors:
  // tabs_/active_tab_/next_tab_id_, network_log_/console_log_ and the store
  // contents.  Held only around short reads/writes; never across network
  // fetches or HTML parsing.
  //
  // LOCK ORDER: a Page's DOM lock is always acquired *before* this mutex, never
  // after.  ProduceFrame lays the page out and only then takes mutex_ to publish
  // the frame; taking mutex_ first and then reaching into tab->page (as
  // FindInTab and DumpDom used to) is an ABBA deadlock against that path, and
  // ThreadSanitizer reports it as a lock-order-inversion.  So: do all Page work
  // with mutex_ released, then take mutex_ only to publish or read tab state.
  mutable std::mutex mutex_;

  // --perf-report measurement state.  Recorded on the worker thread, read from
  // the GUI thread, so it has its own mutex (see SnapshotRuntimeStats).
  void RecordFrameProduced(long long production_ms, long long now_ms);
  // Produces the tab's viewport frame now when an interaction has left it
  // dirty, instead of waiting for the next 50 ms pump tick.  A no-op when
  // nothing changed or the tab is not an in-process HTML document.
  void RepaintNow(int tab_id);
  // Publishes the styled, laid-out document and paints it *before* the page's
  // scripts run, so the user sees content instead of a blank tab while a heavy
  // bundle executes (see LoadBytes).  The load continues and republishes the
  // final document (title, dirty frame) when the scripts are done.
  void
  PublishFirstPaint(Tab& tab, const std::shared_ptr<renderer::Page>& page, const std::string& url);
  mutable std::mutex stats_mutex_;
  PumpStats pump_turn_stats_;
  // Guarded by stats_mutex_ with the measurements above: written by the GUI
  // thread, read by the worker when it pumps.
  std::size_t raf_per_turn_limit_ = 0;
  int turn_budget_ms_ = kInteractiveTurnBudgetMs;
  FrameStats frame_stats_;
  long long last_frame_ms_ = 0;

  std::vector<std::unique_ptr<Tab>> tabs_;
  std::vector<std::unique_ptr<Tab>> detached_tabs_; // guarded by mutex_
  int active_tab_ = -1;
  int next_tab_id_ = 1;

  storage::CookieStore cookies_;
  storage::HistoryStore history_;
  storage::BookmarkStore bookmarks_;
  storage::LocalStorage local_storage_;
  storage::IndexedDbStore indexed_db_;
  storage::PreferencesStore preferences_;
  storage::PasswordStore passwords_;
  DownloadManager downloads_;

  std::vector<NetworkLogEntry> network_log_;
  std::vector<ConsoleEntry> console_log_;

  // Declared LAST so it is destroyed FIRST: ~ThreadPool drains pending tasks
  // while every store/registry above is still alive (background subresource
  // tasks capture |this|-bound fetch hooks).
  std::unique_ptr<base::ThreadPool> pool_;
  // Frame production rasterizes in parallel bands, and it runs while this
  // thread holds the page's DOM lock.  On the shared pool the bands queued
  // behind subresource tasks that were themselves blocked on that lock --
  // every worker busy waiting for a lock the frame producer held -- so the
  // bands never ran and the pump deadlocked (the ASan CI leg reproduced it:
  // the producer woke with the DOM lock, ran its phases, and stopped inside
  // ProduceFrame).  Raster bands never take the DOM lock, so giving them a
  // private pool removes the starvation by construction.
  std::unique_ptr<base::ThreadPool> raster_pool_;
};

// Fetches and decodes the images referenced by <img> elements in |page| and
// attaches them via Page::SetElementImage.  |base_url| resolves relative src
// attributes; failing subresources are skipped silently.  Used by both the
// controller (GUI) and the headless CLI.
void FetchPageImages(renderer::Page& page,
                     const std::string& base_url,
                     const BrowserController::FetchFn& fetch,
                     base::ThreadPool& pool);

// Fetches and applies the page's external stylesheets (<link rel="stylesheet">
// href=...). A second pass over the same document reuses successful sheets
// by request URL, in current link order. |base_url| resolves relative hrefs.
// Used by both the controller (GUI) and the headless CLI.
void FetchExternalStylesheets(renderer::Page& page,
                              const std::string& base_url,
                              const BrowserController::FetchFn& fetch,
                              base::ThreadPool& pool);

// Fetches and registers the page's @font-face web fonts (declared in <style>
// elements and external stylesheets): each font URL is fetched once, decoded
// by FreeType and registered on |page| under its family name; a final
// ReapplyStyles rebuilds text with the new faces.
void FetchWebFonts(renderer::Page& page,
                   const std::string& base_url,
                   const BrowserController::FetchFn& fetch,
                   base::ThreadPool& pool);

// Fetches and decodes the videos referenced by <video src> elements in |page|
// and attaches them via Page::SetElementVideo (first frame + budgeted frame
// strip; autoplay/loop attributes carry over).  |base_url| resolves relative
// src attributes; failing subresources are skipped silently.  Used by both
// the controller (GUI) and the headless CLI.
void FetchPageVideos(renderer::Page& page,
                     const std::string& base_url,
                     const BrowserController::FetchFn& fetch,
                     base::ThreadPool& pool);

} // namespace neko::browser
