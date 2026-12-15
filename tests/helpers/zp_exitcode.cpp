// Test helper: exit with the code given as argv[1] (default 0).
#include <cstdlib>
int main(int argc, char** argv) {
  return argc > 1 ? std::atoi(argv[1]) : 0;
}
