// Test helper for PTY sessions: prints READY, then per input line:
//   "SIZE?" -> "SIZE <cols> <rows>" from the console/terminal size
//   "QUIT"  -> exit 0
//   other   -> "GOT:<line>"
#include <iostream>
#include <string>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace {
void print_size() {
  long cols = -1, rows = -1;
#if defined(_WIN32)
  CONSOLE_SCREEN_BUFFER_INFO info{};
  if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &info)) {
    cols = info.dwSize.X;
    rows = info.dwSize.Y;
  }
#else
  struct winsize size {};
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0) {
    cols = size.ws_col;
    rows = size.ws_row;
  }
#endif
  std::cout << "SIZE " << cols << ' ' << rows << std::endl;
}
}  // namespace

int main() {
  std::cout << "READY" << std::endl;
  std::string line;
  while (std::getline(std::cin, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line == "QUIT") return 0;
    if (line == "SIZE?") { print_size(); continue; }
    std::cout << "GOT:" << line << std::endl;
  }
  return 0;
}
