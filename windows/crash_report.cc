// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#include "platform/crash_context.h"
#include "platform/windows_runtime.h"

#if defined(_WIN32) && defined(__x86_64__)

#include <windows.h>

#include <csignal>
#include <cstdio>
#include <exception>

namespace {

wchar_t report_path[MAX_PATH];
DWORD build_stamp;
volatile LONG reporting_fatal;

void write_line(HANDLE file, const char* text) {
    DWORD written;
    WriteFile(file, text, static_cast<DWORD>(strnlen(text, 16384)), &written, nullptr);
    WriteFile(file, "\r\n", 2, &written, nullptr);
}

HANDLE begin_report(const char* kind) {
    if (!report_path[0]) return INVALID_HANDLE_VALUE;
    HANDLE file = CreateFileW(report_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return file;
    SYSTEMTIME now;
    GetSystemTime(&now);
    char header[256];
    std::snprintf(header, sizeof(header),
                  "\r\n[%04u-%02u-%02uT%02u:%02u:%02u.%03uZ] brwsr build=%08lx pid=%lu tid=%lu %s",
                  now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond,
                  now.wMilliseconds, build_stamp, GetCurrentProcessId(), GetCurrentThreadId(), kind);
    write_line(file, header);
    write_line(file, crash_context::build);
    return file;
}

void write_frame(HANDLE file, unsigned index, DWORD64 pc) {
    MEMORY_BASIC_INFORMATION region{};
    char module[MAX_PATH]{};
    const char* name = "unknown";
    DWORD64 offset = pc;
    if (VirtualQuery(reinterpret_cast<void*>(pc), &region, sizeof(region)) && region.Type == MEM_IMAGE) {
        offset -= reinterpret_cast<DWORD64>(region.AllocationBase);
        DWORD len = GetModuleFileNameA(static_cast<HMODULE>(region.AllocationBase), module, MAX_PATH);
        if (len && len < MAX_PATH) {
            const char* slash = strrchr(module, '\\');
            name = slash ? slash + 1 : module;
        }
    }
    char line[MAX_PATH + 80];
    std::snprintf(line, sizeof(line), "  #%02u 0x%016llx %s+0x%llx", index, pc, name, offset);
    write_line(file, line);
}

// Start at the faulting instruction, before the exception dispatcher ran.
// Emit each frame immediately so partial traces survive a damaged stack.
void write_native_stack(HANDLE file, CONTEXT ctx) {
    char registers[320];
    std::snprintf(registers, sizeof(registers),
                  "RIP=%llx RSP=%llx RBP=%llx RAX=%llx RBX=%llx RCX=%llx RDX=%llx RSI=%llx RDI=%llx",
                  ctx.Rip, ctx.Rsp, ctx.Rbp, ctx.Rax, ctx.Rbx, ctx.Rcx, ctx.Rdx, ctx.Rsi, ctx.Rdi);
    write_line(file, registers);
    ULONG_PTR low, high;
    GetCurrentThreadStackLimits(&low, &high);
    for (unsigned i = 0; i < 64 && ctx.Rip; ++i) {
        write_frame(file, i, ctx.Rip);
        DWORD64 sp = ctx.Rsp;
        if (sp < low || sp > high - sizeof(DWORD64)) break;
        DWORD64 base = 0;
        auto entry = RtlLookupFunctionEntry(ctx.Rip, &base, nullptr);
        if (entry) {
            void* data = nullptr;
            DWORD64 frame = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, ctx.Rip, entry, &ctx, &data, &frame, nullptr);
        } else {
            // A leaf function without unwind metadata returns directly via [RSP].
            if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(sp),
                                   &ctx.Rip, sizeof(ctx.Rip), nullptr)) break;
            ctx.Rsp += sizeof(DWORD64);
        }
        if (ctx.Rsp <= sp) break;
    }
}

void fatal_report(const char* message, const char* stack, const CONTEXT* fault = nullptr) {
    if (InterlockedExchange(&reporting_fatal, 1)) return;
    HANDLE file = begin_report(fault ? "native exception" : "fatal runtime exit");
    if (file == INVALID_HANDLE_VALUE) return;
    write_line(file, message);
    if (stack && *stack) write_line(file, stack);
    jit_diag::dump(fault ? fault->Rip : 0, [file](const char* line) { write_line(file, line); });
    CONTEXT current{};
    if (!fault) RtlCaptureContext(&current);
    write_native_stack(file, fault ? *fault : current);
    CloseHandle(file);
}

LONG WINAPI report_crash(EXCEPTION_POINTERS* exception) {
    if (!exception || !exception->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;
    const auto& record = *exception->ExceptionRecord;
    char detail[160];
    if (record.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record.NumberParameters >= 2) {
        const auto op = record.ExceptionInformation[0];
        std::snprintf(detail, sizeof(detail), "exception 0x%08lx at %p, %s address 0x%llx",
                      record.ExceptionCode, record.ExceptionAddress,
                      op == 0 ? "read" : op == 1 ? "write" : "execute", record.ExceptionInformation[1]);
    } else {
        std::snprintf(detail, sizeof(detail), "exception 0x%08lx at %p",
                      record.ExceptionCode, record.ExceptionAddress);
    }
    fatal_report(detail, nullptr, exception->ContextRecord);
    return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

void report_windows_js_error(const char* message, const char* stack, bool fatal) {
    if (fatal) {
        fatal_report(message, stack);
        return;
    }
    // Bound page-controlled log traffic while always admitting fatal reports.
    static volatile LONG count;
    if (InterlockedIncrement(&count) > 100) return;
    HANDLE file = begin_report("JavaScript error");
    if (file == INVALID_HANDLE_VALUE) return;
    write_line(file, message);
    if (stack && *stack) write_line(file, stack);
    jit_diag::dump(0, [file](const char* line) { write_line(file, line); });
    CloseHandle(file);
}

void install_windows_crash_report() {
    const wchar_t name[] = L"brwsr-crash.log";
    wchar_t temp[MAX_PATH];
    DWORD len = GetTempPathW(MAX_PATH, temp);
    if (!len || len + sizeof(name) / sizeof(*name) > MAX_PATH) return;
    memcpy(report_path, temp, len * sizeof(wchar_t));
    memcpy(report_path + len, name, sizeof(name));
    auto image = reinterpret_cast<const BYTE*>(GetModuleHandleW(nullptr));
    auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    build_stamp = reinterpret_cast<const IMAGE_NT_HEADERS*>(image + dos->e_lfanew)->FileHeader.TimeDateStamp;
    ULONG reserve = 64 * 1024;
    SetThreadStackGuarantee(&reserve);
    SetUnhandledExceptionFilter(report_crash);
    std::signal(SIGABRT, [](int) { fatal_report("SIGABRT", nullptr); });
    std::set_terminate([] { fatal_report("std::terminate", nullptr); std::abort(); });
}

// MinGW's --wrap=exit also catches direct exits from the linked rivr libraries.
// A VM-specific report takes precedence if it already recorded the failure.
extern "C" [[noreturn]] void __real_exit(int);
extern "C" [[noreturn]] void __wrap_exit(int status) {
    if (status) {
        char reason[64];
        std::snprintf(reason, sizeof(reason), "exit(%d)", status);
        fatal_report(reason, nullptr);
    }
    __real_exit(status);
}

#endif // defined(_WIN32) && defined(__x86_64__)
