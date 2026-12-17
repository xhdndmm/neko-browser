// DOM §4.3. The binder owns observers and their queues on the script thread.
// QuickJS jobs carry no C++ pointers. Resolve the binder when a job runs.
#include "neko/dom/element.h"
#include "neko/dom/node.h"

#include "binding_internal.h"

#include <algorithm>
#include <utility>

namespace neko::javascript {
namespace {

std::optional<std::size_t> ObserverIndex(JSContext* ctx, Impl* impl, JSValueConst receiver)
{
  if (impl != nullptr) {
    for (std::size_t i = 0; i < impl->mutation_observers.size(); ++i) {
      if (JS_IsStrictEqual(ctx, impl->mutation_observers[i].self, receiver)) {
        return i;
      }
    }
  }
  return std::nullopt;
}

bool ReadAttributeFilter(JSContext* ctx, JSValueConst filter, std::unordered_set<std::string>& out)
{
  if (!JS_IsArray(filter)) {
    JS_ThrowTypeError(ctx, "attributeFilter must be an array of attribute names");
    return false;
  }
  int64_t length = 0;
  if (JS_GetLength(ctx, filter, &length) < 0)
    return false;
  // Bound walks of sparse arrays in native code, outside the JS interrupt loop.
  if (length > 65536) {
    JS_ThrowRangeError(ctx, "too many attributeFilter entries");
    return false;
  }
  for (int64_t i = 0; i < length; ++i) {
    JSValue value = JS_GetPropertyUint32(ctx, filter, static_cast<uint32_t>(i));
    if (JS_IsException(value))
      return false;
    std::size_t size = 0;
    const char* key = JS_ToCStringLen(ctx, &size, value);
    JS_FreeValue(ctx, value);
    if (key == nullptr)
      return false;
    out.emplace(key, size);
    JS_FreeCString(ctx, key);
  }
  return true;
}

JSValue TakeRecords(Impl& impl, std::size_t index)
{
  // Drain before building any JS objects. No references into the registry
  // may survive code that can create observers or change their registrations.
  const auto batch = std::exchange(impl.mutation_observers[index].records, {});
  JSContext* ctx = impl.ctx;
  JSValue records = JS_NewArray(ctx);
  if (JS_IsException(records)) {
    return records;
  }
  for (std::size_t i = 0; i < batch.size(); ++i) {
    const auto& record = batch[i];
    JSValue item = JS_NewObject(ctx);
    if (JS_IsException(item)) {
      JS_FreeValue(ctx, records);
      return item;
    }
    const auto set = [&](const char* name, JSValue value) {
      return !JS_IsException(value) &&
             JS_DefinePropertyValueStr(ctx, item, name, value, JS_PROP_C_W_E) >= 0;
    };
    if (!set("type", JS_NewString(ctx, record.type.c_str())) ||
        !set("target", impl.WrapNode(record.target)) ||
        !set("oldValue",
             record.old_value
                 ? JS_NewStringLen(ctx, record.old_value->data(), record.old_value->size())
                 : JS_NULL) ||
        !set("attributeNamespace", JS_NULL) ||
        !set("previousSibling", impl.WrapNode(record.previous_sibling)) ||
        !set("nextSibling", impl.WrapNode(record.next_sibling)) ||
        !set("attributeName",
             record.attribute_name.empty() ? JS_NULL
                                           : JS_NewStringLen(ctx,
                                                             record.attribute_name.data(),
                                                             record.attribute_name.size())) ||
        !set("addedNodes", impl.MakeNodeArray(record.added_nodes)) ||
        !set("removedNodes", impl.MakeNodeArray(record.removed_nodes))) {
      JS_FreeValue(ctx, item);
      JS_FreeValue(ctx, records);
      return JS_EXCEPTION;
    }
    if (JS_DefinePropertyValueUint32(ctx, records, static_cast<uint32_t>(i), item, JS_PROP_C_W_E) <
        0) {
      JS_FreeValue(ctx, records);
      return JS_EXCEPTION;
    }
  }
  return records;
}

JSValue NotifyObservers(JSContext* ctx, int, JSValueConst*)
{
  if (Impl* impl = ImplFor(ctx, JS_UNDEFINED)) {
    impl->DeliverMutationObservers();
  }
  return JS_UNDEFINED;
}

} // namespace

JSValue
MutationObserverConstructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, JS_UNDEFINED);
  if (impl == nullptr || argc < 1 || !JS_IsFunction(ctx, argv[0])) {
    return JS_ThrowTypeError(ctx, "MutationObserver callback must be a function");
  }
  JSValue prototype = JS_GetPropertyStr(ctx, new_target, "prototype");
  if (JS_IsException(prototype)) {
    return prototype;
  }
  JSValue observer = JS_NewObjectProto(ctx, prototype);
  JS_FreeValue(ctx, prototype);
  if (!JS_IsException(observer)) {
    Impl::MutationObserver state;
    state.callback = JS_DupValue(ctx, argv[0]);
    state.self = JS_DupValue(ctx, observer);
    impl->mutation_observers.push_back(std::move(state));
  }
  return observer;
}

JSValue MutationObserverObserve(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv)
{
  Impl* impl = ImplFor(ctx, this_val);
  const auto index = ObserverIndex(ctx, impl, this_val);
  if (!index) {
    return JS_ThrowTypeError(ctx, "not a MutationObserver");
  }
  dom::Node* target = argc >= 1 ? UnwrapNodeArgument(ctx, argv[0]) : nullptr;
  if (target == nullptr || argc < 2 || !JS_IsObject(argv[1])) {
    return JS_ThrowTypeError(ctx, "observe requires a Node and options");
  }
  Impl::MutationOptions options;
  options.target = target;
  const auto flag = [&](const char* name, bool& out, bool* present = nullptr) {
    JSValue value = JS_GetPropertyStr(ctx, argv[1], name);
    if (JS_IsException(value))
      return false;
    if (present != nullptr)
      *present = !JS_IsUndefined(value);
    out = JS_ToBool(ctx, value) > 0;
    JS_FreeValue(ctx, value);
    return true;
  };
  JSValue filter = JS_GetPropertyStr(ctx, argv[1], "attributeFilter");
  if (JS_IsException(filter))
    return JS_EXCEPTION;
  if (!JS_IsUndefined(filter)) {
    const bool valid = ReadAttributeFilter(ctx, filter, options.attribute_filter.emplace());
    JS_FreeValue(ctx, filter);
    if (!valid)
      return JS_EXCEPTION;
  }
  bool has_attr_old, has_attrs, has_data, has_data_old;
  if (!flag("attributeOldValue", options.attribute_old_value, &has_attr_old) ||
      !flag("attributes", options.attributes, &has_attrs) ||
      !flag("characterData", options.character_data, &has_data) ||
      !flag("characterDataOldValue", options.character_data_old_value, &has_data_old) ||
      !flag("childList", options.child_list) || !flag("subtree", options.subtree)) {
    return JS_EXCEPTION;
  }
  if (!has_attrs)
    options.attributes = has_attr_old || options.attribute_filter.has_value();
  if (!has_data)
    options.character_data = has_data_old;
  if ((!options.child_list && !options.attributes && !options.character_data) ||
      (!options.attributes && (options.attribute_old_value || options.attribute_filter)) ||
      (!options.character_data && options.character_data_old_value)) {
    return JS_ThrowTypeError(ctx, "invalid MutationObserver options");
  }
  // Option getters are user code. Commit only after successful conversion,
  // and do not replace registrations on other nodes.
  auto& registrations = impl->mutation_observers[*index].registrations;
  const auto existing =
      std::find_if(registrations.begin(), registrations.end(), [target](const auto& entry) {
        return entry.target == target;
      });
  if (existing == registrations.end())
    registrations.push_back(std::move(options));
  else
    *existing = std::move(options);
  return JS_UNDEFINED;
}

JSValue MutationObserverDisconnect(JSContext* ctx, JSValueConst this_val, int, JSValueConst*)
{
  Impl* impl = ImplFor(ctx, this_val);
  const auto index = ObserverIndex(ctx, impl, this_val);
  if (!index)
    return JS_ThrowTypeError(ctx, "not a MutationObserver");
  auto& observer = impl->mutation_observers[*index];
  observer.registrations.clear();
  observer.records.clear();
  return JS_UNDEFINED;
}

JSValue MutationObserverTakeRecords(JSContext* ctx, JSValueConst this_val, int, JSValueConst*)
{
  Impl* impl = ImplFor(ctx, this_val);
  const auto index = ObserverIndex(ctx, impl, this_val);
  if (!index)
    return JS_ThrowTypeError(ctx, "not a MutationObserver");
  return TakeRecords(*impl, *index);
}

void Impl::RecordChildListMutation(dom::Node* target,
                                   std::vector<dom::Node*> added,
                                   std::vector<dom::Node*> removed,
                                   dom::Node* previous,
                                   dom::Node* next)
{
  if (!added.empty() || !removed.empty()) {
    QueueMutation({"childList",
                   target,
                   std::move(added),
                   std::move(removed),
                   {},
                   std::nullopt,
                   previous,
                   next});
  }
}

void Impl::RecordAttributeMutation(dom::Element* target, std::string_view attribute_name)
{
  if (!mutation_observers.empty()) {
    QueueMutation({"attributes", target, {}, {}, std::string(attribute_name)},
                  target->GetAttribute(attribute_name));
  }
}

void Impl::RecordCharacterDataMutation(dom::Node* target)
{
  if (!mutation_observers.empty() && target->NodeValue() != nullptr) {
    QueueMutation({"characterData", target, {}, {}, {}}, *target->NodeValue());
  }
}

void Impl::QueueMutation(const MutationRecord& record, std::optional<std::string_view> old_value)
{
  for (auto& observer : mutation_observers) {
    bool interested = false;
    bool capture_old = false;
    for (const auto& options : observer.registrations) {
      if (options.target != record.target &&
          !(options.subtree && IsAncestorOf(options.target, record.target)))
        continue;
      if (record.type == "attributes") {
        if (!options.attributes || (options.attribute_filter &&
                                    !options.attribute_filter->contains(record.attribute_name)))
          continue;
        capture_old |= options.attribute_old_value;
      } else if (record.type == "characterData") {
        if (!options.character_data)
          continue;
        capture_old |= options.character_data_old_value;
      } else if (!options.child_list) {
        continue;
      }
      interested = true;
    }
    if (!interested)
      continue;
    // One independent copy per observer even for overlapping registrations.
    observer.records.push_back(record);
    observer.pending = true;
    if (capture_old && old_value)
      observer.records.back().old_value.emplace(*old_value);
    if (!mutation_job_queued) {
      mutation_job_queued = JS_EnqueueJob(ctx, NotifyObservers, 0, nullptr) == 0;
    }
  }
}

void Impl::DeliverMutationObservers()
{
  mutation_job_queued = false;
  // Snapshot the notify set in creation order, not the individual records.
  // Earlier callbacks can disconnect a later observer or append to its queue.
  std::vector<std::size_t> pending;
  for (std::size_t i = 0; i < mutation_observers.size(); ++i) {
    if (std::exchange(mutation_observers[i].pending, false))
      pending.push_back(i);
  }
  for (const auto index : pending) {
    if (mutation_observers[index].records.empty())
      continue;
    JSValue records = TakeRecords(*this, index);
    if (JS_IsException(records)) {
      JS_FreeValue(ctx, JS_GetException(ctx));
      return;
    }
    // The registry retains both objects until binder teardown, but the vector
    // can reallocate during JS_Call. Copy the handles, never keep an iterator.
    const JSValue self = mutation_observers[index].self;
    const JSValue callback = mutation_observers[index].callback;
    JSValue args[] = {records, self};
    JSValue result = JS_Call(ctx, callback, self, 2, args);
    JS_FreeValue(ctx, records);
    if (JS_IsException(result)) {
      JSValue error = JS_GetException(ctx);
      LogErrorToConsole(ctx, error);
      JS_FreeValue(ctx, error);
    } else {
      JS_FreeValue(ctx, result);
    }
  }
}

} // namespace neko::javascript
