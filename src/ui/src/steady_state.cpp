// neko::ui::RunSteadyState — the GUI cadence driver (see steady_state.h).

#include "neko/ui/steady_state.h"

#include <QCoreApplication>
#include <algorithm>
#include <functional>
#include <thread>

namespace neko::ui {

SteadyStateResult RunSteadyState(BrowserWorker& worker, const SteadyStateOptions& options)
{
  if (options.raf_per_turn.has_value()) {
    worker.SetRafPerTurnLimit(options.raf_per_turn.value());
  }
  const auto call_start = std::chrono::steady_clock::now();
  SteadyStateResult result;

  // Wait for the page to settle first (bounded): the load is one posted task on
  // the worker, so pumps queued while it runs are not served until it finishes,
  // and a window starting at navigation would measure the load.
  const auto ready_deadline = call_start + options.ready_timeout;
  while (std::chrono::steady_clock::now() < ready_deadline) {
    QCoreApplication::processEvents();
    const browser::TabSnapshot tab = worker.SnapshotActiveTab();
    const bool has_content = tab.page != nullptr || tab.image != nullptr || tab.pdf != nullptr ||
                             tab.audio != nullptr || tab.raw_text != nullptr ||
                             tab.error != nullptr;
    if (has_content && !tab.loading) {
      result.ready = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  result.ready_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - call_start)
                        .count();

  // Interaction probe: issue one action, then wait for the worker to publish a
  // frame that differs from the one the user was looking at.  The frame pointer
  // is the observable -- the controller builds a fresh RemoteFrame for every
  // produced viewport -- so a changed pointer means new pixels reached the GUI.
  // An action that produces no new frame inside |interaction_timeout| is a miss:
  // for a user that is not "slow", it is "it did nothing".
  const auto measure = [&worker,
                        &options](const std::function<void()>& action) -> std::optional<long long> {
    const std::shared_ptr<const browser::RemoteFrame> before = worker.SnapshotActiveTab().frame;
    const auto start = std::chrono::steady_clock::now();
    action();
    // Keep driving the GUI's own cadence while waiting: in a real session
    // MainWindow's 50 ms QTimer keeps posting pumps during an interaction, and
    // the measured latency has to include whatever that cadence costs the user
    // (frames are produced by the pump, so a probe without it would measure
    // nothing at all -- the worker only *marks* the frame dirty).
    auto next_pump = start;
    for (;;) {
      QCoreApplication::processEvents();
      const auto now = std::chrono::steady_clock::now();
      if (now >= next_pump) {
        worker.PumpScriptTimers();
        next_pump = now + options.interval;
      }
      if (worker.SnapshotActiveTab().frame != before) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - start)
            .count();
      }
      if (now - start >= options.interaction_timeout) {
        return std::nullopt;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  };
  const auto record = [](SteadyStateResult::InteractionLatency& out,
                         const std::optional<long long>& sample) {
    if (sample.has_value()) {
      out.samples.push_back(*sample);
    } else {
      ++out.missing;
    }
  };

  const browser::TabSnapshot ready_tab = worker.SnapshotActiveTab();
  if (options.scroll_rounds > 0) {
    int offset = 0;
    for (std::size_t round = 0; round < options.scroll_rounds; ++round) {
      offset += options.scroll_step;
      record(result.scroll, measure([&worker, &ready_tab, offset] {
               worker.SetScrollOffset(ready_tab.id, offset);
             }));
    }
  }
  if (options.click_rounds > 0 && options.click_point.has_value()) {
    // Document coordinates: the worker hit-tests against the layout, so the
    // scroll offset applied above does not move the target.
    for (std::size_t round = 0; round < options.click_rounds; ++round) {
      record(result.click, measure([&worker, &ready_tab, &options] {
               worker.DispatchPointerClick(
                   ready_tab.id, options.click_point->first, options.click_point->second);
             }));
    }
  }
  std::sort(result.scroll.samples.begin(), result.scroll.samples.end());
  std::sort(result.click.samples.begin(), result.click.samples.end());

  const auto deadline = std::chrono::steady_clock::now() + options.duration;
  auto next_pump = std::chrono::steady_clock::now();
  while (std::chrono::steady_clock::now() < deadline) {
    // Qt events first: this is what delivers the worker's frame snapshots to the
    // widgets, and what a real session spends most of its idle time doing.
    QCoreApplication::processEvents();
    const auto now = std::chrono::steady_clock::now();
    if (now >= next_pump) {
      worker.PumpScriptTimers();
      next_pump += options.interval;
      if (next_pump <= now) {
        // Fell behind (a slow pump or a loaded machine): resynchronise instead of
        // firing a burst of pumps to catch up, which would not resemble a session.
        next_pump = now + options.interval;
      }
    }
    // 1 ms granularity keeps the cadence honest without busy-waiting.
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  QCoreApplication::processEvents();
  return result;
}

} // namespace neko::ui
