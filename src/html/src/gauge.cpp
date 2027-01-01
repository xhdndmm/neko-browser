#include "neko/html/gauge.h"

#include "neko/html/input_value.h"

#include <algorithm>
#include <optional>
#include <string_view>

namespace neko::html {
namespace {

// Parses one of the numeric gauge content attributes (value/max/min/low/high/
// optimum).  Missing or unparsable attributes return nullopt so the caller
// can apply the attribute's default.
std::optional<double> GaugeAttribute(const dom::Element& element, std::string_view name)
{
  const std::optional<std::string_view> raw = element.GetAttribute(name);
  if (!raw.has_value()) {
    return std::nullopt;
  }
  return ParseFloatingPointNumber(*raw);
}

} // namespace

ProgressState ComputeProgressState(const dom::Element& element)
{
  ProgressState state;
  // maximum value: the parsed max attribute when it is greater than zero,
  // otherwise 1.0 (HTML §4.10.13).
  if (const std::optional<double> max = GaugeAttribute(element, "max");
      max.has_value() && *max > 0) {
    state.max = *max;
  }
  // Without a value attribute the progress bar is indeterminate.
  const std::optional<std::string_view> raw_value = element.GetAttribute("value");
  if (!raw_value.has_value()) {
    state.indeterminate = true;
    return state;
  }
  state.indeterminate = false;
  // value: the parsed value attribute when it is greater than zero, else 0;
  // the current value is clamped to the maximum value.
  double value = 0;
  if (const std::optional<double> parsed = ParseFloatingPointNumber(*raw_value);
      parsed.has_value() && *parsed > 0) {
    value = *parsed;
  }
  state.value = std::min(value, state.max);
  return state;
}

MeterState ComputeMeterState(const dom::Element& element)
{
  MeterState state;
  // The minimum value.
  if (const std::optional<double> min = GaugeAttribute(element, "min"); min.has_value()) {
    state.min = *min;
  }
  // The maximum value: the candidate maximum (parsed max, else 1.0), or the
  // minimum when the candidate is below it.
  const double candidate_max = GaugeAttribute(element, "max").value_or(1.0);
  state.max = candidate_max >= state.min ? candidate_max : state.min;
  // The actual value: the candidate (parsed value, else 0) clamped to
  // [minimum, maximum].
  const double candidate_value = GaugeAttribute(element, "value").value_or(0.0);
  state.value = std::clamp(candidate_value, state.min, state.max);
  // The low boundary: the candidate (parsed low, else minimum) clamped.
  const double candidate_low = GaugeAttribute(element, "low").value_or(state.min);
  state.low = std::clamp(candidate_low, state.min, state.max);
  // The high boundary: the candidate (parsed high, else maximum); raised to
  // the low boundary when below it and clamped to the maximum.
  const double candidate_high = GaugeAttribute(element, "high").value_or(state.max);
  if (candidate_high < state.low) {
    state.high = state.low;
  } else if (candidate_high > state.max) {
    state.high = state.max;
  } else {
    state.high = candidate_high;
  }
  // The optimum point: the candidate (parsed optimum, else the midpoint of
  // [minimum, maximum]) clamped.
  const double candidate_optimum =
      GaugeAttribute(element, "optimum").value_or((state.min + state.max) / 2.0);
  state.optimum = std::clamp(candidate_optimum, state.min, state.max);
  return state;
}

MeterRegion MeterRegionFor(const MeterState& state)
{
  if (state.optimum >= state.low && state.optimum <= state.high) {
    // The optimum is inside (or on) the low/high boundaries: [low, high] is
    // the optimum region and the low/high parts are suboptimal.
    return (state.value >= state.low && state.value <= state.high) ? MeterRegion::kOptimum
                                                                   : MeterRegion::kSuboptimal;
  }
  if (state.optimum < state.low) {
    // Lower is better: [min, low) optimum, [low, high] suboptimal, (high, max]
    // poor.
    if (state.value < state.low) {
      return MeterRegion::kOptimum;
    }
    if (state.value <= state.high) {
      return MeterRegion::kSuboptimal;
    }
    return MeterRegion::kPoor;
  }
  // Higher is better: (high, max] optimum, [low, high] suboptimal, [min, low)
  // poor.
  if (state.value > state.high) {
    return MeterRegion::kOptimum;
  }
  if (state.value >= state.low) {
    return MeterRegion::kSuboptimal;
  }
  return MeterRegion::kPoor;
}

} // namespace neko::html
