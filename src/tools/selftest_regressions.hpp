#pragma once

namespace urn::tools {

// Regression suite covering PE64 Win32/CRT/GPU shim behavior. Runs inside the
// existing forked self-test child (Runtime/CPU backend already initialized).
// Returns true when every case passes.
bool run_win32_regression_suites(int report_fd);

} // namespace urn::tools
