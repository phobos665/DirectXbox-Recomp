/* Xbox speakers onto the host's: see audio_speakers.h. */
#include "audio_speakers.h"

#include <stdlib.h>
#include <string.h>

#define MINUS_3DB 0.70710678f

enum { FL, FR, FC, LFE, BL, BR, SL, SR, BC, NONE = -1 };

/* Which device channel holds each named speaker, or NONE. */
static void layout(uint32_t n, int at[9])
{
    int i;
    for (i = 0; i < 9; i++)
        at[i] = NONE;
    switch (n) {
    case 1:  break;                                   /* handled by the caller */
    case 3:  at[FL] = 0; at[FR] = 1; at[LFE] = 2; break;
    case 4:  at[FL] = 0; at[FR] = 1; at[BL] = 2; at[BR] = 3; break;
    case 5:  at[FL] = 0; at[FR] = 1; at[LFE] = 2; at[BL] = 3; at[BR] = 4; break;
    case 6:  at[FL] = 0; at[FR] = 1; at[FC] = 2; at[LFE] = 3; at[BL] = 4; at[BR] = 5; break;
    case 7:  at[FL] = 0; at[FR] = 1; at[FC] = 2; at[LFE] = 3; at[BC] = 4; at[SL] = 5; at[SR] = 6; break;
    case 8:  at[FL] = 0; at[FR] = 1; at[FC] = 2; at[LFE] = 3; at[BL] = 4; at[BR] = 5;
             at[SL] = 6; at[SR] = 7; break;
    default: at[FL] = 0; at[FR] = 1; break;           /* stereo, or unknown */
    }
}

void recomp_audio_fold_matrix(uint32_t out_channels,
                              float fold[RECOMP_SPEAKERS][RECOMP_FOLD_MAX_CHANNELS])
{
    int at[9], ch;
    memset(fold, 0, sizeof(float) * RECOMP_SPEAKERS * RECOMP_FOLD_MAX_CHANNELS);

    if (out_channels == 1u) {
        int s;
        for (s = 0; s < RECOMP_SPEAKERS; s++)
            if (s != RECOMP_SPEAKER_LFE)
                fold[s][0] = MINUS_3DB;
        return;
    }
    layout(out_channels, at);

    fold[RECOMP_SPEAKER_FRONT_LEFT][at[FL]] = 1.0f;
    fold[RECOMP_SPEAKER_FRONT_RIGHT][at[FR]] = 1.0f;

    if (at[FC] != NONE) {
        fold[RECOMP_SPEAKER_CENTER][at[FC]] = 1.0f;
    } else {
        fold[RECOMP_SPEAKER_CENTER][at[FL]] = MINUS_3DB;
        fold[RECOMP_SPEAKER_CENTER][at[FR]] = MINUS_3DB;
    }

    if (at[LFE] != NONE)
        fold[RECOMP_SPEAKER_LFE][at[LFE]] = 1.0f;     /* else dropped */

    ch = at[BL] != NONE ? at[BL] : at[SL];
    if (ch != NONE) fold[RECOMP_SPEAKER_BACK_LEFT][ch] = 1.0f;
    else            fold[RECOMP_SPEAKER_BACK_LEFT][at[FL]] = MINUS_3DB;

    ch = at[BR] != NONE ? at[BR] : at[SR];
    if (ch != NONE) fold[RECOMP_SPEAKER_BACK_RIGHT][ch] = 1.0f;
    else            fold[RECOMP_SPEAKER_BACK_RIGHT][at[FR]] = MINUS_3DB;
}

int recomp_audio_centre_fold_all(void)
{
    const char *e = getenv("RECOMP_AUDIO_CENTRE_FOLD");
    return e && e[0] == '1' && e[1] == '\0';
}

/* 0 at or below a quarter, 1 at or above 1, linear between. */
static float taper(float x)
{
    return x <= 0.25f ? 0.0f : x >= 1.0f ? 1.0f : (x - 0.25f) / 0.75f;
}

void recomp_audio_scale_stereo_centre(uint32_t src_channels, int has_centre, int back_folds,
                                      int fold_all, float levels[2][RECOMP_SPEAKERS])
{
    static const int front[2] = {RECOMP_SPEAKER_FRONT_LEFT, RECOMP_SPEAKER_FRONT_RIGHT};
    static const int back[2] = {RECOMP_SPEAKER_BACK_LEFT, RECOMP_SPEAKER_BACK_RIGHT};
    float near_keep[2], far_keep[2], feed[2][2];
    uint32_t c, side;
    if (fold_all || has_centre || src_channels != 2u)
        return;
    /* What each channel gives each front speaker besides the centre: its
     * front send, and its back send where the backs fold into the fronts. */
    for (c = 0; c < 2u; c++)
        for (side = 0; side < 2u; side++)
            feed[c][side] = levels[c][front[side]] +
                            ((back_folds >> side) & 1 ? MINUS_3DB * levels[c][back[side]] : 0.0f);
    /* All factors from the levels as given, before any is changed. */
    for (c = 0; c < 2u; c++) {
        float centre = levels[c][RECOMP_SPEAKER_CENTER], own, other, shared, one_sided;
        near_keep[c] = far_keep[c] = 1.0f;
        if (!(centre > 0.0f))
            continue;
        /* This channel on its own side's speaker, against the centre. No
         * faster than 1/0.75 per unit of feed, so the feed plus the folded
         * centre (-3 dB) never falls as the feed rises. */
        own = taper(feed[c][c] / centre);
        /* A centre the other channel feeds too (fully at half this
         * channel's) is the voice's own centre image and folds whole. */
        shared = levels[c ^ 1u][RECOMP_SPEAKER_CENTER] / centre;
        one_sided = shared <= 0.0f ? 1.0f : shared >= 0.5f ? 0.0f : 1.0f - 2.0f * shared;
        /* The other channel on its own side's speaker: that speaker keeps a
         * feed. */
        other = taper(feed[c ^ 1u][c ^ 1u] / centre);
        /* The speaker on this channel's own side never depends on the other
         * channel's fronts, so fading the other channel's front never moves
         * it; only the crossfeed does. */
        near_keep[c] = 1.0f - own * one_sided;
        far_keep[c] = 1.0f - own * other * one_sided;
    }
    /* The device has both fronts and no centre (has_centre 0), so the centre
     * is folded here, each side at its own level, and the fold matrix then
     * sees none. */
    for (c = 0; c < 2u; c++) {
        float centre = levels[c][RECOMP_SPEAKER_CENTER];
        if (!(centre > 0.0f))
            continue;
        levels[c][front[c]] += MINUS_3DB * centre * near_keep[c];
        levels[c][front[c ^ 1u]] += MINUS_3DB * centre * far_keep[c];
        levels[c][RECOMP_SPEAKER_CENTER] = 0.0f;
    }
}

int recomp_audio_back_folds(uint32_t out_channels)
{
    int at[9];
    if (out_channels <= 1u)
        return 0;
    layout(out_channels, at);
    return (at[BL] == NONE && at[SL] == NONE ? 1 : 0) |
           (at[BR] == NONE && at[SR] == NONE ? 2 : 0);
}

int recomp_audio_has_centre(uint32_t out_channels)
{
    int at[9];
    if (out_channels <= 1u)
        return 1;                                      /* mono: no width to keep */
    layout(out_channels, at);
    return at[FC] != NONE;
}
