/* The XAudio2 output adds nothing of its own to a silent mix.
 *
 * Jet Set Radio Future starts four voices that play zeros, and the room reverb,
 * mono in and stereo out -- a layout XAudio2's reverb does not support and does
 * not refuse -- answered with garbage far past full scale. It depended on what
 * the memory held, so several processes are tried, all at once. Two more check
 * that a room a title does describe is heard, and stays within reason.
 *
 * Nothing is heard: RECOMP_MUTE is forced in every process, and the figures
 * are RECOMP_AUDIO_METER's, read before the master's volume. */
#include "audio_output.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#define SILENT 6
#define ROOMS  2
#define SKIP   77

static int child(int room, const char *log)
{
    static int16_t pcm[4800];                       /* 100 ms, 48 kHz mono */
    char line[512];
    float worst = -1000.0f;
    int reports = 0, device = 0, reverb = 0, i, slot;
    ULONGLONG t0;
    FILE *f;

    _putenv("RECOMP_MUTE=1");
    _putenv("RECOMP_AUDIO_METER=1");
    _putenv("RECOMP_AUDIO_GAIN=");
    if (!freopen(log, "w", stderr))
        return 2;
    if (room) {
        RecompAudioMix mix;
        RecompI3dl2 r;
        for (i = 0; i < 4800; i++)
            pcm[i] = (int16_t)(8000.0 * sin(i * 6.283185307 * 440.0 / 48000.0));
        memset(&mix, 0, sizeof mix);                /* nothing dry: only the room */
        mix.reverb[0] = 1.0f;
        mix.ratio = 1.0f;
        for (slot = 0; slot < 4; slot++)
            recomp_audio_output_set_mix(slot, &mix);
        memset(&r, 0, sizeof r);
        r.room = -1000; r.room_hf = -500;
        r.decay_time = 1.5f; r.decay_hf_ratio = 0.8f;
        r.reflections = -1000; r.reflections_delay = 0.01f;
        r.reverb = 0; r.reverb_delay = 0.02f;
        r.diffusion = 100.0f; r.density = 100.0f; r.hf_reference = 5000.0f;
        recomp_audio_output_set_reverb(&r);
    }
    for (t0 = GetTickCount64(); GetTickCount64() - t0 < 5600; Sleep(10))
        for (slot = 0; slot < 4; slot++) {
            uint32_t queued = 0;
            uint64_t played = 0;
            recomp_audio_output_position(slot, &played, &queued);
            if (queued < 4)
                recomp_audio_output_submit(slot, (const uint8_t *)pcm, sizeof pcm,
                                           48000, 1, 16, -600);
        }
    fflush(stderr);
    f = fopen(log, "r");
    while (f && fgets(line, sizeof line, f)) {
        const char *p = strstr(line, "master peak ");
        if (strstr(line, "initialized backend=")) device = 1;
        if (strstr(line, "reverb: ready")) reverb = 1;
        if (p) {
            float db = (float)atof(p + 12);         /* "inf" and "nan" are not quiet */
            if (strstr(p, "inf") || strstr(p, "nan")) db = 1000.0f;
            if (db > worst) worst = db;
            reports++;
        }
    }
    if (f) fclose(f);
    if (!device || (room && !reverb))
        return SKIP;
    if (!reports) {
        printf("FAIL: the meter never reported\n");
        return 1;
    }
    printf("%s: peak %.1f dBFS\n", room ? "a room" : "silence", worst);
    if (room ? worst < -60.0f || worst > 6.0f : worst > -100.0f) {
        printf("FAIL: %s\n", room ? "the room is missing or far too loud"
                                  : "silence went in and sound came out");
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    HANDLE proc[SILENT + ROOMS];
    char self[MAX_PATH], dir[MAX_PATH], log[MAX_PATH], cmd[3 * MAX_PATH];
    int i, skipped = 0, failed = 0;

    if (argc == 3) {
        int r = child(atoi(argv[1]), argv[2]);
        fflush(stdout);
        ExitProcess((UINT)r);                       /* the engine goes with the process */
    }
    GetModuleFileNameA(NULL, self, sizeof self);
    GetTempPathA(sizeof dir, dir);
    for (i = 0; i < SILENT + ROOMS; i++) {
        STARTUPINFOA si;
        PROCESS_INFORMATION pi;
        memset(&si, 0, sizeof si);
        si.cb = sizeof si;
        snprintf(log, sizeof log, "%saudio_silence_%lu_%d.log", dir, GetCurrentProcessId(), i);
        snprintf(cmd, sizeof cmd, "\"%s\" %d \"%s\"", self, i >= SILENT, log);
        proc[i] = NULL;
        if (CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
            CloseHandle(pi.hThread);
            proc[i] = pi.hProcess;
        }
    }
    for (i = 0; i < SILENT + ROOMS; i++) {
        DWORD code = 3;
        if (proc[i]) {
            WaitForSingleObject(proc[i], 60000);
            GetExitCodeProcess(proc[i], &code);
            CloseHandle(proc[i]);
        }
        if (code == SKIP) skipped++;
        else if (code) failed++;
        snprintf(log, sizeof log, "%saudio_silence_%lu_%d.log", dir, GetCurrentProcessId(), i);
        DeleteFileA(log);
    }
    if (skipped == SILENT + ROOMS)
        printf("SKIP: no audio device\n");
    printf("audio_output_silence: %d run(s), %d skipped, %d failed\n",
           SILENT + ROOMS, skipped, failed);
    return failed != 0;
}
