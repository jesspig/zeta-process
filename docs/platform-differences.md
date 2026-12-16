# 平台差异登记表

公共头（`include/zeta_process/process.hpp`）三平台一致；差异只存在于实现层。逐项登记已观察到的后端差异与吸收方式，下游消费方不应感知这些差异。

## 管道进程（spawn_pipe）

| 维度 | Windows（CreateProcess + 匿名管道） | POSIX（fork + execvp + 管道） | 吸收方式 |
| --- | --- | --- | --- |
| 进程组 | 无内建进程组概念；整树终止靠工具帮助快照枚举后代 | 子进程 `setpgid` 自成组，终止时整组发信号（进程组为后代枚举的兜底） | `terminate_tree()` 对外语义一致：杀光后代并回收根进程 |
| 退出码 | `GetExitCodeProcess` 原样返回；被库终止时以 `signaled` 标记改报无退出码 | `WEXITSTATUS`；信号终止（`WIFSIGNALED`）报无退出码并记录信号号 | `WaitResult::exit_code` 为 `optional`：正常退出（含非零）必有值，信号终止必为 `nullopt`；`terminating_signal` 在 POSIX 为信号号、Windows 为 0（未知） |
| 终止强度 | `TerminateProcess` 立即终止，无优雅退出通道；`cancel()` 在 Windows 即强杀整树 | `cancel()` 向进程组发 SIGTERM 并在宽限内等待（组发失败回退单进程）；`kill_tree()`/`terminate_tree()` 发 SIGKILL 整树/`kill()` 只杀根进程 | 优雅路径只有 `cancel(grace_ms)`：POSIX 为 SIGTERM 宽限语义（宽限到期报 `kTimeout` 且不强杀），强杀留 `kill_tree()` 单独入口；Windows 无优雅信号，cancel 与强杀等价（已登记差异） |
| 环境变量 | 完整替换：环境块恰为共同层解析后的集合；全空时块须为双 NUL（单 NUL 被本机 Windows 以 ERROR_INVALID_PARAMETER 拒绝，实测登记）；`CREATE_UNICODE_ENVIRONMENT` | 完整替换：`envp` 恰为解析后的集合，经 `execvpe` 传入 | 默认空环境 + 十键白名单过滤（见下「映射与登记偏差」）；全继承仅 `inherit_full_environment` 显式 opt-in；键去重在 Windows 大小写不敏感、POSIX 精确 |
| 工作目录 | `lpCurrentDirectory`，不存在则创建失败 | 子进程 `chdir`，失败经错误管道回传 | 均返回结构化 `kSpawnFailed`，无残留进程 |
| 可执行文件搜索 | `CreateProcessW` 默认搜索顺序（应用目录、系统目录、`PATH` 等） | `execvpe` 的 `PATH` 搜索 | 裸名在两端均可解析；含路径分隔符时按相对/绝对路径处理 |

## 伪终端（spawn_pty）

| 维度 | Windows（ConPTY） | POSIX（forkpty） | 吸收方式 |
| --- | --- | --- | --- |
| 会话建立 | `CreatePseudoConsole` + `PROC_THREAD_ATTRIBUTE_PSEUDO_CONSOLE`；本机实测还须同时在 STARTUPINFOEX 中以 `STARTF_USESTDHANDLES` 指向伪终端管道端，否则子进程会沿用父进程标准句柄（某些 Windows 版本的属性单独生效，两种写法并存无害） | `forkpty`，子进程成为会话首领并获得控制终端 | `spawn_pty()` 对外一致；上述 Windows  quirk 只留在实现层 |
| 输入输出 | 控制台输入/输出经一对匿名管道泵送，stderr 与 stdout 是同一控制台流 | master fd 单流双向，stderr 与 stdout 是同一终端流 | `read_stdout` 读唯一流，`read_stderr` 立即 EOF |
| 回显 | conhost 默认回显输入（终端行规程在 conhost 内） | 内核行规程默认回显（canonical 模式 + ECHO） | 回显由终端层产生、非库行为；测试以「回显 + 程序回复」双重断言 |
| resize 粒度 | `ResizePseudoConsole` 一次设定整组行列；子进程经控制台缓冲信息观察到新尺寸（无逐像素粒度）——规格开放问题 OQ-01 的本机结论：粒度即整组行列，无中间事件 | `TIOCSWINSZ` 设定行列并向会话首领组发 `SIGWINCH` | `resize_pty(cols, rows)` 一次调用设定整组尺寸；观察手段差异（缓冲信息 vs 信号）留给子程序自身 |
| EOF | 输出读端在伪终端关闭（`ClosePseudoConsole`）且缓冲排空后 EOF；子进程退出本身不必然让读端 EOF | slave 全部关闭后 master 读端 EOF（子进程退出即关闭 slave，通常直接 EOF） | 库在 `close()` 中先回收子进程再关伪终端、最后停泵（T-02 关闭顺序：先停泵后关句柄之外的进程回收在前）；消费方不应依赖「子进程退出即流 EOF」的子进程仅靠 wait 排空 PTY 时序，而应以读取到的期望内容或 `close()` 收尾 |
| close_stdin | 关闭伪终端输入写端，子程序读输入见 EOF | 无独立 stdin fd（master 单流双向）；投递 VEOF（Ctrl-D）字符：cooked 模式下为真 EOF，raw 模式下只是普通数据字节 | 差异登记于此并写入公共头契约；管道模式下两端均真实关闭写端；close_stdin 后写入两端均静默丢弃 |
| 行尾 | 控制台 Enter 产生 CRLF；`\r` alone 即完整一行 | 终端行规程（ICRNL）把 `\r` 映射为 `\n` | 测试与消费方写 PTY 输入时以 `\r` 结尾一行 |

## I/O 泵与背压

- 两端同一实现：每条输出流一个泵线程 + 有界队列（默认 1 MiB/流，可由 `stream_buffer_capacity` 调整）。队列满时泵线程阻塞 → 操作系统管道写满 → 子进程写阻塞，即背压不落在本进程内存上。
- Windows 管道为字节流；但 MSVC CRT 默认文本模式的子进程会把 `\n` 翻为 `\r\n`——这是子程序自身的 stdio 模式问题（如测试辅助程序须 `_setmode(_O_BINARY)`），库不做任何文本转换。

## 所有权与释放

- `DR-01` 单点释放：`Process::close()`（析构函数走同一路径）依次回收子进程、关闭伪终端、停泵、一次性关全部句柄/fd；重复调用幂等。
- 析构时子进程若仍在运行，先整树终止再释放——不存在「对象消失但进程残留」的路径。
- `Impl` 析构兜底：move 赋值覆盖活 `Process`、销毁未 close 的 Impl 时，先停 spawn 看门狗线程再回收子进程；`close()` 全程 catch-all，保证析构路径真实 noexcept（历史上未停看门狗线程会在此路径触发 std::terminate→abort，回归场景 `move_assign_watchdog` 覆盖）。


## 与 launcher 语义的映射与登记偏差

- **环境模型**：默认完整替换——子进程环境为空起步，仅 `SpawnOptions::environment` 中通过十键白名单过滤的条目进入（键匹配大小写不敏感、保留原键名、`environment_remove` 再删键：Windows 删除大小写不敏感、POSIX 精确）。当前白名单为 `PATH`、`SystemRoot`、`SystemDrive`、`WINDIR`、`TMPDIR`、`TEMP`、`TMP`、`LANG`、`LC_ALL`、`LC_CTYPE` 共十键，与上游原件逐键一致（经总监核对原件后改齐）；本 API 的值恒为字符串，无 undefined 值可跳过。全继承 opt-in（`inherit_full_environment=true`）绕过白名单：父环境为底 + 请求覆盖 + 删除键生效，属显式偏离入口。
- **spawn 超时**：`timeout_ms>0` 时看门狗到期以 `kill_signal`（默认 SIGKILL）终止子进程，`wait()` 报已退出且无退出码；`wait(timeout)` 仍只是有界等待、不改变进程存活。
- **cancel 与强杀分工**：`cancel(grace_ms)` 为优雅路径（见上表终止强度行）；`kill_tree()`/`terminate_tree()` 为强杀整树；`kill(signal)` 为单进程信号。旧版 `cancel()` 即强杀别名的语义已废止。
- **spawn 失败通道（登记偏差）**：本库同步返回 `Result<Process>`（失败在调用返回前可知），不模仿异步 error 事件；空命令同步报独立错误码 `kEmptyCommand`，口径与上游空命令同步抛错对齐。
- **stdio ignore 与 merge**：`ignore_stdin/stdout/stderr` 逐项接空设备（读端立即 EOF）；`merge_stderr_to_stdout` 为本库扩展项，上游无此项；PTY 会话忽略 ignore 选项。
- **detached**：默认（`nullopt`）POSIX 为自成组、Windows 为不建组；显式 true/false 两端均可达（Windows 映射 `CREATE_NEW_PROCESS_GROUP`）；PTY 会话下忽略。
- **stdin 写入**：关闭后、ignored 时、子进程退出后（含写时断管 EPIPE/ERROR_BROKEN_PIPE）一律静默丢弃报成功；其余写失败报 `kIoFailed`。注意写仍是同步阻塞语义：双向大流量时调用方须并发读写，契约见公共头。
- **PTY 定位**：`spawn_pty`/`resize_pty` 为本库扩展面（上游 launcher 无 PTY）；close_stdin 的跨平台差异已在公共头明示，不再笼统承诺两端语义相同。
- **close()/析构语义（C++ 新增）**：关闭或析构仍在运行的 `Process` 会整树终止并回收；没有「丢弃引用放行子进程」的模式，上游放手不管的用法迁移到此须注意此强杀语义（公共头已标注）。
- **launcher 抽象面取舍**：不设 ProcessLauncher 类型；静态工厂 `spawn_pipe`/`spawn_pty` 即映射面；name/confinement 等策略字段属消费层，本库不携带。
- **pid 哨兵**：`pid()` 在无子进程时返回 0（空对象/被移动/失败 spawn），为「无 pid」哨兵。
- **POSIX 探活修复**：`running()` 改用 `waitid(WNOWAIT)` 只窥探不回收，杜绝「先 running() 后 wait() 」在 POSIX 上丢失退出状态而挂死；回归场景 `running_then_wait` 在 Windows 本地冒烟通过（Windows 探活不回收、本无此问题），POSIX 行为以 CI 为准。
## 验证状态如实申报

- Windows 路径：本机以 Ninja + clang++ 真实编译并跑通全部 17 个 ctest 场景（Debug 与 Release 各一遍）。ConPTY 尺寸 quirk、空环境块双 NUL、文本模式 CRLF 均由实测定位并回归覆盖。
- POSIX 路径：既有实现已在总监 CI 的 Ubuntu/macOS 矩阵通过构建与测试（据 CI 证据）；本轮 POSIX 改动（环境替换 envp、waitid 探活、信号退出码、ignore 的 /dev/null、detached、SIGTERM 组取消、PTY VEOF）本机（Windows）未编译，仅经代码审查与 Windows 同场景冒烟，**以 CI 复验为准**，不得视为已验证。
