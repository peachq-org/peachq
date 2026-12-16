/*
 *   Copyright (c) 2025-2026 Anton Kundenko <singaraiona@gmail.com>
 *   All rights reserved.

 *   Permission is hereby granted, free of charge, to any person obtaining a copy
 *   of this software and associated documentation files (the "Software"), to deal
 *   in the Software without restriction, including without limitation the rights
 *   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *   copies of the Software, and to permit persons to whom the Software is
 *   furnished to do so, subject to the following conditions:

 *   The above copyright notice and this permission notice shall be included in all
 *   copies or substantial portions of the Software.

 *   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *   SOFTWARE.
 */

/* Feature test macros must come before any includes */
#if defined(__linux__)
  #define _GNU_SOURCE
#endif

#include "platform.h"

/* ==========================================================================
 * Linux / macOS (POSIX)
 * ========================================================================== */
#if defined(RAY_OS_LINUX) || defined(RAY_OS_MACOS)

#include <sys/mman.h>
#include <unistd.h>
#include <pthread.h>
#include "mem/sys.h"

/* --------------------------------------------------------------------------
 * Virtual memory
 * -------------------------------------------------------------------------- */
void* ray_vm_alloc(size_t size) {
    void* p = mmap(NULL, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return (p == MAP_FAILED) ? NULL : p;
}

void ray_vm_free(void* ptr, size_t size) {
    if (ptr) munmap(ptr, size);
}

void ray_vm_release(void* ptr, size_t size) {
    if (!ptr) return;
#if defined(RAY_OS_MACOS)
    madvise(ptr, size, MADV_FREE);
#else
    madvise(ptr, size, MADV_DONTNEED);
#endif
}

void ray_vm_release_block(void* blk, size_t bsize, bool hugepage) {
    if (!hugepage) {
        /* Release only whole pages strictly INSIDE the block, keeping its
         * first page resident: the buddy free-list links (fl_prev/fl_next
         * at offset 0-15) live there and the block stays linked on the
         * freelist after this call.
         *
         * The page size is not always 4096 — macOS arm64 and some aarch64
         * Linux kernels use 16K (or 64K) pages.  Worse, Darwin's madvise
         * rounds an unaligned range OUTWARD (trunc_page(addr),
         * round_page(addr+len)), so the old `blk + 4096` start was rounded
         * back to `blk` on 16K pages and MADV_FREE hit the header page of
         * a linked freelist block; once the kernel reclaimed it, fl_next
         * read back as zero and the next GC freelist walk crashed on a
         * NULL link (issue #240).  Rounding inward to page-aligned bounds
         * makes the kernel's own rounding a no-op on every platform. */
        static size_t pg = 0;
        if (pg == 0) {
            long ps = sysconf(_SC_PAGESIZE);
            pg = (ps > 0) ? (size_t)ps : 4096;
        }
        uintptr_t s = ((uintptr_t)blk + 32 + (pg - 1)) & ~(uintptr_t)(pg - 1);
        uintptr_t e = ((uintptr_t)blk + bsize) & ~(uintptr_t)(pg - 1);
        if (e > s) ray_vm_release((void*)s, e - s);
        return;
    }
    /* THP pool: release only the whole 2MB-aligned interior so a partial
     * MADV_DONTNEED does not shatter the transparent huge page.
     *
     * Crucially, never discard the block's FIRST page: the free-list links
     * (fl_prev/fl_next at offset 0-15) live there and the block stays linked
     * after release, so dropping that page zeroes the links and corrupts the
     * free-list for every later traversal (alloc, GC).  When blk is itself
     * 2MB-aligned the rounded-up start equals blk and would MADV_DONTNEED the
     * header; advance past the first 2MB region so the header survives — we
     * still release only whole 2MB regions, so no THP shatter. */
    uintptr_t s = ((uintptr_t)blk + (2u << 20) - 1) & ~((uintptr_t)(2u << 20) - 1);
    if (s == (uintptr_t)blk) s += (2u << 20);
    uintptr_t e = ((uintptr_t)blk + bsize) & ~((uintptr_t)(2u << 20) - 1);
    if (e > s) ray_vm_release((void*)s, e - s);
}

void* ray_vm_alloc_aligned(size_t size, size_t alignment, size_t probe_stride) {
    size_t total = size + alignment;
    int rw = PROT_READ | PROT_WRITE;
    void* mem = mmap(NULL, total, probe_stride ? PROT_READ : rw,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) return NULL;

    uintptr_t addr = (uintptr_t)mem;
    uintptr_t aligned = (addr + alignment - 1) & ~(alignment - 1);

    /* Trim leading excess */
    if (aligned > addr)
        munmap(mem, aligned - addr);

    /* Trim trailing excess */
    uintptr_t end = addr + total;
    uintptr_t aligned_end = aligned + size;
    if (end > aligned_end)
        munmap((void*)aligned_end, end - aligned_end);

    /* A one-byte protection change covers the header's entire native page. */
    if (probe_stride && (mprotect((void*)aligned, 1, rw) ||
                         mprotect((void*)(aligned + size / 2), size / 2, rw))) {
        munmap((void*)aligned, size);
        return NULL;
    }
    return (void*)aligned;
}

bool ray_vm_hugepage(void* ptr, size_t size) {
#if defined(MADV_HUGEPAGE)
    if (!ptr) return false;
    return madvise(ptr, size, MADV_HUGEPAGE) == 0;
#else
    (void)ptr; (void)size; return false;
#endif
}

/* --------------------------------------------------------------------------
 * Threading
 * -------------------------------------------------------------------------- */

/* pthread entry expects void*(*)(void*), but ray_thread_fn is void(*)(void*).
 * Use a small trampoline to bridge the signatures.                          */
typedef struct {
    ray_thread_fn fn;
    void*        arg;
} ray_thread_trampoline_t;

static void* thread_trampoline(void* raw) {
    ray_thread_trampoline_t ctx = *(ray_thread_trampoline_t*)raw;
    /* Free the trampoline struct allocated on the heap. We copied it first
     * so the creating thread can proceed freely.                            */
    ray_sys_free(raw);
    ctx.fn(ctx.arg);
    return NULL;
}

ray_err_t ray_thread_create(ray_thread_t* t, ray_thread_fn fn, void* arg) {
    ray_thread_trampoline_t* ctx = (ray_thread_trampoline_t*)ray_sys_alloc(sizeof(*ctx));
    if (!ctx) return RAY_ERR_OOM;
    ctx->fn  = fn;
    ctx->arg = arg;

    /* glibc's default thread stack is 8 MiB, musl's 128 KiB: pin glibc's so the
     * static release runs kernels the way every other build does (Dlaupz). */
    pthread_attr_t attr;
    pthread_attr_t* ap = NULL;
    if (pthread_attr_init(&attr) == 0) {
        ap = &attr;
        if (pthread_attr_setstacksize(&attr, (size_t)8 << 20) != 0) {
            pthread_attr_destroy(&attr);
            ap = NULL;
        }
    }
    pthread_t pt;
    int rc = pthread_create(&pt, ap, thread_trampoline, ctx);
    if (ap) pthread_attr_destroy(ap);
    if (rc != 0) {
        ray_sys_free(ctx);
        return RAY_ERR_OOM;
    }
    *t = (ray_thread_t)pt;
    return RAY_OK;
}

ray_err_t ray_thread_join(ray_thread_t t) {
    int rc = pthread_join((pthread_t)t, NULL);
    return (rc == 0) ? RAY_OK : RAY_ERR_IO;
}

uint32_t ray_thread_count(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return (n > 0) ? (uint32_t)n : 1;
}

int64_t ray_phys_mem(void) {
    long pages = sysconf(_SC_PHYS_PAGES), psz = sysconf(_SC_PAGESIZE);
    return (pages > 0 && psz > 0) ? (int64_t)pages * (int64_t)psz : 0;
}

/* --------------------------------------------------------------------------
 * Semaphore
 * -------------------------------------------------------------------------- */
#if defined(RAY_OS_MACOS)

ray_err_t ray_sem_init(ray_sem_t* s, uint32_t initial_value) {
    *s = dispatch_semaphore_create((long)initial_value);
    return (*s) ? RAY_OK : RAY_ERR_OOM;
}

void ray_sem_destroy(ray_sem_t* s) {
    /* dispatch_semaphore is ARC-managed on modern macOS; explicit release for
     * non-ARC builds (our C code).                                           */
    if (*s) dispatch_release(*s);
    *s = NULL;
}

void ray_sem_wait(ray_sem_t* s) {
    dispatch_semaphore_wait(*s, DISPATCH_TIME_FOREVER);
}

void ray_sem_signal(ray_sem_t* s) {
    dispatch_semaphore_signal(*s);
}

#else /* Linux */

ray_err_t ray_sem_init(ray_sem_t* s, uint32_t initial_value) {
    return (sem_init(s, 0, initial_value) == 0) ? RAY_OK : RAY_ERR_OOM;
}

void ray_sem_destroy(ray_sem_t* s) {
    sem_destroy(s);
}

void ray_sem_wait(ray_sem_t* s) {
    while (sem_wait(s) != 0) { /* retry on EINTR */ }
}

void ray_sem_signal(ray_sem_t* s) {
    sem_post(s);
}

#endif /* macOS vs Linux semaphore */

/* ==========================================================================
 * Windows
 * ========================================================================== */
#elif defined(RAY_OS_WINDOWS)

#ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <string.h>

/* --------------------------------------------------------------------------
 * Virtual memory
 * -------------------------------------------------------------------------- */
void* ray_vm_alloc(size_t size) {
    return VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

void ray_vm_free(void* ptr, size_t size) {
    (void)size;
    if (!ptr) return;
    /* MEM_RELEASE wants the reservation's own base; an aligned pool is an interior pointer of its reservation */
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(ptr, &mbi, sizeof mbi)) ptr = mbi.AllocationBase;
    VirtualFree(ptr, 0, MEM_RELEASE);
}

void ray_vm_release(void* ptr, size_t size) {
    if (!ptr) return;
    /* DiscardVirtualMemory (Win8.1+) or fallback to decommit+recommit */
    DiscardVirtualMemory(ptr, size);
}

void ray_vm_release_block(void* blk, size_t bsize, bool hugepage) {
    (void)hugepage;
    if (bsize > 4096) ray_vm_release((char*)blk + 4096, bsize - 4096);
}

void* ray_vm_alloc_aligned(size_t size, size_t alignment, size_t probe_stride) {
    /* Over-allocate, find aligned offset. Can't trim on Windows; ray_vm_free
     * finds the reservation's base from the aligned pointer. */
    DWORD flags = MEM_RESERVE | (probe_stride ? 0 : MEM_COMMIT);
    void* mem = VirtualAlloc(NULL, size + alignment, flags, PAGE_READWRITE);
    if (!mem) return NULL;
    uintptr_t aligned = ((uintptr_t)mem + alignment - 1) & ~(alignment - 1);
    if (probe_stride) {
        if (!VirtualAlloc((void*)(aligned + size / 2), size / 2, MEM_COMMIT, PAGE_READWRITE))
            goto fail;
        /* Reserved pages cannot be read. Commit the header page and
         * one page at each subsequent probe point for ray_pool_of. */
        for (size_t off = 0; off < size / 2; off += probe_stride) {
            DWORD prot = off ? PAGE_READONLY : PAGE_READWRITE;
            if (!VirtualAlloc((void*)(aligned + off), 1, MEM_COMMIT, prot)) goto fail;
        }
    }
    return (void*)aligned;
fail:
    VirtualFree(mem, 0, MEM_RELEASE);
    return NULL;
}

bool ray_vm_hugepage(void* ptr, size_t size) { (void)ptr; (void)size; return false; }

/* --------------------------------------------------------------------------
 * Threading
 * -------------------------------------------------------------------------- */
typedef struct {
    ray_thread_fn fn;
    void*        arg;
} ray_thread_trampoline_t;

static DWORD WINAPI thread_trampoline(LPVOID raw) {
    ray_thread_trampoline_t ctx = *(ray_thread_trampoline_t*)raw;
    HeapFree(GetProcessHeap(), 0, raw);
    ctx.fn(ctx.arg);
    return 0;
}

ray_err_t ray_thread_create(ray_thread_t* t, ray_thread_fn fn, void* arg) {
    ray_thread_trampoline_t* ctx = HeapAlloc(GetProcessHeap(), 0, sizeof(*ctx));
    if (!ctx) return RAY_ERR_OOM;
    ctx->fn  = fn;
    ctx->arg = arg;

    HANDLE h = CreateThread(NULL, 0, thread_trampoline, ctx, 0, NULL);
    if (!h) {
        HeapFree(GetProcessHeap(), 0, ctx);
        return RAY_ERR_OOM;
    }
    *t = (ray_thread_t)h;
    return RAY_OK;
}

ray_err_t ray_thread_join(ray_thread_t t) {
    DWORD rc = WaitForSingleObject((HANDLE)t, INFINITE);
    CloseHandle((HANDLE)t);
    return (rc == WAIT_OBJECT_0) ? RAY_OK : RAY_ERR_IO;
}

uint32_t ray_thread_count(void) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return (uint32_t)si.dwNumberOfProcessors;
}

int64_t ray_phys_mem(void) {
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof(ms);
    return GlobalMemoryStatusEx(&ms) ? (int64_t)ms.ullTotalPhys : 0;
}

/* --------------------------------------------------------------------------
 * Semaphore
 * -------------------------------------------------------------------------- */
ray_err_t ray_sem_init(ray_sem_t* s, uint32_t initial_value) {
    *s = CreateSemaphoreA(NULL, (LONG)initial_value, LONG_MAX, NULL);
    return (*s) ? RAY_OK : RAY_ERR_OOM;
}

void ray_sem_destroy(ray_sem_t* s) {
    if (*s) CloseHandle(*s);
    *s = NULL;
}

void ray_sem_wait(ray_sem_t* s) {
    WaitForSingleObject(*s, INFINITE);
}

void ray_sem_signal(ray_sem_t* s) {
    ReleaseSemaphore(*s, 1, NULL);
}

/* --------------------------------------------------------------------------
 * Console key records
 * -------------------------------------------------------------------------- */
static int32_t console_utf8(uint32_t cp, char* out) {
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    static const unsigned char lead[] = { 0, 0, 0xC0, 0xE0, 0xF0 };
    int32_t n = cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
    for (int32_t i = n - 1; i > 0; i--, cp >>= 6) out[i] = (char)(0x80 | (cp & 0x3F));
    out[0] = (char)(lead[n] | cp);
    return n;
}

static int32_t console_csi_num(char* out, int32_t n, int v) {
    if (v >= 10) out[n++] = (char)('0' + v / 10);
    out[n++] = (char)('0' + v % 10);
    return n;
}

int32_t ray_console_key_bytes(const struct _INPUT_RECORD* r, uint16_t low, char out[RAY_CONSOLE_KEY_MAX]) {
    if (r->EventType != KEY_EVENT) return 0;
    const KEY_EVENT_RECORD* k = &r->Event.KeyEvent;
    uint32_t ch = k->uChar.UnicodeChar;
    DWORD st = k->dwControlKeyState;
    int shift = (st & SHIFT_PRESSED) != 0;
    int alt   = (st & (LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED)) != 0;
    int ctrl  = (st & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) != 0;
    /* an Alt+numpad char arrives on the Alt key-UP */
    if (!k->bKeyDown && !(ch && k->wVirtualKeyCode == VK_MENU)) return 0;
    /* Windows edit aliases, before UnicodeChar: Ctrl+Backspace can carry DEL,
     * Backspace or no character. Leave AltGr, Shift and pasted characters alone. */
    if (ctrl && !alt && !shift && (ch == 0 || ch == 8 || ch == 127) &&
        (k->wVirtualKeyCode == VK_DELETE || k->wVirtualKeyCode == VK_BACK)) {
        out[0] = 0x17;  /* Ctrl+W */
        return 1;
    }
    if (ch) {
        if (ch == '\t' && shift) { memcpy(out, "\033[Z", 3); return 3; }
        int32_t n = 0;
        if (alt && !ctrl && k->bKeyDown) out[n++] = '\033';   /* AltGr is Ctrl+Alt, and its char is plain */
        if (ch >= 0xD800 && ch < 0xDC00 && low >= 0xDC00 && low < 0xE000)
            ch = 0x10000 + ((ch - 0xD800) << 10) + (low - 0xDC00u);
        else if (ch >= 0xD800 && ch < 0xE000)
            ch = 0xFFFD;
        return n + console_utf8(ch, out + n);
    }
    char fin = '~';
    int num = 0;
    switch (k->wVirtualKeyCode) {
    case VK_UP:     fin = 'A'; break;
    case VK_DOWN:   fin = 'B'; break;
    case VK_RIGHT:  fin = 'C'; break;
    case VK_LEFT:   fin = 'D'; break;
    case VK_HOME:   fin = 'H'; break;
    case VK_END:    fin = 'F'; break;
    case VK_F1: case VK_F2: case VK_F3: case VK_F4: fin = (char)('P' + (k->wVirtualKeyCode - VK_F1)); break;
    case VK_INSERT: num = 2;  break;
    case VK_DELETE: num = 3;  break;
    case VK_PRIOR:  num = 5;  break;
    case VK_NEXT:   num = 6;  break;
    case VK_F5:     num = 15; break;
    case VK_F6: case VK_F7: case VK_F8: case VK_F9: case VK_F10: num = 17 + (k->wVirtualKeyCode - VK_F6); break;
    case VK_F11: case VK_F12: num = 23 + (k->wVirtualKeyCode - VK_F11); break;
    default:        return 0;
    }
    int mod = 1 + shift + 2 * alt + 4 * ctrl;
    int32_t n = 0;
    out[n++] = '\033';
    out[n++] = fin >= 'P' && fin <= 'S' && mod == 1 ? 'O' : '[';
    if (num || mod > 1) n = console_csi_num(out, n, num ? num : 1);
    if (mod > 1) { out[n++] = ';'; n = console_csi_num(out, n, mod); }
    out[n++] = fin;
    return n;
}

#endif /* RAY_OS_WINDOWS */

/* ==========================================================================
 * WASM (Emscripten)
 *
 * Single-threaded by construction.  VM allocs are plain malloc; mmap of
 * files goes through MEMFS via mmap()/munmap() (still works in emscripten
 * for files written into the in-memory FS).  Thread/semaphore ops are
 * stubs — pool.c will see thread_count() == 1 and skip worker creation.
 * ========================================================================== */
#if defined(RAY_OS_WASM)

#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "mem/sys.h"

void* ray_vm_alloc(size_t size) {
    /* Emscripten provides MAP_ANONYMOUS; this is the cleanest way to get a
     * page-aligned region the heap can hand out.  Falls back to aligned
     * malloc if mmap is somehow refused (shouldn't happen on MEMFS). */
    void* p = mmap(NULL, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        /* aligned_alloc requires size to be a multiple of alignment.
         * Round up to a 64KB WASM page. */
        size_t aligned = (size + 65535u) & ~(size_t)65535u;
        p = aligned_alloc(65536, aligned);
        return p;
    }
    return p;
}

void ray_vm_free(void* ptr, size_t size) {
    if (!ptr) return;
    if (munmap(ptr, size) != 0) free(ptr);   /* not mapped: the aligned_alloc fallback's, a libc block */
}

/* madvise hints are advisory and have no analog on WASM — no-op. */
void ray_vm_release(void* ptr, size_t size)         { (void)ptr; (void)size; }

void ray_vm_release_block(void* blk, size_t bsize, bool hugepage) {
    (void)hugepage;
    if (bsize > 4096) ray_vm_release((char*)blk + 4096, bsize - 4096);
}

void* ray_vm_alloc_aligned(size_t size, size_t alignment, size_t probe_stride) {
    (void)probe_stride;
    /* aligned_alloc requires size to be a multiple of alignment per C17. */
    size_t aligned_size = (size + alignment - 1) & ~(alignment - 1);
    return aligned_alloc(alignment, aligned_size);
}

bool ray_vm_hugepage(void* ptr, size_t size) { (void)ptr; (void)size; return false; }

/* Threading — return errors / 1.  pool.c with n_workers==0 (the result of
 * thread_count==1 ⇒ ncpu-1 == 0) never invokes thread_create. */
ray_err_t ray_thread_create(ray_thread_t* t, ray_thread_fn fn, void* arg) {
    (void)t; (void)fn; (void)arg;
    return RAY_ERR_NYI;
}

ray_err_t ray_thread_join(ray_thread_t t) {
    (void)t;
    return RAY_OK;
}

uint32_t ray_thread_count(void) { return 1; }

int64_t ray_phys_mem(void) {
    long pages = sysconf(_SC_PHYS_PAGES), psz = sysconf(_SC_PAGESIZE);
    return (pages > 0 && psz > 0) ? (int64_t)pages * (int64_t)psz : 0;
}

/* Semaphore — counter-only.  Single-threaded so wait never blocks (the
 * counter must already be positive when wait fires). */
ray_err_t ray_sem_init(ray_sem_t* s, uint32_t initial_value) {
    *s = (int32_t)initial_value;
    return RAY_OK;
}

void ray_sem_destroy(ray_sem_t* s) { (void)s; }

void ray_sem_wait(ray_sem_t* s) {
    if (*s > 0) (*s)--;
}

void ray_sem_signal(ray_sem_t* s) { (*s)++; }

#endif /* RAY_OS_WASM */
