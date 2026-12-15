# 平台差异登记表

公共头（`include/zeta_process/process.hpp`）三平台一致；差异只存在于实现层。逐项登记已观察到的后端差异与吸收方式，下游消费方不应感知这些差异。

## 管道进程（spawn_pipe）

| 维度 | Windows（CreateProcess + 匿名管道） | POSIX（fork + execvp + 管道） | 吸收方式 |
| --- | --- | --- | --- |
| 进程组 | 无内建进程组概念；整树终止靠工具帮助快照枚举后代 | 子进程 `setpgid` 自成组，终止时整组发信号（进程组为后代枚举的兜底） | `terminate_tree()` 对外语义一致：杀光后代并回收根进程 |
| 退出码 | `GetExitCodeProcess` 原样返回 | `WEXITSTATUS`；信号终止为 `128 + 信号号` | 被信号杀死的退出码约定见公共头；两端测试只断言「已退出」与正常退出码精确值 |
| 终止强度 | `TerminateProcess` 立即终止，无优雅退出通道 | 直接 `SIGKILL` | `terminate_tree()`/`cancel()` 均为不可恢复强杀；需要优雅退出时由消费方先走正常输入关闭再等待 |
| 环境变量 | `GetEnvironmentStringsW` 基础上按不区分大小写键覆盖，`CREATE_UNICODE_ENVIRONMENT` | 继承 `environ` 后按精确键覆盖，经 `execvpe` 传入 | `SpawnOptions::environment` 语义一致 |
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
| close_stdin | 关闭伪终端输入写端，子程序读输入见 EOF | 无独立 stdin fd 可关（master 单流双向）；实现为不关闭，PTY 输入 EOF 靠会话终止/`close()` | 差异登记于此；管道模式下两端均真实关闭写端 |
| 行尾 | 控制台 Enter 产生 CRLF；`\r` alone 即完整一行 | 终端行规程（ICRNL）把 `\r` 映射为 `\n` | 测试与消费方写 PTY 输入时以 `\r` 结尾一行 |

## I/O 泵与背压

- 两端同一实现：每条输出流一个泵线程 + 有界队列（默认 1 MiB/流，可由 `stream_buffer_capacity` 调整）。队列满时泵线程阻塞 → 操作系统管道写满 → 子进程写阻塞，即背压不落在本进程内存上。
- Windows 管道为字节流；但 MSVC CRT 默认文本模式的子进程会把 `\n` 翻为 `\r\n`——这是子程序自身的 stdio 模式问题（如测试辅助程序须 `_setmode(_O_BINARY)`），库不做任何文本转换。

## 所有权与释放

- `DR-01` 单点释放：`Process::close()`（析构函数走同一路径）依次回收子进程、关闭伪终端、停泵、一次性关全部句柄/fd；重复调用幂等。
- 析构时子进程若仍在运行，先整树终止再释放——不存在「对象消失但进程残留」的路径。

## 验证状态如实申报

- Windows 路径：本机以 Ninja + clang++ 真实编译并跑通全部 10 个 ctest 场景（Debug 与 Release 各一遍，另有 ASan Release 构建 10/10）。ConPTY 尺寸 quirk、文本模式 CRLF 均由实测定位并回归覆盖。
- POSIX 路径：`src/process_posix.cpp` 以平台守卫隔离，本机（Windows）未编译、未测试，不得视为已验证。POSIX CI 上线前须在 Linux/macOS 首次构建验证 forkpty 头文件与 `execvpe` 可用性（glibc 与现代 macOS 均有），并跑通同一套 ctest。
