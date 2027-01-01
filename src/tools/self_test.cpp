#include "tools/self_test.hpp"

#include "cpu/exec_backend.hpp"

#include <cstdio>
#include <sys/wait.h>
#include <unistd.h>

namespace urn::tools {

bool run_selftest_pe64_child(int report_fd);
bool run_selftest_pe32_child(int report_fd);

namespace {

bool run_forked_phase(bool is_pe32, std::string* out) {
  int pipefd[2]{-1, -1};
  if (pipe(pipefd) != 0) return false;

  pid_t pid = fork();
  if (pid < 0) {
    close(pipefd[0]);
    close(pipefd[1]);
    return false;
  }
  if (pid == 0) {
    close(pipefd[0]);
#ifdef __ANDROID__
    // When invoked from UrnLibraryActivity (non-SDLActivity UI process), SDL3 Android JNI
    // is not initialized; force dummy drivers so CreateWindowEx / WM self-tests run cleanly.
    setenv("SDL_VIDEODRIVER", "dummy", 1);
    setenv("SDL_AUDIODRIVER", "dummy", 1);
#endif
    alarm(15);
    bool ok = is_pe32 ? run_selftest_pe32_child(pipefd[1]) : run_selftest_pe64_child(pipefd[1]);
    close(pipefd[1]);
    _exit(ok ? 0 : 1);
  }

  close(pipefd[1]);
  char buf[512];
  ssize_t n = 0;
  while ((n = ::read(pipefd[0], buf, sizeof(buf))) > 0) {
    if (out) out->append(buf, static_cast<size_t>(n));
  }
  close(pipefd[0]);

  int status = 0;
  waitpid(pid, &status, 0);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    if (out) {
      char err[128];
      if (WIFSIGNALED(status)) {
        std::snprintf(err, sizeof(err), "[FAIL] %s child killed by signal %d!\n",
                      is_pe32 ? "PE32" : "PE64", WTERMSIG(status));
      } else {
        std::snprintf(err, sizeof(err), "[FAIL] %s child exited with code %d!\n",
                      is_pe32 ? "PE32" : "PE64", WEXITSTATUS(status));
      }
      out->append(err);
    }
    return false;
  }
  return true;
}

} // namespace

bool run_self_test_suite(std::string* out_report) {
  std::string report;
  char hdr[128];
  std::snprintf(hdr, sizeof(hdr), "=== Urn Runtime & CPU Backend Self-Test (%s) ===\n",
                cpu::backend().name());
  report += hdr;

  bool ok64 = run_forked_phase(/*is_pe32=*/false, &report);
  bool ok32 = run_forked_phase(/*is_pe32=*/true, &report);
  bool all_ok = ok64 && ok32;

  if (all_ok) {
    size_t passed = 0;
    for (size_t pos = 0; (pos = report.find("[PASS]", pos)) != std::string::npos; pos += 6) ++passed;
    char foot[96];
    std::snprintf(foot, sizeof(foot), "=== ALL %zu TORTURE SUITES PASSED! ===\n", passed);
    report += foot;
  } else {
    report += "=== SELF-TEST FAILED (see above) ===\n";
  }
  if (out_report) *out_report = std::move(report);
  return all_ok;
}

} // namespace urn::tools
