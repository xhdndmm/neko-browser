# TESTING

neko-browser 将测试视为实现的一部分。任何重要行为都必须有验证策略。

## 运行测试

```bash
cmake --preset debug
cmake --build --preset debug --parallel
ctest --preset debug
```

只运行某个测试二进制：

```bash
./build/debug/bin/neko_base_tests            # base 模块测试
./build/debug/bin/neko_base_tests --gtest_filter='StatusTest.*'
./build/debug/bin/neko_browser_tests         # CLI 选项测试
```

## 测试分层

| 层级 | 目录 | 说明 |
| --- | --- | --- |
| 单元测试 | `tests/unit/` | 快速、无外部 I/O（除临时文件），覆盖各模块 |
| 集成测试 | `tests/integration/` | Phase 2+，引擎级流程 |
| 网络测试 | `tests/network/` | Phase 2+，本地 HTTP 服务器 |
| HTML/CSS/布局/渲染 | `tests/{html,css,layout,rendering}/` | Phase 3–6+ |
| 模糊测试 | `tests/fuzz/` | Phase 1+，parser 安全 |
| Web Platform Tests | `tests/web-platform/` | Phase 13+ |

> **现状（诚实标注）**：当前只建立了 `tests/unit/`（按模块）、`tests/cmake/`
> （CMake 预设校验）、`tests/pages/`（端到端页面与媒体夹具）；表中其余目录
> **尚未建立**。集成/端到端性质的测试暂置于 `tests/unit/{browser,renderer,ui}/`。

## 添加新测试

1. 在 `tests/unit/<module>/` 下新建 `xxx_test.cpp`。
2. 在 `tests/unit/CMakeLists.txt` 中把它加入对应测试二进制，或新建二进制。
3. 写有意义的断言 —— 覆盖率不是唯一指标，禁止为了覆盖率写无意义测试。

### 时间相关测试

不要用 `sleep_for` 去赌一个时间窗口：CI 机器负载不同，sleep 可能比预期多睡几十到上百毫秒，
让帧调度/动画断言随机失败（见 AGENTS.md §44，且不得靠放宽断言掩盖）。

- 需要推进动画、视频帧的测试用 `renderer::Page::SetAnimationClockForTesting()` 注入一个可手动
  推进的单调时钟（毫秒），不要真实等待；这样测试同时更快、跨平台稳定。
- 只能依赖真实时间的场景（Qt 冒烟测试、子进程事件循环）改用带超时的轮询
  （`WaitFor` / 有界重试），等状态到达再断言，而不是 `sleep` 之后只断言一次。
- 字体度量依赖系统字体栈，跨平台断言要留出合理容差，并优先比较引擎内部一致的两条路径
  （例如 SVG 文本整形与 layout 文本测量走同一个 advance 来源）。

## 内存与占用测量

`tools/measure_rss.py` 用 wait4(2) 的 rusage 测量任意命令的子进程峰值 RSS，无第三方
依赖（Linux/macOS；Windows 不受支持，用 `Get-Process <name> | Select PeakWorkingSet64`）：

```bash
python3 tools/measure_rss.py --label dump-dom -- build/release/bin/neko_browser \
    --url file://$PWD/tests/pages/forms.html --dump-dom
python3 tools/measure_rss.py --json -- <command>   # 机器可读输出
```

内存敏感路径的回归（例如截图的分带光栅化）应同时断言“输出与整页光栅化逐字节一致”
（`PageTest.BandedRasterizeMatchesFullRasterization`）与峰值 RSS——只看输出相等
无法发现缓冲区膨胀。

对象生命周期与实际内存归还是两件事，GUI 场景分开验证：

- `UiSmokeTest.ClosingTabReleasesThePage` / `ClosingTabInWindowReleasesThePage`
  用 `weak_ptr` 断言关闭标签页后 `Page` 被销毁（跨平台、确定性）；
- `UiSmokeTest.ClosingTabsReturnsMemory`（Linux + glibc）等待长页面首帧、历史记录提交
  和提交后的重绘完成，再采集 RSS。
  关闭最后一个标签后，等待新的空白标签激活且原页面的弱引用失效，再采集 RSS。
  这样能避免在布局尚未完成时取样，也能区分关闭前后同为一个标签的状态。
  glibc 会把已释放的块留在 per-thread arena 中，必须由 `base::ReleaseFreeMemory()`
  （`malloc_trim`）显式归还给 OS，否则对象已释放而 RSS 不动。断言很宽松
  （仅在载入增量 > 20 MiB 时要求释放 ≥ 1/4），sanitizer 构建只打印不断言。

WebIDL 一致性测试使用 CMake 配置时找到的 `NEKO_CLANG_FORMAT`。
仅安装 `clang-format-18` 的环境无需另建 `clang-format` 符号链接。

## Sanitizer 测试

```bash
cmake --workflow --preset asan     # ASan + UBSan
cmake --workflow --preset tsan     # TSan
```

发现内存错误 / 数据竞争 / UB 时必须修复，而不是关闭 sanitizer。
参见 [sanitizers.md](docs/development/sanitizers.md)。

## 覆盖率

```bash
cmake --workflow --preset coverage
cd build/coverage
lcov --capture --directory . --output-file coverage.info --ignore-errors mismatch
lcov --remove coverage.info -o filtered.info '/usr/*' '*/_deps/*' '*/tests/*' '*/build/*'
lcov --list filtered.info
```

覆盖率报告在 CI 中以 artifact 形式上传。

## 测试失败处理

当测试失败，先确定失败类别，再修复真正原因：

```text
测试代码 Bug
实现 Bug
基础设施 Bug
平台差异
规格理解错误
```

禁止通过删除测试、修改期望来掩盖问题（见 AGENTS.md §44、§61）。
