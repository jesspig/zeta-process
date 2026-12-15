// Test helper: binary stdin -> stdout copy until EOF, exit 0.
#include <cstdio>
#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#endif
int main() {
#if defined(_WIN32)
  _setmode(_fileno(stdin), _O_BINARY);
  _setmode(_fileno(stdout), _O_BINARY);
#endif
  char buffer[64 * 1024];
  for (;;) {
    const std::size_t n = std::fread(buffer, 1, sizeof(buffer), stdin);
    if (n == 0) break;
    if (std::fwrite(buffer, 1, n, stdout) != n) return 3;
    std::fflush(stdout);
  }
  return 0;
}
