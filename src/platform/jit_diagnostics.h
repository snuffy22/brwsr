// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <atomic>
#include <stdint.h>

namespace jit_diag {
// Never follow a pointer into the VM from a fault handler. Images live until
// runtime teardown, even after a newer tier supersedes their entry points.
struct Range {
    const void* owner;
    uintptr_t start, size;
    unsigned line, column, tier, level;
    bool fast;
    char name[64], file[112];
};

constexpr unsigned capacity = 2048, depth = 8;
inline Range ranges[capacity]{};
inline unsigned cursor = 0;
inline std::atomic_flag busy{};
inline std::atomic<unsigned> head{0};
inline std::atomic<uintptr_t> recent[depth]{};
static_assert(__atomic_always_lock_free(sizeof(uintptr_t), nullptr));
static_assert(__atomic_always_lock_free(sizeof(unsigned), nullptr));

template<class F> inline F entered(F fn) {
    const auto i = head.fetch_add(1, std::memory_order_relaxed);
    recent[i % depth].store(reinterpret_cast<uintptr_t>(fn), std::memory_order_relaxed);
    return fn;
}

template<unsigned N> inline void copy(char (&out)[N], const char* s, bool url = false) {
    unsigned i = 0;
    while (i + 1 < N && *s && !(url && (*s == '?' || *s == '#'))) {
        unsigned char c = *s++;
        out[i++] = c < 32 || c == 127 ? '?' : c;
    }
    out[i] = 0;
}

inline void install(const void* owner, uintptr_t start, uintptr_t size, const char* name,
                    const char* file, unsigned line, unsigned column, unsigned tier,
                    unsigned level, bool fast) {
    if (!start || !size) return;
    Range r{owner, start, size, line, column, tier, level, fast, {}, {}};
    copy(r.name, *name ? name : "<anonymous>");
    copy(r.file, *file ? file : "<anonymous>", true);
    while (busy.test_and_set(std::memory_order_acquire)) {}
    // An evicted address may now belong to an entirely different runtime.
    for (auto& pc : recent) {
        uintptr_t old = pc.load(std::memory_order_relaxed);
        if (old == start) pc.compare_exchange_strong(old, 0);
    }
    ranges[cursor] = r;
    cursor = (cursor + 1) % capacity;
    busy.clear(std::memory_order_release);
}

inline void retire(const void* owner) {
    while (busy.test_and_set(std::memory_order_acquire)) {}
    for (auto& r : ranges) if (r.owner == owner) r.size = 0;
    busy.clear(std::memory_order_release);
}

// Fixed storage and integer formatting only. A signal may interrupt install()
// or retire() on this very thread, so a reader must never wait for the writer.
struct Line {
    char data[416];
    unsigned n = 0;
    void text(const char* s) {
        while (*s && n + 1 < sizeof(data)) data[n++] = *s++;
        data[n] = 0;
    }
    void number(uintptr_t v, unsigned base = 10) {
        char buf[3 * sizeof(v) + 1];
        char* end = buf + sizeof(buf);
        *--end = 0;
        do { *--end = "0123456789abcdef"[v % base]; v /= base; } while (v);
        text(end);
    }
};

template<class Emit> void dump(uintptr_t pc, Emit emit) {
    if (busy.test_and_set(std::memory_order_acquire)) {
        emit("jit registry busy");
        return;
    }
    auto describe = [&](uintptr_t address, const char* kind) {
        if (!address) return;
        for (const auto& r : ranges) {
            if (address < r.start || address - r.start >= r.size) continue;
            Line line;
            line.text(kind); line.text(r.name); line.text(" at "); line.text(r.file);
            line.text(":"); line.number(r.line); line.text(":"); line.number(r.column);
            line.text(" tier="); line.number(r.tier);
            line.text(" O"); line.number(r.level);
            if (r.fast) line.text(" jitFast");
            line.text(" start=0x"); line.number(r.start, 16);
            line.text(" size=0x"); line.number(r.size, 16);
            line.text(" offset=0x"); line.number(address - r.start, 16);
            emit(line.data);
            return;
        }
    };
    describe(pc, "jit fault ");
    unsigned i = head.load(std::memory_order_relaxed);
    for (unsigned j = 0; j < depth; ++j)
        describe(recent[--i % depth].load(std::memory_order_relaxed), "jit recent ");
    busy.clear(std::memory_order_release);
}
} // namespace jit_diag
