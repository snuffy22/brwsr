// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "platform/jit_diagnostics.h"

#ifndef BRWSR_REVISION
#define BRWSR_REVISION unknown
#endif
#ifndef BRWSR_RIVR_REVISION
#define BRWSR_RIVR_REVISION unknown
#endif
#define BRWSR_STR_IMPL(x) #x
#define BRWSR_STR(x) BRWSR_STR_IMPL(x)
namespace crash_context {
using jit_diag::dump;
#define BRWSR_BUILD_IDS "brwsr=" BRWSR_STR(BRWSR_REVISION) " rivr=" BRWSR_STR(BRWSR_RIVR_REVISION)
constexpr char build[] = BRWSR_BUILD_IDS;
constexpr char prefix[] = BRWSR_BUILD_IDS " ";
#undef BRWSR_BUILD_IDS
} // namespace crash_context
#undef BRWSR_STR
#undef BRWSR_STR_IMPL
