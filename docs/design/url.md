# URL 设计

> 位置：`neko::url`（`src/url/`）

## 为什么存在

URL 是浏览器一切网络活动的地基。解析、规范化、相对解析、Origin 计算必须精确且
可测试。

## 语义（Phase 1 范围）

- WHATWG URL / RFC 3986 风格：
  - scheme（小写）、authority（userinfo@host:port）、path、query、fragment
  - host 小写、IPv6 字面量（`[::1]`）方括号、默认端口省略
  - 特殊 scheme（http/https/ws/wss/ftp）强制 authority；空 host 报错
  - 相对引用解析（RFC 3986 §5.2）+ dot-segment 移除（§5.2.4）
- 百分号编码/解码（unreserved 集：`A-Z a-z 0-9 -._~`）
- 绝对地址和相对地址都在提取查询参数前分离片段。空引用保留原查询，清除片段。
- 表单字段使用独立的 [URL §5](https://url.spec.whatwg.org/#application/x-www-form-urlencoded)
  编解码接口 `FormEncodeComponent` 和 `FormDecodeComponent`。空格写成 `+`，
  字面量加号写成 `%2B`。解码先替换加号，再进行百分号解码，最后按
  [UTF-8 decode without BOM](https://encoding.spec.whatwg.org/#utf-8-decode-without-bom)
  转换字节，保留字段开头的 U+FEFF。
- `Origin()`：scheme://host[:非默认端口]

## 页面 URL 组件（Partial）

`NormalizeWebComponents` 在页面向脚本公开解析结果前应用组件编码，省略默认端口。
`GetComponent` 和 `SetComponent` 共享 [URL §6.1](https://url.spec.whatwg.org/#api) 的字段
语义，覆盖 HTTP(S) 常用组件。写入路径、查询、片段或用户信息时按字段分别编码分隔符。
将 `host` 改为不带端口的主机名会保留原端口。无效组件写入返回 false，保留原记录。
原生网络接口继续按请求目标规则编码。原生解析器对原始控制字符的处理比 WHATWG
的输入预处理更严格，端口和主机名赋值也只接受能完整解析的输入。

## 未实现（Phase 1 范围外）

- IDNA（非 ASCII 域名）
- `file:` 特例语义、opaque path（非特殊 scheme 的完整规范化）
- 完整 IPv6 校验

## 测试

见 `tests/unit/url/url_test.cpp`（含 RFC 3986 §5.4.1 全部 Normal Examples）。
