#pragma once

#include "neko/browser/browser_controller.h"
#include "neko/javascript/script_engine.h"

#include <QObject>
#include <QString>
#include <QThread>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace neko::base {
class ThreadPool;
}

namespace neko::ui {

// Owns the BrowserController and runs it on a dedicated thread so that the
// synchronous network fetches never block the GUI thread.
//
// Threading: the worker owns all page mutations. Tab list operations run
// immediately under the controller lock, with deferred worker teardown. The GUI
// thread never touches controller internals directly (there is no controller
// accessor); it reads consistent copies through the Snapshot* methods, which
// lock briefly inside the controller and are safe to call at ANY time —
// including from repaint/wheel events while the worker is navigating or
// closing tabs.  StateChanged() is emitted after each action for refresh.
class BrowserWorker : public QObject
{
  Q_OBJECT
public:
  explicit BrowserWorker(QString profile_dir,
                         QObject* parent = nullptr,
                         browser::RendererOptions renderer = {},
                         browser::NetworkOptions network = {},
                         browser::BrowserController::FetchFn fetch = {});
  ~BrowserWorker() override;

  // -------------------------------------------------------------------------
  // Thread-safe GUI reads (safe at any time, including while the worker is
  // mid-navigation or closing tabs).
  // -------------------------------------------------------------------------
  std::vector<browser::TabSnapshot> SnapshotTabs() const;
  browser::TabSnapshot SnapshotTab(int id) const;
  browser::TabSnapshot SnapshotActiveTab() const;
  // Sampled on the owner thread after a task. Compare only within one Page.
  std::uint64_t ActiveDomMutationVersion() const
  {
    return active_dom_version_.load();
  }
  int ActiveTabIndex() const;
  std::vector<storage::HistoryEntry> SnapshotHistory() const;
  std::vector<storage::Bookmark> SnapshotBookmarks() const;
  std::vector<browser::Download> SnapshotDownloads() const;
  size_t SnapshotCookieCount() const;
  std::vector<storage::Cookie> SnapshotCookies() const;
  std::vector<browser::NetworkLogEntry> SnapshotNetworkLog() const;
  // Worker-side pump/frame measurements for the screenshot tool's
  // --perf-report (see perf_report.h).
  browser::RuntimeStats SnapshotRuntimeStats() const;
  // Opt-in per-turn requestAnimationFrame budget for the pump (0 = engine
  // default); the steady-state harness uses it to A/B the budget on the
  // interactive path.
  void SetRafPerTurnLimit(std::size_t limit);
  std::vector<browser::ConsoleEntry> SnapshotConsoleLog() const;
  // Context-menu point query for one tab (thread-safe synchronous read).
  browser::PointInfo QueryPoint(int tab_id, float doc_x, float doc_y) const;
  // All preferences as (key, value) pairs (thread-safe).
  std::vector<std::pair<std::string, std::string>> SnapshotPreferences() const;
  std::string profile_dir() const
  {
    return controller_.profile_dir();
  }

  // -------------------------------------------------------------------------
  // Thread-safe actions. Bind queued commands to the selected tab at submission.
  // -------------------------------------------------------------------------
  void Navigate(int tab_id, const QString& input);
  void NavigateActive(const QString& input);
  void Back();
  void Forward();
  void Reload();
  // Page zoom for the active tab (Ctrl+= / Ctrl+- / Ctrl+0).  The applied
  // factor shows up in the next SnapshotActiveTab().zoom, which the GUI uses to
  // update its zoom indicator.
  void ZoomIn();
  void ZoomOut();
  void ResetZoom();
  // Find-in-page (Ctrl+F) for the active tab: |direction| 0 starts a new query,
  // +1/-1 steps the match list.  The result arrives in the next snapshot
  // (find_query / find_match_count / find_current_index).
  void Find(const QString& query, int direction);
  void ClearFind();
  // Dispatches a user click (document coordinates) to the page's script
  // runtime on the worker thread; runs the cancelable "click" event and the
  // default action (hyperlink navigation) unless preventDefault was called.
  void DispatchPointerClick(int tab_id, float doc_x, float doc_y);
  // Fires page-side hover events (mouseover/mouseout) when the hovered element
  // changes; the worker hit-tests |doc_x|,|doc_y| against the current layout.
  void DispatchHover(int tab_id, float doc_x, float doc_y);
  void DispatchHoverClear(int tab_id);
  // Dispatches a wheel event (vertical delta px) to the page's script runtime.
  void DispatchWheel(int tab_id, double delta_y);
  // Post the tab's current vertical scroll offset to the worker (the GUI scroll
  // bar's value); the worker records it so window.scrollY reads it live.
  //
  // Coalesced: only the newest offset per tab is queued, so a burst of wheel
  // notches costs one scroll handler chain instead of one per notch (on
  // bilibili.com a chain is ~100 ms of page script).  Intermediate offsets are
  // dropped, like a browser's frame-rate scroll event throttling.
  void SetScrollOffset(int tab_id, int y);
  // Renderer mode: the viewport the child should lay the page out for (the
  // WebView reports its size; a fresh frame is pulled when it changes).
  // |width|/|height| are frame pixels (the widget's logical size times the
  // display's device pixel ratio), so the page is rasterized at native resolution
  // on HiDPI; layout converts them back to CSS pixels.
  void SetViewportSize(int tab_id, int width, int height, float device_scale = 1.0f);
  // Post a script-requested scroll (window.scrollTo / element.scrollTop).
  void SetScrollRequest(int tab_id, int y);
  // Dispatches a keyboard event (keydown/keyup) to the page's script runtime.
  void DispatchKeyboard(int tab_id, const QString& type, const QString& key, const QString& code);
  void NewTab(const QString& url, bool activate);
  void CloseTab(int id);
  void ActivateTab(int id);
  // Preferences (settings page): persist |key| = |value| on the worker
  // thread; the change shows up in the next snapshot refresh.
  void SetPreference(const QString& key, const QString& value);
  // History management (history panel).
  void RemoveHistoryEntry(const QString& url);
  void ClearHistory();
  // Removes finished download records from the list.
  void ClearFinishedDownloads();
  // The directory downloads are written to (empty when unset).
  QString DownloadDir() const;
  // Password manager: saved logins for the settings panel (origin + username
  // only, never the password).  Thread-safe synchronous read.
  std::vector<browser::SavedLogin> SavedLogins() const;
  // Deletes one saved login (worker thread; persists the store).
  void RemoveSavedLogin(const QString& origin, const QString& username);
  // Stores the tab's pending submitted login / drops it without saving.
  void SavePendingCredential(int tab_id);
  void DismissPendingCredential(int tab_id);
  void BookmarkActive();
  void RemoveBookmark(const QString& url);
  void Download(const QString& url);
  void ClearStorage();
  void ClearNetworkLog();

  // Runs the active tab's pending page-script timers and advances animated
  // image frames (GIF) on the worker thread (see
  // BrowserController::PumpScriptTimers).  The GUI calls this on a periodic
  // timer so setTimeout/setInterval callbacks and animations progress.
  void PumpScriptTimers();

  // Evaluates |script| in the DevTools console context (persistent global
  // scope, runs on the worker thread so the UI never blocks).  Emits
  // JavaScriptResult() with the formatted output.
  void EvaluateJavaScript(const QString& script);

signals:
  void FirstPaintReady(int tab_id);
  // Emitted from either thread (connect queued) after any action that
  // may have changed state; the GUI should refresh everything.
  void StateChanged();
  void DownloadFinished(qint64 id, bool ok);
  // Console evaluation completed: |script| echoed, |output| formatted
  // result, |error| true when it was a JavaScript error.
  void JavaScriptResult(const QString& script, const QString& output, bool error);

private:
  void Run();
  void Post(std::function<void()> fn);

  browser::BrowserController controller_;
  std::atomic<std::uint64_t> active_dom_version_{0};
  std::unique_ptr<QThread> thread_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<std::function<void()>> queue_;
  bool quit_ = false;
  // The queued script-timer pump, or empty.  It lives outside |queue_| on
  // purpose: the pump is low priority, so a scroll, click or keystroke that
  // arrives while one is waiting runs first.  Interaction latency measured on
  // bilibili.com was p50 32 ms purely from sitting behind a queued pump turn.
  // |pump_queued_| is the coalescing flag (one pending pump is enough; it sees
  // the latest state when it finally runs).
  bool pump_queued_ = false;
  std::function<void()> pump_task_;
  // When the pending pump became pending.  Interactive actions are served first,
  // but a continuous stream of them (mouse moves dispatch hover events) must not
  // freeze timers, animations and the deferred scroll event forever: once the
  // pump has waited this long it runs even if actions are still queued.
  std::chrono::steady_clock::time_point pump_queued_at_{};
  // Newest scroll offset per tab waiting for its (single) queued action; see
  // BrowserWorker::SetScrollOffset.  Guarded by mutex_.
  std::unordered_map<int, int> pending_scroll_;
  // DevTools console engine; only touched on the worker thread.
  std::unique_ptr<javascript::ScriptEngine> js_engine_;
};

} // namespace neko::ui
