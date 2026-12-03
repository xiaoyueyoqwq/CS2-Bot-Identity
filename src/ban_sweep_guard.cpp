#include "ban_sweep_guard.h"
#include "entity_access.h"
#include "plugin.h"

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>

#if !defined(_WIN32)
#include <sys/mman.h>
#endif

namespace botid {

namespace {

// libengine2 addip/banip client sweep (14201): iterates the client
// array, keeps slots whose signon state is FULL and whose fake flag
// reads 0, then derefs client->m_NetChannel (+0x58) to compare remote
// addresses. Managed bots are FULL + not-fake + netchan=NULL, so the
// sweep segfaults at address 0. Deref site:
//   49 8b 7d 58    mov rdi, [r13+0x58]
//   48 8b 07       mov rax, [rdi]          <- segfault
//   ff 50 10       call [rax+0x10]
//   8b 50 1c       mov edx, [rax+0x1c]
//   85 d2          test edx, edx
constexpr const char* kDerefSig = "49 8B 7D 58 48 8B 07 FF 50 10 8B 50 1C 85 D2";
constexpr size_t kPrologueBackscan = 0x200;
constexpr unsigned char kPrologue[] = {
    0x55,                    // push rbp
    0x48, 0x89, 0xE5,        // mov rbp, rsp
    0x41, 0x57,              // push r15
    0x41, 0x56,              // push r14
    0x41, 0x55,              // push r13
    0x41, 0x54,              // push r12
    0x53,                    // push rbx
    0x48, 0x83, 0xEC, 0x08,  // sub rsp, 8
    0x48, 0x85, 0xF6,        // test rsi, rsi
};
// "xor eax, eax; ret; nop" over the leading push rbp/mov rbp,rsp.
constexpr unsigned char kReturnNullStub[] = {0x31, 0xC0, 0xC3, 0x90};

unsigned char* g_Patched = nullptr;
unsigned char g_OrigBytes[4] = {};

void GuardLog(const char* fmt, ...) {
    if (!g_BotIdentityPlugin.ismm_) return;
    char buffer[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);
    g_BotIdentityPlugin.ismm_->ConPrintf("[BotIdentity] %s", buffer);
}

#if !defined(_WIN32)
bool WritePatch(unsigned char* addr, const unsigned char* bytes, size_t len) {
    const uintptr_t page = reinterpret_cast<uintptr_t>(addr) & ~static_cast<uintptr_t>(0xfff);
    const size_t span = (reinterpret_cast<uintptr_t>(addr) - page) + len;
    if (mprotect(reinterpret_cast<void*>(page), span,
                 PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        return false;
    }
    std::memcpy(addr, bytes, len);
    mprotect(reinterpret_cast<void*>(page), span, PROT_READ | PROT_EXEC);
    return true;
}
#endif

}  // namespace

void InstallBanSweepGuard() {
    g_Patched = nullptr;
#if defined(_WIN32)
    GuardLog("addip sweep guard: non-linux build, skipped\n");
    return;
#else
    unsigned char* deref = static_cast<unsigned char*>(
        FindPatternInModule("libengine2.so", kDerefSig));
    if (!deref) {
        GuardLog("addip sweep guard: sweep signature miss (engine changed?)\n");
        return;
    }
    // Walk back to the owning function's prologue.
    unsigned char* start = deref - kPrologueBackscan;
    unsigned char* pro = nullptr;
    for (unsigned char* p = deref; p > start; --p) {
        if (std::memcmp(p, kPrologue, sizeof(kPrologue)) == 0) {
            pro = p;
            break;
        }
    }
    if (!pro) {
        GuardLog("addip sweep guard: prologue not found before %p\n", deref);
        return;
    }
    std::memcpy(g_OrigBytes, pro, sizeof(g_OrigBytes));
    if (!WritePatch(pro, kReturnNullStub, sizeof(kReturnNullStub))) {
        GuardLog("addip sweep guard: mprotect/write failed at %p\n", pro);
        return;
    }
    g_Patched = pro;
    GuardLog("addip sweep guard installed sweep=%p deref=%p\n", pro, deref);
#endif
}

void UninstallBanSweepGuard() {
#if !defined(_WIN32)
    if (!g_Patched) return;
    if (WritePatch(g_Patched, g_OrigBytes, sizeof(g_OrigBytes))) {
        GuardLog("addip sweep guard removed sweep=%p\n", g_Patched);
    } else {
        GuardLog("addip sweep guard: restore failed at %p\n", g_Patched);
    }
    g_Patched = nullptr;
#endif
}

}  // namespace botid
