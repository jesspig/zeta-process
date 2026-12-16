#pragma once

// zeta_process: zero-dependency platform process primitives.
//
// Public contract:
//   - spawn a child process either with anonymous pipes (spawn_pipe) or
//     attached to a pseudo terminal (spawn_pty);
//   - feed the child on stdin and pump stdout/stderr (or the merged PTY
//     stream) through bounded, back-pressured readers so that a child
//     producing large output while also consuming input cannot deadlock
//     against the parent;
//   - wait for exit with an optional timeout, read the (optional) exit
//     code, resize a PTY, gracefully cancel (SIGTERM semantics), kill a
//     single process, or force-kill the whole tree;
//   - every platform handle/fd is owned at exactly one place and released
//     exactly once through close().
//
// C++-side additions relative to a plain launcher surface (registered
// here and in docs/platform-differences.md, not hidden):
//   - spawn_pipe/spawn_pty are synchronous and report failure through
//     Result instead of an asynchronous error channel, so the failure
//     check happens before the call returns;
//   - close() and the destructor terminate a still-running process tree
//     before releasing handles. There is no "drop the reference and let
//     the child run" mode: destroying a Process kills its tree;
//   - PTY sessions, merge_stderr_to_stdout, wait timeouts and the
//     read_*_all helpers are extensions of this library.
// There is deliberately no ProcessLauncher abstraction type: the static
// spawn factories on Process are the mapping surface, and policy-level
// fields such as confinement belong to the consuming layer.
//
// Platform differences are absorbed in the implementation layer wherever
// possible; the remaining registered differences (notably PTY
// close_stdin and graceful-cancel strength on Windows) are listed in
// docs/platform-differences.md, which is part of this contract.
//
// All fallible operations report a structured Error (E-PROC-01). No
// exception escapes this API, and a failed spawn leaves no process and
// no handle behind.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace zeta::process {

enum class ErrorCode : int {
  kOk = 0,
  kInvalidArgument,
  kSpawnFailed,
  kPtyUnavailable,
  kTerminateFailed,
  kIoFailed,
  kTimeout,
  kNotRunning,
  kEmptyCommand,  // executable was empty; rejected synchronously at spawn
};

struct Error {
  ErrorCode code = ErrorCode::kOk;
  std::string message;
  [[nodiscard]] bool ok() const noexcept { return code == ErrorCode::kOk; }
  explicit operator bool() const noexcept { return ok(); }
};

inline Error make_error(ErrorCode code, std::string message) {
  return Error{code, std::move(message)};
};

template <typename T>
class Result {
 public:
  Result(T value) : value_(std::move(value)) {}
  Result(Error error) : error_(std::move(error)) {}
  [[nodiscard]] bool ok() const noexcept { return value_.has_value(); }
  explicit operator bool() const noexcept { return ok(); }
  [[nodiscard]] const Error& error() const noexcept { return error_; }
  [[nodiscard]] T& value() & { return *value_; }
  [[nodiscard]] const T& value() const& { return *value_; }
  [[nodiscard]] T&& value() && { return std::move(*value_); }
  T* operator->() { return &*value_; }
  const T* operator->() const { return &*value_; }
 private:
  std::optional<T> value_;
  Error error_;
};

// Termination signals. kTerminate asks the process to exit (SIGTERM on
// POSIX; on Windows no graceful signal exists, so it is as forceful as
// kKill there). kKill is SIGKILL / TerminateProcess.
enum class Signal : int { kTerminate, kKill };

struct SpawnOptions {
  std::string executable;  // required; PATH lookup applies when it has no separator
  std::vector<std::string> arguments;
  std::string working_directory;  // empty = inherit the parent's directory
  // The complete requested environment for the child. Default empty.
  //
  // Environment model (replacement, not inheritance): by default the
  // child starts from an EMPTY environment and only the requested
  // entries whose keys match the built-in minimal allowlist
  // (docs/platform-differences.md) are passed; key matching against the
  // allowlist is case-insensitive and the requested key name is kept.
  // Entries in environment_remove are then deleted (case-insensitive on
  // Windows, case-exact on POSIX). Duplicate requested keys: the last
  // one wins (Windows matches keys case-insensitively).
  //
  // inherit_full_environment is the explicit opt-in escape hatch: the
  // child starts from the full parent environment, environment entries
  // override it, environment_remove deletes from it, and no allowlist
  // filtering happens. This mode deliberately deviates from the
  // filtered default and must be chosen consciously by the caller.
  std::vector<std::pair<std::string, std::string>> environment;
  std::vector<std::string> environment_remove;
  bool inherit_full_environment = false;
  // Spawn-level timeout: when > 0, the child is terminated with
  // kill_signal once this many milliseconds have elapsed since spawn,
  // and wait() then reports it as exited with no exit code. 0 disables.
  int timeout_ms = 0;
  Signal kill_signal = Signal::kKill;
  // Per-stream ignore: the child end is connected to the null device.
  // Reads on an ignored stream return kEof immediately (no pump runs);
  // writes to an ignored stdin are silently dropped. Ignored options
  // have no effect on PTY sessions (single terminal stream).
  bool ignore_stdin = false;
  bool ignore_stdout = false;
  bool ignore_stderr = false;
  // Process-group creation. Empty selects the platform default (POSIX:
  // detached/own group; Windows: not detached). True on POSIX puts the
  // child in its own process group; false keeps it in the parent group.
  // On Windows true maps to CREATE_NEW_PROCESS_GROUP. Ignored for PTY
  // sessions (POSIX PTY children always lead a session; Windows PTY has
  // no group notion here).
  std::optional<bool> detached;
  // Pipe mode only: fold stderr into the stdout stream. C++ extension;
  // PTY sessions always present one combined stream.
  bool merge_stderr_to_stdout = false;
  // Per-stream bound for the I/O pump queues (backpressure contract):
  // when a queue is full the pump thread blocks before reading more, so
  // the OS pipe fills and the child blocks instead of this process
  // buffering without bound. The bound is soft at chunk granularity: a
  // queue drained to empty always accepts the next chunk even if that
  // single chunk exceeds the capacity, so the effective bound is
  // max(capacity, one read chunk). 0 selects the default of 1 MiB.
  std::size_t stream_buffer_capacity = 0;
};

struct PtyOptions {
  SpawnOptions spawn;
  std::uint16_t columns = 80;
  std::uint16_t rows = 24;
};

enum class WaitStatus : int { kExited, kTimeout, kError };

struct WaitResult {
  WaitStatus status = WaitStatus::kError;
  // The child's exit code, or std::nullopt when the child was terminated
  // by a signal (cancel/kill/timeout on either platform, any termination
  // on Windows). A normally exited child always carries a value,
  // including non-zero exits. Valid only when status == kExited.
  std::optional<int> exit_code;
  // Signal number that terminated the child (POSIX), or 0 for a normal
  // exit and for terminated children on Windows (signal unknown there).
  int terminating_signal = 0;
  Error error;
};

enum class ReadStatus : int { kData, kEof, kTimeout, kError };

struct ProcessImpl;  // defined only in the implementation (src/process.cpp)

class Process {
 public:
  Process();
  ~Process();
  Process(const Process&) = delete;
  Process& operator=(const Process&) = delete;
  Process(Process&&) noexcept;
  Process& operator=(Process&&) noexcept;

  [[nodiscard]] static Result<Process> spawn_pipe(const SpawnOptions& options);
  [[nodiscard]] static Result<Process> spawn_pty(const PtyOptions& options);

  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] bool is_pty() const noexcept;
  // Child pid, or 0 when this object holds no child (default-constructed,
  // moved-from, or after a failed spawn). 0 is the sentinel for "no pid".
  [[nodiscard]] std::int64_t pid() const noexcept;
  [[nodiscard]] bool running() const;

  [[nodiscard]] WaitResult wait(int timeout_ms = -1);
  // Graceful cancel: POSIX sends SIGTERM to the child's process group
  // (falling back to the single child when group signaling is not
  // applicable, e.g. detached=false) and waits up to grace_ms for the
  // root to exit; on expiry it reports kTimeout and leaves the child
  // running for the force entries below. Windows has no graceful
  // signal, so cancel is a forceful tree termination there (registered
  // difference). Idempotent: canceling an exited child succeeds.
  Error cancel(int grace_ms = 5000);
  // Forceful single-process kill (root only, never descendants).
  Error kill(Signal signal = Signal::kKill);
  // Forceful whole-tree termination, then reap the root. Idempotent.
  Error terminate_tree();
  Error kill_tree();
  Error resize_pty(std::uint16_t columns, std::uint16_t rows);
  // Write bytes to the child stdin (or PTY input). POSIX blocks while
  // the OS pipe is full. Writing after close_stdin(), to an ignored
  // stdin, or after the child exited is silently dropped and reports
  // success; other I/O failures report kIoFailed.
  Error write_stdin(std::string_view bytes);
  // Close the stdin side exactly once; later calls succeed silently.
  // Pipe sessions deliver EOF to the child. PTY sessions differ by
  // platform (registered): Windows closes the terminal input; POSIX
  // delivers the VEOF character to the master, which is end-of-input
  // in cooked mode and plain data in raw mode.
  Error close_stdin();

  ReadStatus read_stdout(std::string& chunk, int timeout_ms = -1);
  ReadStatus read_stderr(std::string& chunk, int timeout_ms = -1);
  [[nodiscard]] std::string read_stdout_all();
  [[nodiscard]] std::string read_stderr_all();
  [[nodiscard]] Error last_error() const;
  // Single release path: stop the spawn watchdog, reap/terminate if
  // needed, stop the pumps, then close every owned handle exactly once.
  // Idempotent. NOTE (C++-added semantics): closing or destroying a
  // still-running Process terminates its whole tree; there is no mode
  // where dropping the object leaves the child running.
  void close() noexcept;

 private:
  explicit Process(std::unique_ptr<ProcessImpl> impl);
  std::unique_ptr<ProcessImpl> impl_;
};

}  // namespace zeta::process
