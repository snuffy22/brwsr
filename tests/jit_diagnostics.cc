// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#include "platform/jit_diagnostics.h"
#include <cassert>
#include <string>

static std::string report(uintptr_t pc) {
    std::string out;
    jit_diag::dump(pc, [&](const char* line) { out += line; out += '\n'; });
    return out;
}

int main() {
    int first, second;
    jit_diag::install(&first, 0x1000, 32, "work\nitem", "a.js?token=hidden", 12, 5, 2, 2, true);
    jit_diag::install(&second, 0x2000, 16, "other", "b.js", 2, 1, 1, 1, false);
    assert(report(0xfff).empty());
    assert(report(0x1020).empty());
    const auto fault = report(0x101f);
    assert(fault.find("jit fault work?item at a.js:12:5 tier=2 O2 jitFast") == 0);
    assert(fault.find("offset=0x1f") != std::string::npos);
    assert(fault.find("hidden") == std::string::npos);
    jit_diag::entered(reinterpret_cast<void*>(0x1000));
    jit_diag::entered(reinterpret_cast<void*>(0x2000));
    assert(report(0).find("jit recent other") == 0);
    jit_diag::retire(&first);
    assert(report(0x1000).find("work") == std::string::npos);
    jit_diag::install(&second, 0x1000, 16, "reuse", "c.js", 1, 1, 3, 2, false);
    assert(report(0).find("reuse") == std::string::npos);
    for (unsigned i = 0; i < jit_diag::depth; ++i)
        jit_diag::entered(reinterpret_cast<void*>(0x1000));
    assert(report(0).find("other") == std::string::npos);
    jit_diag::busy.test_and_set();
    assert(report(0x1000) == "jit registry busy\n");
    jit_diag::busy.clear();
    jit_diag::retire(&second);
    assert(report(0x1000).empty());
}
