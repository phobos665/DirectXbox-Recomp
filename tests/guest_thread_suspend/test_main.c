/* A guest thread suspended straight after its first resume, with the guest
 * lock on, is never stopped by the host half way through its start-up.
 *
 * SuspendThread stops a thread wherever it is, and a thread that is starting
 * can be inside the host's loader lock. xbox_GuestThreadSuspend asks the
 * thread to park instead, but it only knew threads that had already run their
 * first lines. CRI's sound library resumes and suspends a new thread at once,
 * and Marvel vs. Capcom 2 stopped for good as its audio device opened.
 *
 * The host's own suspend count tells the two apart: 0 when the thread was
 * asked to park, 1 or more when it was stopped where it stood.
 *
 * And a thread waiting for the lock moves up when its priority is raised.
 * CRI's library raises its file server and spins until it answers; the server
 * was still counted at the priority it had when it began to wait, so BLiNX
 * stood still for the starvation valve's 500 ms at the start of a movie. */
#include "kernel.h"
#include "xbox_memory_layout.h"
#include <stdio.h>
#include <stdlib.h>

/* What a title's generated code would supply. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

void recomp_guest_backedge_yield(void);     /* recomp_types.h, at every loop header */

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; \
    printf("line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static volatile LONG quit, turns;

static DWORD WINAPI worker(LPVOID unused)
{
    (void)unused;
    xbox_GuestLockEnter();
    while (!quit) {
        int held;
        InterlockedIncrement(&turns);
        held = xbox_GuestLockDrop();
        Sleep(0);
        xbox_GuestLockRestore(held);
    }
    xbox_GuestThreadExiting();
    xbox_GuestLockLeave();
    return 0;
}

static DWORD WINAPI answerer(LPVOID unused)
{
    (void)unused;
    xbox_GuestLockEnter();
    InterlockedIncrement(&turns);
    xbox_GuestThreadExiting();
    xbox_GuestLockLeave();
    return 0;
}

/* How long a thread already waiting at -2 takes to run once it is raised to
 * 15 by a thread at 0 that then spins, as lifted code does. */
static DWORD raised_waiter_ms(void)
{
    DWORD tid = 0, prev, t0, took;
    LONG at = turns;
    int held;
    HANDLE th = CreateThread(NULL, 0, answerer, NULL, CREATE_SUSPENDED, &tid);
    CHECK(th != NULL, "no thread");
    xbox_GuestThreadCreated(th);
    xbox_GuestLockNotePriority(tid, -2);
    xbox_GuestThreadResume(th, &prev);
    Sleep(50);                          /* holding the lock: it waits */
    CHECK(turns == at, "a thread ran without the lock");
    xbox_GuestLockNewQuantum();
    t0 = GetTickCount();
    xbox_GuestLockNotePriority(tid, 15);
    while (turns == at && GetTickCount() - t0 < 5000)
        recomp_guest_backedge_yield();
    took = GetTickCount() - t0;
    held = xbox_GuestLockDrop();
    WaitForSingleObject(th, 10000);
    xbox_GuestLockRestore(held);
    CloseHandle(th);
    return took;
}

/* From guest context, let the other guest threads run for a while. */
static void let_run(DWORD ms)
{
    int held = xbox_GuestLockDrop();
    Sleep(ms);
    xbox_GuestLockRestore(held);
}

int main(void)
{
    int i;
    DWORD best = 5000;
#ifdef _WIN32
    _putenv("RECOMP_GUEST_LOCK=1");
#else
    setenv("RECOMP_GUEST_LOCK", "1", 1);
#endif
    xbox_GuestLockInit();
    xbox_GuestLockEnter();              /* the title's main thread */

    for (i = 0; i < 200 && !failures; i++) {
        DWORD prev = 99, host;
        LONG at;
        int held;
        HANDLE th = CreateThread(NULL, 0, worker, NULL, CREATE_SUSPENDED, NULL);
        CHECK(th != NULL, "no thread");
        xbox_GuestThreadCreated(th);

        /* Suspended once more before it has run: the counts are the host's. */
        if (i & 1) {
            CHECK(xbox_GuestThreadSuspend(th, &prev) && prev == 1,
                  "suspend before it ran: previous count %lu, want 1", (unsigned long)prev);
            CHECK(xbox_GuestThreadResume(th, &prev) && prev == 2,
                  "first of two resumes: previous count %lu, want 2", (unsigned long)prev);
        }
        CHECK(xbox_GuestThreadResume(th, &prev) && prev == 1,
              "first resume: previous count %lu, want 1", (unsigned long)prev);
        CHECK(xbox_GuestThreadSuspend(th, &prev) && prev == 0,
              "suspend at start-up: previous count %lu, want 0", (unsigned long)prev);

        host = SuspendThread(th);
        ResumeThread(th);
        CHECK(host == 0, "the host had stopped the thread in its start-up (count %lu)",
              (unsigned long)host);

        /* It does stay stopped, and it does come back. */
        if (i < 8) {
            let_run(20);
            at = turns;
            let_run(20);
            CHECK(turns == at, "a suspended thread ran %ld turns", (long)(turns - at));
        }
        CHECK(xbox_GuestThreadResume(th, &prev) && prev == 1,
              "last resume: previous count %lu, want 1", (unsigned long)prev);
        if (i < 8) {
            at = turns;
            let_run(100);
            CHECK(turns != at, "a resumed thread did not run");
        }

        quit = 1;
        held = xbox_GuestLockDrop();
        CHECK(WaitForSingleObject(th, 10000) == WAIT_OBJECT_0, "the thread never ended");
        xbox_GuestLockRestore(held);
        quit = 0;
        CloseHandle(th);
    }

    /* The best of five: a busy machine can delay one, but not hide the valve,
     * which every one of them waited for. */
    for (i = 0; i < 5; i++) {
        DWORD ms = raised_waiter_ms();
        if (ms < best)
            best = ms;
    }
    CHECK(best < 250, "a waiting thread raised to 15 got its turn after %lu ms",
          (unsigned long)best);
    printf("raised waiter: %lu ms\n", (unsigned long)best);
    printf("guest_thread_suspend: %d failure(s)\n", failures);
    fflush(stdout);
    return failures != 0;
}
