# JavaScript 模块

> 状态：**Partial**（Phase 8 里程碑 1 + 里程碑 2 子集：runtime + DOM 绑定 +
> 页面脚本执行 + 最小事件循环）

## 现状

### 里程碑 1：运行时

- **运行时**：QuickJS（quickjs-ng v0.16.1，MIT），经 FetchContent 固定版本构建。
  封装在 `neko::javascript` 自有接口之后（`ScriptEngine` / `ScriptValue`），
  第三方头文件不泄漏到公共 API（见 ADR 0008）。
- **能力**：ES2025 核心语言、`ScriptEngine::Evaluate/CallGlobal/GetGlobal/
  SetGlobal`、值转换（ToString/ToNumber/ToBoolean/JsonStringify）、
  项目自有 `console` 绑定、执行时限中断、内存上限。
- **集成**：CLI `--eval`；GUI DevTools Console 持久 REPL。

### 里程碑 2（子集）：DOM 绑定 + 页面脚本 + 事件循环

`DomBinder`（`neko/javascript/dom_binding.h`）把一个 `dom::Document` 绑定进
一个专用 ScriptEngine（每页一个 runtime），并注册以下面：

- **全局对象**：`document`、`window`、`setTimeout`、`clearTimeout`、
  `setInterval`、`clearInterval`、`addEventListener`/`removeEventListener`/
  `dispatchEvent`（window 别名，转发到 document）、`navigator`、`screen`、
  `matchMedia`，以及 DOM 接口构造器
  `Node`/`Element`/`HTMLElement`/`Document`/`Text`/`Comment`/
  `DocumentFragment`/`CSSStyleDeclaration`/`Event`/`CustomEvent`
  （其 `.prototype` 指向真实 wrapper 原型，因此 `x instanceof Element` 与
  `Element.prototype.foo = ...` 扩展都可用；直接 `new` 会抛 "Illegal
  constructor"）。
- **window === globalThis**：window 就是全局对象（浏览器语义），因此
  `window._G = {...}` 落在全局作用域，下一个 `<script>` 可用裸 `_G` 读取，
  反之亦然。这是 bing 那串 ~47 个脚本得以依次执行的前提：早期脚本定义全局、
  后期脚本消费。**window.self/top/parent/frames 均 === window**（引擎无帧树）。
  另外全局事件处理属性（HTML §8.1.7.2 的 `onload`/`onerror`/`onclick`/…）
  以可写 null 槽暴露为全局属性，脚本可裸读/裸赋值（事件系统暂不自动触发它们）。
- **window**：`navigator`、`screen`、`innerWidth`/`innerHeight`/
  `devicePixelRatio`（引擎默认视口 800×600@1x，与 `renderer::Page` 默认布局
  宽度一致；真实窗口尺寸的接入是后续工作）、`matchMedia`。
- **navigator**：`userAgent`（与网络栈发送的 UA 一致）、`platform`
  （按 OS 宏）、`language`/`languages`（默认 "en-US"）、`onLine`、
  `cookieEnabled`、`hardwareConcurrency`、`vendor`、`mimeTypes`（稳定的空
  legacy collection，支持 `length`/`item()`/`namedItem()`；尚未实现 MIME
  类型发现）。缺失的接口（如 geolocation/clipboard）不提供，
  `"x" in navigator` 诚实地返回 false。
- **screen**：`width`/`height`/`availWidth`/`availHeight`（800×600）、
  `colorDepth`/`pixelDepth`（24）。
- **Document**：`documentElement`、`body`、`head`、`readyState`（恒为
  `"complete"`，脚本在解析完成后运行）、`title`（读写）、`getElementById`、
  `querySelector(All)`、`createElement`、`createTextNode`、
  `currentScript`（只读：返回正在执行脚本体的 `<script>` 元素，非脚本执行
  期间为 `null`；`browser::RunPageScripts` 在每个脚本体执行前后设置/清除，
  见下）、`domain`（getter 返回页面 host；setter 只允许**缩短**到父域——
  按标签边界判定，非父域抛 `SecurityError`（带 `name`），空串恢复真实
  host；真实站点用它做跨子域通信的判定，bilibili 的域名探测代码依赖它
  可读；值本身尚未参与同源判定，也没有 PSL 守卫，见“未实现”）。
- **Node**：`nodeType`、`nodeName`、`textContent`（读写）、`parentNode`、
  `firstChild`、`lastChild`、`childNodes`、`appendChild`、`append`、
  `replaceChildren`、`insertBefore`、`removeChild`、`hasChildNodes`、
  `cloneNode`、`addEventListener`、`removeEventListener`、`dispatchEvent`。
  `append`、`prepend`、`replaceChildren`、`before`、`after`、`replaceWith`
  支持节点与字符串混排，按 [DOM 插入算法](https://dom.spec.whatwg.org/#concept-node-insert)
  保持片段内的顺序。`replaceChild(newChild, oldChild)` 返回被替换的旧节点。
  按 [DOM §4.4](https://dom.spec.whatwg.org/#interface-node) 支持 `getRootNode()`、
  `isSameNode()`、`isEqualNode()`、`compareDocumentPosition()` 及 Node 常量。
  树顺序和 Range 共享比较逻辑，分离树的排序在当前绑定内稳定。
  尚未实现 ShadowRoot，`composed` 选项返回普通根节点。Attr 尚未纳入节点比较。
- **Element**：`tagName`、`id`/`className`（读写）、`attributes`、
  `getAttribute/setAttribute/removeAttribute/hasAttribute/hasAttributes`、`children`、
  `firstElementChild`、`querySelector(All)`、`getElementsByTagName`、
  `getElementsByClassName`、`innerHTML`（读写）、`innerText`（读；
  **textContent 近似**——真实 innerText 是渲染文本：隐藏元素剔除、
  空白归一化，本引擎暂未实现布局相关 innerText）、
  `style`（CSSStyleDeclaration）。
- **CSSStyleDeclaration** 支持 `cssText`、`length`、`item()`、数字下标、
  `setProperty/getPropertyValue/getPropertyPriority/removeProperty` 以及
  一组直接访问器（width/height/color/background-color/font-size/...），
  `element.style` 保留对象身份，读写内联 style 属性。`getComputedStyle` 每次返回
  一个独立的只读声明，写入会抛出 `NoModificationAllowedError`。
  内联属性名保留 CSS 变量的大小写，支持 `important` 优先级，拒绝通过单值接口
  传入多条声明。内联简写仍以原属性名枚举，尚未实现完整的 CSSOM 简写展开和语法校验。
- **事件循环**：`setTimeout/setInterval/clearTimeout/clearInterval` +
  `DomBinder::RunPendingTimers()`（到期即执行，重复定时器按间隔累加避免漂移）；
  `addEventListener` 注册的监听器可通过 `dispatchEvent`（JS 侧，元素或
  document）或 `DomBinder::DispatchEvent` / `DomBinder::DispatchDocumentEvent`
  （C++ 侧）同步派发。window 与 document 共享同一事件目标集：window 级
  监听器存储在 document 节点下。

**页面 Web API（Phase 8 M3 子集）**：`browser::RunPageScripts` 通过
`PageScriptServices` 接线后，页面脚本可使用：

- `window.localStorage`（按页面 origin 分区）：`getItem`/`setItem`/
  `removeItem`/`clear`/`key(i)`/`length`。数据由 C++ `storage::LocalStorage`
  持久化到 profile（跨导航保留）；对象使用全局不可直接构造的 `Storage`
  接口及其 prototype。无 sessionStorage/storage 事件。
- `window.fetch(url)`：返回 Promise，解析为最小 Response 对象
  （`status`/`ok`/`statusText`/`url`/`headers.get(name)`/`text()`/`json()`）；
  相对 URL 按页面 base 解析；网络错误 reject。同步网络调用立即 resolve，
  由 microtask 泵送推进 `await`/`.then` 链。无 Request/AbortController/
  FormData。
- `window.indexedDB`：`open(name[, version])`/`deleteDatabase(name)`（返回带
  `onsuccess`/`onerror`/`onupgradeneeded` 与 `result`/`error`/`readyState`
  的 IDBRequest 风格对象，回调经 microtask 派发）；`IDBDatabase` 提供
  `createObjectStore`/`deleteObjectStore`（仅升级事务内）/`transaction`/
  `objectStoreNames`；`IDBTransaction` 提供 `objectStore`/`oncomplete`/
  `onabort`/`abort`（只读事务写入同步抛 `ReadOnlyError`，auto-commit）； 
  `IDBObjectStore` 提供 `add`/`put`/`get`/`delete`/`clear`/`count`/`getAll`
  （keyPath/autoIncrement 支持，键为 number|string，值走 JSON 结构化克隆
  子集，重复 add 报 `ConstraintError`）。数据由 C++ `storage::IndexedDbStore`
  按 origin 持久化到 `indexed_db.txt`（跨导航保留）。无游标/索引/范围、
  无 Date/BinaryData/循环克隆；错误对象带 DOMException 风格 `.name`。
- `window.matchMedia(query)`：按引擎固定视口（800×600）对常见媒体查询
  求值（`(min|max)-(width|height): Npx`、`orientation`、`prefers-color-scheme`、
  `prefers-reduced-motion`、`(any-)pointer`/`hover`），逗号列表按 OR 求值；
  返回的 MediaQueryList 是静态的（`addEventListener`/`removeListener` 等
  为 no-op），未知特性保守返回 `matches:false`。
- **HTMLMediaElement（`<video>` 子集）**：`play()`/`pause()`（非媒体元素
  上调用抛 TypeError）、`currentTime`（读写，秒）、`duration`/`paused`
  （只读，无媒体时 duration/currentTime 为 NaN、paused 为 true）。状态由
  页面的视频帧时钟驱动（与 GIF/定时器同泵），对应
  `Page::PlayVideo/PauseVideo/SeekVideo/VideoDuration/VideoCurrentTime`。
  无 `controls`/音轨/缓冲（buffered/readyState 未实现）。
- **Canvas 2D（最小真实子集）**：`<canvas>` 使用独立
  `HTMLCanvasElement.prototype`；`getContext("2d")` 对同一元素返回稳定的
  `CanvasRenderingContext2D`，未知 context 类型与 WebGL 返回 `null`。context
  支持 `fillStyle`（CSS 颜色）与 `fillRect(x, y, width, height)`。首次绘制建立
  300×150 透明 RGBA backing store，矩形按画布边界裁剪并执行 source-over
  合成；canvas 作为 replaced element 进入 layout、`DrawImage` 和最终 raster，
  不是只为脚本消错的空对象。JS 绑定测试覆盖 context/颜色/绘制回调，renderer
  像素测试覆盖默认尺寸、透明背景、裁剪及半透明 source-over。CCTV13 直播页
  实测生成 71×71 二维码 canvas，`jquery.qrcode.min.js` 的同步脚本错误由 1 降为
  0。当前无 width/height 属性变化时重建 backing store、clearRect、路径、文字、
  变换、渐变、drawImage、getImageData/putImageData、导出及 WebGL。
- `window.performance`：`now()`、`timeOrigin`、`timing.navigationStart`
  （均为页面加载起点）。bing 的启动脚本读取 `performance.timing.
  navigationStart`。
- `new CustomEvent(type, {detail, bubbles, cancelable})`：Event 的子类构造器，
  `detail` 默认 null；`CustomEvent.prototype` 继承 `Event.prototype`。
  脚本间用 CustomEvent 携带数据派发事件。

**Promise / 微任务**：`ScriptEngine::Evaluate`/`CallGlobal` 在求值后泵送
QuickJS 的 job 队列（promise 的 `.then` 延续、async 函数），因此顶层启动的
`async` 函数能推进到完成；定时器回调和事件派发后同样泵送。未处理的
rejection 通过 `JS_SetHostPromiseRejectionTracker` 记录，在微任务检查点
（job 队列清空后）报告为 `Uncaught (in promise) ...`，与浏览器的
unhandledrejection 时序一致（同一轮内被 `.catch` 的不报告）。执行时限通过
中断处理器同样适用于 job 泵送。

**页面集成**：`browser::RunPageScripts`（`neko/browser/page_scripts.h`）在
HTML 解析后按文档顺序执行页内 `<script>`，全部脚本执行完后向 document
派发 `DOMContentLoaded` 与 `load`（近似：真实浏览器在子资源全部加载后才
触发 `load`，同步引擎没有该信号），随后重跑样式级联（脚本可改 DOM）。
`BrowserController::LoadBytes` 在发布页面之前调用它，并把运行时句柄存到
Tab（`PumpScriptTimers` 供工作者线程推进定时器）；GUI 用 50ms QTimer 驱动；
CLI `--url` 路径同样执行脚本。

**外部脚本与 async/defer**（WHATWG HTML §4.12.1 的 classic 模型）：

- classic（无 async/defer）：按文档序抓取并同步执行，阻塞后续脚本；
- `defer`：在全部 classic 脚本之后按文档序执行（解析已完成，与规范一致）；
- `async`：在 classic+defer 阶段之后按文档序执行 —— 同步引擎的文档化近似
  （不抢占管线，无法先于更早的 classic 运行）。
- 外部脚本经同一网络栈（生产带 Cookie）抓取；`<script type="module">`
  按 ES 模块求值（见兼容性矩阵的 ES 模块行），classic 脚本中的动态
  `import()` 也已接通。

**动态插入的 `<script>`**（2026-10，WHATWG HTML §4.12.1 "prepare the script
element"）：页面通过 DOM API 插入的脚本现在会真正执行，而不只是进入 DOM。

- **触发点**：`appendChild`/`insertBefore`/`replaceChild`/`append`/
  `prepend`/`before`/`after`/`replaceWith`/`insertAdjacentElement`/
  `Range.insertNode` 等插入路径统一经过 `InsertNodeChecked`；节点插入后
  若已连到 document，则遍历插入子树收集 `<script>`，每个元素**只执行一次**
  （"already started" 集合）。插入未连接的游离子树不执行，等整棵子树接入
  document 时才执行；移动/重复插入不会再次执行。
- **内联/外部**：内联脚本在全局作用域执行其文本；外部脚本经与解析期外部
  脚本完全相同的 `ScriptFetcher` 路径抓取（Cookie、重定向、no-cors 请求
  上下文），HTTP >= 400 视为抓取失败。
- **`document.currentScript`**：执行期间指向该动态元素，结束后恢复此前值
  （动态脚本可能在另一个 classic 脚本执行中被同步插入，因此必须保存/恢复）；
  动态插入的 module 求值期间恒为 `null`。
- **事件**：动态外部脚本完成后，当前文档在后续事件循环轮次派发非冒泡
  `load` 或 `error`。派发时才查找监听器，支持在插入后立即注册回调。
  回调触发的新请求留到下一轮，文档销毁时丢弃未派发事件。
  对照 [HTML 脚本处理模型](https://html.spec.whatwg.org/multipage/scripting.html#prepare-the-script-element)，
  这里只延后通知。获取和求值仍同步，求值失败仍走 `error`，内联脚本保留原有的同步通知。
- **执行时机**：classic 动态脚本在插入调用内同步执行，因此按插入顺序执行；
  这是对规范“动态 classic 脚本默认 async”的文档化近似（引擎网络抓取本身
  是同步的，且顺序执行正好满足 `async=false` 的顺序加载器）。`defer` 对
  动态插入的脚本无效（与规范一致）；`async` 被接受但不改变顺序。
- **不执行的路径**：解析器创建的脚本只由加载阶段执行；`innerHTML`/
  `insertAdjacentHTML`/片段解析产生的 `<script>` 一律标记为已启动，即使
  之后被移入 document 也不会执行（HTML §4.12.1）。
- **module**：动态插入的 `<script type="module">` 按模块求值，外部模块以
  自身绝对 URL、内联模块以 document URL 作为 import 解析基准；加载后插入的
  import map 被忽略（DEFERRED）。

`PageApis::execute_script_element` 是 JavaScript 绑定层与浏览器层的接缝：
绑定层负责 connected/once/innerHTML 抑制与 `currentScript` 栈，浏览器层
`browser::RunPageScripts` 负责抓取、module 求值与 load/error 派发。插入钩子
对未接线 `PageApis` 的独立 `DomBinder` 是惰性的（不伪造执行）。

**测试**：107 个 JS 单元测试 + 浏览器集成测试（脚本执行/console/错误/
定时器/外部脚本/文档序/defer/async/失败不中断/生命周期事件/promise 泵送/
未处理 rejection/localStorage/fetch/多图并行解码/页面 origin/`window ===
globalThis` 全局互通/事件处理属性/CustomEvent/innerText/matchMedia/
performance.timing）。ASan 无泄漏、TSan 无数据竞争。

### 外部 JavaScript 模块（Partial）

静态和动态插入的模块入口使用 `DomBinder::FetchModuleScript`，与 import 和
import() 共用 [HTML 模块加载算法](https://html.spec.whatwg.org/multipage/webappapis.html#fetch-a-single-module-script)
的响应检查。来源授权、成功状态、正文和
[JavaScript MIME 类型](https://mimesniff.spec.whatwg.org/#javascript-mime-type)
均通过后才按 UTF-8 解码。入口重定向后，import.meta.url 和相对导入均使用最终地址。
`PageScriptsTest.ModuleEntriesAndImportsRequireSuccessCorsAndJavascriptMimeType`
覆盖错误类型、缺失类型、HTTP 错误和跨源授权。
`PageScriptsTest.RedirectedModuleResolvesImportsAndMetaUrlAtDestination`
覆盖跳转后的入口。

有重定向的依赖通过 `ScriptEngine::SetModuleSourceFetcher` 返回响应网址。
QuickJS 仍按请求网址复用模块，import.meta.url 和下一级导入则使用响应网址。
[模块映射表](https://html.spec.whatwg.org/multipage/webappapis.html#module-map)的键保留片段，
HTTP 传输删除片段。`PageScriptsTest.ImportedModuleRetainsCacheKeyAndUsesRedirectedBase`
和 `ModuleFragmentsAreDistinctWithoutReachingTransport` 覆盖这两层语义。

限制包括凭据模式在完整模块图中的继承、非 JavaScript
模块和异步下载。显式 `crossorigin="use-credentials"` 目前应用于外部入口。

### XHR 完成任务（Partial）

`send()` 仍同步获取数据。异步模式下，事件循环持有每次请求自己的响应及 XHR 引用，
按请求代次检查后发布，重新 `open()` 或 `abort()` 不会让旧任务交付新数据。
每次异步完成后进行 [HTML 微任务检查](https://html.spec.whatwg.org/multipage/webappapis.html#perform-a-microtask-checkpoint)，
回调可以取消本轮已到期的定时器。交互模式仍遵守脚本执行预算。
测试见 `FetchTest.Xhr*`。

`open()` 和 `setRequestHeader()` 检查 HTTP 方法与字段语法。
脚本不能设置 [Fetch 禁止的请求头](https://fetch.spec.whatwg.org/#forbidden-request-header)，
包括 Cookie、Origin 和代理保留字段。重复字段保留首个名称并合并值。
发送后修改标头或凭据模式会得到 [InvalidStateError](https://xhr.spec.whatwg.org/#the-setrequestheader()-method)。

### 脚本内的样式和布局读取（Partial）

脚本写入后，在首次读取样式、元素几何或交叉观察目标之前，通过 `PageApis::flush_layout`
同步执行本批所需的级联和布局。只有属性变化时沿用局部重算，结构或文本变化走完整重算。
回调运行在拥有文档的脚本线程，借用的根节点仅在回调内有效，不执行用户脚本。
连续读取不会重复触发，浏览器仍消费变更标志以更新标题、帧和图片。
[CSSOM 计算样式](https://drafts.csswg.org/cssom/#dom-window-getcomputedstyle) 对象在属性读取时
检查布局版本。相同版本复用已序列化的值，移除节点后读到空值，重新连接后按最新级联更新。
`style::SerializeForCssom` 输出长属性、四边简写、继承的自定义属性和
[CSS Color 4 的 sRGB 颜色](https://drafts.csswg.org/css-color-4/#serializing-sRGB-values)。
部分尺寸仍输出计算值（如百分比或 `calc()`），尚未全部转换为布局后的实际像素值。
未实现伪元素样式查询，带非空伪元素参数时返回空声明。

### 结构化克隆（Partial）

[`structuredClone`](https://html.spec.whatwg.org/multipage/structured-data.html#structuredserializeinternal)
在所属脚本线程内复制对象图。循环和重复引用在新图中保持身份，普通对象只枚举自有可枚举
字符串键。保留稀疏数组长度、BigInt、Date、ArrayBuffer、DataView 和类型数组的视图关系。
Map 和 Set 在进入键值 getter 前先保存条目顺序。RegExp 保存模式和标志并重置 `lastIndex`。
按原生类型识别缓冲区，不调用页面自定义的 `constructor`。
单次克隆的对象嵌套上限为 128 层，对象数和单个集合的条目上限均为 65,536。超限、不可克隆值和失效视图抛出
`DataCloneError`，普通属性 getter 自身的异常原样传播。
`{transfer}` 支持可迭代的普通 ArrayBuffer 列表。实现先验证和复制，再统一分离源缓冲区。
暂不支持转移 MessagePort、SharedArrayBuffer 或保留可调整缓冲区的容量属性。

[`MessagePort.postMessage`](https://html.spec.whatwg.org/multipage/web-messaging.html#message-ports)
使用相同的克隆算法，接受转移列表或 `{transfer}`。消息在脚本线程上立即复制，计时器泵
负责后续投递。接收端口和载荷由队列保活，投递完成、关闭后清理或页面销毁时释放。
通信仅限同一绑定环境。

### 同文档导航（Partial）

`pushState` 和 `replaceState` 按 [HTML 的地址重写规则](https://html.spec.whatwg.org/multipage/nav-history-apis.html#can-have-its-url-rewritten)
校验目标。解析失败、身份信息变化或跨源时抛出 `SecurityError`，浏览器不会先写入历史。
省略地址、空字符串和 null 保持原地址。文档 URL、节点 baseURI、脚本读到的链接和
动态 Fetch/XHR 请求使用更新后的地址。嵌入者若提供自定义 `PageApis::resolve_url`
会优先使用该解析器。静态脚本预取仍以页面初始地址为准。
`history.state` 在绑定层保留当前条目的一个结构化副本，同一条目的多次读取共享该对象。
克隆失败时不会更新地址、当前状态或调用宿主写入回调。可选的宿主 JSON 接口只用于导入
初值和兼容旧的嵌入者，不参与浏览器的状态读写。
`location.replace` 目前沿用 `assign` 的导航回调，跨条目遍历仍需重新加载。

### URL 和 URLSearchParams（Partial）

`new URL(input, base)`、`URL.parse` 和 `URL.canParse` 使用浏览器自己的 URL 解析器。
原型上的组件访问器按 [URL §6.1](https://url.spec.whatwg.org/#api) 读取和修改同一条记录。
`origin` 只读。写入无效 `href` 会抛出 TypeError 并保留原记录。组件编码和支持范围见
[URL 设计](../design/url.md)。

[链接的 URL 组件](https://html.spec.whatwg.org/multipage/links.html#api-for-a-and-area-elements)
和 `Location` 共用 URL 记录的读写逻辑。`<a>` 和 `<area>` 的组件写入会反映到
`href` 属性，`Location` 写入沿用浏览器的延后导航回调。脚本解析地址时保留片段，
Fetch 和 XHR 在传给传输层前去掉片段。片段里的问号不会变成查询参数。

`url.searchParams` 始终返回同一对象。改写 `href` 或 `search` 会更新列表，反向修改
列表后会在下一次读取 URL 时序列化。只读访问保留原始查询字节。URL 向 QuickJS GC
标记参数对象，解析记录由参数对象拥有，页面单独持有列表时也不会访问已释放的 URL。
测试入口为 `DomBinderTest.Url*`。

按 [URL §6.2](https://url.spec.whatwg.org/#interface-urlsearchparams) 支持字符串、
可迭代二元组和自有可枚举字符串键记录。重复键保留顺序，`delete` 和 `has`
可按值筛选。`sort` 稳定地按 UTF-16 码元排序。`keys`、`values`、`entries`、
`Symbol.iterator` 和 `forEach` 在遍历时读取当前列表。

绑定层对来自脚本的序列、记录与原生 `forEach` 循环设置了 65,536 项的处理上限。
迭代器在脚本线程上持有源对象，并向 QuickJS GC 报告这一引用。转换抛错时，
保留脚本抛出的值，放弃未完成的构造。测试入口为 `DomBinderTest.UrlSearchParams*`。

### MutationObserver（Partial）

按 [DOM §4.3](https://dom.spec.whatwg.org/#mutation-observers)，脚本线程在有匹配变更时
排入一个 QuickJS 微任务。投递前按创建顺序保存待通知观察者的索引，在每个回调前
取出该观察者的当前记录。这样，前一个回调可以取消后一个注册或继续修改 DOM，
`takeRecords()` 清空记录也不会改变本轮通知顺序。回调抛错后继续通知其他观察者。

`observe()` 支持在多个目标上注册，重复注册同一目标会更新选项。支持
`subtree`、可迭代的 `attributeFilter`（最多 65,536 项）、属性及字符数据旧值。
节点引用由 DOM 树或绑定层保留至文档释放。反射属性遵循
[HTML 属性反射](https://html.spec.whatwg.org/multipage/common-dom-interfaces.html#reflect)，
例如 `title = ""` 保留空属性。`innerHTML` 替换会合并为一条子节点记录。

现有限制包括未实现移除子树后的临时观察，属性命名空间和部分表单控件专用写入路径
没有完整覆盖。观察者由页面持有至绑定销毁，`disconnect()` 清除注册和记录。
回归入口为 `DomBinderTest.MutationObserver*`。

## 生命周期 / GC 注意点

每个页面在自己的脚本线程上持有独立的 QuickJS 运行时。
[quickjs-ng v0.16.1](https://github.com/quickjs-ng/quickjs/blob/v0.16.1/quickjs.c)
的 `JS_NewClassID` 计数器属于运行时，非零的输出参数会跳过分配。所有原生绑定
统一使用 `EnsureNativeClassId`，首次分配时在进程内同步，避免不同页面交错初始化
时为两种类型分配同一编号。每个运行时仍需独立检查 `JS_IsRegisteredClass` 并注册
类定义。原生对象和回调不跨脚本线程共享。测试见 `DomBinderConcurrencyTest`。

`DomBinder` 把 `window` 建成全局对象本身，因此页面在 `window`/全局上创建的
任意属性（如 bing 的 `window._G`、事件对象的 `window._ev`）都直接挂在全局
对象上，随页面 runtime 一起被 GC 回收。`Event` 类的 `gc_mark` 回调标记其
opaque 中持有的 `target`/`current_target`，否则一个"活"事件的 target（如
document wrapper）只靠 GC 看不到的引用计数存活，runtime 销毁时会触发
`JS_FreeRuntime` 的 `gc_obj_list is empty` 断言。`~Impl` 显式删除它安装到
全局对象的每个属性（含 window/self/top/parent/frames 自引用）以保持 teardown
确定性。

## bing.com 实测（阶段 1：脚本链打通）

`window === globalThis` 修复后，bing 首页的脚本链不再从首个 `window._w` 处
断开（此后 `_G`、`EventsToDuplicate`、`sj_evt`、`Feedback` 相继可用），搜索框
`<textarea id="sb_form_q">` 正常渲染。残余报错与真实浏览器控制台一致，均为
bing 自身问题：

- `_w is not defined`：bing 脚本 1 在脚本 31 定义 `_w` **之前**就执行
  `_w.sj_pt=sj_pt`。任何符合规范的浏览器都会在此抛 ReferenceError（bing
  控制台常年有该报错），且不致命（后续脚本继续执行并定义 `_w`）。
- `Feedback is not defined` / `.controller` / `.trigger` / `.match` of
  undefined：均来自 bing 的动态模块加载器（`_w.rms.js`）与遥测脚本，依赖其
  异步模块时序；同步引擎不仿真该时序，故这些辅助脚本报错但不阻塞主渲染。
- 搜索框本身是服务端渲染进 HTML 的（非纯 JS 现拼），脚本链负责的是建议、
  IOTD、登录态、反馈等增强功能。

**历史注记（2026-10 撤销）**：曾为消除上述 ReferenceError 在引擎里注入过
`window.jQuery`/`$`/`_w`/`_d`/`Feedback`/`BM`/`Log` 的假对象。该做法被
bilibili 实测证伪 —— bundle 检测到 `window.jQuery` 为真值后会写
`jQuery.fn.lazyload`，在假对象上直接崩溃（“cannot set property 'lazyload'
of undefined”）。**伪造全局已全部移除**：浏览器不定义这些名字，feature
detection 必须得到真实答案，页面自行降级或加载真正的库。详见
`docs/compatibility/compatibility-matrix.md` 的 “Web IDL 一致性” 行。

## bilibili.com 实测（2026-10：真实站点驱动的引擎修复）

www.bilibili.com 首页（Vue 3 SSR + hydration + 大量异步 chunk）作为真实站点
靶标，三种执行模式（进程内 / `--network-process` / `--renderer-process`）
加载后 **JS 错误为零**（修复前 46 个），推荐流卡片 394 张。修复链条（各带
回归测试）：

1. **伪造 `window.jQuery`/`$` 全局**（见上节）导致 bundle 在 `jQuery.fn`
   写入处崩溃 → 全部移除。
2. **Proxy 接收者**：Vue reactivity 以 `Reflect.get(target, key, receiver)`
   读取 DOM 属性，接收者是 Proxy。Web IDL 要求 Proxy（目标为实现接口的平台
   对象）透明工作；引擎此前对一切 Proxy 接收者抛 “detached node”，现
   `ResolveProxyReceiver` 在 `UnwrapNode`/`ImplFor` 及其全部调用点统一解包。
3. **Annex B 遗留 RegExp 静态属性**：`RegExp.$1` 等此前为 undefined，而
   bilibili 的日期格式化在 `test()` 后读 `RegExp.$1.length`。引擎包装
   `RegExp.prototype.exec`（test/match/replace/split 均经 `exec` 属性），
   在每次成功匹配时记录 $1-$9/lastMatch/lastParen/leftContext/rightContext/
   input，并把它们作为 RegExp 构造器上的访问器暴露。
4. **`template.content`**：`HTMLTemplateElement` 此前完全缺失，
   Vue 的 `insertStaticContent` 在 `content.firstChild` 处崩溃。现解析器与
   `createElement('template')` 均产出 `HTMLTemplateElement`，按 13.2.5.3
   将子节点路由进 contents fragment；`innerHTML` 读写 contents；
   `template.content` 可直接插入文档（借用 fragment 路径，children 移出、
   fragment 留空）。
5. **XHR 可写属性**：`withCredentials`/`timeout` 补上 setter（jQuery
   transport 对 `xhrFields` 逐属性赋值，此前抛 “no setter for property”）。
6. **`document.createEvent` + `initEvent`**（遗留 DOM Level 2/3 API）：
   LoginInfo emitter 的 `emit` 路径依赖；createEvent 支持常见接口名并抛
   `NotSupportedError`，init*Event 含 `InvalidStateError` 语义。

**后续批次（2026-10，动态图片子资源）**：懒加载站点在首屏后动态设置
`img.src`/背景图，此前不会被抓取（首屏图片仅在载入后统一抓取一次），且
`img` 的 **load/error 事件从未派发**（站点靠 `onload` 移除占位、`onerror`
走回退/换源）。现已修复：

- **认领式晚到抓取**：`Page::ClaimPendingImageSources` 按 (元素, URL)
  记忆每个源只处理一次；浏览器层在滚动/交互/定时器回调产生的 DOM 变更后
  调度复用池的增量 pass（`BrowserController::SchedulePendingImageFetch`，
  按标签页合并并发，中途有新变更则再跑一轮），CLI 在安静泵后跑
  最多 3 轮“抓取→派发事件”（覆盖一次回退换源）。稳态代价 = 一次 DOM 行走、
  零请求。
- **`img` load/error 事件**：抓取层把 (元素, 成功/失败) 经 Page 队列
  归纳，脚本线程上以**非冒泡**事件派发（不会误触 `<body onload>`）。
- **滚动感知 IntersectionObserver**：视口根是文档坐标下的可见带
  （`viewport_size` + `scroll_offset`），新增注册表 +
  `RefreshIntersectionObservers()`（返回是否有存活观察者），浏览器层在
  滚动处理与 50ms 定时泵中调用并当场投递回调——这是真实站点懒加载的
  驱动源。旧限制（“只在 observe() 时计算一次”）已移除。

验证：滚动探针（`intersecting` 随 `scroll_y` 翻转、无变化不重复回调）、
动态 `src` 探针（静态/动态图片均渲染）、`load`/`error` 探针
（`start|a-load|b-err`）、浏览器集成测试（定时器换源 → 晚到抓取 + load
事件到页）。**2026-10 第二批修复**：IO 的几何查询不再要求目标已有解码
图像（抓取**前**就要判定相交，此前行内 img 直接漏报）、`img.src` setter
置脏（IO 回调在定时器之外赋值）、抓取完成置脏（图片到达后帧泵重建——
滚动集成测试现断言**帧像素**包含抓取结果而不仅 DOM 状态）。**2026-10 性能批次**：脏标记分层为 `dom_dirty`（DOM 变更，驱动晚到抓取）与
`style_dirty`（级联输入变更，驱动全量重算）；媒体加载属性（`src`/`srcset`/
`sizes`/`loading`/`decoding`）只置前者，其余（类/样式/结构/普通属性）两者
都置。为此补齐了此前漏置脏的绑定：classList、dataset、逐属性
`style.width` 类 setter、节点插入/删除、文本 data、表单/链接反射 setter。
`RefreshLiveCollections` 改为按变更节点范围刷新（集合根不在变更节点祖先
链上则跳过；插入/移动节点会补刷新旧父节点与 fragment 源根）：2000 次
变更实测 3137ms→686ms。**剩余**：
bilibili 播放页画面需 MSE（NOT IMPLEMENTED，见兼容性矩阵“视频解码”行）；
无滚动截图中仅绘制视口内卡片封面（与浏览器不滚动时一致）。

## 所有权与生命周期

- 每个 `DomBinder` 拥有自己的 `ScriptEngine`（每文档一个 runtime）。
- 节点 wrapper 注册表把每个 wrapper 保活到 binder 销毁；从树中移除的节点
  由 binder 保留（`retained`），JS 可安全重新插入；`createElement` 创建的
  节点在插入文档前由 binder 持有。
- `document` 必须比 binder 活得久（binder 在页面加载时创建、随页面销毁）。
- `PageApis` 回调由浏览器层持有（`LocalStorage*`/网络栈），必须比 binder
  活得久（binder 随页面销毁，先于 controller）。
- 线程约束：与 `ScriptEngine` 一致，单个 binder 同一时刻只能在一个线程使用。

## 未实现（诚实标注）

- 属性 getter 仅覆盖上述子集；`childNodes`/`querySelectorAll` 返回快照数组
  （非活 NodeList）；无事件冒泡/捕获/默认行为；**module 脚本与动态 import**
  不执行；无 storage 事件。
- 插入操作会在移动任何参数前校验所有目标节点，避免失败时丢失已有子树。
  对无效的多参数插入，这可能与规范中先将节点移入临时片段再抛错的可观察顺序不同。
  尚未为所有树操作维护实时 Range 的边界点。
- Web API 子集：无 `sessionStorage`、`fetch` 无 Request/AbortController/
  FormData/取消；无 WebSocket/XHR。
- `Intl` 未编译进 quickjs-ng v0.16.1（需要升级引擎或引入 ICU 依赖，见
  依赖政策）；`navigator`/`screen`/`window.innerWidth` 等为引擎默认值
  （UA `neko-browser/0.1.0`、语言 "en-US"、视口 800×600@1x），真实窗口
  尺寸与浏览器语言尚未接入。
- async 脚本在同步引擎中按文档序在 classic+defer 之后执行（规范允许先于
  部分 classic 运行，本引擎为文档化近似）。
- microtask/Promise：job 队列在 Evaluate/CallGlobal/定时器/事件派发后泵送
  （见上文），但尚未与浏览器事件循环做完整对接（无宏任务/requestAnimationFrame）。
- Web IDL 完整类型系统（接口继承、字典、枚举转换等）。
- `document.domain` 的赋值**不**放宽引擎自己的同源判定（后者仍用页面真实
  origin），因此它目前只影响脚本读到/写到的值；且缺少 Public Suffix List
  校验（允许缩到 TLD）。在把该值接入 origin 比较之前必须先加 PSL 守卫。

## 长期架构目标

```text
JavaScript Engine → {Parser, AST, Bytecode, VM, GC} + Web IDL 绑定层
```

- QuickJS 仅作 JS runtime，**不得**替代 DOM/CSS/布局/渲染/导航/安全/存储。

## 绑定生成（WebIDL）

手写绑定与 `tools/webidl/gen.py` 生成的绑定共存。哪些成员可以进生成器、
如何新增、当前支持的子集与边界，见
[WebIDL 生成绑定](webidl-bindings.md)（决策记录：[ADR 0023](../architecture/adr/0023-webidl-generated-bindings.md)）。

## 参考

- ECMAScript Specification
- Web IDL Specification
- CSS Flexbox 1（auto margin/order/align-self）
- QuickJS: https://github.com/quickjs-ng/quickjs
