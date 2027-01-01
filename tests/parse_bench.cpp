// In-memory parser timings. See docs/development/perf-baselines.md.
#include "neko/css/parser.h"
#include "neko/html/parser.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace {

template <typename Parse, typename Serialize>
int Measure(std::string_view input, std::size_t runs, Parse parse, Serialize serialize)
{
  // Warm up once. File I/O, serializing, and destroying the returned tree
  // are outside the timed section. --dump emits that same tree for diffing.
  const std::string expected = serialize(parse());
  if (runs == 0) {
    std::cout << expected;
    return std::cout ? 0 : 1;
  }

  using Clock = std::chrono::steady_clock;
  std::vector<double> samples;
  samples.reserve(runs);
  for (std::size_t i = 0; i < runs; ++i) {
    const auto start = Clock::now();
    auto result = parse();
    const auto elapsed = Clock::now() - start;
    samples.push_back(std::chrono::duration<double, std::micro>(elapsed).count());
    if (i + 1 == runs && serialize(result) != expected) {
      std::cerr << "Inconsistent parser output\n";
      return 1;
    }
  }
  std::sort(samples.begin(), samples.end());
  const double median = (samples[(runs - 1) / 2] + samples[runs / 2]) / 2;
  std::cout << "{\"bytes\":" << input.size() << ",\"runs\":" << runs << ",\"median_us\":" << median
            << ",\"p95_us\":" << samples[runs - 1 - runs / 20] << "}\n";
  return 0;
}

} // namespace

int main(int argc, char** argv)
{
  if (argc < 3 || argc > 4) {
    std::cerr << "usage: neko_parse_bench html|fragment|css FILE [RUNS|--dump]\n";
    return 2;
  }
  std::size_t runs = 101;
  if (argc == 4) {
    const std::string_view arg(argv[3]);
    if (arg == "--dump") {
      runs = 0;
    } else {
      const auto result = std::from_chars(arg.data(), arg.data() + arg.size(), runs);
      if (result.ec != std::errc{} || result.ptr != arg.data() + arg.size() || runs == 0 ||
          runs > 1000000) {
        std::cerr << "Expected 1 to 1000000 runs\n";
        return 2;
      }
    }
  }
  std::ifstream file(argv[2], std::ios::binary | std::ios::ate);
  if (!file || file.tellg() < 0) {
    std::cerr << "Cannot open " << argv[2] << '\n';
    return 1;
  }
  const auto size = static_cast<std::streamsize>(file.tellg());
  std::string input(static_cast<std::size_t>(size), '\0');
  if (!file.seekg(0).read(input.data(), size)) {
    std::cerr << "Cannot read " << argv[2] << '\n';
    return 1;
  }
  const std::string_view mode(argv[1]);
  const auto serialize_node = [](const auto& root) { return root->ToString(); };
  if (mode == "html") {
    return Measure(input, runs, [&] { return neko::html::Parser(input).Parse(); }, serialize_node);
  }
  if (mode == "fragment") {
    const neko::dom::Element context("div");
    return Measure(
        input,
        runs,
        [&] { return neko::html::Parser(input, context).ParseFragment(); },
        serialize_node);
  }
  if (mode == "css") {
    return Measure(
        input,
        runs,
        [&] { return neko::css::ParseStyleSheet(input); },
        neko::css::SerializeStyleSheet);
  }
  std::cerr << "Unknown parser: " << mode << '\n';
  return 2;
}
