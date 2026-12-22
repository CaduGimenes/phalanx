/* The guest address space and crash reports, per host OS. See guestmem.h. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "guestmem.h"
#include "rt.h"

#define GUEST_SPAN (1ull << 32)
#define PHYS_RAM   0x10000000u
#define WC_ALIAS   0xF0000000u                    /* the write-combined alias D3D hands out for locked surfaces */
#define WC_SIZE    0x04000000u                    /* 64 MB of it */

static void report_fault(const char *what, uintptr_t a) {
    int in = a >= (uintptr_t)G && a < (uintptr_t)G + GUEST_SPAN;
    fprintf(stderr, "stw: fatal %s, fault address %p (%s)\n", what, (void *)a, in ? "inside guest memory" : "host address");
    if (in) fprintf(stderr, "stw: guest address %#x\n", (uint32_t)(a - (uintptr_t)G));
    host_backtrace(24);
}

#ifdef _WIN32
#include <windows.h>

/* VirtualAlloc2 and MapViewOfFile3 (Windows 10 1803+) are looked up at run time: not every MinGW import library has them. */
typedef PVOID (WINAPI *VirtualAlloc2Fn)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef PVOID (WINAPI *MapViewOfFile3Fn)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);
#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER 0x00004000
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif

/* Guest memory outside physical RAM is reserved, not committed (Windows has no lazy "no reserve" mapping): a first touch faults,
 * and this handler commits the 64 KB around it, the way Linux would hand out zero pages. */
static LONG CALLBACK commit_on_touch(EXCEPTION_POINTERS *e) {
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    uintptr_t a = (uintptr_t)e->ExceptionRecord->ExceptionInformation[1];
    if (a < (uintptr_t)G || a >= (uintptr_t)G + GUEST_SPAN) return EXCEPTION_CONTINUE_SEARCH;
    MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery((void *)a, &mi, sizeof mi) || mi.State != MEM_RESERVE) return EXCEPTION_CONTINUE_SEARCH;   /* committed: a real fault (STW_PROTECT) */
    uintptr_t lo = a & ~(uintptr_t)0xFFFF, hi = lo + 0x10000;
    uintptr_t rlo = (uintptr_t)mi.AllocationBase, rhi = (uintptr_t)mi.BaseAddress + mi.RegionSize;
    if (lo < rlo) lo = rlo;                                    /* stay inside this reservation */
    if (hi > rhi) hi = rhi;
    if (!VirtualAlloc((void *)lo, hi - lo, MEM_COMMIT, PAGE_READWRITE) && !VirtualAlloc((void *)(a & ~(uintptr_t)0xFFF), 0x1000, MEM_COMMIT, PAGE_READWRITE))
        return EXCEPTION_CONTINUE_SEARCH;
    return EXCEPTION_CONTINUE_EXECUTION;
}

static LONG WINAPI crash_filter(EXCEPTION_POINTERS *e) {
    char what[64];
    snprintf(what, sizeof what, "exception %#lx", (unsigned long)e->ExceptionRecord->ExceptionCode);
    uintptr_t a = e->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION ? (uintptr_t)e->ExceptionRecord->ExceptionInformation[1]
                                                                                  : (uintptr_t)e->ExceptionRecord->ExceptionAddress;
    report_fault(what, a);
    _exit(139);
}

int guestmem_map(void) {
    HMODULE kb = GetModuleHandleA("kernelbase.dll");
    VirtualAlloc2Fn va2 = kb ? (VirtualAlloc2Fn)(void *)GetProcAddress(kb, "VirtualAlloc2") : NULL;
    MapViewOfFile3Fn mv3 = kb ? (MapViewOfFile3Fn)(void *)GetProcAddress(kb, "MapViewOfFile3") : NULL;
    if (!va2 || !mv3) { fprintf(stderr, "stw: this Windows is too old (needs Windows 10 version 1803 or newer)\n"); return -1; }
    uint8_t *g = va2(NULL, NULL, GUEST_SPAN, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
    if (!g) { fprintf(stderr, "stw: cannot reserve 4 GB of address space (error %lu)\n", GetLastError()); return -1; }
    /* Physical RAM: one section mapped at 0 and at 0x80000000 (the Xbox kernel's identity and contiguous windows) and its first
     * 64 MB again at 0xF0000000. Everything else is plain reserved memory. */
    static const struct { uint64_t off, size; int view; } parts[] = {
        { 0, PHYS_RAM, 1 }, { PHYS_RAM, 0x80000000u - PHYS_RAM, 0 },
        { 0x80000000u, PHYS_RAM, 1 }, { 0x80000000u + PHYS_RAM, WC_ALIAS - 0x80000000u - PHYS_RAM, 0 },
        { WC_ALIAS, WC_SIZE, 1 }, { WC_ALIAS + WC_SIZE, GUEST_SPAN - WC_ALIAS - WC_SIZE, 0 },
    };
    for (size_t i = 0; i + 1 < sizeof parts / sizeof parts[0]; i++)     /* split the placeholder at every boundary */
        if (!VirtualFree(g + parts[i].off, parts[i].size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
            fprintf(stderr, "stw: cannot split the guest reservation (error %lu)\n", GetLastError()); return -1;
        }
    HANDLE ram = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE | SEC_COMMIT, 0, PHYS_RAM, NULL);
    if (!ram) { fprintf(stderr, "stw: cannot allocate guest RAM (error %lu)\n", GetLastError()); return -1; }
    for (size_t i = 0; i < sizeof parts / sizeof parts[0]; i++) {
        void *p = parts[i].view ? mv3(ram, GetCurrentProcess(), g + parts[i].off, 0, parts[i].size, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0)
                                : va2(NULL, g + parts[i].off, parts[i].size, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
        if (p != g + parts[i].off) { fprintf(stderr, "stw: cannot map guest memory at %#llx (error %lu)\n", (unsigned long long)parts[i].off, GetLastError()); return -1; }
    }
    CloseHandle(ram);                                          /* the views keep the section alive */
    G = g;
    return 0;
}

int guestmem_protect_ro(uint32_t addr, uint32_t size) {
    DWORD old;
    return VirtualProtect(G + addr, size, PAGE_READONLY, &old) ? 0 : -1;
}

void guestmem_install_fault_handlers(void) {
    AddVectoredExceptionHandler(1, commit_on_touch);
    SetUnhandledExceptionFilter(crash_filter);
}

void host_backtrace(int max) {
    void *bt[64];
    if (max > 64) max = 64;
    USHORT n = CaptureStackBackTrace(0, (DWORD)max, bt, NULL);
    HMODULE self = GetModuleHandleA(NULL);
    for (USHORT i = 0; i < n; i++) fprintf(stderr, "  #%u %p (exe+%#llx)\n", i, bt[i], (unsigned long long)((uintptr_t)bt[i] - (uintptr_t)self));
}

#else
#include <execinfo.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include <sys/mman.h>

int guestmem_map(void) {
    uint8_t *g = mmap(NULL, GUEST_SPAN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (g == MAP_FAILED) { perror("mmap"); return -1; }
    /* Physical RAM: [0, 256 MB) is backed by one shared object mapped twice, at 0 and at 0x80000000,
     * like the Xbox kernel's identity + contiguous-memory windows (virtual 0x80000000+p == physical p). */
    char name[64];
    snprintf(name, sizeof name, "/stw_ram_%d", (int)getpid());
    int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0 || (shm_unlink(name), ftruncate(fd, PHYS_RAM))) { perror("shm"); return -1; }
    if (mmap(g, PHYS_RAM, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED ||
        mmap(g + 0x80000000u, PHYS_RAM, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED ||
        mmap(g + WC_ALIAS, WC_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED) {
        perror("mmap ram"); return -1;
    }
    close(fd);
    G = g;
    return 0;
}

int guestmem_protect_ro(uint32_t addr, uint32_t size) { return mprotect(G + addr, size, PROT_READ); }

static void fault_handler(int sig, siginfo_t *si, void *ctx) {
    (void)ctx;
    char what[32];
    snprintf(what, sizeof what, "signal %d", sig);
    report_fault(what, (uintptr_t)si->si_addr);
    _exit(139);
}

void guestmem_install_fault_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = fault_handler;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGTRAP, &sa, NULL);
}

void host_backtrace(int max) {
    void *bt[64];
    if (max > 64) max = 64;
    int n = backtrace(bt, max);
    backtrace_symbols_fd(bt, n, 2);
}
#endif
