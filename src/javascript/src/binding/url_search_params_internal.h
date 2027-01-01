#pragma once

#include "neko/url/url.h"

#include <quickjs.h>

namespace neko::javascript {

// A URL strongly owns its [SameObject] query object. The query object owns
// the associated URL record, so retained params outlive a collected URL
// without a native back pointer or a JS reference cycle.
JSValue MakeUrlQueryObject(JSContext* ctx, url::Url value);
url::Url& AssociatedUrl(JSValueConst params);
void ResetUrlQueryObject(JSValueConst params);

} // namespace neko::javascript
