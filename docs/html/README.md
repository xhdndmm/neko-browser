# HTML 模块

> 状态：**Implemented**（Phase 3，子集）

## 已实现

- 表单数字校验（部分支持）遵循 [HTML 浮点数语法](https://html.spec.whatwg.org/multipage/common-microsyntaxes.html#floating-point-numbers)，
  以句点作为小数点。数字输入值使用严格语法，约束校验中的 `min`、`max`、`step` 也接受单个前导正号和末尾小数点。
  当前要求整个属性都是数字，不接受首尾空白或数字前缀后附带其他字符。测试见 `HtmlTest.*Number*`。
- 真实 tokenizer（非正则）：标签/属性（各引号风格）/注释/doctype/字符引用
  （数值 + **完整 WHATWG 命名字符引用表 2125 项**，含双码点序列，二分查找；
  旧名无分号集合按 WHATWG entities.json 生成）/RAWTEXT(style,xmp,iframe,
  noembed)/RCDATA(title,textarea)/PLAINTEXT(plaintext)/script data（含
  escape、double-escape 状态）
- 输入预处理：CRLF/CR → LF 归一化（§13.2.3.5）；EOF-in-tag 丢弃未闭合标签
- [分词状态机](https://html.spec.whatwg.org/multipage/parsing.html#tokenization)
  在判断 EOF 前处理待重新消费的字符，保留片段结尾的字面量 `<` 和 `<3`。
  回归覆盖普通文本、RCDATA、RAWTEXT、脚本、引号属性和字符引用边界。
- DOCTYPE 完整状态机：public/system identifier（单/双引号）、bogus doctype、
  force-quirks 标志（EOF/缺失标识符等错误置位）；属性值上下文按 §13.2.5.78
  规则处理（legacy 无分号名后接 `=`/alnum 时按字面输出）
- 树构建：initial → before html → before head → in head → after head →
  in body → text → after body，外加完整表格模式链：
  in table → in table text → in caption → in column group → in table body →
  in row → in cell，以及 **in select / in select in table**、
  **in template（含模板插入模式栈，2026-10）**；隐含 html/head/body、
  隐含 p/li/标题闭合、void 元素、
  hr/center 关闭 p、dd/dt 互闭、游离结束标签、EOF 骨架
- **表格容错（foster parenting）**：表格内误置的文本/元素被「寄养」到表格之前
  （§13.2.6.1、13.2.6.4.9-4.15），含 pending table character tokens 缓冲与
  清空栈至 table/table body/table row 上下文的算法
- [单元格解析](https://html.spec.whatwg.org/multipage/parsing.html#parsing-main-incell)
  和表格标题借用正文规则处理脚本、样式及文本控件时，保存表格的插入模式。
  匹配的结束标签恢复原模式，后续单元格和行仍归入原表格。
- **活动格式化元素列表的 marker**（td/th/caption 进入时插入，清栈回 table
  上下文时清除）+ Noah's Ark 条款 + adoption agency 算法（错嵌套格式化
  元素的领养/重建）
- **`<template>` 与 "in template" 插入模式（WHATWG 13.2.6.4.4 / 13.2.6.4.18，
  2026-10）**：`<template>` 在 in head / in body / in table 中按 in head 规则
  插入，压入活动格式化元素 marker，切换到 "in template" 并把该模式压入
  **模板插入模式栈**（`template_modes_`）。内容按 13.2.6.4.18 路由：
  base/basefont/bgsound/link/meta/noframes/script/style/template/title 走
  in head；caption/colgroup/tbody/tfoot/thead → in table，col → in column
  group，tr → in table body，td/th → in row（均先弹出当前模板模式再压入目标）；
  其它起始标签 → in body；character/comment/doctype → in body。
  `</template>` 弹出到 template、清除活动格式化至 marker、弹出模板插入模式并
  `ResetInsertionMode()`。按 13.2.5.3，插入目标为 `<template>` 的节点进入其
  独立的 template contents fragment（即 `template.content`），因此解析出的子树
  与 `template.content` 一致。`ResetInsertionMode` 遇到 template 节点时采用
  当前模板插入模式（13.2.6.1）；fragment parsing 的 template context 先压入
  "in template"（13.4），其节点仍写入返回的 `DocumentFragment`（context 元素
  本身从不插入）。**未建模**：frameset-ok 标志——本解析器无 in frameset 模式，
  该步骤没有可观察差异（见 `OpenTemplate` 注释）。
  模板独占其内容片段。片段以非拥有指针记录宿主，`parentNode` 仍为 `null`。
  按 [DOM 插入有效性检查](https://dom.spec.whatwg.org/#concept-node-ensure-pre-insertion-validity)，
  插入前沿父节点和宿主检查循环。深度上限为 512 层，片段和宿主共享一层，
  移动片段时只有实际插入的子节点占用深度。测试见 `DomTest.TemplateContents*`
  及 `DomBinderTest.TemplateContentRejectsHostMovesBeforeDetaching`。
- **form element pointer（WHATWG 13.2.1 / 13.2.6.4.7，2026-10）**：in body 的
  `<form>` 在指针非空且栈上无 template 时是 parse error 并忽略；否则若默认
  作用域内有打开的 form，先把它移出开元素栈再插入新元素，且仅当栈上无
  template 时把指针指向新元素。`</form>` 分两条路径：无 template 时以指针为
  目标（先清空指针），空或不在作用域内则忽略；栈上有 template 时改为移除
  最近的 in-scope form，指针不变。因此 template 内的 form 不影响外层 form
  所有权，连续兄弟 form 也可各自正常解析。
- **列表项闭合**：`<li>` 按 WHATWG 13.2.6.4.7 规则闭合——逐节点向上找打开的
  li，遇 special 元素（非 address/div/p，如嵌套 `<ul>/<ol>`）即停止，因此嵌套
  列表的 li 不会错误关闭外层 li；`</li>` 结束标签按 list item scope 判定
- after head 模式下 base/link/meta/style/script 等仍按 in head 规则追加到
  head 元素（head element pointer）
- 作用域判定：默认作用域 + button 作用域 + table 作用域 + list item 作用域
- 畸形 HTML 作为普通输入处理
- 字符集：解析前由 `neko::base::encoding` 完成检测与转码（BOM > HTTP
  Content-Type > meta 预扫描 > UTF-8 默认；见 ADR 0012），解析器只接收
  已转码的 UTF-8
- **foreign content（WHATWG 13.2.6.5，2026-10）**：`<svg>`/`<math>` 起始标签在
  in body 模式按 SVG（`http://www.w3.org/2000/svg`）/ MathML
  （`http://www.w3.org/1998/Math/MathML`）命名空间创建元素；其后由 tree
  construction dispatcher（13.2.6）按「adjusted current node」的命名空间切换到
  foreign content 规则：
  * 任意起始标签在 adjusted current node 的命名空间内插入；**自闭合标签立即弹出**
    （`<svg><circle/><rect/>` 中 circle 与 rect 是兄弟而非父子）
  * **MathML 文本集成点**（`mi`/`mo`/`mn`/`ms`/`mtext`）与 **HTML 集成点**（SVG
    `foreignObject`/`desc`/`title`，以及 `annotation-xml` 且 `encoding` 为
    `text/html`/`application/xhtml+xml`）内部按 HTML 规则解析，因此其中的 HTML
    标签仍属 HTML 命名空间
  * **越界起始标签**（`b`/`big`/`div`/`font`(带 color/face/size)/`p`/`table`/…）与
    `</p>`/`</br>` 会沿栈弹出 foreign 元素直到集成点或 HTML 元素，再按 HTML 规则
    重新处理
  * **「调整 SVG 标签名」表全量实现**（37 项：`lineargradient`→`linearGradient`、
    `foreignobject`→`foreignObject`、`clippath`→`clipPath` 等）；SVG 属性名调整
    （`viewbox`→`viewBox` …）与 MathML `definitionurl`→`definitionURL` 亦已实现
  * **`Any other end tag`**：沿栈向下查找匹配节点，找到即弹到该节点；若先遇到
    HTML 命名空间元素，则改用当前插入模式的 HTML 规则；否则（到栈顶仍未匹配）忽略
- **CDATA section（WHATWG 13.2.5.69-71，2026-10）**：tokenizer 新增
  `SetForeignContext`，由树构建器在每次取 token 前按 adjusted current node 更新；
  foreign content 中的 `<![CDATA[…]]>` 产生字符 token（`]]>` 被消费）；HTML 内容
  中的相同构造按 `cdata-in-html-content` 处理为以 `[CDATA[` 起始的 bogus comment

## 未实现

- processing instruction：`<?…>` 目前仍按 **bogus comment** 处理（tokenizer 既有
  行为，任务要求保持；`?` 由 tag open 状态直接进入 bogus comment）。注意现行
  WHATWG 已把 `?` 改为进入 processing instruction 状态（最终多被忽略或转为注释），
  本实现未单独建模 PI token，故对 `<?php … ?>` 这类输入会产出一条注释而非忽略
- foreign attribute 的命名空间化（`xlink:`/`xml:`/`xmlns:` 前缀 + XLink/XML/XMLNS
  命名空间）**NOT IMPLEMENTED**：`dom::Attribute` 仅存名字与值，无法表示
  前缀/本地名/命名空间三元组（见 §13.2.6.5「adjust foreign attributes」）
- SVG `<script>` 的执行步骤（13.2.6.5）**NOT IMPLEMENTED**：自闭合的
  `<script/>` 按普通弹出处理，不执行脚本
- in frameset 模式
- ~~无 fragment parsing~~ **已实现（2026-10）**：`html::Parser(html, context)` +
  `ParseFragment()` 按 WHATWG 13.4 用 context element 初始化栈/模式/tokenizer
  状态（title/textarea→RCDATA、script→script data、style/xmp/iframe/noembed/
  noframes/noscript→RAWTEXT、plaintext→PLAINTEXT），结果是一棵
  `DocumentFragment`；`innerHTML`/`insertAdjacentHTML` 已改走该路径（表格、
  select、RCDATA 上下文与 in-body 忽略游离 `td/tr` 的规则因此正确）。仍差：
  构造函数仍只按**标签名**选择 tokenizer 状态（不读命名空间），但 tree
  construction dispatcher 会采用 context 元素自身的命名空间（传入带 SVG/MathML
  命名空间的 context 会按 foreign content 解析其内容）；
  `insertAdjacentHTML` 的
  `beforebegin`/`afterend` 目前也用元素自身作 context（规范用父元素）
## 已修正的解析器缺陷（曾经的静默失真）

以下几项曾静默产出错误 DOM，现已修复并各有回归测试：

- **in-head `<noscript>` / `<noframes>`**：按 WHATWG 13.2.6.4.4 在脚本**启用**
  时切 RAWTEXT。此前该分支只插入元素、不切 tokenizer，也不弹出，插入模式仍
  停在 `kInHead` 且 `<noscript>` 留在开元素栈上，于是 `<noscript>` 内的第一个
  起始标签走 "in head anything else" 分支，`PopElement()` 弹出的是
  `noscript` 而不是 `head`；此后模式栈与开元素栈**整篇文档失步**：真正的
  `<body>` 被插到 `<head>` 之下，其后所有元素成了 `<html>` 的直接子节点，
  **`document.body` 全程为 null**。`<noscript>` 内容此前还会被解析成活动元素
  并触发真实网络请求（`<img src>`）。`<template>` 曾同样有失步风险，现已按
  WHATWG 13.2.5.3 把子节点路由进 template contents fragment（2026-10，见上文
  `<template>` 与 "in template" 条目）。
- **命名字符引用 13.2.5.78**：`for historical reasons` 规则只适用于属性上下文，
  且不查 legacy 名单。此前该拒绝逻辑被用在所有上下文并额外要求 legacy 名单，
  结果「缺分号」几乎在所有真实标记里都静默禁用实体。现缺分号仍展开：
  `&notit;`→`¬it;`、`&copyx`→`©x`、`Arts&ampcrafts`→`Arts&crafts`。
  **注意**：`html_test.cpp` 中原有两个用例把旧（错误）行为写成了断言，已随之更正。
- **重复属性（13.2.5.34）**：应保留**首个**，此前 `SetAttribute` 覆盖导致末个胜出。
  这不只是规范问题——它构成典型的解析器差异面（HTML 清洗器读首个，朴素过滤器
  常读末个）。

- **in select 缺失（2026-10 修复）**：此前没有 select 插入模式——`<select><option>a<option>b`
  产生 option 套 option；`<select><input>` 把输入框吞进 select；表格中的 select 不会
  被 `<td>`/`</table>` 正确打断。现按 13.2.6.4.16/17 实现 in select 与 in select in
  table（option/optgroup 兄弟化、`hr`、嵌套 select 弹旧开新、input/keygen/textarea 中止），
  回归覆盖 9 个用例（`OptionsBecomeSiblings` 等）。

## 命名字符引用（生成代码）

`src/html/src/entities_generated.inc` 由 `tools/gen_html_entities.py` 从
`tools/html/entities.json`（WHATWG HTML Standard §13.2.5.73 官方实体表，
https://html.spec.whatwg.org/entities.json）生成，**请勿手工编辑**。重新生成：

```bash
python3 tools/gen_html_entities.py
```

生成内容：2125 个 `&name;` 实体（按名称排序，二分查找；少数为双码点序列）
+ 106 个可省略分号的旧名（legacy set，由 entities.json 中无分号键推导）。

## 架构

```text
HTML Source → Tokenizer → Token Stream → Parser → DOM
```

参考：WHATWG HTML Standard。
