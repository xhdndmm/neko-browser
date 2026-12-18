#include "neko/ui/browser_worker.h"

#include "neko/base/logging.h"
#include "neko/base/thread_pool.h"

#include <QUrl>
#include <stdexcept>
#include <utility>

namespace neko::ui {

namespace {
// The default macOS worker stack is smaller than QuickJS's 1 MiB stack
// budget. Reserve room for the surrounding navigation and native bindings
// so that QuickJS can report a script error before the OS guard page.
constexpr unsigned int kWorkerStackBytes = 8U * 1024U * 1024U;

// How long a pending pump may wait behind interactive actions before it runs
// anyway (about one frame, so timers and animations keep their cadence).
// Measured cost of the lower bound: at 16 ms (one frame) a continuously moving
// pointer pushed interactions behind pump turns often enough to raise scroll p50
// from 2 ms to 50-170 ms on bilibili.com, because one pump turn can still run a
// single long microtask job to completion.  200 ms still keeps timers, animations
// and the deferred scroll event alive during a mouse-move flood while leaving
// interactions first in line almost always (a hover event costs microseconds).
constexpr std::chrono::milliseconds kPumpStarvationMs{200};
} // namespace

BrowserWorker::BrowserWorker(QString profile_dir,
                             QObject* parent,
                             browser::RendererOptions renderer,
                             browser::NetworkOptions network,
                             browser::BrowserController::FetchFn fetch)
    : QObject(parent),
      controller_(
          profile_dir.toStdString(), std::move(fetch), std::move(renderer), std::move(network))
{
  // Load persisted profile data on the caller (GUI) thread at startup.
  auto loaded = controller_.Load();
  if (!loaded) {
    NEKO_LOG_WARNING("profile load failed: " + loaded.error().message());
  }
  controller_.SetFirstPaintCallback([this](int id) { emit FirstPaintReady(id); });
  thread_.reset(QThread::create([this] { Run(); }));
  thread_->setStackSize(kWorkerStackBytes);
  thread_->start();
  if (!thread_->isRunning()) {
    throw std::runtime_error("Failed to start browser worker thread");
  }
}

BrowserWorker::~BrowserWorker()
{
  {
    std::lock_guard<std::mutex> lock(mutex_);
    quit_ = true;
  }
  cv_.notify_all();
  thread_->wait();
  // A document fetch can still call Post(). Drain it before the queue and
  // its mutex are destroyed. No worker task can start another fetch now.
  controller_.pool().WaitIdle();
  // controller_ destructor persists the profile.
}

void BrowserWorker::Post(std::function<void()> fn)
{
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (quit_)
      return;
    queue_.push_back(std::move(fn));
  }
  cv_.notify_one();
}

void BrowserWorker::Run()
{
  for (;;) {
    std::function<void()> fn;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      cv_.wait(lock, [this] { return quit_ || !queue_.empty() || pump_task_ != nullptr; });
      if (quit_) {
        // Shutdown: drop anything still queued.  A renderer round-trip or a
        // heavy restyle can take seconds, and the GUI must not wait for a
        // backlog of actions it is about to discard anyway.
        break;
      }
      // Interactive actions first: a pending pump is speculative work that will
      // see the same (or newer) state whenever it runs.  Fairness bound: a
      // stream of hover events must not starve it -- timers, animations and the
      // deferred scroll event only advance in a pump.
      const bool pump_overdue =
          pump_task_ != nullptr &&
          std::chrono::steady_clock::now() - pump_queued_at_ >= kPumpStarvationMs;
      if (!queue_.empty() && !pump_overdue) {
        fn = std::move(queue_.front());
        queue_.pop_front();
      } else {
        fn = std::move(pump_task_);
        pump_task_ = nullptr;
      }
    }
    fn();
    const browser::Tab* tab = controller_.ActiveTab();
    active_dom_version_.store(tab && tab->script_runtime ? tab->script_runtime->DomMutationVersion()
                                                         : 0);
    emit StateChanged();
  }
  controller_.ReclaimDetachedTabs();
}

void BrowserWorker::Navigate(int tab_id, const QString& input)
{
  Post([this, tab_id, input = input.toStdString()] {
    (void)controller_.Navigate(
        tab_id, input, [this](std::function<void()> ready) { Post(std::move(ready)); });
  });
}

// ---------------------------------------------------------------------------
// GUI snapshots (thread-safe; forward to the controller's locked copies)
// ---------------------------------------------------------------------------

browser::RuntimeStats BrowserWorker::SnapshotRuntimeStats() const
{
  return controller_.SnapshotRuntimeStats();
}

void BrowserWorker::SetRafPerTurnLimit(std::size_t limit)
{
  controller_.SetRafPerTurnLimit(limit);
}

std::vector<browser::TabSnapshot> BrowserWorker::SnapshotTabs() const
{
  return controller_.SnapshotTabs();
}

browser::TabSnapshot BrowserWorker::SnapshotTab(int id) const
{
  return controller_.SnapshotTab(id);
}

browser::TabSnapshot BrowserWorker::SnapshotActiveTab() const
{
  return controller_.SnapshotActiveTab();
}

int BrowserWorker::ActiveTabIndex() const
{
  return controller_.active_tab();
}

std::vector<storage::HistoryEntry> BrowserWorker::SnapshotHistory() const
{
  return controller_.SnapshotHistory();
}

std::vector<storage::Bookmark> BrowserWorker::SnapshotBookmarks() const
{
  return controller_.SnapshotBookmarks();
}

std::vector<browser::Download> BrowserWorker::SnapshotDownloads() const
{
  return controller_.SnapshotDownloads();
}

size_t BrowserWorker::SnapshotCookieCount() const
{
  return controller_.SnapshotCookieCount();
}

std::vector<storage::Cookie> BrowserWorker::SnapshotCookies() const
{
  return controller_.SnapshotCookies();
}

std::vector<browser::NetworkLogEntry> BrowserWorker::SnapshotNetworkLog() const
{
  return controller_.SnapshotNetworkLog();
}

std::vector<browser::ConsoleEntry> BrowserWorker::SnapshotConsoleLog() const
{
  return controller_.SnapshotConsoleLog();
}

browser::PointInfo BrowserWorker::QueryPoint(int tab_id, float doc_x, float doc_y) const
{
  return controller_.QueryPoint(tab_id, doc_x, doc_y);
}

std::vector<std::pair<std::string, std::string>> BrowserWorker::SnapshotPreferences() const
{
  return controller_.SnapshotPreferences();
}

void BrowserWorker::NavigateActive(const QString& input)
{
  Navigate(SnapshotActiveTab().id, input);
}

void BrowserWorker::Back()
{
  Post([this, id = SnapshotActiveTab().id] { controller_.Back(id); });
}

void BrowserWorker::Forward()
{
  Post([this, id = SnapshotActiveTab().id] { controller_.Forward(id); });
}

void BrowserWorker::Reload()
{
  Post([this, id = SnapshotActiveTab().id] { controller_.Reload(id); });
}

void BrowserWorker::ZoomIn()
{
  Post([this, id = SnapshotActiveTab().id] { (void)controller_.ZoomInTab(id); });
}

void BrowserWorker::ZoomOut()
{
  Post([this, id = SnapshotActiveTab().id] { (void)controller_.ZoomOutTab(id); });
}

void BrowserWorker::ResetZoom()
{
  Post([this, id = SnapshotActiveTab().id] { (void)controller_.ResetTabZoom(id); });
}

void BrowserWorker::Find(const QString& query, int direction)
{
  Post([this, id = SnapshotActiveTab().id, query = query.toStdString(), direction] {
    (void)controller_.FindInTab(id, query, direction);
  });
}

void BrowserWorker::ClearFind()
{
  Post([this, id = SnapshotActiveTab().id] { controller_.ClearFindInTab(id); });
}

void BrowserWorker::DispatchPointerClick(int tab_id, float doc_x, float doc_y)
{
  Post([this, tab_id, doc_x, doc_y] {
    (void)controller_.DispatchPointerClick(tab_id, doc_x, doc_y);
  });
}

void BrowserWorker::DispatchHover(int tab_id, float doc_x, float doc_y)
{
  Post([this, tab_id, doc_x, doc_y] { (void)controller_.DispatchHover(tab_id, doc_x, doc_y); });
}

void BrowserWorker::DispatchHoverClear(int tab_id)
{
  Post([this, tab_id] { controller_.DispatchHoverClear(tab_id); });
}

void BrowserWorker::DispatchWheel(int tab_id, double delta_y)
{
  Post([this, tab_id, delta_y] { (void)controller_.DispatchWheel(tab_id, delta_y); });
}

void BrowserWorker::SetScrollOffset(int tab_id, int y)
{
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto [it, inserted] = pending_scroll_.insert_or_assign(tab_id, y);
    (void)it;
    if (!inserted) {
      return; // the queued action below will pick up |y|
    }
  }
  Post([this, tab_id] {
    int offset = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      const auto it = pending_scroll_.find(tab_id);
      if (it == pending_scroll_.end()) {
        return; // consumed by an earlier action
      }
      offset = it->second;
      pending_scroll_.erase(it);
    }
    controller_.SetTabScrollOffset(tab_id, static_cast<float>(offset));
  });
}

void BrowserWorker::SetViewportSize(int tab_id, int width, int height, float device_scale)
{
  Post([this, tab_id, width, height, device_scale] {
    controller_.SetTabViewport(tab_id, width, height, device_scale);
    // A changed viewport produces a fresh frame; let the GUI pick it up.
    emit StateChanged();
  });
}

void BrowserWorker::SetScrollRequest(int tab_id, int y)
{
  Post([this, tab_id, y] { controller_.SetTabScrollRequest(tab_id, static_cast<float>(y)); });
}

void BrowserWorker::DispatchKeyboard(int tab_id,
                                     const QString& type,
                                     const QString& key,
                                     const QString& code)
{
  Post(
      [this,
       tab_id,
       type = type.toStdString(),
       key = key.toStdString(),
       code = code.toStdString()] { (void)controller_.DispatchKeyboard(tab_id, type, key, code); });
}

void BrowserWorker::PumpScriptTimers()
{
  // Coalesce: the GUI pumps on a 50 ms timer, but a heavy page (large restyle
  // or renderer round-trip) can take longer than that per pump.  Queueing one
  // per tick would grow the queue without bound, starve every other action and
  // block shutdown; one pending pump is enough (it sees the latest state).
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (pump_queued_) {
      return;
    }
    pump_queued_ = true;
    pump_queued_at_ = std::chrono::steady_clock::now();
    pump_task_ = [this] {
      {
        std::lock_guard<std::mutex> pump_lock(mutex_);
        pump_queued_ = false;
      }
      controller_.PumpScriptTimers();
    };
  }
  cv_.notify_one();
}

void BrowserWorker::NewTab(const QString& url, bool activate)
{
  const int id = controller_.CreateBlankTab(activate);
  emit StateChanged();
  if (!url.isEmpty()) {
    Navigate(id, url);
  }
}

void BrowserWorker::CloseTab(int id)
{
  controller_.DetachTab(id);
  emit StateChanged();
  Post([this] { controller_.ReclaimDetachedTabs(); });
}

void BrowserWorker::SetPreference(const QString& key, const QString& value)
{
  Post([this, key = key.toStdString(), value = value.toStdString()] {
    controller_.SetPreference(key, value);
  });
}

void BrowserWorker::RemoveHistoryEntry(const QString& url)
{
  Post([this, url = url.toStdString()] { controller_.RemoveHistoryEntry(url); });
}

void BrowserWorker::ClearHistory()
{
  Post([this] { controller_.ClearHistory(); });
}

void BrowserWorker::ClearFinishedDownloads()
{
  Post([this] { (void)controller_.ClearFinishedDownloads(); });
}

QString BrowserWorker::DownloadDir() const
{
  return QString::fromStdString(controller_.download_dir());
}

std::vector<browser::SavedLogin> BrowserWorker::SavedLogins() const
{
  return controller_.SavedLogins();
}

void BrowserWorker::RemoveSavedLogin(const QString& origin, const QString& username)
{
  Post([this, origin = origin.toStdString(), username = username.toStdString()] {
    (void)controller_.RemoveSavedLogin(origin, username);
  });
}

void BrowserWorker::SavePendingCredential(int tab_id)
{
  Post([this, tab_id] { controller_.SavePendingCredential(tab_id); });
}

void BrowserWorker::DismissPendingCredential(int tab_id)
{
  Post([this, tab_id] { controller_.DismissPendingCredential(tab_id); });
}

void BrowserWorker::ActivateTab(int id)
{
  controller_.ActivateTab(id);
  emit StateChanged();
}

void BrowserWorker::BookmarkActive()
{
  Post([this, id = SnapshotActiveTab().id] { (void)controller_.BookmarkTab(id); });
}

void BrowserWorker::RemoveBookmark(const QString& url)
{
  Post([this, url = url.toStdString()] { controller_.RemoveBookmark(url); });
}

void BrowserWorker::Download(const QString& url)
{
  Post([this, url = url.toStdString()] {
    const auto parsed = neko::url::Url::Parse(url);
    if (!parsed.has_value()) {
      emit DownloadFinished(-1, false);
      return;
    }
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    auto result =
        controller_.StartDownload(parsed.value(), controller_.CookieHeader(parsed.value(), now));
    emit DownloadFinished(result.has_value() ? static_cast<qint64>(result.value().id) : -1,
                          result.has_value());
  });
}

void BrowserWorker::ClearStorage()
{
  Post([this] { controller_.ClearAllStorage(); });
}

void BrowserWorker::ClearNetworkLog()
{
  Post([this] { controller_.ClearNetworkLog(); });
}

namespace {
// Formats a JavaScript completion value for the DevTools console (objects as
// JSON).  Returns an empty string for undefined.
QString FormatJsResult(const javascript::ScriptValue& value)
{
  if (value.Kind() == javascript::ValueKind::kUndefined)
    return {};
  if (value.Kind() == javascript::ValueKind::kObject) {
    const auto json = value.JsonStringify();
    if (json.has_value())
      return QString::fromStdString(json.value());
  }
  const auto str = value.ToString();
  return str.has_value() ? QString::fromStdString(str.value()) : QString();
}
} // namespace

void BrowserWorker::EvaluateJavaScript(const QString& script)
{
  Post([this, script = script.toStdString()] {
    if (js_engine_ == nullptr) {
      js_engine_ = std::make_unique<javascript::ScriptEngine>();
      js_engine_->SetConsoleSink([this](std::string_view /*level*/, std::string_view text) {
        emit JavaScriptResult(
            QString(), QString::fromUtf8(text.data(), static_cast<int>(text.size())), false);
      });
    }
    auto result = js_engine_->Evaluate(script);
    if (!result.has_value()) {
      emit JavaScriptResult(
          QString::fromStdString(script), QString::fromStdString(result.error().message()), true);
      return;
    }
    emit JavaScriptResult(QString::fromStdString(script), FormatJsResult(result.value()), false);
  });
}

} // namespace neko::ui
