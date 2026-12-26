/* See CMakeLists.txt. The case is Burnout 2's: physical ranges pinned up to
 * the top of the window, one hole left below them, small allocations at its
 * start, and then a back buffer on a 16 KB alignment. */
#include "kernel.h"
#include "xbox_memory_layout.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void *recomp_lookup(ULONG address) { (void)address; abort(); }
void *recomp_lookup_manual(ULONG address) { (void)address; abort(); }

#define HOLE  (XBOX_CONTIG_BASE + XBOX_CONTIG_RESERVED_LOW)
#define PIN   0x82377000u
#define TOP   (XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE - XBOX_GPU_INSTANCE_DEFAULT)

static int failed;

static void check(const char *what, int ok)
{
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failed |= !ok;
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
    uint32_t page, big, lead, all;

    make_xbe();
    if (!xbox_MemoryLayoutInit(g_xbe, sizeof g_xbe)) {
        printf("FAIL no guest memory\n");
        return 10;
    }
    xbox_ContiguousPin(PIN, TOP - PIN);

    page = xbox_ContiguousAlloc(0x1000, 0x1000);
    check("a page at the start of the hole", page == HOLE);
    big = xbox_ContiguousAlloc(2457600, 0x4000);
    check("an aligned block from the hole", big == HOLE + 0x4000);
    lead = xbox_ContiguousAlloc(0x3000, 0x1000);
    check("the pages before it are still free", lead == HOLE + 0x1000);
    check("a request larger than the hole is refused",
          xbox_ContiguousAlloc(PIN - HOLE, 0x4000) == 0);

    check("free", xbox_ContiguousFree(page) && xbox_ContiguousFree(big) &&
                  xbox_ContiguousFree(lead));
    all = xbox_ContiguousAlloc(PIN - HOLE, 0x1000);
    check("the hole is one block again", all == HOLE);
    return failed;
}
