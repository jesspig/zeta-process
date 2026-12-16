// Windows backend: CreateProcess with anonymous pipes, ConPTY sessions,
// Toolhelp-based process-tree termination.

#include "internal.hpp"

#include <tlhelp32.h>

#include <algorithm>
#include <cwctype>
#include <map>
#include <queue>
#include <set>
#include <utility>

namespace zeta::process {
namespace {

std::string win32_error(const char* what, DWORD code) {
  return std::string(what) + " (Win32 error " + std::to_string(code) + ")";
}

bool utf8_to_wide(const std::string& input, std::wstring& output) {
  if (input.empty()) { output.clear(); return true; }
  const int size = MultiByteToWideChar(CP_UTF8, 0, input.data(), static_cast<int>(input.size()), nullptr, 0);
  if (size <= 0) return false;
  output.assign(static_cast<std::size_t>(size), L'\0');
  const int written = MultiByteToWideChar(CP_UTF8, 0, input.data(), static_cast<int>(input.size()), output.data(), size);
  return written == size;
}

// Quote one command-line argument following the inverse of the standard
// CommandLineToArgvW rules: quote when the argument is empty or contains
// a space, tab or quote; double backslashes that precede a quote or the
// closing quote; escape embedded quotes with a backslash.
std::wstring quote_argument(const std::wstring& arg) {
  if (!arg.empty() && arg.find_first_of(L" \t\"") == std::wstring::npos) return arg;
  std::wstring out = L"\"";
  std::size_t backslashes = 0;
  for (const wchar_t ch : arg) {
    if (ch == L'\\') { ++backslashes; continue; }
    if (ch == L'\"') {
      out.append(backslashes * 2 + 1, L'\\');
      out += L'\"';
    } else {
      out.append(backslashes, L'\\');
      out += ch;
    }
    backslashes = 0;
  }
  out.append(backslashes * 2, L'\\');
  out += L'\"';
  return out;
}

bool build_command_line(const SpawnOptions& options, std::wstring& command_line) {
  std::wstring exe;
  if (!utf8_to_wide(options.executable, exe)) return false;
  command_line = quote_argument(exe);
  for (const std::string& argument : options.arguments) {
    std::wstring wide;
    if (!utf8_to_wide(argument, wide)) return false;
    command_line += L' ';
    command_line += quote_argument(wide);
  }
  return true;
}

bool wide_to_utf8(const std::wstring& input, std::string& output) {
  if (input.empty()) { output.clear(); return true; }
  const int size = WideCharToMultiByte(CP_UTF8, 0, input.data(), static_cast<int>(input.size()), nullptr, 0, nullptr, nullptr);
  if (size <= 0) return false;
  output.assign(static_cast<std::size_t>(size), '\0');
  const int written = WideCharToMultiByte(CP_UTF8, 0, input.data(), static_cast<int>(input.size()), output.data(), size, nullptr, nullptr);
  return written == size;
}

// Build an environment block containing exactly the resolved entries
// (resolution happens in the common layer; see SpawnOptions).
std::unique_ptr<wchar_t[]> build_environment_block(
    const std::vector<std::pair<std::string, std::string>>& entries, bool& ok) {
  ok = false;
  std::vector<std::wstring> wide_entries;
  for (const auto& [key, value] : entries) {
    if (key.empty()) continue;
    std::wstring wkey, wvalue;
    if (!utf8_to_wide(key, wkey) || !utf8_to_wide(value, wvalue)) return nullptr;
    wide_entries.push_back(wkey + L"=" + wvalue);
  }
  // CreateProcessW requires the block to end with an empty string; an
  // all-empty block therefore needs two NULs (empirically, a single NUL
  // is rejected with ERROR_INVALID_PARAMETER).
  if (wide_entries.empty()) wide_entries.push_back(L"");
  std::size_t total = 1;
  for (const std::wstring& entry : wide_entries) total += entry.size() + 1;
  auto block = std::make_unique<wchar_t[]>(total);
  wchar_t* cursor = block.get();
  for (const std::wstring& entry : wide_entries) {
    std::copy(entry.begin(), entry.end(), cursor);
    cursor += entry.size();
    *cursor++ = L'\0';
  }
  *cursor = L'\0';
  ok = true;
  return block;
}

void close_handle(HANDLE& handle) {
  if (handle != nullptr && handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
  handle = nullptr;
}

bool make_pipe(HANDLE* read_end, HANDLE* write_end) {
  SECURITY_ATTRIBUTES attrs{sizeof(attrs), nullptr, TRUE};
  if (!CreatePipe(read_end, write_end, &attrs, 0)) return false;
  return true;
}

std::vector<DWORD> collect_descendants(DWORD root) {
  std::map<DWORD, std::vector<DWORD>> children_of;
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) return {};
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  if (Process32FirstW(snapshot, &entry)) {
    do {
      children_of[entry.th32ParentProcessID].push_back(entry.th32ProcessID);
    } while (Process32NextW(snapshot, &entry));
  }
  CloseHandle(snapshot);
  std::vector<DWORD> order;
  std::set<DWORD> seen{root};
  std::queue<DWORD> frontier;
  frontier.push(root);
  while (!frontier.empty()) {
    const DWORD parent = frontier.front();
    frontier.pop();
    for (const DWORD child : children_of[parent]) {
      if (!seen.insert(child).second) continue;
      order.push_back(child);
      frontier.push(child);
    }
  }
  return order;
}

bool reap_if_exited(ProcessImpl& impl, DWORD wait_ms) {
  if (impl.reaped) return true;
  if (impl.platform.process == nullptr) return false;
  if (WaitForSingleObject(impl.platform.process, wait_ms) != WAIT_OBJECT_0) return false;
  DWORD code = 0;
  if (GetExitCodeProcess(impl.platform.process, &code) == FALSE) code = 0;
  impl.reaped = true;
  impl.exit_code = impl.signaled ? std::nullopt : std::optional<int>(static_cast<int>(code));
  return true;
}

}  // namespace

std::vector<std::pair<std::string, std::string>> platform_parent_environment() {
  std::vector<std::pair<std::string, std::string>> result;
  if (LPWCH raw = GetEnvironmentStringsW(); raw != nullptr) {
    for (const wchar_t* p = raw; *p != L'\0';) {
      const std::wstring entry(p);
      const std::size_t eq = entry.find(L'=');
      if (eq != std::wstring::npos && eq > 0) {
        std::string key, value;
        if (wide_to_utf8(entry.substr(0, eq), key) && wide_to_utf8(entry.substr(eq + 1), value)) {
          result.emplace_back(std::move(key), std::move(value));
        }
      }
      p += entry.size() + 1;
    }
    FreeEnvironmentStringsW(raw);
  }
  return result;
}

Pump::ReadFn make_pump_reader(const Platform& platform, StreamKind kind) {
  HANDLE handle = kind == StreamKind::kStdout ? platform.stdout_read : platform.stderr_read;
  return [handle](std::string& chunk, std::string& error) -> bool {
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) return false;
    char buffer[64 * 1024];
    DWORD read = 0;
    if (!ReadFile(handle, buffer, sizeof(buffer), &read, nullptr)) {
      const DWORD code = GetLastError();
      if (code != ERROR_BROKEN_PIPE) error = win32_error("ReadFile failed", code);
      return false;
    }
    if (read == 0) return false;
    chunk.assign(buffer, read);
    return true;
  };
}

Error platform_spawn_pipe(ProcessImpl& impl, const SpawnOptions& options) {
  std::wstring command_line;
  if (!build_command_line(options, command_line)) {
    return make_error(ErrorCode::kInvalidArgument, "arguments are not valid UTF-8");
  }
  bool env_ok = false;
  auto env_block = build_environment_block(impl.effective_env, env_ok);
  if (!env_ok) return make_error(ErrorCode::kInvalidArgument, "environment is not valid UTF-8");
  std::wstring cwd;
  if (!options.working_directory.empty() && !utf8_to_wide(options.working_directory, cwd)) {
    return make_error(ErrorCode::kInvalidArgument, "working_directory is not valid UTF-8");
  }
  HANDLE stdin_read = nullptr, stdin_write = nullptr;
  HANDLE stdout_read = nullptr, stdout_write = nullptr;
  HANDLE stderr_read = nullptr, stderr_write = nullptr;
  auto cleanup_pipes = [&] {
    close_handle(stdin_read); close_handle(stdin_write);
    close_handle(stdout_read); close_handle(stdout_write);
    close_handle(stderr_read); close_handle(stderr_write);
  };
  auto make_null = [](DWORD access, HANDLE* handle) {
    SECURITY_ATTRIBUTES attrs{sizeof(attrs), nullptr, TRUE};
    *handle = CreateFileW(L"NUL", access, FILE_SHARE_READ | FILE_SHARE_WRITE, &attrs, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    return *handle != INVALID_HANDLE_VALUE;
  };
  if (options.ignore_stdin) {
    if (!make_null(GENERIC_READ, &stdin_read)) {
      const DWORD code = GetLastError(); cleanup_pipes();
      return make_error(ErrorCode::kSpawnFailed, win32_error("CreateFile(NUL stdin) failed", code));
    }
  } else if (!make_pipe(&stdin_read, &stdin_write)) {
    const DWORD code = GetLastError(); cleanup_pipes();
    return make_error(ErrorCode::kSpawnFailed, win32_error("CreatePipe(stdin) failed", code));
  }
  if (options.ignore_stdout) {
    if (!make_null(GENERIC_WRITE, &stdout_write)) {
      const DWORD code = GetLastError(); cleanup_pipes();
      return make_error(ErrorCode::kSpawnFailed, win32_error("CreateFile(NUL stdout) failed", code));
    }
  } else if (!make_pipe(&stdout_read, &stdout_write)) {
    const DWORD code = GetLastError(); cleanup_pipes();
    return make_error(ErrorCode::kSpawnFailed, win32_error("CreatePipe(stdout) failed", code));
  }
  HANDLE child_stderr = stdout_write;
  if (!options.merge_stderr_to_stdout) {
    if (options.ignore_stderr) {
      if (!make_null(GENERIC_WRITE, &stderr_write)) {
        const DWORD code = GetLastError(); cleanup_pipes();
        return make_error(ErrorCode::kSpawnFailed, win32_error("CreateFile(NUL stderr) failed", code));
      }
    } else if (!make_pipe(&stderr_read, &stderr_write)) {
      const DWORD code = GetLastError(); cleanup_pipes();
      return make_error(ErrorCode::kSpawnFailed, win32_error("CreatePipe(stderr) failed", code));
    }
    child_stderr = stderr_write;
  }
  // Parent-held ends must not be inherited by the child (or later spawns).
  if (stdin_write != nullptr) SetHandleInformation(stdin_write, HANDLE_FLAG_INHERIT, 0);
  if (stdout_read != nullptr) SetHandleInformation(stdout_read, HANDLE_FLAG_INHERIT, 0);
  if (stderr_read != nullptr) SetHandleInformation(stderr_read, HANDLE_FLAG_INHERIT, 0);
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdInput = stdin_read;
  startup.hStdOutput = stdout_write;
  startup.hStdError = child_stderr;
  PROCESS_INFORMATION info{};
  DWORD creation_flags = CREATE_UNICODE_ENVIRONMENT;
  if (options.detached.value_or(false)) creation_flags |= CREATE_NEW_PROCESS_GROUP;
  const BOOL created = CreateProcessW(
      nullptr, command_line.data(), nullptr, nullptr, TRUE,
      creation_flags, env_block.get(),
      cwd.empty() ? nullptr : cwd.c_str(), &startup, &info);
  if (!created) {
    const DWORD code = GetLastError(); cleanup_pipes();
    return make_error(ErrorCode::kSpawnFailed, win32_error("CreateProcessW failed", code));
  }
  close_handle(stdin_read);
  close_handle(stdout_write);
  if (!options.merge_stderr_to_stdout) close_handle(stderr_write);
  close_handle(info.hThread);
  impl.platform.process = info.hProcess;
  impl.platform.pid32 = info.dwProcessId;
  impl.platform.stdin_write = stdin_write;
  impl.platform.stdout_read = stdout_read;
  impl.platform.stderr_read = options.merge_stderr_to_stdout ? nullptr : stderr_read;
  impl.pid = static_cast<std::int64_t>(info.dwProcessId);
  return Error{};
}

Error platform_spawn_pty(ProcessImpl& impl, const PtyOptions& options) {
  std::wstring command_line;
  if (!build_command_line(options.spawn, command_line)) {
    return make_error(ErrorCode::kInvalidArgument, "arguments are not valid UTF-8");
  }
  bool env_ok = false;
  auto env_block = build_environment_block(impl.effective_env, env_ok);
  if (!env_ok) return make_error(ErrorCode::kInvalidArgument, "environment is not valid UTF-8");
  std::wstring cwd;
  if (!options.spawn.working_directory.empty() && !utf8_to_wide(options.spawn.working_directory, cwd)) {
    return make_error(ErrorCode::kInvalidArgument, "working_directory is not valid UTF-8");
  }
  HANDLE input_read = nullptr, input_write = nullptr;
  HANDLE output_read = nullptr, output_write = nullptr;
  auto cleanup_pipes = [&] {
    close_handle(input_read); close_handle(input_write);
    close_handle(output_read); close_handle(output_write);
  };
  if (!make_pipe(&input_read, &input_write) || !make_pipe(&output_read, &output_write)) {
    const DWORD code = GetLastError(); cleanup_pipes();
    return make_error(ErrorCode::kPtyUnavailable, win32_error("CreatePipe for ConPTY failed", code));
  }
  SetHandleInformation(input_write, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(output_read, HANDLE_FLAG_INHERIT, 0);
  HPCON console = nullptr;
  const COORD size{static_cast<SHORT>(options.columns), static_cast<SHORT>(options.rows)};
  if (FAILED(CreatePseudoConsole(size, input_read, output_write, 0, &console))) {
    cleanup_pipes();
    return make_error(ErrorCode::kPtyUnavailable, "CreatePseudoConsole failed");
  }
  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof(startup);
  // Point the standard handles at the pseudo console pipes as well as
  // attaching the console attribute: on some Windows builds the
  // attribute alone leaves the child with the parent's standard handles.
  startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  startup.StartupInfo.hStdInput = input_read;
  startup.StartupInfo.hStdOutput = output_write;
  startup.StartupInfo.hStdError = output_write;
  SIZE_T attribute_bytes = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &attribute_bytes);
  std::vector<char> attribute_storage(attribute_bytes);
  auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attribute_storage.data());
  if (!InitializeProcThreadAttributeList(attributes, 1, 0, &attribute_bytes)) {
    const DWORD code = GetLastError();
    ClosePseudoConsole(console); cleanup_pipes();
    return make_error(ErrorCode::kPtyUnavailable, win32_error("InitializeProcThreadAttributeList failed", code));
  }
  constexpr DWORD kPseudoConsoleAttribute = 22 | 0x00020000;
  if (!UpdateProcThreadAttribute(attributes, 0, kPseudoConsoleAttribute, console, sizeof(console), nullptr, nullptr)) {
    const DWORD code = GetLastError();
    DeleteProcThreadAttributeList(attributes);
    ClosePseudoConsole(console); cleanup_pipes();
    return make_error(ErrorCode::kPtyUnavailable, win32_error("UpdateProcThreadAttribute(PseudoConsole) failed", code));
  }
  startup.lpAttributeList = attributes;
  PROCESS_INFORMATION info{};
  const BOOL created = CreateProcessW(
      nullptr, command_line.data(), nullptr, nullptr, FALSE,
      EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT, env_block.get(),
      cwd.empty() ? nullptr : cwd.c_str(), &startup.StartupInfo, &info);
  const DWORD create_error = GetLastError();
  DeleteProcThreadAttributeList(attributes);
  if (!created) {
    ClosePseudoConsole(console); cleanup_pipes();
    return make_error(ErrorCode::kSpawnFailed, win32_error("CreateProcessW (ConPTY) failed", create_error));
  }
  close_handle(input_read);
  close_handle(output_write);
  close_handle(info.hThread);
  impl.platform.process = info.hProcess;
  impl.platform.pid32 = info.dwProcessId;
  impl.platform.pty = console;
  impl.platform.stdin_write = input_write;
  impl.platform.stdout_read = output_read;
  impl.platform.stderr_read = nullptr;
  impl.pid = static_cast<std::int64_t>(info.dwProcessId);
  return Error{};
}

bool platform_running(const ProcessImpl& impl) {
  if (impl.platform.process == nullptr) return false;
  return WaitForSingleObject(impl.platform.process, 0) != WAIT_OBJECT_0;
}

WaitResult platform_wait(ProcessImpl& impl, int timeout_ms) {
  WaitResult result;
  if (impl.reaped) {
    result.status = WaitStatus::kExited;
    result.exit_code = impl.exit_code;
    return result;
  }
  if (impl.platform.process == nullptr) {
    result.error = make_error(ErrorCode::kNotRunning, "no live process handle");
    return result;
  }
  const DWORD wait_ms = timeout_ms < 0 ? INFINITE : static_cast<DWORD>(timeout_ms);
  const DWORD outcome = WaitForSingleObject(impl.platform.process, wait_ms);
  if (outcome == WAIT_TIMEOUT) {
    result.status = WaitStatus::kTimeout;
    result.error = make_error(ErrorCode::kTimeout, "process did not exit within the timeout");
    return result;
  }
  if (outcome != WAIT_OBJECT_0) {
    result.error = make_error(ErrorCode::kIoFailed, win32_error("WaitForSingleObject failed", GetLastError()));
    return result;
  }
  DWORD code = 0;
  GetExitCodeProcess(impl.platform.process, &code);
  impl.reaped = true;
  impl.exit_code = impl.signaled ? std::nullopt : std::optional<int>(static_cast<int>(code));
  result.status = WaitStatus::kExited;
  result.exit_code = impl.exit_code;
  return result;
}

Error platform_terminate_tree(ProcessImpl& impl) {
  if (impl.reaped) return Error{};
  if (impl.platform.process == nullptr) {
    return make_error(ErrorCode::kTerminateFailed, "no live process handle");
  }
  if (reap_if_exited(impl, 0)) return Error{};
  std::vector<DWORD> descendants = collect_descendants(impl.platform.pid32);
  std::reverse(descendants.begin(), descendants.end());
  for (const DWORD pid : descendants) {
    HANDLE handle = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
    if (handle != nullptr) {
      TerminateProcess(handle, 1);
      CloseHandle(handle);
    }
  }
  TerminateProcess(impl.platform.process, 1);
  if (!reap_if_exited(impl, INFINITE)) {
    return make_error(ErrorCode::kTerminateFailed, "root process did not exit after termination");
  }
  return Error{};
}

Error platform_kill_single(ProcessImpl& impl, Signal) {
  if (impl.reaped) return Error{};
  if (reap_if_exited(impl, 0)) return Error{};
  if (impl.platform.process == nullptr) {
    return make_error(ErrorCode::kTerminateFailed, "no live process handle");
  }
  TerminateProcess(impl.platform.process, 1);
  if (!reap_if_exited(impl, INFINITE)) {
    return make_error(ErrorCode::kTerminateFailed, "process did not exit after termination");
  }
  return Error{};
}

Error platform_cancel_graceful(ProcessImpl& impl, int grace_ms) {
  (void)grace_ms;
  // Windows has no graceful termination signal; cancel is forceful here
  // (registered difference, docs/platform-differences.md).
  return platform_terminate_tree(impl);
}

Error platform_resize_pty(ProcessImpl& impl, std::uint16_t columns, std::uint16_t rows) {
  if (impl.platform.pty == nullptr) {
    return make_error(ErrorCode::kPtyUnavailable, "no pseudo console attached");
  }
  const COORD size{static_cast<SHORT>(columns), static_cast<SHORT>(rows)};
  if (FAILED(ResizePseudoConsole(impl.platform.pty, size))) {
    return make_error(ErrorCode::kIoFailed, "ResizePseudoConsole failed");
  }
  return Error{};
}

Error platform_write_stdin(ProcessImpl& impl, std::string_view bytes) {
  HANDLE handle = impl.platform.stdin_write;
  if (handle == nullptr) return make_error(ErrorCode::kIoFailed, "stdin is closed");
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 64 * 1024));
    DWORD written = 0;
    if (!WriteFile(handle, bytes.data() + offset, chunk, &written, nullptr)) {
      const DWORD code = GetLastError();
      if (code == ERROR_BROKEN_PIPE) return Error{};  // child gone: drop silently
      return make_error(ErrorCode::kIoFailed, win32_error("WriteFile(stdin) failed", code));
    }
    offset += written;
  }
  return Error{};
}

void platform_close_stdin(ProcessImpl& impl) { close_handle(impl.platform.stdin_write); }

void platform_dispose_streams(ProcessImpl& impl) {
  if (impl.platform.pty != nullptr) {
    ClosePseudoConsole(impl.platform.pty);
    impl.platform.pty = nullptr;
  }
}

void platform_release_handles(ProcessImpl& impl) {
  close_handle(impl.platform.stdin_write);
  close_handle(impl.platform.stdout_read);
  close_handle(impl.platform.stderr_read);
  platform_dispose_streams(impl);
  close_handle(impl.platform.thread);
  close_handle(impl.platform.process);
}

}  // namespace zeta::process
