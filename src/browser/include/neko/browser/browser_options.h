#pragma once

#include "neko/base/logging.h"

#include <optional>
#include <string>

namespace neko::browser {

// Parsed command-line options for the browser executable.
//
// Phase 0 honors the flags syntactically; navigation/rendering options are
// reported as NOT IMPLEMENTED by main() until their owning phases land.
struct BrowserOptions
{
  // URL requested via --url or as a positional argument.
  std::optional<std::string> url;
  // --headless: run without a GUI (engine-only mode).
  bool headless = false;
  // --dump-dom: print the DOM after load (requires Phase 3).
  bool dump_dom = false;
  // --screenshot <path>: render and write a screenshot (requires Phase 6).
  std::optional<std::string> screenshot_path;
  // --profile <dir>: browser profile directory.
  std::optional<std::string> profile_name;
  // --disable-gpu: force software rendering.
  bool disable_gpu = false;
  // --renderer-process: load pages through an out-of-process renderer child
  // (ADR 0016 M1; headless CLI only for now).
  bool renderer_process = false;
  // --renderer-child: internal mode — run as a renderer child serving
  // LoadRequest frames on stdin/stdout (spawned by RendererHost).
  bool renderer_child = false;
  // --renderer-session: internal mode — serve a live renderer session on
  // stdin/stdout (ADR 0016 M2; spawned by RendererSession).
  bool renderer_session = false;
  // --network-process: fetch top-level documents through an out-of-process
  // network child (ADR 0016 M3a; headless CLI).
  bool network_process = false;
  // --network-child: internal mode — serve network requests on stdin/stdout
  // (spawned by NetworkSession).
  bool network_child = false;
  // --perf-report: print one machine-readable JSON line of load counters and
  // phase timings (see perf_report.h and docs/development/perf-baselines.md).
  bool perf_report = false;
  // --raf-per-turn <n>: cap requestAnimationFrame callbacks served per pump turn
  // (0 = unlimited).  A measurement knob: it exists so the budget can be A/B'd on
  // the same page instead of being a constant nobody can vary.  Unset means the
  // engine default (javascript::DomBinder's), which is what the GUI uses.
  std::optional<std::size_t> raf_per_turn;
  // --viewport-width <px> / --viewport-height <px>: the layout viewport the
  // headless renderer uses (screenshot canvas, --renderer-process child and
  // --eval-page geometry).  Defaults are the engine's historical 800x600.
  // A real desktop window is wider, and many desktop sites declare a ~1200px
  // min-width: at 800 they lay out wider than the screenshot canvas and the
  // right-hand part of the page is simply not in the image (jd.com, taobao).
  int viewport_width = 800;
  int viewport_height = 600;
  // --verbose / --log-level <level>.
  base::LogLevel log_level = base::LogLevel::kInfo;

  // Storage / content commands.
  bool dump_history = false;                   // print the browsing history
  bool dump_bookmarks = false;                 // print bookmarks
  bool show_cookies = false;                   // print stored cookies
  std::optional<std::string> download_url;     // --download <url>
  std::optional<std::string> download_dir;     // --download-dir <dir>
  std::optional<std::string> extract_pdf_path; // --extract-pdf <file>
  // PDF page rendering (with --extract-pdf): write the rasterized page as a
  // binary PPM.
  std::optional<std::string> pdf_render_out;  // --pdf-render-out <path>
  int pdf_page = 0;                           // --pdf-page <n> (0-based)
  float pdf_scale = 1.0f;                     // --pdf-scale <f> (1 = 72 dpi)
  std::optional<std::string> audio_info_path; // --audio-info <file>
  std::optional<std::string> image_info_path; // --image-info <file>
  std::optional<std::string> image_out_ppm;   // --image-out <path>
  std::optional<std::string> video_info_path; // --video-info <file>
  std::optional<std::string> video_out_ppm;   // --video-out <path> (first frame)
  // --eval <script>: evaluate a JavaScript expression (QuickJS runtime).
  std::optional<std::string> eval_script;
  // --eval-page <script>: evaluate a script in the loaded page's JavaScript
  // context (element APIs, page globals).  Needs --url and a page whose
  // scripts are enabled.
  std::optional<std::string> eval_page_script;
};

struct ParseResult
{
  enum class Action
  {
    kRun,
    kHelp,
    kVersion,
    kError
  };

  Action action = Action::kRun;
  std::string error_message;
  BrowserOptions options;
};

// Parses argc/argv.  Never throws; failures are reported via Action::kError.
ParseResult ParseCommandLine(int argc, char** argv);

std::string UsageText();

} // namespace neko::browser
