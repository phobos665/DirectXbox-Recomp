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
 * asked to park, 1 or more when it was stopped where it stood. */
#include "kernel.h"
#include "xbox_memory_layout.h"
#include <stdio.h>
#include <stdlib.h>

/* What a title's generated code would supply. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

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
    printf("guest_thread_suspend: %d threads, %d failure(s)\n", i, failures);
    fflush(stdout);
    return failures != 0;
}
