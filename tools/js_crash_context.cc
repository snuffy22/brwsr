// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// Instrument generated JavaScript code for crash reports.
#include "js_crash_hooks.h"

void add_context_hooks(VmSource& js) {
    // Match the RX entry to its exact emitted symbol, excluding padding and data.
    const std::string hook = "  void reconcileJitPatchSites(JitImage& img);";
    js.replace_once(hook, hook + R"(
  template<class Image>
  void recordJit(Image& code, JSProto* p, void* entry, unsigned tier, unsigned level, bool fast) {
    for (u32 i = 0; i < code.obj.funcs.n; ++i) {
      const auto& f = code.obj.funcs[i];
      if (f.emitted && f.size && code.img.func(code.obj, i) == entry) {
        jit_diag::install(this, (uintptr_t)entry, f.size, p->name.c_str(), p->fileName.c_str(),
                          p->startLine, p->startCol, tier, level, fast);
        return;
      }
    }
  })");
    const std::string shutdown = "~JSRuntime() {\n    shutdownAsyncJit();";
    js.replace_once(shutdown, shutdown + "\n    jit_diag::retire(this);");
    // The VM owns the job tag. Its low 32 bits are the OSR bytecode PC.
    js.replace_once("job->tag = (u64)osrPc;",
                    "job->tag = (u64)osrPc | ((u64)opt.optLevel << 32) | ((u64)opt.jitFast << 40);");

    // Exports can be tiny wrappers. Record private bodies too, including
    // numeric specializations and OSR implementations. Kind 3 is diagnostic
    // only and must never be installed or affect queue accounting.
    const std::string enqueue = "    if (!asyncJit.enqueue(std::move(job)))";
    js.replace_once(enqueue, R"(
    for (u32 i = 0; i < irOwner.size(); ++i)
      if (auto* p = irOwner[i]; p && !job->M->funcs[i]->exported)
        job->addExport(S(job->M->funcs[i]->name), (u64)(uintptr_t)p, 3, p->jitProtoEpoch);
)" + enqueue);
    const std::string decrement = "        if (ex.target != lastDec) {";
    js.replace_once(decrement, R"(
        recordJit(*res, p, ex.ptr, res->tier, (res->tag >> 32) & 255, res->tag >> 40);
        if (ex.kind == 3) continue;
)" + decrement);
    const std::string tier = "  u8 installedTier = (opt.optLevel < 2) ? 1 : (opt.jitFast ? 2 : 3);";
    js.replace_once(tier, tier + R"(
  for (u32 i = 0; i < irOwner.size() && i < bundle->obj.funcs.n; ++i)
    if (auto* p = irOwner[i]; p && !M.funcs[i]->exported && bundle->obj.funcs[i].emitted)
      recordJit(*bundle, p, bundle->img.func(bundle->obj, i), installedTier, opt.optLevel, opt.jitFast);
)");

    auto record = [&](const std::string& statement, const std::string& args) {
        js.replace_once(statement, "{ recordJit(*bundle, " + args +
                        ", installedTier, opt.optLevel, opt.jitFast); " + statement + " }");
    };
    record("root->jitGen = (JitGenFn)ptr;", "root, ptr");
    record("p->jitEntry = (JitEntryFn)ptr;", "p, ptr");
    record("p->jitFast = fp;", "p, fp");
    record("root->ensureOsr().osrEntries[osrPc] = (JitOsrFn)ptr;", "root, ptr");

    // Preserve the two statements used by the Windows statistics hook.
    for (std::string call : {"proto->jitEntry(this, cl, thisVal, args, argc)",
                             "it->second(this, cl, thisVal, locCopy.data())"}) {
        auto statement = "JSVal r = " + call + ";";
        js.replace_once(statement, "jit_diag::entered(" + call.substr(0, call.find('(')) + "); " + statement);
    }
    for (std::string call : {"ccl->proto->jitEntry(rt,", "proto->jitEntry(rt,", "p->jitEntry(rt,",
                             "p->jitGen(rt,", "p->jitGen(this,", "fn(rt, ccl, JS_UNDEF,"}) {
        auto pos = call.find('(');
        js.replace_all(call, "jit_diag::entered(" + call.substr(0, pos) + ")" + call.substr(pos));
    }
    js.replace_all(">(ccl->proto->jitFast)(rt,", ">(jit_diag::entered(ccl->proto->jitFast))(rt,");
}
