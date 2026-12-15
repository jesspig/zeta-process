#pragma once

// zeta_process: zero-dependency platform process primitives.
//
// Public contract (IF-01 / IF-02):
//   - spawn a child process either with anonymous pipes (spawn_pipe) or
//     attached to a pseudo terminal (spawn_pty);
//   - feed the child on stdin and pump stdout/stderr (or the merged PTY
//     stream) through bounded, back-pressured readers so that a child
//     producing large output while also consuming input cannot deadlock
//     against the parent;
//   - wait for exit with an optional timeout, read the exit code, resize
//     a PTY, and terminate the whole process tree with a single call;
//   - every platform handle/fd is owned at exactly one place and released
//     exactly once through close(); close() and the destructor are
//     idempotent, and destroying a still-running Process terminates its
//     process tree first (no orphaned children, no leaked handles).
//
// Platform differences never leak into this header: the same API and
// semantics apply on Windows (CreateProcess / ConPTY) and POSIX
// (fork+exec / forkpty). Observed backend differences are recorded in
// docs/platform-differences.md.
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

struct SpawnOptions {
  std::string executable;
  std::vector<std::string> arguments;
  std::string working_directory;
  std::vector<std::pair<std::string, std::string>> environment;
  bool merge_stderr_to_stdout = false;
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
  int exit_code = 0;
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
  [[nodiscard]] std::int64_t pid() const noexcept;
  [[nodiscard]] bool running() const;

  [[nodiscard]] WaitResult wait(int timeout_ms = -1);
  Error terminate_tree();
  Error cancel();
  Error resize_pty(std::uint16_t columns, std::uint16_t rows);
  Error write_stdin(std::string_view bytes);
  Error close_stdin();

  ReadStatus read_stdout(std::string& chunk, int timeout_ms = -1);
  ReadStatus read_stderr(std::string& chunk, int timeout_ms = -1);
  [[nodiscard]] std::string read_stdout_all();
  [[nodiscard]] std::string read_stderr_all();
  [[nodiscard]] Error last_error() const;
  void close() noexcept;

 private:
  explicit Process(std::unique_ptr<ProcessImpl> impl);
  std::unique_ptr<ProcessImpl> impl_;
};

}  // namespace zeta::process
