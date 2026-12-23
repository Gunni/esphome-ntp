// Built and run by tests/run.py --sanitize address. The signed overflow below must make the program exit
// non-zero: it proves that UBSan findings are fatal in the sanitizer build.
#include <climits>
#include <cstdio>

int main(int argc, char **) {
  int x = INT_MAX;
  x += argc;  // argc >= 1 at run time, so the compiler cannot fold the overflow away
  std::printf("%d\n", x);
  return 0;
}
