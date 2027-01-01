# CSS 模块

> 状态：**Implemented**（Phase 4，子集）

## 已实现

- 将 [CSS 绝对长度](https://www.w3.org/TR/css-values-4/#absolute-lengths)
  换算为 CSS 像素，`72pt`、`1in` 和 `96px` 等长。字号、数学表达式和
  宽高媒体查询使用同一套换算，设备倍率仍由渲染阶段处理。
  见 `AbsoluteLengthsUseCanonicalCssPixels` 和
  `PointSizedFontsAndCalculatedLengthsUseTheSameScale`。
- 链接样式表的 `background` 和 `background-image` 以实际响应 URL
  解析相对路径（含重定向和已匹配的 `@media`），保留 CSSOM 的原始声明。
  参见 [CSS Values §4.5.1](https://drafts.csswg.org/css-values-4/#relative-urls)
  和 `BrowserControllerTest.BackgroundImagesResolveAgainstWinningSheetResponseUrl`。
- `@media` 和[视口单位](https://drafts.csswg.org/css-values-4/#viewport-relative-lengths)
  使用同一 CSS 视口。首次布局、窗口大小、用户缩放和设备倍率改变时，
  如果 CSS 视口改变，重新计算样式。首次布局前保留 800×600 默认值。
  见 `PageTest.ViewportUnitsAndMediaQueriesFollowTheCssViewport`。
- `box-sizing: inherit` 逐层沿用父元素的计算值，支持根元素设置
  `border-box` 后用通配选择器显式继承。`unset` 和 `initial` 仍回到
  `content-box`。覆盖见 `StyleTest.BoxSizingInheritsOnlyWhenRequested`。

- tokenizer（ident/at-keyword/hash/数字/尺寸/百分比/字符串/标点/注释）
- parser 支持样式表（限定规则和 @media 嵌套）、声明块和 !important。
  按 [CSS Syntax 的声明解析步骤](https://drafts.csswg.org/css-syntax-3/#consume-declaration)
  区分顶层与括号内的分隔符，仅将末尾、顶层的 `!important`（忽略 ASCII 大小写）视为优先级。
  `ParseSingleProperty` 为 CSSOM 单次写入校验一个属性和一个值，拒绝夹带其他声明或优先级。
  具体属性的取值语法仍由级联处理，尚未实现全部 CSS 语法错误恢复。
- 选择器（实现位于 `neko::dom`，`querySelector` 与级联共用）：type/id/class/属性（全部操作符）/伪类(:first-child/:last-child/
  :nth-child/**:nth-of-type/:first-of-type/:last-of-type**/:root/:not(simple-selector))
  + 组合器（后代/子/相邻/后续兄弟），特异性计算；类型伪类按同类元素兄弟
  序号匹配（An+B 与 nth-child 同一算术）
- 颜色（#hex、rgb()/rgba()、~150 命名色）与类型化值解析
- **CSS 自定义属性**（CSS Custom Properties Level 1）：`:root` 上定义
  `--name`，任意属性用 `var(--name[, fallback])` 引用；自定义属性默认继承；
  var() 无法解析且无 fallback 时该声明在 computed-value 时无效（按 unset
  处理）。限制：不支持 var() 内嵌/fallback 内 var()、同一元素上的自定义
  属性链式引用。
- **逻辑属性**（CSS Logical Properties 1）：inline-size/block-size、
  min/max-inline-size、min/max-block-size、margin/padding-inline(-start/end)、
  margin/padding-block(-start/end)、border-block-start/end、
  border-inline-start/end；margin/padding-inline/block 支持 1–2 值展开；
  place-items 折叠为 align-items。
- **数学函数与视口单位**：`calc()`（+/- 线性组合，**2026-10 起支持 `*`/`/`**：
  按 CSS Values 4 §10.5，`*` 至少一侧为纯数字、`/` 除数须为非零纯数字，
  否则声明无效；`calc(2 * var(--x))` 这类真实站点写法此前整条被丢）、
  `min()`/`max()`/`clamp()`（参数可为 calc 表达式，支持嵌套 calc 与 var()）、
  `vw`/`vh`/`vmin`/`vmax` 单位。解析为线性组合（`percent% × 包含块 + offset
  px`），在布局时对包含块求值；`font-size` 的数学函数在样式时解析（百分比相对
  继承字号）。限制：嵌套 min/max 参数未实现。
- **aspect-ratio**（CSS Box Sizing 4）：`1`、`16/9`、`1 / 1` 形式；宽度确定、
  高度 auto 时由布局推导高度（显式高度优先）。
- **border-radius**：单一圆角（长度或百分比），背景填充按圆角矩形绘制
  （百分比相对盒宽）。限制：1–4 值/椭圆变体、圆角边框未实现。
- flex 属性解析：display:flex/inline-flex、flex-direction/flex-wrap/
  justify-content/align-items/align-content、flex-grow/flex-shrink/flex-basis、
  flex 简写、gap/row-gap/column-gap；**遗留 2009 前缀（2026-10）**：
  `display:-webkit-box/-webkit-inline-box`（映射为块级/行内级 flex）与
  `-webkit-box-orient/-box-flex/-box-pack/-box-align/-box-ordinal-group`
  → flex-direction/flex-grow/justify-content/align-items/order（同时给出
  现代属性时现代优先；`-webkit-line-clamp` 未实现）
- grid 属性解析：display:grid、grid-template-columns/rows
  （px/%/fr/auto/min-content/max-content + repeat()）、grid-column/row
  （含 start/end longhand）、gap（与 flex 共用）；**grid-gap/grid-row-gap/
  grid-column-gap 旧别名（2026-10）**映射到 gap/row-gap/column-gap
- **visibility**（2026-10，CSS 2.2 §11.2）：visible/hidden/collapse（非表格
  按 hidden）；继承，隐藏容器可由后代 `visibility:visible` 恢复；绘制层逐盒
  门控（隐藏盒保留布局空间）

## 未实现

- transform/动画/过渡、媒体查询完整求值（prefers-color-scheme 等按匹配
  处理，仅 print/speech 不匹配）
- calc 内的嵌套 min/max/clamp 参数、`-webkit-line-clamp` 独立生效
- border-radius 多值/椭圆/圆角边框；box-shadow；place-items 的 inline
  （justify）分量
- grid：minmax()、repeat(auto-fit/auto-fill)、命名线/区域
- 完整伪类集（:hover 等按不匹配处理）

## 架构

```text
CSS Source → Tokenizer → Parser → Stylesheet → Selector Matching → Cascade → Computed Style
```
