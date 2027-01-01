#pragma once

#include "neko/dom/element.h"

namespace neko::html {

// <progress> semantics (WHATWG HTML §4.10.13, "User agent requirements" and
// "The progress element" IDL).  Shared by the paint layer (bar rendering) and
// the JavaScript HTMLProgressElement bindings so both read the same state.
struct ProgressState
{
  // True when the value attribute is absent: an indeterminate progress bar.
  bool indeterminate = true;
  // The current value: the parsed value attribute clamped to max, or 0 when
  // indeterminate (or when the attribute is invalid).
  double value = 0;
  // The maximum value: the parsed max attribute when it is > 0, else 1.
  double max = 1;
};

// <meter> semantics (WHATWG HTML §4.10.14: minimum value, maximum value,
// actual value, low boundary, high boundary and optimum point, evaluated in
// that order as the standard specifies).  Every field is clamped so that
// min <= value <= max, min <= low <= high <= max and min <= optimum <= max.
struct MeterState
{
  double min = 0;
  double max = 1;
  double value = 0;
  double low = 0;
  double high = 1;
  double optimum = 0.5;
};

// Gauge region of the actual value (WHATWG HTML §4.10.14 "UA requirements
// for regions of the gauge").
enum class MeterRegion
{
  kOptimum,    // in the region containing the optimum point
  kSuboptimal, // adjacent region
  kPoor         // the region farthest from the optimum (only when optimum is
                // outside [low, high])
};

ProgressState ComputeProgressState(const dom::Element& element);
MeterState ComputeMeterState(const dom::Element& element);
MeterRegion MeterRegionFor(const MeterState& state);

} // namespace neko::html
