#include "neko/browser/browser_options.h"

#include <gtest/gtest.h>
#include <string>
#include <vector>

namespace neko::browser {
namespace {

inline constexpr char kProgramName[] = "neko-browser";

// Builds a real argv layout: argv[0] is the program name and argc includes it,
// exactly like main() receives it.
std::vector<char*> ToArgv(std::vector<std::string>& args)
{
  std::vector<char*> argv;
  argv.reserve(args.size() + 1);
  argv.push_back(const_cast<char*>(kProgramName));
  for (std::string& s : args) {
    argv.push_back(s.data());
  }
  return argv;
}

ParseResult Parse(std::vector<std::string> args)
{
  std::vector<char*> argv = ToArgv(args);
  return ParseCommandLine(static_cast<int>(argv.size()), argv.data());
}

TEST(OptionsTest, VersionAction)
{
  const ParseResult r = Parse({"--version"});
  EXPECT_EQ(r.action, ParseResult::Action::kVersion);
}

TEST(OptionsTest, VersionShortFlag)
{
  const ParseResult r = Parse({"-v"});
  EXPECT_EQ(r.action, ParseResult::Action::kVersion);
}

TEST(OptionsTest, HelpAction)
{
  const ParseResult r = Parse({"--help"});
  EXPECT_EQ(r.action, ParseResult::Action::kHelp);
}

TEST(OptionsTest, HelpShortFlag)
{
  const ParseResult r = Parse({"-h"});
  EXPECT_EQ(r.action, ParseResult::Action::kHelp);
}

TEST(OptionsTest, UrlFlag)
{
  const ParseResult r = Parse({"--url", "https://example.com"});
  EXPECT_EQ(r.action, ParseResult::Action::kRun);
  ASSERT_TRUE(r.options.url.has_value());
  EXPECT_EQ(r.options.url.value(), "https://example.com");
}

TEST(OptionsTest, PositionalUrl)
{
  const ParseResult r = Parse({"https://example.com"});
  EXPECT_EQ(r.action, ParseResult::Action::kRun);
  ASSERT_TRUE(r.options.url.has_value());
  EXPECT_EQ(r.options.url.value(), "https://example.com");
}

TEST(OptionsTest, DoubleDashPrefixUrl)
{
  const ParseResult r = Parse({"--", "https://example.com"});
  EXPECT_EQ(r.action, ParseResult::Action::kRun);
  ASSERT_TRUE(r.options.url.has_value());
  EXPECT_EQ(r.options.url.value(), "https://example.com");
}

TEST(OptionsTest, HeadlessFlag)
{
  const ParseResult r = Parse({"--headless"});
  EXPECT_TRUE(r.options.headless);
}

TEST(OptionsTest, DumpDomFlag)
{
  const ParseResult r = Parse({"--dump-dom"});
  EXPECT_TRUE(r.options.dump_dom);
}

// --perf-report is the committed measurement surface: it must parse, and it
// must default to off (a stray JSON line on stdout would break --dump-dom
// consumers that do not ask for it).
TEST(OptionsTest, PerfReportFlag)
{
  EXPECT_FALSE(Parse({"--dump-dom"}).options.perf_report);
  const ParseResult r = Parse({"--dump-dom", "--perf-report"});
  EXPECT_TRUE(r.options.perf_report);
  EXPECT_TRUE(r.options.dump_dom);
}

// --raf-per-turn is the knob that makes the rAF budget measurable (0 = unlimited);
// an unset value means the engine default, so the option must distinguish the two.
TEST(OptionsTest, RafPerTurnFlag)
{
  EXPECT_FALSE(Parse({"--dump-dom"}).options.raf_per_turn.has_value());
  EXPECT_EQ(Parse({"--raf-per-turn", "0"}).options.raf_per_turn.value(), 0u);
  EXPECT_EQ(Parse({"--raf-per-turn", "16"}).options.raf_per_turn.value(), 16u);
  EXPECT_EQ(Parse({"--raf-per-turn"}).action, ParseResult::Action::kError);
  EXPECT_EQ(Parse({"--raf-per-turn", "x"}).action, ParseResult::Action::kError);
  EXPECT_EQ(Parse({"--raf-per-turn", "-1"}).action, ParseResult::Action::kError);
}

// --viewport-width/--viewport-height drive the headless layout viewport
// (screenshot canvas, renderer child).  800x600 stays the default so existing
// screenshot expectations do not move; desktop sites that declare a ~1200px
// min-width only show their real layout above that width.
TEST(OptionsTest, ViewportSizeFlags)
{
  const ParseResult defaults = Parse({"--dump-dom"});
  EXPECT_EQ(defaults.options.viewport_width, 800);
  EXPECT_EQ(defaults.options.viewport_height, 600);

  const ParseResult wide = Parse({"--viewport-width", "1280", "--viewport-height", "900"});
  EXPECT_EQ(wide.action, ParseResult::Action::kRun);
  EXPECT_EQ(wide.options.viewport_width, 1280);
  EXPECT_EQ(wide.options.viewport_height, 900);

  // One flag without the other keeps the other default.
  const ParseResult width_only = Parse({"--viewport-width", "1024"});
  EXPECT_EQ(width_only.options.viewport_width, 1024);
  EXPECT_EQ(width_only.options.viewport_height, 600);

  EXPECT_EQ(Parse({"--viewport-width"}).action, ParseResult::Action::kError);
  EXPECT_EQ(Parse({"--viewport-height"}).action, ParseResult::Action::kError);
  EXPECT_EQ(Parse({"--viewport-width", "0"}).action, ParseResult::Action::kError);
  EXPECT_EQ(Parse({"--viewport-height", "-1"}).action, ParseResult::Action::kError);
  EXPECT_EQ(Parse({"--viewport-width", "wide"}).action, ParseResult::Action::kError);
  EXPECT_EQ(Parse({"--viewport-width", "99999"}).action, ParseResult::Action::kError);
}

TEST(OptionsTest, DisableGpuFlag)
{
  const ParseResult r = Parse({"--disable-gpu"});
  EXPECT_TRUE(r.options.disable_gpu);
}

TEST(OptionsTest, ScreenshotFlag)
{
  const ParseResult r = Parse({"--screenshot", "/tmp/out.png"});
  ASSERT_TRUE(r.options.screenshot_path.has_value());
  EXPECT_EQ(r.options.screenshot_path.value(), "/tmp/out.png");
}

TEST(OptionsTest, ProfileFlag)
{
  const ParseResult r = Parse({"--profile", "default"});
  ASSERT_TRUE(r.options.profile_name.has_value());
  EXPECT_EQ(r.options.profile_name.value(), "default");
}

TEST(OptionsTest, VerboseSetsDebugLevel)
{
  const ParseResult r = Parse({"--verbose"});
  EXPECT_EQ(r.options.log_level, neko::base::LogLevel::kDebug);
}

TEST(OptionsTest, LogLevelFlag)
{
  const ParseResult r = Parse({"--log-level", "error"});
  EXPECT_EQ(r.options.log_level, neko::base::LogLevel::kError);
}

TEST(OptionsTest, UnknownOptionIsError)
{
  const ParseResult r = Parse({"--bogus"});
  EXPECT_EQ(r.action, ParseResult::Action::kError);
  EXPECT_NE(r.error_message.find("unknown option"), std::string::npos);
}

TEST(OptionsTest, MissingUrlArgumentIsError)
{
  const ParseResult r = Parse({"--url"});
  EXPECT_EQ(r.action, ParseResult::Action::kError);
  EXPECT_NE(r.error_message.find("--url"), std::string::npos);
}

TEST(OptionsTest, MissingScreenshotArgumentIsError)
{
  const ParseResult r = Parse({"--screenshot"});
  EXPECT_EQ(r.action, ParseResult::Action::kError);
}

TEST(OptionsTest, InvalidLogLevelIsError)
{
  const ParseResult r = Parse({"--log-level", "loud"});
  EXPECT_EQ(r.action, ParseResult::Action::kError);
  EXPECT_NE(r.error_message.find("invalid log level"), std::string::npos);
}

TEST(OptionsTest, ExtraPositionalIsError)
{
  const ParseResult r = Parse({"https://a.example", "https://b.example"});
  EXPECT_EQ(r.action, ParseResult::Action::kError);
  EXPECT_NE(r.error_message.find("extra argument"), std::string::npos);
}

TEST(OptionsTest, EmptyCommandLineRuns)
{
  const ParseResult r = Parse({});
  EXPECT_EQ(r.action, ParseResult::Action::kRun);
  EXPECT_FALSE(r.options.url.has_value());
  EXPECT_FALSE(r.options.headless);
}

TEST(OptionsTest, CombinedFlags)
{
  const ParseResult r = Parse({"https://example.com", "--headless", "--verbose", "--dump-dom"});
  EXPECT_EQ(r.action, ParseResult::Action::kRun);
  ASSERT_TRUE(r.options.url.has_value());
  EXPECT_EQ(r.options.url.value(), "https://example.com");
  EXPECT_TRUE(r.options.headless);
  EXPECT_TRUE(r.options.dump_dom);
  EXPECT_EQ(r.options.log_level, neko::base::LogLevel::kDebug);
}

TEST(OptionsTest, EvalFlag)
{
  const ParseResult r = Parse({"--eval", "1 + 2"});
  EXPECT_EQ(r.action, ParseResult::Action::kRun);
  ASSERT_TRUE(r.options.eval_script.has_value());
  EXPECT_EQ(r.options.eval_script.value(), "1 + 2");
}

TEST(OptionsTest, MissingEvalArgumentIsError)
{
  const ParseResult r = Parse({"--eval"});
  EXPECT_EQ(r.action, ParseResult::Action::kError);
}

} // namespace
} // namespace neko::browser
