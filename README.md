# zeta-process

**进程与伪终端**：平台进程原语：子进程创建与监督、管道 I/O 泵、伪终端会话（Windows ConPTY 与 POSIX forkpty）、进程树终止与超时取消。

> 状态：进程与管道、PTY 会话、进程树终止、I/O 泵已实现并在本机（Windows/Ninja/clang++）全量测试通过；POSIX 后端已实现但待 POSIX 主机验证（见 `docs/platform-differences.md`）。本仓为独立仓库，由主仓在验收后以 Git submodule 钉版引入组装；执行计划与任务分解以本仓任务文档维护。

## 功能

- 进程创建、等待回收与退出码
- 双向管道与 PTY 的统一 I/O 泵接口
- 进程树终止、超时与取消语义

## 非范围

- shell 语义与具体命令工具（留主仓应用层）
- 策略判定（白名单与配额留消费方）

## 快速开始

首个标签发布前，下游仓库以下列目标方式接入本仓（接口以首个标签冻结的公共头为准）：

```cmake
find_package(zeta-process REQUIRED)
target_link_libraries(your_target PRIVATE zeta_process)
```

## 构建与测试

CMake presets 已建立（Windows 以 Ninja + clang++ 为准，POSIX 同名 preset 内容一致）：

```bash
cmake --preset windows-ninja-debug
cmake --build --preset windows-ninja-debug
ctest --test-dir build/windows-ninja-debug --output-on-failure
```

无 preset 的等价命令：

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
```

测试场景（每个场景一个 ctest 用例）：`exit_code`、`spawn_failure`、`big_output`、`big_output_stderr`、`bidirectional`（背压下双向 1 MiB）、`pty_echo_resize`、`kill_tree`、`timeout_cancel`、`handle_leak`（30 轮循环句柄计数）、`idempotent_release`、`env_filter`（默认空环境+十键白名单+删除键+全继承 opt-in）、`spawn_timeout`、`kill_single`、`running_then_wait`、`stdio_ignore`、`detached_option`、`move_assign_watchdog`。平台差异登记见 `docs/platform-differences.md`。

- 跑单个测试：`ctest --test-dir build -R <pattern>`
- 质量门：测试计数棘轮（只增不减、零未登记跳过）、ASan/UBSan 构建常绿。

## 依赖关系

| 关系 | 内容 |
| --- | --- |
| 上游 | 无（叶子仓，仅平台 API 与标准库） |
| 下游 | zeta-security、主仓应用层（内置工具与子进程） |
| 第三方 | 无第三方依赖 |

- 第三方只经 Git submodule 按锁定提交引入，禁止 FetchContent 与构建期下载。
- 许可证红线：GPL、LGPL、AGPL、MPL 一律先找替代、无替代则自研。

## 开发

参与开发（含 AI 智能体）先读本仓 `AGENTS.md`：它规定了命令、风格、测试与不可逾越的边界。

## 许可证

MIT，见 `LICENSE`。版权持有人行待确认后定稿。

