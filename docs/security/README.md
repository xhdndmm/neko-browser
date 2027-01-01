# Security 模块

> **Partial**。已有 Origin 模型、Cookie 规则和部分 CORS 检查。
> 当前范围与限制见[安全模型](security-model.md)。

## 现状（M1）

- `neko::security::Origin`（`src/security`）：scheme + host + effective port
  三元组，`IsSameOrigin` 同源判定，不透明 origin（data: 等）永不与任何
  origin 同源；`Serialize()` 输出规范形式（默认端口省略，不透明为 `"null"`）。
- 浏览器接入：每个标签页加载后记录页面 origin（`Tab::origin` /
  `TabSnapshot::origin`），GUI 可经快照读取。
- 测试：8 个单元测试 + 1 个浏览器集成测试。

## 未实现（诚实标注）

- 完整的跨源资源策略、CSP、安全上下文和权限系统。

## 参考

- HTML Standard — Origin / same origin
- [WHATWG Fetch](https://fetch.spec.whatwg.org/#http-cors-protocol)
- docs/security/security-model.md（威胁模型总纲）
