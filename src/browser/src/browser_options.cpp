#include "neko/browser/browser_options.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace neko::browser {

std::string UsageText()
{
  return "Usage: neko-browser [options] [url]\n"
         "\n"
         "A from-scratch, cross-platform browser engine (Phase 0 bootstrap).\n"
         "\n"
         "Options:\n"
         "  -h, --help                 Show this help and exit.\n"
         "  -v, --version              Print version information and exit.\n"
         "      --headless             Run without a GUI (engine-only mode).\n"
         "      --url <url>            URL to navigate to.\n"
         "      --dump-dom             Dump the DOM after load (requires Phase 3).\n"
         "      --raf-per-turn <n>      Cap requestAnimationFrame callbacks per pump\n"
         "                            turn (0 = unlimited; default: engine value).\n"
         "      --viewport-width <px>   Layout viewport width for headless rendering\n"
         "                            (default 800).\n"
         "      --viewport-height <px>  Layout viewport height for headless rendering\n"
         "                            (default 600).\n"
         "      --perf-report           Print one JSON line of load counters and\n"
         "                            phase timings (docs/development/perf-baselines.md).\n"
         "      --screenshot <path>    Render a screenshot to <path> (requires Phase 6).\n"
         "      --dump-history         Print the browsing history.\n"
         "      --dump-bookmarks       Print the bookmarks.\n"
         "      --show-cookies         Print the stored cookies.\n"
         "      --download <url>       Download a URL to the download directory.\n"
         "      --download-dir <dir>   Download directory (default: <profile>/downloads).\n"
         "      --extract-pdf <file>   Extract text from a PDF; with --pdf-render-out,\n"
         "                            rasterize a page to PPM.\n"
         "      --audio-info <file>    Print WAV metadata.\n"
         "      --image-info <file>    Decode an image; optionally write PPM via --image-out.\n"
         "      --video-info <file>    Decode a video (FFmpeg); print container/codec/metadata.\n"
         "      --video-out <file>     With --video-info: write the first frame as PPM.\n"
         "      --eval <script>         Evaluate a JavaScript expression.\n"
         "      --eval-page <script>    Evaluate a script in the loaded page's\n"
         "                            JavaScript context (with --url).\n"
         "      --profile <dir>        Browser profile directory.\n"
         "      --disable-gpu          Force software rendering.\n"
         "      --renderer-process    Load pages through an out-of-process renderer\n"
         "                            child (ADR 0016 M1; headless CLI).\n"
         "      --renderer-child      Internal: serve renderer protocol on\n"
         "                            stdin/stdout (spawned by --renderer-process).\n"
         "      --renderer-session    Internal: serve a live renderer session on\n"
         "                            stdin/stdout (spawned by the GUI in\n"
         "                            --renderer-process mode).\n"
         "      --network-process     Fetch top-level documents through an\n"
         "                            out-of-process network child (ADR 0016 M3a).\n"
         "      --network-child       Internal: serve network requests on\n"
         "                            stdin/stdout (spawned by --network-process).\n"
         "      --verbose              Enable debug logging.\n"
         "      --log-level <level>    One of trace, debug, info, warning, error, fatal.\n"
         "\n"
         "Phase 6 status: http:// fetching, HTML parsing, styling, layout and\n"
         "software rendering are implemented; the GUI is not yet available.\n";
}

namespace {

// Upper bound for --viewport-width/--viewport-height: a rasterizer buffer at
// 16384 px wide still fits comfortably (16384 * 4096 * 4 ~ 256 MiB per band)
// while rejecting nonsense that would only fail later in the allocator.
constexpr long long kMaxViewportDimension = 16384;

} // namespace

ParseResult ParseCommandLine(int argc, char** argv)
{
  ParseResult result;
  const std::vector<std::string_view> args(argv + 1, argv + argc);

  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string_view arg = args[i];

    if (arg == "-h" || arg == "--help") {
      result.action = ParseResult::Action::kHelp;
      return result;
    }
    if (arg == "-v" || arg == "--version") {
      result.action = ParseResult::Action::kVersion;
      return result;
    }
    if (arg == "--headless") {
      result.options.headless = true;
      continue;
    }
    if (arg == "--dump-dom") {
      result.options.dump_dom = true;
      continue;
    }
    if (arg == "--disable-gpu") {
      result.options.disable_gpu = true;
      continue;
    }
    if (arg == "--renderer-process") {
      result.options.renderer_process = true;
      continue;
    }
    if (arg == "--renderer-child") {
      result.options.renderer_child = true;
      continue;
    }
    if (arg == "--renderer-session") {
      result.options.renderer_session = true;
      continue;
    }
    if (arg == "--network-process") {
      result.options.network_process = true;
      continue;
    }
    if (arg == "--network-child") {
      result.options.network_child = true;
      continue;
    }
    if (arg == "--raf-per-turn") {
      if (i + 1 >= args.size()) {
        result.action = ParseResult::Action::kError;
        result.error_message = "--raf-per-turn requires a value";
        return result;
      }
      try {
        const long long value = std::stoll(std::string(args[++i]));
        if (value < 0) {
          result.action = ParseResult::Action::kError;
          result.error_message = "--raf-per-turn must be >= 0";
          return result;
        }
        result.options.raf_per_turn = static_cast<std::size_t>(value);
      } catch (const std::exception&) {
        result.action = ParseResult::Action::kError;
        result.error_message = "--raf-per-turn requires a number";
        return result;
      }
      continue;
    }
    if (arg == "--viewport-width" || arg == "--viewport-height") {
      const bool wants_width = arg == "--viewport-width";
      if (i + 1 >= args.size()) {
        result.action = ParseResult::Action::kError;
        result.error_message = std::string(arg) + " requires a value";
        return result;
      }
      int value = 0;
      try {
        const long long parsed = std::stoll(std::string(args[++i]));
        if (parsed < 1 || parsed > kMaxViewportDimension) {
          result.action = ParseResult::Action::kError;
          result.error_message =
              std::string(arg) + " must be between 1 and " + std::to_string(kMaxViewportDimension);
          return result;
        }
        value = static_cast<int>(parsed);
      } catch (const std::exception&) {
        result.action = ParseResult::Action::kError;
        result.error_message = std::string(arg) + " requires a number";
        return result;
      }
      if (wants_width) {
        result.options.viewport_width = value;
      } else {
        result.options.viewport_height = value;
      }
      continue;
    }
    if (arg == "--perf-report") {
      result.options.perf_report = true;
      continue;
    }
    if (arg == "--verbose") {
      result.options.log_level = base::LogLevel::kDebug;
      continue;
    }
    if (arg == "--url") {
      if (i + 1 >= args.size()) {
        result.action = ParseResult::Action::kError;
        result.error_message = "option '--url' requires an argument";
        return result;
      }
      result.options.url = std::string(args[++i]);
      continue;
    }
    if (arg == "--screenshot") {
      if (i + 1 >= args.size()) {
        result.action = ParseResult::Action::kError;
        result.error_message = "option '--screenshot' requires an argument";
        return result;
      }
      result.options.screenshot_path = std::string(args[++i]);
      continue;
    }
    if (arg == "--dump-history") {
      result.options.dump_history = true;
      continue;
    }
    if (arg == "--dump-bookmarks") {
      result.options.dump_bookmarks = true;
      continue;
    }
    if (arg == "--show-cookies") {
      result.options.show_cookies = true;
      continue;
    }
    if (arg == "--download") {
      if (i + 1 >= args.size()) {
        result.action = ParseResult::Action::kError;
        result.error_message = "option '--download' requires an argument";
        return result;
      }
      result.options.download_url = std::string(args[++i]);
      continue;
    }
    if (arg == "--download-dir") {
      if (i + 1 >= args.size()) {
        result.action = ParseResult::Action::kError;
        result.error_message = "option '--download-dir' requires an argument";
        return result;
      }
      result.options.download_dir = std::string(args[++i]);
      continue;
    }
    if (arg == "--extract-pdf") {
      if (i + 1 >= args.size()) {
        result.action = ParseResult::Action::kError;
        result.error_message = "option '--extract-pdf' requires an argument";
        return result;
      }
      result.options.extract_pdf_path = std::string(args[++i]);
      continue;
    }
    if (arg == "--pdf-render-out") {
      if (i + 1 >= args.size()) {
        result.action = ParseResult::Action::kError;
        result.error_message = "option '--pdf-render-out' requires an argument";
        return result;
      }
      result.options.pdf_render_out = std::string(args[++i]);
      continue;
    }
    if (arg == "--pdf-page") {
      if (i + 1 >= args.size()) {
        result.action = ParseResult::Action::kError;
        result.error_message = "option '--pdf-page' requires an argument";
        return result;
      }
      result.options.pdf_page = std::atoi(std::string(args[++i]).c_str());
      continue;
    }
    if (arg == "--pdf-scale") {
      if (i + 1 >= args.size()) {
        result.action = ParseResult::Action::kError;
        result.error_message = "option '--pdf-scale' requires an argument";
        return result;
      }
      result.options.pdf_scale = static_cast<float>(std::atof(std::string(args[++i]).c_str()));
      continue;
    }
    if (arg == "--audio-info") {
      if (i + 1 >= args.size()) {
        result.action = ParseResult::Action::kError;
        result.error_message = "option '--audio-info' requires an argument";
        return result;
      }
      result.options.audio_info_path = std::string(args[++i]);
      continue;
    }
    if (arg == "--image-info") {
      if (i + 1 >= args.size()) {
        result.action = ParseResult::Action::kError;
        result.error_message = "option '--image-info' requires an argument";
        return result;
      }
      result.options.image_info_path = std::string(args[++i]);
      continue;
    }
    if (arg == "--image-out") {
      if (i + 1 >= args.size()) {
        result.action = ParseResult::Action::kError;
        result.error_message = "option '--image-out' requires an argument";
        return result;
      }
      result.options.image_out_ppm = std::string(args[++i]);
      continue;
    }
    if (arg == "--video-info") {
      if (i + 1 >= args.size()) {
        result.action = ParseResult::Action::kError;
        result.error_message = "option '--video-info' requires an argument";
        return result;
      }
      result.options.video_info_path = std::string(args[++i]);
      continue;
    }
    if (arg == "--video-out") {
      if (i + 1 >= args.size()) {
        result.action = ParseResult::Action::kError;
        result.error_message = "option '--video-out' requires an argument";
        return result;
      }
      result.options.video_out_ppm = std::string(args[++i]);
      continue;
    }
    if (arg == "--eval") {
      if (i + 1 >= args.size()) {
        result.action = ParseResult::Action::kError;
        result.error_message = "option '--eval' requires an argument";
        return result;
      }
      result.options.eval_script = std::string(args[++i]);
      continue;
    }
    if (arg == "--eval-page") {
      if (i + 1 >= args.size()) {
        result.action = ParseResult::Action::kError;
        result.error_message = "option '--eval-page' requires an argument";
        return result;
      }
      result.options.eval_page_script = std::string(args[++i]);
      continue;
    }
    if (arg == "--profile") {
      if (i + 1 >= args.size()) {
        result.action = ParseResult::Action::kError;
        result.error_message = "option '--profile' requires an argument";
        return result;
      }
      result.options.profile_name = std::string(args[++i]);
      continue;
    }
    if (arg == "--log-level") {
      if (i + 1 >= args.size()) {
        result.action = ParseResult::Action::kError;
        result.error_message = "option '--log-level' requires an argument";
        return result;
      }
      base::LogLevel level = base::LogLevel::kInfo;
      if (!base::ParseLogLevel(args[++i], level)) {
        result.action = ParseResult::Action::kError;
        result.error_message = "invalid log level: " + std::string(args[i]);
        return result;
      }
      result.options.log_level = level;
      continue;
    }
    if (arg == "--") {
      // Everything after "--" is treated as a positional URL.
      if (i + 1 < args.size()) {
        result.options.url = std::string(args[i + 1]);
      }
      return result;
    }
    if (!arg.empty() && arg[0] == '-') {
      result.action = ParseResult::Action::kError;
      result.error_message = "unknown option: " + std::string(arg);
      return result;
    }
    if (!result.options.url.has_value()) {
      result.options.url = std::string(arg);
    } else {
      result.action = ParseResult::Action::kError;
      result.error_message = "unexpected extra argument: " + std::string(arg);
      return result;
    }
  }

  return result;
}

} // namespace neko::browser
