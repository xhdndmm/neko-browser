// Web IDL sequence / record conversion and live pair iterators. Values and
// callbacks are confined to the owning QuickJS context and its script thread.
#pragma once

#include <functional>
#include <optional>
#include <quickjs.h>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neko::javascript {

// An owned local QuickJS handle. Never store it beyond the current native
// call. Arguments and properties retained by a JS class have different lives.
class LocalValue
{
public:
  LocalValue(JSContext* ctx, JSValue value) : ctx_(ctx), value_(value) {}
  LocalValue(const LocalValue&) = delete;
  LocalValue& operator=(const LocalValue&) = delete;
  ~LocalValue()
  {
    JS_FreeValue(ctx_, value_);
  }
  JSValueConst get() const
  {
    return value_;
  }
  JSValue release()
  {
    return std::exchange(value_, JS_UNDEFINED);
  }
  bool failed() const
  {
    return JS_IsException(value_);
  }

private:
  JSContext* ctx_;
  JSValue value_;
};

using StringPairs = std::vector<std::pair<std::string, std::string>>;
using ConvertString = std::optional<std::string> (*)(JSContext*, JSValueConst);
// Headers use Web IDL ByteString, URLSearchParams uses UTF-8.
using PairString = JSValue (*)(JSContext*, std::string_view);
using ReadPairs = const StringPairs* (*)(JSValueConst);
enum class PairKind
{
  kKey,
  kValue,
  kEntry
};

void InstallPairIterator(JSContext* ctx, JSAtom iterator_symbol);
bool VisitSequence(JSContext* ctx,
                   JSValueConst input,
                   const std::function<bool(JSValueConst)>& visit);
bool ReadStringPairs(JSContext* ctx, JSValueConst init, ConvertString convert, StringPairs& pairs);
JSValue MakePairIterator(JSContext* ctx,
                         JSValueConst source,
                         ReadPairs read,
                         PairKind kind,
                         PairString convert = nullptr);
JSValue ForEachPair(JSContext* ctx,
                    JSValueConst source,
                    ReadPairs read,
                    int argc,
                    JSValueConst* argv,
                    PairString convert = nullptr);

} // namespace neko::javascript
