#ifndef DKR_AUDIO_AICAFLOW_H
#define DKR_AUDIO_AICAFLOW_H

#include <stdint.h>

int dkr_afx_init(void);
/* AICAflow's splash screen (dreamcast/splash.c). dkr_afx_init plays it once,
 * right after afx_init, when DKR_SPLASH is 1. */
void dkr_splash(void);
void dkr_afx_update(void);
/* The game thread, once a frame, holding no lock: loads requested unplanned sounds. */
void dkr_afx_frame(void);
/* Call while the DKR audio mutex is held, before a level fills the heap. */
int dkr_afx_music_prepare(uint8_t sequence);
void dkr_afx_music_prefetch(uint8_t sequence);
void dkr_afx_music_play(uint8_t sequence);
void dkr_afx_music_stop(void);
int dkr_afx_music_playing(void);
uint8_t dkr_afx_music_current(void);
void dkr_afx_music_gain(uint8_t gain);
void dkr_afx_music_tempo(uint16_t bpm);
void dkr_afx_music_lane_mute(uint8_t lane, int muted);
void dkr_afx_music_lane_volume(uint8_t lane, uint8_t volume);
void dkr_afx_music_lane_fade(uint8_t lane, uint8_t fade);
/* The jingle player. A jingle starts once the one playing has ended; one that
 * loops starts again from the top when it ends. Any thread. */
void dkr_afx_jingle_play(uint8_t sequence, int loops);
void dkr_afx_jingle_stop(void);
int dkr_afx_jingle_playing(void);
void dkr_afx_jingle_gain(uint8_t gain);
void dkr_afx_scene_reverb(uint8_t enabled);
/* The room reverb's level (the debug menu's Reverb row). Off only mutes the
 * returns; the others take effect at the next audio update by installing the
 * room program again, which cuts the tail that is sounding. Any thread. */
enum { DKR_REVERB_OFF, DKR_REVERB_FAINT, DKR_REVERB_NORMAL, DKR_REVERB_STRONG, DKR_REVERB_LEVELS };
extern int gDkrReverbLevel;
void dkr_afx_reverb_level(int level);
int dkr_afx_sfx_scene_prepare(uint16_t level);
/* Called by the scene gate (dreamcast/scene_gate.c): hold back new sounds and music. */
void dkr_afx_scene_hold(int held);
/* Call after dkr_afx_music_prepare(), while the DKR audio mutex is held. */
void dkr_afx_voices_prepare(const uint8_t *characters, unsigned count);
int dkr_afx_sfx_stop_all(void);
int dkr_afx_sfx_play(uint16_t id, void *owner, uint8_t priority);
/* Call once after successful play, while holding the game audio mutex. */
void dkr_afx_sfx_start_controls(void *owner, uint8_t gain, float pitch, uint8_t pan, uint8_t fx);
void dkr_afx_sfx_stop(void *owner);
void dkr_afx_sfx_priority(void *owner, uint8_t priority);
void dkr_afx_sfx_volume(void *owner, uint8_t gain);
void dkr_afx_sfx_pitch(void *owner, float pitch);
void dkr_afx_sfx_pan(void *owner, uint8_t pan);
void dkr_afx_sfx_fx(void *owner, uint8_t fx);
/* Plays the chime for the Dreamcast swirl once, when the scene gate opens.
 * Any thread, no lock: it only asks. Only the boot screen has it loaded, and
 * only a build given one (SWIRL_CHIME_LEFT in Makefile.dc) has one. */
void dkr_afx_chime_play(void);

#endif
