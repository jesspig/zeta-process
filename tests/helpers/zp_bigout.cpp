// Test helper: write N deterministic bytes to stdout (argv[3]=="err" for
// stderr), then exit with argv[2]. Byte at global offset i is
// (i * 31 + 7) & 0xFF; the test recomputes the same pattern.
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <string>
#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#endif
int main(int argc, char** argv) {
  const std::size_t total = argc > 1 ? static_cast<std::size_t>(std::atoll(argv[1])) : 0;
  const int code = argc > 2 ? std::atoi(argv[2]) : 0;
  const bool to_stderr = argc > 3 && std::string(argv[3]) == "err";
  FILE* out = to_stderr ? stderr : stdout;
#if defined(_WIN32)
  _setmode(_fileno(out), _O_BINARY);  // pipes here are byte streams; disable CRLF translation
#endif
  std::string chunk(64 * 1024, '\0');
  std::size_t offset = 0;
  while (offset < total) {
    const std::size_t n = std::min(chunk.size(), total - offset);
    for (std::size_t i = 0; i < n; ++i) chunk[i] = static_cast<char>(((offset + i) * 31 + 7) & 0xFF);
    if (std::fwrite(chunk.data(), 1, n, out) != n) return 3;
    offset += n;
  }
  std::fflush(out);
  return code;
}
