#pragma once

#include <string>

namespace urn::tools {

// Runs Urn's adversarial PE64 + PE32 CPU/ABI/SEH/SMC/GC/TSO torture suite in isolated
// forked child processes (so both 64-bit and 32-bit CPU backend modes are tested cleanly).
// Appends human-readable PASS/FAIL lines to `out_report` and returns true iff all tests pass.
bool run_self_test_suite(std::string* out_report = nullptr);

} // namespace urn::tools
