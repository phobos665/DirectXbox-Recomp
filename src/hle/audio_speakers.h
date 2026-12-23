/*
 * Xbox speakers onto the host's: one fold-down for every path that has
 * 5.1 levels and a device with some other number of channels.
 *
 * The rules are the XAudio2 backend's (foldSpeaker in
 * audio_output_xaudio2.cpp), which is the reference: each Xbox speaker goes
 * to the same speaker when the device has it; else the centre to both fronts
 * and each back to its side or its front at -3 dB; the LFE is dropped; a mono
 * device takes everything but the LFE at -3 dB.
 *
 * Why it exists: SDL's own 5.1-to-stereo conversion scales the fronts by
 * 0.29 (-10.6 dB) to keep a full 5.1 signal from clipping, so a voice handed
 * to SDL as 5.1 played 10 dB quieter than one handed over as mono or stereo,
 * and quieter than the same voice on XAudio2. Folding before the device
 * keeps every path at one level; the limiter after the mix keeps it from
 * clipping.
 */
#pragma once

#include <stdint.h>

#include "audio_output.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Device layouts, in SDL's channel order (which is WAVEFORMATEXTENSIBLE's):
 *   1  mono
 *   2  FL FR
 *   3  FL FR LFE
 *   4  FL FR BL BR
 *   5  FL FR LFE BL BR
 *   6  FL FR FC LFE BL BR
 *   7  FL FR FC LFE BC SL SR       (BL/BR fold to the sides)
 *   8  FL FR FC LFE BL BR SL SR
 * Anything else is taken as stereo in its first two channels. */
#define RECOMP_FOLD_MAX_CHANNELS 8u

/* fold[s][o]: how much of Xbox speaker s (RecompSpeaker order) reaches
 * device channel o, for a device with `out_channels`. */
void recomp_audio_fold_matrix(uint32_t out_channels,
                              float fold[RECOMP_SPEAKERS][RECOMP_FOLD_MAX_CHANNELS]);

/* Whether a device with `out_channels` (laid out as above) has a centre
 * speaker of its own. */
int recomp_audio_has_centre(uint32_t out_channels);

/* Fold, in `levels` (a source voice's, heard directly, `src_channels`
 * wide), each stereo channel's centre into the two fronts itself, for a
 * device with no centre speaker of its own (`has_centre` 0), leaving out the
 * crossfeed a one-sided centre would make. The centre send is then 0, so the
 * fold matrix adds nothing more.
 *
 * A stereo voice's mix bins take its channels in turn (even bins the left,
 * odd the right, as the console's voice processor feeds them), so a voice
 * sent to all six speakers puts its LEFT channel alone on the centre and its
 * right alone on the LFE. Folded into both fronts, that centre crosses the
 * left channel into the right speaker and pulls the sound left. xemu does
 * neither: Pirates!' tavern music (a stereo voice on bins 0-5) measured
 * left-to-left and right-to-right with no crossfeed, against 0.4 of the left
 * in the right speaker here, and its left/right correlation was 0.40-0.71
 * there against 0.81-0.92 here.
 *
 * Each channel's centre reaches the speaker on its own side at -3 dB, less
 * as far as the channel reaches its own side (whole at a quarter of the
 * centre's level, none at the centre's, never so fast that turning that
 * front up makes the speaker quieter) and the other channel sends the centre
 * nothing (at half this channel's it is a shared centre, the voice's own
 * centre image, and folds whole on both sides). The other channel's fronts
 * never move it. It reaches the other side's speaker likewise, and that
 * crossfeed is kept besides as far as the other channel does not reach its
 * own front, so both speakers keep a feed. A channel "reaches" a front
 * speaker through its front send and, where that side's bit of `back_folds` is
 * set (1 left, 2 right: no back or side speaker there), its back send at
 * -3 dB. Every
 * factor is faded in, so no fade of any send steps the level. A mono voice,
 * a 5.1 device and `fold_all` leave `levels` as they are. Backends read
 * `fold_all` (RECOMP_AUDIO_CENTRE_FOLD=1) once, at start-up
 * (recomp_audio_centre_fold_all), and say a device "has a centre" unless it
 * has both fronts and no centre, since a device missing a front cannot
 * carry the channel on its own side. */
void recomp_audio_scale_stereo_centre(uint32_t src_channels, int has_centre, int back_folds,
                                      int fold_all, float levels[2][RECOMP_SPEAKERS]);

/* Which backs of a device with `out_channels` fold into the fronts at -3 dB
 * for want of a back or side speaker on their side: 1 the left, 2 the right. */
int recomp_audio_back_folds(uint32_t out_channels);

/* RECOMP_AUDIO_CENTRE_FOLD=1: fold every centre as before. Reads the
 * environment; call it once while the backend starts, before any mixing. */
int recomp_audio_centre_fold_all(void);

#ifdef __cplusplus
}
#endif
