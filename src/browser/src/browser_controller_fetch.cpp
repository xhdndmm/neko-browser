// BrowserController implementation: fetch.
#include "browser_controller_internal.h"

namespace neko::browser {
namespace {

std::shared_ptr<renderer::Page> MakeBrowserPage()
{
  // A resource job or a GUI snapshot can release the last reference after
  // both tab and view teardown have already trimmed their heaps. Keep the
  // trim guard in the same allocation, destroyed after the Page's members.
  struct PageStorage
  {
    HeapTrimOnExit trim;
    renderer::Page page;
  };
  auto storage = std::make_shared<PageStorage>();
  return {storage, &storage->page};
}

} // namespace

// ---------------------------------------------------------------------------
// Renderer-process mode (ADR 0016 M2)
// ---------------------------------------------------------------------------

void BrowserController::LoadHtmlInRenderer(Tab& tab,
                                           std::string_view bytes,
                                           std::string_view content_type,
                                           const std::string& final_url,
                                           const std::string& origin)
{
  int viewport_width = kDefaultRemoteViewportWidth;
  int viewport_height = kDefaultRemoteViewportHeight;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (tab.viewport_width > 0) {
      viewport_width = tab.viewport_width;
    }
    if (tab.viewport_height > 0) {
      viewport_height = tab.viewport_height;
    }
  }

  // Sessions are per site: the tab's child is reused while it serves the same
  // origin (same-site navigation reuses the process, per ADR 0016 M2) and
  // replaced when the site changes or the previous child died.
  std::shared_ptr<RendererSession> session;
  if (tab.session != nullptr && tab.session->alive() && tab.session_origin == origin) {
    session = tab.session;
  } else {
    // Shut the old child down before starting the new one (outside the lock:
    // the destructor reaps the process).
    std::shared_ptr<RendererSession> retired;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      retired = std::move(tab.session);
    }
    auto spawned = RendererSession::Spawn(renderer_executable_, origin);
    retired.reset();
    if (!spawned.has_value()) {
      MarkSessionFailed(tab, spawned.error().message());
      return;
    }
    session = spawned.value();
    std::lock_guard<std::mutex> lock(mutex_);
    tab.session = session;
    tab.session_origin = origin;
    tab.remote_frame.reset();
    tab.remote_content_height = 0;
    tab.remote_scroll_dirty = false;
    tab.remote_last_frame_ms = 0;
    tab.scroll_offset_y = 0;
    tab.pending_scroll_y = 0;
  }

  auto reply = session->Load(bytes, content_type, final_url, viewport_width, viewport_height);
  if (!reply.has_value()) {
    MarkSessionFailed(tab, reply.error().message());
    return;
  }
  if (tab.zoom != 1.0F) {
    // A zoomed tab keeps its zoom across navigations (browser behavior); the
    // child clamps and re-lays out, so the frame pulled below is scaled.
    auto zoomed = session->SetZoom(tab.zoom);
    if (!zoomed.has_value()) {
      MarkSessionFailed(tab, zoomed.error().message());
      return;
    }
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    tab.content_type = ContentType::kHtml;
    tab.error.reset();
    // The document lives in the child: no in-process page or script runtime.
    tab.page.reset();
    tab.script_runtime.reset();
    // A previous find-in-page session described the old document; the child's
    // list starts empty for the new one.
    tab.find_query.clear();
    tab.find_matches.clear();
    tab.find_index = -1;
    tab.find_match = renderer::FindMatch{};
    tab.find_match_count = 0;
    tab.title = reply.value().title.empty() ? std::string("Untitled") : reply.value().title;
    tab.remote_content_height = reply.value().content_height;
    tab.remote_hover_link = reply.value().hover_link;
  }
  // The first frame of the new document.
  PullRemoteFrame(tab, /*force=*/true);
  RecordVisit(final_url, tab.title);
}

bool BrowserController::ApplyRendererUpdate(Tab& tab, const RendererUpdate& update)
{
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!update.title.empty()) {
      tab.title = update.title;
    }
    tab.remote_content_height = update.content_height;
    tab.remote_hover_link = update.hover_link;
    // The child's script-requested scroll latch drives the GUI scroll bar
    // through the same code path the in-process latch uses.
    if (update.scroll_request_id != 0) {
      tab.scroll_request_id = update.scroll_request_id;
      tab.pending_scroll_y = update.pending_scroll_y;
    }
  }
  // A navigation that happened inside the page is re-run here, so cookies,
  // history and content routing stay browser-side.
  if (!update.redirect_url.empty()) {
    (void)Navigate(tab.id, update.redirect_url);
    return true;
  }
  if (update.changed) {
    // Interaction-driven changes repaint immediately; only scroll-driven
    // pulls are throttled and coalesced (see PullRemoteFrame callers).
    PullRemoteFrame(tab, /*force=*/true);
  }
  return true;
}

void BrowserController::PullRemoteFrame(Tab& tab, bool force)
{
  if (tab.session == nullptr || !tab.session->alive()) {
    return;
  }
  const int64_t now = NowMillis();
  if (!force && now - tab.remote_last_frame_ms < kRemoteFrameMinIntervalMs) {
    // Coalesce: the next pump pulls the frame at the latest offset.
    tab.remote_scroll_dirty = true;
    return;
  }
  const int width = tab.viewport_width > 0 ? tab.viewport_width : kDefaultRemoteViewportWidth;
  const int height = tab.viewport_height > 0 ? tab.viewport_height : kDefaultRemoteViewportHeight;
  RemoteFrame frame;
  auto reply = tab.session->Snapshot(width, height, tab.scroll_offset_y, &frame);
  if (!reply.has_value()) {
    MarkSessionFailed(tab, reply.error().message());
    return;
  }
  tab.remote_last_frame_ms = now;
  tab.remote_scroll_dirty = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    tab.remote_content_height = reply.value().content_height;
    tab.remote_frame_scroll_y = reply.value().scroll_y;
    tab.remote_hover_link = reply.value().hover_link;
    if (frame.width > 0 && frame.height > 0 && !frame.rgba.empty()) {
      tab.remote_frame = std::make_shared<const RemoteFrame>(std::move(frame));
    }
  }
}

void BrowserController::MarkSessionFailed(Tab& tab, std::string_view message)
{
  std::shared_ptr<RendererSession> dead;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    dead = std::move(tab.session);
    tab.remote_frame.reset();
    tab.remote_content_height = 0;
    tab.remote_hover_link.clear();
    tab.content_type = ContentType::kError;
    tab.error =
        std::make_shared<std::string>("renderer process unavailable: " + std::string(message));
    tab.title = "Renderer error";
    tab.loading = false;
  }
  // Reap the child outside the lock (the destructor waits for it).
  dead.reset();
  LogConsole("error", "renderer session failed: " + std::string(message));
}

// ---------------------------------------------------------------------------
// Fetch + content routing
// ---------------------------------------------------------------------------

BrowserController::DocumentFetch BrowserController::FetchDocument(const url::Url& url,
                                                                  const RequestContext& context)
{
  // Pool-safe. Only request data crosses the thread boundary, never a Tab.
  const auto start = std::chrono::steady_clock::now();
  const auto& initiator_site = context.initiator_site;
  const storage::CookieSameSiteContext same_site{
      /*cross_site=*/!initiator_site.empty() && security::SiteForCookies(url) != initiator_site,
      /*top_level_navigation=*/true};
  const std::string cookie = CookieHeader(url, NowUnix(), same_site);
  auto response = fetch_(url, cookie, context);
  const auto end = std::chrono::steady_clock::now();
  const double elapsed_ms = std::chrono::duration<double, std::milli>(end - start).count();

  NetworkLogEntry entry;
  entry.method = context.method;
  entry.url = url.Serialize();
  entry.elapsed_ms = elapsed_ms;
  entry.timestamp = NowUnix();
  if (!response) {
    entry.error = response.error().message();
  } else {
    entry.status = response.value().status_code;
    entry.bytes = static_cast<int64_t>(response.value().body.size());
  }
  return {std::move(entry), std::move(response)};
}

void BrowserController::LoadResponse(Tab& tab, DocumentFetch fetched, PostToWorker post)
{
  const auto& requested = fetched.entry.url;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    network_log_.push_back(fetched.entry);
  }
  auto& response = fetched.response;
  if (!response) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      tab.content_type = ContentType::kError;
      tab.error = std::make_shared<std::string>("network error: " + response.error().message());
      tab.title = "Network error";
    }
    LogConsole("error", "failed to fetch " + requested + ": " + response.error().message());
    return;
  }

  // The transport returns the last hop's headers. Its URL owns both the
  // cookie domain check and the default path (RFC 6265, sections 5.1.4, 5.3).
  const std::string& final_url =
      response.value().final_url.empty() ? requested : response.value().final_url;
  const auto destination = url::Url::Parse(final_url);
  if (destination &&
      (destination.value().scheme() == "http" || destination.value().scheme() == "https")) {
    // A transport redirect belongs to this navigation. Publish its address
    // before first paint, and keep Back/Forward and relative links in sync.
    if (final_url != requested) {
      std::lock_guard<std::mutex> lock(mutex_);
      if (tab.history_index >= 0) {
        const auto index = static_cast<std::size_t>(tab.history_index);
        if (index < tab.history.size() && tab.history[index] == tab.url) {
          tab.history[index] = final_url;
        }
      }
      tab.url = final_url;
    }
    for (const network::HttpHeader& header : response.value().headers) {
      if (base::AsciiEqualsIgnoreCase(header.name, "set-cookie")) {
        cookies_.SetCookieFromHeader(destination.value(), header.value, NowUnix());
      }
    }
  }

  if (response.value().status_code >= 400) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      tab.content_type = ContentType::kError;
      tab.error = std::make_shared<std::string>(
          "HTTP " + std::to_string(response.value().status_code) + " " + response.value().reason);
      tab.title = "HTTP " + std::to_string(response.value().status_code);
    }
    LogConsole("warning", *tab.error);
    return;
  }

  const std::string response_content_type = response.value().GetHeader("content-type");
  LoadBytes(tab, response.value().body, response_content_type, final_url, std::move(post));
}

void BrowserController::LoadBytes(Tab& tab,
                                  std::string_view bytes,
                                  std::string_view content_type,
                                  const std::string& final_url,
                                  PostToWorker post)
{
  const std::string ct = base::ToLower(content_type);

  // The security origin of the loaded content (Phase 10 M1): the tuple of the
  // final URL's scheme/host/port, "null" for non-URL content.  This is the
  // basis for the Same-Origin Policy (enforcement is future work).
  // The assignment is guarded by the controller mutex: the GUI reads snapshots
  // under the same lock (see ToSnapshot), so every Tab field write must be
  // locked even on the worker thread.
  const auto parsed = url::Url::Parse(final_url);
  const std::string origin = parsed.has_value()
                                 ? security::Origin::FromUrl(parsed.value()).Serialize()
                                 : std::string("null");
  {
    std::lock_guard<std::mutex> lock(mutex_);
    tab.origin = origin;
  }

  const bool is_image = ct.find("image/") != std::string::npos || neko::image::IsPng(bytes) ||
                        neko::image::IsJpeg(bytes);
  const bool is_pdf = ct.find("pdf") != std::string::npos || neko::pdf::IsPdf(bytes);
  const bool is_audio = ct.find("audio/") != std::string::npos || neko::media::IsWav(bytes);
  const bool is_text = ct.find("text/") != std::string::npos;
  const bool is_html = ct.find("html") != std::string::npos ||
                       ct.find("xml") != std::string::npos ||
                       (ct.empty() && !is_image && !is_pdf && !is_audio && LooksLikeHtml(bytes));

  if (is_html) {
    // Renderer-process mode (ADR 0016 M2): the document is parsed, styled,
    // laid out, painted and scripted in a child process.  The browser fetched
    // it (cookies are browser-side) and ships the bytes over the session.
    if (renderer_.enabled) {
      LoadHtmlInRenderer(tab, bytes, content_type, final_url, origin);
      return;
    }
    // The worker owns the live page, including after first paint.
    auto new_page = MakeBrowserPage();
    // The HTTP Content-Type charset (if any) is the sniffing algorithm's
    // transport-layer hint; the BOM and <meta charset> still take precedence
    // inside Page::LoadHtml.
    const std::optional<base::encoding::Charset> http_charset =
        base::encoding::CharsetFromHttpHeader(content_type);
    auto r = new_page->LoadHtml(bytes, http_charset.value_or(base::encoding::Charset::kUnknown));
    if (!r) {
      std::lock_guard<std::mutex> lock(mutex_);
      tab.content_type = ContentType::kError;
      tab.error = std::make_shared<std::string>("HTML parse error: " + r.error().message());
      tab.title = "Parse error";
      return;
    }
    // The page's own site: these are subresource requests initiated by it.
    RequestContext subresource_context;
    if (const base::Result<url::Url> page_url = url::Url::Parse(final_url); page_url.has_value()) {
      subresource_context.initiator_site = security::SiteForCookies(page_url.value());
    }
    const auto fetch_subresource = [this, subresource_context](const url::Url& resource_url,
                                                               std::string_view,
                                                               const RequestContext&) {
      const storage::CookieSameSiteContext same_site{
          /*cross_site=*/!subresource_context.initiator_site.empty() &&
              security::SiteForCookies(resource_url) != subresource_context.initiator_site,
          /*top_level_navigation=*/false};
      return fetch_(
          resource_url, CookieHeader(resource_url, NowUnix(), same_site), subresource_context);
    };
    // Fetch and apply the page's external <link rel=stylesheet> sheets before
    // scripts run, so scripts see the fully styled cascade.
    FetchExternalStylesheets(*new_page, final_url, fetch_subresource, *pool_);
    if (!FindTab(tab.id)) {
      return; // closed while waiting for resources
    }
    // Everything the first frame must already show, applied before it is
    // painted: the tab's zoom (a zoomed tab keeps it across navigations), a saved
    // login filled into the form (so the user does not see empty fields fill in
    // afterwards) and the previous document's find state dropped (its highlight
    // would otherwise be drawn over the new page until the load finishes).
    // Autofocus stays after the scripts: it dispatches focus events, and a script
    // that focuses during the load must win.
    if (tab.zoom != 1.0F) {
      new_page->SetUserZoom(tab.zoom);
    }
    AutofillLoginForms(*new_page, origin);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      tab.find_query.clear();
      tab.find_matches.clear();
      tab.find_index = -1;
      tab.find_match = renderer::FindMatch{};
      tab.find_match_count = 0;
      // A scroll owed to the *previous* document must not fire in this one.
      tab.scroll_event_pending = false;
    }
    // First contentful paint: publish and paint the styled document now, before
    // the page's scripts run.  A heavy bundle (bilibili.com: 2.4 s of script
    // execution, 17 MB of payload) used to keep the tab blank for that whole
    // time; browsers paint progressively and repaint as scripts and
    // subresources arrive, which is what the pump does for the rest of the
    // load.  The document published here is complete except for what scripts
    // add -- and if a script navigates instead (baidu.com's anti-bot redirect),
    // the frame is replaced like any other intermediate paint.
    PublishFirstPaint(tab, new_page, final_url);
    const ScriptFetcher fetch_script = [this](const url::Url& script_url,
                                              const RequestContext& context) {
      storage::CookieSameSiteContext same_site;
      same_site.cross_site = !context.initiator_site.empty() &&
                             security::SiteForCookies(script_url) != context.initiator_site;
      const auto cookie =
          context.send_credentials ? CookieHeader(script_url, NowUnix(), same_site) : std::string();
      auto result = fetch_(script_url, cookie, context);
      if (result && context.single_hop && context.send_credentials &&
          (result.value().final_url.empty() ||
           result.value().final_url == script_url.Serialize())) {
        for (const auto& header : result.value().headers) {
          if (base::AsciiEqualsIgnoreCase(header.name, "set-cookie"))
            cookies_.SetCookieFromHeader(script_url, header.value, NowUnix());
        }
      }
      return result;
    };
    FinishHtml(tab, new_page, final_url, fetch_subresource, fetch_script, std::move(post));
    return;
  }

  if (is_image) {
    // An animated GIF navigated to directly plays like any other image in a
    // browser: decode every frame and let the frame clock advance the display.
    std::shared_ptr<image::GifAnimation> animation;
    if (image::IsGif(bytes)) {
      auto decoded_animation = image::DecodeGifAnimation(bytes);
      if (decoded_animation.has_value() && decoded_animation.value().frames.size() > 1) {
        animation = std::make_shared<image::GifAnimation>(std::move(decoded_animation.value()));
      }
    }
    image::Image decoded;
    if (animation != nullptr) {
      decoded.width = animation->width;
      decoded.height = animation->height;
      decoded.rgba = animation->frames[0].rgba;
    } else {
      // Direct SVG navigation: decode with the tab's font stack so <text>
      // draws.  (A single-frame GIF falls through here.)
      const image::SvgTextShaper shaper =
          tab.page != nullptr ? tab.page->MakeSvgTextShaper() : image::SvgTextShaper{};
      auto result = neko::image::DecodeImage(bytes, shaper);
      if (!result) {
        std::lock_guard<std::mutex> lock(mutex_);
        tab.content_type = ContentType::kError;
        tab.error =
            std::make_shared<std::string>("image decode error: " + result.error().message());
        tab.title = "Image error";
        return;
      }
      decoded = std::move(result.value());
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      tab.content_type = ContentType::kImage;
      tab.image = std::make_shared<image::Image>(std::move(decoded));
      tab.gif_animation = std::move(animation);
      tab.gif_frame = 0;
      tab.gif_loops = 0;
      tab.gif_finished = false;
      // Playback starts when the image is published (not on the first pump):
      // the first frame's delay must elapse in real time.
      tab.gif_started = true;
      tab.gif_start_ms = static_cast<double>(NowMillis());
      tab.image_frame = 0;
      tab.title = final_url;
    }
    RecordVisit(final_url, tab.title);
    return;
  }

  if (is_pdf) {
    auto pdf_result = neko::pdf::ExtractText(bytes);
    if (!pdf_result) {
      std::lock_guard<std::mutex> lock(mutex_);
      tab.content_type = ContentType::kError;
      tab.error = std::make_shared<std::string>("pdf error: " + pdf_result.error().message());
      tab.title = "PDF error";
      return;
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      tab.content_type = ContentType::kPdf;
      tab.pdf = std::make_shared<pdf::PdfDocument>(std::move(pdf_result.value()));
      tab.title = tab.pdf->title.empty() ? final_url : tab.pdf->title;
    }
    RecordVisit(final_url, tab.title);
    return;
  }

  if (is_audio) {
    auto decoded = neko::media::DecodeWav(bytes);
    if (!decoded) {
      std::lock_guard<std::mutex> lock(mutex_);
      tab.content_type = ContentType::kError;
      tab.error = std::make_shared<std::string>("audio decode error: " + decoded.error().message());
      tab.title = "Audio error";
      return;
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      tab.content_type = ContentType::kAudio;
      tab.audio = std::make_shared<media::AudioData>(std::move(decoded.value()));
      tab.title = final_url;
    }
    RecordVisit(final_url, tab.title);
    return;
  }

  if (is_text) {
    // Decode legacy-encoded text (e.g. GBK) into UTF-8 so the viewer shows
    // readable text instead of mojibake.
    const std::optional<base::encoding::Charset> charset =
        base::encoding::CharsetFromHttpHeader(content_type);
    const std::string utf8 =
        base::encoding::DecodeToUtf8(bytes, charset.value_or(base::encoding::Charset::kUtf8));
    {
      std::lock_guard<std::mutex> lock(mutex_);
      tab.content_type = ContentType::kText;
      tab.raw_text = std::make_shared<std::string>(utf8);
      tab.title = final_url;
    }
    RecordVisit(final_url, tab.title);
    return;
  }

  // Unknown binary content.
  {
    std::lock_guard<std::mutex> lock(mutex_);
    tab.content_type = ContentType::kOther;
    tab.raw_text = std::make_shared<std::string>(bytes);
    tab.title = final_url;
  }
  RecordVisit(final_url, tab.title);
}

void BrowserController::RecordVisit(const std::string& url, const std::string& title)
{
  history_.RecordVisit(url, title, NowUnix());
}

void BrowserController::FinishHtml(Tab& tab,
                                   std::shared_ptr<renderer::Page> new_page,
                                   const std::string& final_url,
                                   const FetchFn& fetch_subresource,
                                   const ScriptFetcher& fetch_script,
                                   PostToWorker post)
{
  // Keep the page alive through any synchronous script navigation.
  auto document_lock = new_page->AcquireDomLock();
  const bool after_load = !tab.loading && !tab.pending_scripts.dynamic.empty();
  if (tab.pending_scripts.resume || after_load) {
    // A body can insert another script. A deque keeps the current element
    // stable, and each inserted body has its own wake-up.
    auto& dynamic = tab.pending_scripts.dynamic;
    const auto count = dynamic.size();
    for (std::size_t i = 0; i < count; ++i) {
      if (!dynamic.front()(*tab.script_runtime))
        break;
      dynamic.pop_front();
    }
    if (tab.pending_scripts.resume && tab.pending_scripts.resume())
      tab.pending_scripts.resume = {};
  } else {
    if (post) {
      // Each completed resource wakes the owner. Never pass page pointers,
      // runtime state, or a suspended script loop to a pool thread.
      tab.pending_scripts.notify = [this,
                                    id = tab.id,
                                    generation = tab.navigation_generation,
                                    final_url,
                                    post = std::move(post),
                                    fetch_subresource,
                                    fetch_script] {
        post([this, id, generation, final_url, fetch_subresource, fetch_script] {
          Tab* current = FindTab(id);
          if (!current || current->navigation_generation != generation ||
              (!current->pending_scripts.resume && current->pending_scripts.dynamic.empty()))
            return;
          NavigationDepthGuard guard(20);
          FinishHtml(*current, current->page, final_url, fetch_subresource, fetch_script, {});
          std::lock_guard<std::mutex> lock(mutex_);
          current->loading = static_cast<bool>(current->pending_scripts.resume);
        });
      };
    }
    // Phase 8 M2: execute the page's <script> elements (inline text and
    // external src=) with DOM bindings, fetching external scripts through the
    // same fetch path (with cookies).  Scripts may mutate the DOM;
    // RunPageScripts re-applies styles inside.  Console output from scripts
    // goes to DevTools' console log.  Phase 8 M3: the page's JS also gets
    // localStorage (scoped to the page origin) and fetch.
    browser::PageScriptServices services;
    services.local_storage = &local_storage_;
    // window.sessionStorage is tab-scoped: values survive navigation within
    // this tab and vanish when it is closed (WHATWG HTML 7.1).
    services.session_storage = &tab.session_storage;
    services.indexed_db = &indexed_db_;
    services.cookies = &cookies_;
    services.origin = tab.origin;
    // Seed the script-visible session history (window.history) with the loaded
    // URL; the page's pushState/replaceState extend it.  Worker-thread only.
    tab.script_history = {final_url};
    tab.script_history_index = 0;
    services.script_history = &tab.script_history;
    services.script_history_index = &tab.script_history_index;
    // Scroll bridging: the tab's offset is read live (window.scrollY) and a
    // script-requested scroll bumps the GUI-visible latch for the WebView to
    // apply to its scroll bar.  [this] and &tab are worker-thread only.
    services.scroll_offset_y = &tab.scroll_offset_y;
    services.set_scroll_request = [this, &tab](int, float y) { SetTabScrollRequest(tab.id, y); };
    // Focus control (WHATWG HTML §6.6): Element.focus()/blur(),
    // document.activeElement and document.hasFocus() go through the browser's
    // focus state -- the same machinery clicks, Tab and autofocus use.  The
    // page may be replaced by a navigation, so these callbacks target
    // |new_page| explicitly; a script may focus during the load, and
    // ApplyAutofocus below then leaves that focus alone.  They never dispatch
    // the focus events themselves: the binder that called focus() runs the UI
    // Events sequence, so handlers fire in the calling realm.  [&tab] and
    // |new_page| are worker-thread only, like the binder they outlive.
    services.focus_element = [&tab, new_page](dom::Element& element) {
      if (!CanFocus(element, new_page.get())) {
        return false;
      }
      if (tab.focused_element != &element) {
        SetFocusState(&tab, &element, new_page.get());
        // Script focus behaves like keyboard focus: a text control's contents
        // are selected (browsers' focus()/select() behavior).
        FocusTextControlSelection(element, /*select_contents=*/true);
      }
      return true;
    };
    services.blur_element = [&tab, new_page](dom::Element& element) {
      if (tab.focused_element != &element) {
        return false;
      }
      SetFocusState(&tab, nullptr, new_page.get());
      return true;
    };
    services.active_element = [&tab, new_page]() -> dom::Element* {
      const dom::Document* document = new_page->document();
      if (tab.focused_element == nullptr || document == nullptr ||
          !IsInDocument(*tab.focused_element, *document)) {
        return nullptr;
      }
      return tab.focused_element;
    };
    services.has_focus = [this, &tab]() { return ActiveTab() == &tab; };
    // The navigation request lives in the tab (stable address): the runtime's
    // callback keeps writing into it when a timer navigates later.
    tab.pending_script_navigation = {};
    tab.pending_form_submission = {};
    // The runtime's location callbacks keep this handle alive; alias the tab's
    // storage (owned by the tab, which outlives the runtime) instead of
    // handing out a bare pointer.
    std::shared_ptr<ScriptRequestedNavigation> nav_recorder(&tab.pending_script_navigation,
                                                            [](ScriptRequestedNavigation*) {});
    tab.script_runtime = RunPageScripts(
        *new_page,
        final_url,
        fetch_script,
        [this](std::string_view level, std::string_view text) { LogConsole(level, text); },
        pool(),
        services,
        std::move(nav_recorder),
        /*timings=*/nullptr,
        &tab.pending_form_submission,
        &tab.pending_scripts);
  }

  if (!FindTab(tab.id)) {
    return; // closed while waiting for resources
  }
  // A script can submit a form before the load completes. Handle it
  // before resuming parser scripts or committing the final document.
  if (tab.pending_form_submission.form != nullptr) {
    const ScriptRequestedFormSubmission request = tab.pending_form_submission;
    tab.pending_form_submission = {};
    const bool navigated = RunFormSubmission(tab, *new_page, final_url, request);
    if (navigated) {
      return;
    }
  }

  // A script may have requested a navigation (window.location.href=,
  // assign()/replace(), or reload()) — e.g. Baidu's anti-bot page replaces
  // the URL.  Act on it instead of publishing the script's own document;
  // the requested navigation is already resolved to an absolute URL.
  const std::string requested_url = tab.pending_script_navigation.url;
  const bool requested_reload = tab.pending_script_navigation.is_reload;
  tab.pending_script_navigation = {};
  if (!requested_url.empty()) {
    document_lock.unlock();
    NavigateToUrl(tab, requested_url);
    return;
  }
  if (requested_reload && !tab.url.empty()) {
    document_lock.unlock();
    NavigateToUrl(tab, tab.url);
    return;
  }

  if (after_load) {
    RefreshTabTitle(tab);
    const bool style_changed = ReflectScriptStyleMutations(tab);
    const bool dom_changed = tab.script_runtime->TakeDomDirty();
    if (style_changed || dom_changed)
      SchedulePendingImageFetch(tab);
    tab.frame_dirty = true;
    RepaintNow(tab.id);
    return;
  }
  if (tab.pending_scripts.resume) {
    RefreshTabTitle(tab);
    tab.frame_dirty = true;
    return;
  }

  // Autofocus processing (HTML §6.6.1) runs once the document has loaded and
  // after every navigation decision was taken; a script that focused another
  // element during the load wins (ApplyAutofocus checks the tab state).
  ApplyAutofocus(tab, *new_page);

  // Publish first so the UI paints text immediately; <img>/<video>
  // subresources load on the pool afterwards and pop in through the
  // page-version invalidation + periodic refresh (a single failing CDN
  // request used to block first paint for its whole connect timeout).
  std::string title = new_page->document()->Title();
  if (title.empty())
    title = final_url;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    tab.content_type = ContentType::kHtml;
    tab.page = new_page; // shared: the background task keeps it alive
    // A fresh document must produce a fresh viewport frame (ADR 0020).
    tab.frame_dirty = true;
    tab.title = std::move(title);
    // Reflect a script history.pushState/replaceState in the address bar.
    // Only when the page actually pushed/replaced (the ended-on entry differs
    // from the loaded URL): otherwise leave the controller's own tab.url
    // (e.g. a bare file path) untouched.
    if (!tab.script_history.empty() && tab.script_history_index < tab.script_history.size() &&
        tab.script_history[tab.script_history_index] != final_url) {
      tab.url = tab.script_history[tab.script_history_index];
    }
  }
  document_lock.unlock();
  RecordVisit(final_url, tab.title);

  // The three independent loaders can outlive the tab and each other.
  // Share one immutable copy of the request context across their jobs.
  if (pool_->thread_count() >= 2) {
    const auto fetch = std::make_shared<const FetchFn>(fetch_subresource);
    if (pool_->thread_count() >= 4) {
      pool_->Post([page = new_page, final_url, fetch, &pool = *pool_] {
        FetchWebFonts(*page, final_url, *fetch, pool);
      });
      pool_->Post([page = new_page, final_url, fetch, &pool = *pool_] {
        FetchPageImages(*page, final_url, *fetch, pool);
      });
      pool_->Post([page = std::move(new_page), final_url, fetch, &pool = *pool_] {
        FetchPageVideos(*page, final_url, *fetch, pool);
      });
    } else {
      // Leave room for the loaders' per-URL requests in a small pool.
      pool_->Post([page = std::move(new_page), final_url, fetch, &pool = *pool_] {
        FetchWebFonts(*page, final_url, *fetch, pool);
        FetchPageImages(*page, final_url, *fetch, pool);
        FetchPageVideos(*page, final_url, *fetch, pool);
      });
    }
  } else {
    // Single-worker pool: decoding inside a pool task would deadlock on
    // its own futures — keep the old inline path.
    FetchPageImages(*new_page, final_url, fetch_subresource, *pool_);
    FetchPageVideos(*new_page, final_url, fetch_subresource, *pool_);
  }
}

} // namespace neko::browser
