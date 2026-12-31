// Standalone process. Never run the deliberate fault inside the test runner.
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#include "platform/crash_report.h"
#include "platform/jit_diagnostics.h"
#include <stdint.h>
#include <stdlib.h>

[[gnu::noinline]] static int fault(volatile int* p) {
    return *p;
}

#ifdef BRWSR_KRNL
extern "C"
#endif
int main(int argc, char** argv) {
#ifdef _WIN32
    install_windows_crash_report();
#else
    install_crash_report();
#endif
    // A deterministic stand-in for an emitted symbol tests the actual fault PC.
    jit_diag::install(&argc, reinterpret_cast<uintptr_t>(&fault), 64,
                      "probeFunction", "probe.js", 7, 3, 2, 2, true);
    return jit_diag::entered(&fault)(reinterpret_cast<volatile int*>(argc > 1 ? strtoul(argv[1], nullptr, 0) : 0)) + 1;
}
