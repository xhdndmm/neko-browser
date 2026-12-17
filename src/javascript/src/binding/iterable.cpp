#include "iterable.h"

#include "binding_internal.h"

#include <array>
#include <mutex>

namespace neko::javascript {
namespace {

// Native loops also handle user-supplied iterators with no JS loop backedge
// for QuickJS's execution timeout to interrupt.
constexpr std::size_t kMaxSequenceLength = 65536;

void CloseOnError(JSContext* ctx, JSValueConst iterator)
{
  LocalValue original(ctx, JS_GetException(ctx));
  LocalValue close(ctx, JS_GetPropertyStr(ctx, iterator, "return"));
  if (JS_IsFunction(ctx, close.get())) {
    LocalValue result(ctx, JS_Call(ctx, close.get(), iterator, 0, nullptr));
  }
  if (JS_HasException(ctx))
    JS_FreeValue(ctx, JS_GetException(ctx));
  JS_Throw(ctx, original.release());
}

bool Visit(JSContext* ctx,
           JSValueConst input,
           JSValueConst method,
           const std::function<bool(JSValueConst)>& visit)
{
  if (!JS_IsFunction(ctx, method)) {
    JS_ThrowTypeError(ctx, "expected an iterable");
    return false;
  }
  LocalValue iterator(ctx, JS_Call(ctx, method, input, 0, nullptr));
  if (iterator.failed())
    return false;
  if (!JS_IsObject(iterator.get())) {
    JS_ThrowTypeError(ctx, "iterator must be an object");
    return false;
  }
  LocalValue next(ctx, JS_GetPropertyStr(ctx, iterator.get(), "next"));
  if (next.failed())
    return false;
  for (std::size_t i = 0;; ++i) {
    LocalValue result(ctx, JS_Call(ctx, next.get(), iterator.get(), 0, nullptr));
    if (result.failed())
      return false;
    if (!JS_IsObject(result.get())) {
      JS_ThrowTypeError(ctx, "iterator result must be an object");
      return false;
    }
    LocalValue done(ctx, JS_GetPropertyStr(ctx, result.get(), "done"));
    if (done.failed())
      return false;
    if (JS_ToBool(ctx, done.get()))
      return true;
    if (i >= kMaxSequenceLength) {
      JS_ThrowRangeError(ctx, "sequence is too long");
      CloseOnError(ctx, iterator.get());
      return false;
    }
    LocalValue value(ctx, JS_GetPropertyStr(ctx, result.get(), "value"));
    if (value.failed())
      return false;
    if (!visit(value.get())) {
      CloseOnError(ctx, iterator.get());
      return false;
    }
  }
}

bool AppendPair(JSContext* ctx, JSValueConst item, ConvertString convert, StringPairs& pairs)
{
  std::array<std::string, 2> fields;
  std::size_t count = 0;
  if (!VisitSequence(ctx, item, [&](JSValueConst value) {
        if (count == fields.size()) {
          JS_ThrowTypeError(ctx, "expected exactly two fields");
          return false;
        }
        auto text = convert(ctx, value);
        if (!text)
          return false;
        fields[count++] = std::move(*text);
        return true;
      }))
    return false;
  if (count != fields.size()) {
    JS_ThrowTypeError(ctx, "expected exactly two fields");
    return false;
  }
  pairs.emplace_back(std::move(fields[0]), std::move(fields[1]));
  return true;
}

struct PairIterator
{
  JSValue source;
  ReadPairs read;
  PairKind kind;
  PairString convert;
  std::size_t index = 0;
  bool done = false;
};

JSClassID g_pair_iterator_class = 0;
std::mutex g_iterator_mutex;

void Finalize(JSRuntime* rt, JSValue value)
{
  if (auto* it = static_cast<PairIterator*>(JS_GetOpaque(value, g_pair_iterator_class))) {
    JS_FreeValueRT(rt, it->source);
    delete it;
  }
}

void Mark(JSRuntime* rt, JSValueConst value, JS_MarkFunc* mark)
{
  if (auto* it = static_cast<PairIterator*>(JS_GetOpaque(value, g_pair_iterator_class)))
    JS_MarkValue(rt, it->source, mark);
}

JSValue IteratorSelf(JSContext* ctx, JSValueConst receiver, int, JSValueConst*)
{
  return JS_DupValue(ctx, receiver);
}

JSValue String(JSContext* ctx, std::string_view value)
{
  return JS_NewStringLen(ctx, value.data(), value.size());
}

JSValue
PairValue(JSContext* ctx, const StringPairs::value_type& pair, PairKind kind, PairString convert)
{
  if (kind == PairKind::kKey)
    return convert(ctx, pair.first);
  if (kind == PairKind::kValue)
    return convert(ctx, pair.second);
  LocalValue entry(ctx, JS_NewArray(ctx));
  if (entry.failed() ||
      JS_DefinePropertyValueUint32(ctx, entry.get(), 0, convert(ctx, pair.first), JS_PROP_C_W_E) <
          0 ||
      JS_DefinePropertyValueUint32(ctx, entry.get(), 1, convert(ctx, pair.second), JS_PROP_C_W_E) <
          0)
    return JS_EXCEPTION;
  return entry.release();
}

JSValue Next(JSContext* ctx, JSValueConst receiver, int, JSValueConst*)
{
  auto* it = static_cast<PairIterator*>(JS_GetOpaque2(ctx, receiver, g_pair_iterator_class));
  if (!it)
    return JS_EXCEPTION;
  const auto* pairs = it->read(it->source);
  if (!pairs || it->index >= pairs->size())
    it->done = true;
  LocalValue result(ctx, JS_NewObject(ctx));
  if (result.failed())
    return JS_EXCEPTION;
  JSValue value =
      it->done ? JS_UNDEFINED : PairValue(ctx, (*pairs)[it->index++], it->kind, it->convert);
  if (JS_IsException(value) ||
      JS_DefinePropertyValueStr(ctx, result.get(), "value", value, JS_PROP_C_W_E) < 0 ||
      JS_DefinePropertyValueStr(
          ctx, result.get(), "done", JS_NewBool(ctx, it->done), JS_PROP_C_W_E) < 0)
    return JS_EXCEPTION;
  return result.release();
}

} // namespace

bool VisitSequence(JSContext* ctx,
                   JSValueConst input,
                   const std::function<bool(JSValueConst)>& visit)
{
  auto* impl = ImplFor(ctx, JS_UNDEFINED);
  if (!impl || !JS_IsObject(input)) {
    JS_ThrowTypeError(ctx, "expected an iterable object");
    return false;
  }
  LocalValue method(ctx, JS_GetProperty(ctx, input, impl->iterator_symbol));
  return !method.failed() && Visit(ctx, input, method.get(), visit);
}

bool ReadStringPairs(JSContext* ctx, JSValueConst init, ConvertString convert, StringPairs& pairs)
{
  auto* impl = ImplFor(ctx, JS_UNDEFINED);
  if (!impl || !JS_IsObject(init)) {
    JS_ThrowTypeError(ctx, "expected iterable pairs or a record");
    return false;
  }
  LocalValue method(ctx, JS_GetProperty(ctx, init, impl->iterator_symbol));
  if (method.failed())
    return false;
  if (!JS_IsUndefined(method.get()) && !JS_IsNull(method.get())) {
    return Visit(ctx, init, method.get(), [&](JSValueConst item) {
      return AppendPair(ctx, item, convert, pairs);
    });
  }

  JSPropertyEnum* props = nullptr;
  std::uint32_t count = 0;
  if (JS_GetOwnPropertyNames(ctx, &props, &count, init, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) < 0)
    return false;
  bool ok = count <= kMaxSequenceLength;
  if (!ok)
    JS_ThrowRangeError(ctx, "record has too many keys");
  for (std::uint32_t i = 0; ok && i < count; ++i) {
    LocalValue key(ctx, JS_AtomToString(ctx, props[i].atom));
    auto name = key.failed() ? std::nullopt : convert(ctx, key.get());
    if (!name) {
      ok = false;
      break;
    }
    LocalValue member(ctx, JS_GetProperty(ctx, init, props[i].atom));
    auto value = member.failed() ? std::nullopt : convert(ctx, member.get());
    if (!value) {
      ok = false;
      break;
    }
    pairs.emplace_back(std::move(*name), std::move(*value));
  }
  JS_FreePropertyEnum(ctx, props, count);
  return ok;
}

void InstallPairIterator(JSContext* ctx, JSAtom iterator_symbol)
{
  JSRuntime* rt = JS_GetRuntime(ctx);
  {
    std::lock_guard<std::mutex> lock(g_iterator_mutex);
    EnsureNativeClassId(rt, g_pair_iterator_class);
    if (!JS_IsRegisteredClass(rt, g_pair_iterator_class)) {
      JSClassDef definition{};
      definition.class_name = "Pair Iterator";
      definition.finalizer = Finalize;
      definition.gc_mark = Mark;
      JS_NewClass(rt, g_pair_iterator_class, &definition);
    }
  }
  JSValue proto = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, proto, "next", JS_NewCFunction(ctx, Next, "next", 0));
  JS_SetProperty(
      ctx, proto, iterator_symbol, JS_NewCFunction(ctx, IteratorSelf, "[Symbol.iterator]", 0));
  JS_SetClassProto(ctx, g_pair_iterator_class, proto);
}

JSValue MakePairIterator(
    JSContext* ctx, JSValueConst source, ReadPairs read, PairKind kind, PairString convert)
{
  if (!read(source))
    return JS_ThrowTypeError(ctx, "invalid iterator receiver");
  JSValue result = JS_NewObjectClass(ctx, g_pair_iterator_class);
  if (!JS_IsException(result))
    JS_SetOpaque(
        result, new PairIterator{JS_DupValue(ctx, source), read, kind, convert ? convert : String});
  return result;
}

JSValue ForEachPair(JSContext* ctx,
                    JSValueConst source,
                    ReadPairs read,
                    int argc,
                    JSValueConst* argv,
                    PairString convert)
{
  if (!convert)
    convert = String;
  const auto* pairs = read(source);
  if (!pairs || argc == 0 || !JS_IsFunction(ctx, argv[0]))
    return JS_ThrowTypeError(ctx, "forEach requires a callback");
  const auto receiver = argc > 1 ? argv[1] : JS_UNDEFINED;
  // Read by index. A callback can change the sequence, so no entry reference
  // or iterator may outlive the conversion to independent JS strings.
  for (std::size_t i = 0; i < pairs->size(); ++i) {
    if (i >= kMaxSequenceLength)
      return JS_ThrowRangeError(ctx, "too many forEach iterations");
    LocalValue value(ctx, convert(ctx, (*pairs)[i].second));
    if (value.failed())
      return JS_EXCEPTION;
    LocalValue key(ctx, convert(ctx, (*pairs)[i].first));
    if (key.failed())
      return JS_EXCEPTION;
    JSValueConst args[] = {value.get(), key.get(), source};
    LocalValue result(ctx, JS_Call(ctx, argv[0], receiver, 3, args));
    if (result.failed())
      return JS_EXCEPTION;
  }
  return JS_UNDEFINED;
}

} // namespace neko::javascript
