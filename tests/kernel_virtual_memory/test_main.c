/* See CMakeLists.txt. The case is Jet Set Radio Future's: a file is read into
 * an allocation whose size is no multiple of a page, the allocation is made
 * read-only, and the next small pool block used to land in its last page. */
#include "kernel.h"
#include "xbox_memory_layout.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*guest_fn)(void);
extern guest_fn recomp_lookup_kernel(uint32_t);
extern ptrdiff_t g_xbox_mem_offset;
void *recomp_lookup(ULONG address) { (void)address; abort(); }
void *recomp_lookup_manual(ULONG address) { (void)address; abort(); }

#define THUNKS 0x70000u     /* RAM the small image below leaves alone */
#define STACK  0x71000u
#define BASE   0x72000u     /* PVOID BaseAddress */
#define SIZE   0x72004u     /* ULONG RegionSize */
#define OLD    0x72008u
#define MEM(a) (*(uint32_t *)(g_xbox_mem_offset + (uintptr_t)(a)))

static int failed;

static uint32_t call(int slot, int argc, const uint32_t *argv)
{
    guest_fn fn = recomp_lookup_kernel(MEM(THUNKS + 4 * slot));
    int i;

    if (!fn)
        exit(11);
    MEM(STACK) = 0x12345678u;
    for (i = 0; i < argc; i++)
        MEM(STACK + 4 + 4 * i) = argv[i];
    g_esp = STACK;
    fn();
    return g_eax;
}

static void check(const char *what, int ok)
{
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failed |= !ok;
}

static DWORD protection(uint32_t va)
{
    MEMORY_BASIC_INFORMATION mbi;
    return VirtualQuery((void *)(g_xbox_mem_offset + (uintptr_t)va), &mbi, sizeof mbi) ? mbi.Protect : 0;
}

/* The least an XBE can be: a header, a certificate and one code section. */
static uint8_t g_xbe[0x2000];

static void put32(uint32_t at, uint32_t v)
{
    memcpy(g_xbe + at, &v, 4);
}

static void make_xbe(void)
{
    memcpy(g_xbe, "XBEH", 4);
    put32(0x104, 0x00010000);                   /* base address */
    put32(0x108, 0x1000);                       /* size of headers */
    put32(0x10C, 0x2000);                       /* size of image */
    put32(0x118, 0x00010200);                   /* certificate */
    put32(0x11C, 1);
    put32(0x120, 0x00010300);                   /* section headers */
    put32(0x158, 0x00011000u ^ 0x5B6D40B6u);    /* thunks (retail key): empty */
    memcpy(g_xbe + 0x400, ".text", 6);
    put32(0x300, 0x00000006);                   /* preload, executable */
    put32(0x304, 0x00011000);
    put32(0x308, 0x1000);
    put32(0x30C, 0x1000);
    put32(0x310, 0x1000);
    put32(0x314, 0x00010400);
}

int main(void)
{
    const uint32_t alloc[] = { BASE, 0, SIZE, 0x3000, PAGE_READWRITE };
    const uint32_t protect[] = { BASE, SIZE, PAGE_READONLY, OLD };
    const uint32_t release[] = { BASE, SIZE, 0x8000 };
    const uint32_t pool[] = { 0x11C, 0x626F5344 };
    uint32_t file, small;

    make_xbe();
    if (!xbox_MemoryLayoutInit(g_xbe, sizeof g_xbe)) {
        printf("FAIL no guest memory\n");
        return 10;
    }
    MEM(THUNKS + 0) = 0x80000000u | 184;    /* NtAllocateVirtualMemory */
    MEM(THUNKS + 4) = 0x80000000u | 204;    /* NtProtectVirtualMemory */
    MEM(THUNKS + 8) = 0x80000000u | 199;    /* NtFreeVirtualMemory */
    MEM(THUNKS + 12) = 0x80000000u | 15;    /* ExAllocatePoolWithTag */
    xbox_kernel_set_thunk_address(THUNKS, 4);
    xbox_kernel_bridge_init();

    MEM(BASE) = 0;
    MEM(SIZE) = 0x46500;
    check("allocate", call(0, 5, alloc) == 0);
    file = MEM(BASE);
    check("the region is whole pages", MEM(SIZE) == 0x47000 && !(file & 0xFFF));

    MEM(SIZE) = 0x46500;
    check("protect", call(1, 4, protect) == 0);
    check("its last page is read-only", protection(file + 0x46FFF) == PAGE_READONLY);

    small = call(3, 2, pool);
    check("a pool block is not in the protected page",
          small && (small >= file + 0x47000 || small + 0x11C <= file));

    MEM(BASE) = file;
    MEM(SIZE) = 0;
    check("free", call(2, 3, release) == 0);
    check("freeing lifts the protection",
          protection(file) == PAGE_READWRITE && protection(file + 0x46FFF) == PAGE_READWRITE);

    MEM(BASE) = 0;
    MEM(SIZE) = 0x1000;
    check("the space is handed out again", call(0, 5, alloc) == 0 && MEM(BASE) == file);
    return failed;
}
