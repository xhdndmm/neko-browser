// neko::javascript::DomBinder — public API entry points.
//
// Binds a DOM document into a JavaScript runtime (Phase 8 M2).  The
// implementation is split by API family across src/binding/*.cpp around the
// internal binding/binding_internal.h header; this file keeps only the
// DomBinder surface (construction, script evaluation, event dispatch entry
// points, timer pump).  See dom_binding.h for the full contract.

#include "neko/javascript/dom_binding.h"

#include "neko/javascript/script_engine_internal.h"

#include "binding/binding_internal.h"
#include "binding/fetch_internal.h"

#include <chrono>
#include <memory>
#include <optional>
#include <quickjs.h>
#include <string>
#include <string_view>
#include <utility>

namespace neko::javascript {

// ---------------------------------------------------------------------------
// DomBinder (public API).
// ---------------------------------------------------------------------------

DomBinder::DomBinder(dom::Document& document) : impl_(std::make_unique<Impl>(document, PageApis{}))
{
  impl_->owner = this;
  // Every script present before the binder existed was created by the HTML
  // parser and is executed by the document load pass (RunPageScripts), never
  // by the dynamic-insertion hook.
  impl_->MarkScriptsAlreadyStarted(document);
}

DomBinder::DomBinder(dom::Document& document, const PageApis& apis)
    : impl_(std::make_unique<Impl>(document, apis))
{
  impl_->owner = this;
  impl_->MarkScriptsAlreadyStarted(document);
}

DomBinder::~DomBinder() = default;

base::Result<ScriptValue> DomBinder::Evaluate(std::string_view source, std::string_view filename)
{
  return impl_->engine.Evaluate(source, filename);
}

base::Result<FetchResponse> DomBinder::FetchModuleScript(const std::string& url,
                                                         bool include_credentials)
{
  return LoadModuleScript(*impl_, url, include_credentials);
}

base::Result<ScriptValue> DomBinder::EvaluateModule(std::string_view source, std::string_view url)
{
  return impl_->engine.EvaluateModule(source, url);
}

void DomBinder::SetCurrentScript(dom::Element* element)
{
  impl_->SetCurrentScript(element);
}

dom::Element* DomBinder::CurrentScript() const
{
  return impl_->current_script;
}

void DomBinder::SetConsoleSink(ScriptEngine::ConsoleSink sink)
{
  impl_->engine.SetConsoleSink(std::move(sink));
}

void DomBinder::SetModuleSpecifierResolver(ScriptEngine::SpecifierResolver resolver)
{
  impl_->engine.SetModuleSpecifierResolver(std::move(resolver));
}

int DomBinder::RunPendingTimers(TurnBreakdown* breakdown)
{
  return impl_->RunPendingTimers(breakdown);
}

void DomBinder::SetRafPerTurnLimit(std::size_t limit)
{
  impl_->SetRafPerTurnLimit(limit);
}

std::size_t DomBinder::raf_per_turn_limit() const
{
  return impl_->raf_per_turn_limit_value();
}

void DomBinder::SetTurnBudgetMs(int budget_ms)
{
  impl_->SetTurnBudgetMs(budget_ms);
}

int DomBinder::turn_budget_ms() const
{
  return impl_->turn_budget_ms;
}

std::optional<std::chrono::steady_clock::time_point> DomBinder::NextTimerDeadline() const
{
  return impl_->NextTimerDeadline();
}

std::optional<std::chrono::steady_clock::time_point> DomBinder::NextOneShotTimerDeadline() const
{
  return impl_->NextOneShotTimerDeadline();
}

void DomBinder::DispatchEvent(dom::Element& element, std::string_view type)
{
  impl_->DispatchEvent(element, type);
}

void DomBinder::DispatchNonBubblingEvent(dom::Element& element, std::string_view type)
{
  impl_->DispatchNonBubblingToNode(&element, type);
}

void DomBinder::QueueScriptCompletion(dom::Element& script, bool success)
{
  impl_->script_completions.push_back({&script, success});
}

bool DomBinder::RefreshIntersectionObservers()
{
  return ::neko::javascript::RefreshIntersectionObservers(impl_->ctx);
}

bool DomBinder::RefreshResizeObservers()
{
  return ::neko::javascript::RefreshResizeObservers(impl_->ctx);
}

bool DomBinder::DispatchCancelableEvent(dom::Element& element, std::string_view type)
{
  return impl_->DispatchCancelableToNode(&element, type);
}

bool DomBinder::DispatchKeyboardEvent(dom::Element& element,
                                      std::string_view type,
                                      std::string_view key,
                                      std::string_view code)
{
  return impl_->DispatchKeyboardToNode(&element, type, key, code);
}

bool DomBinder::DispatchMouseEvent(
    dom::Element& element, std::string_view type, double client_x, double client_y, int button)
{
  return impl_->DispatchMouseToNode(&element, type, client_x, client_y, button);
}

bool DomBinder::DispatchWheelEvent(dom::Element& element, std::string_view type, double delta_y)
{
  return impl_->DispatchWheelToNode(&element, type, delta_y);
}

void DomBinder::DispatchFocusEvent(dom::Element& element, std::string_view type)
{
  impl_->DispatchFocusToNode(&element, type);
}

void DomBinder::DispatchInputEvent(dom::Element& element)
{
  impl_->DispatchInputToNode(&element);
}

std::uint64_t DomBinder::DomMutationVersion() const
{
  return impl_->DomMutationVersion();
}

bool DomBinder::TakeDomDirty()
{
  return impl_->TakeDomDirty();
}

bool DomBinder::TakeStyleDirty()
{
  return impl_->TakeStyleDirty();
}

DomBinder::StyleDirtyScope DomBinder::TakeStyleDirtyScope()
{
  return impl_->TakeStyleDirtyScope();
}

void DomBinder::DispatchDocumentEvent(std::string_view type)
{
  impl_->DispatchDocumentEvent(type);
}

void DomBinder::NotifyMediaChanged()
{
  impl_->RefreshMediaListeners();
}

ScriptEngine& DomBinder::engine()
{
  return impl_->engine;
}

dom::Document& DomBinder::document() const
{
  return impl_->document;
}

} // namespace neko::javascript
