#include <kos.h>
#include <stdint.h>

#include "audio_aicaflow.h"

typedef int32_t s32;
typedef uint32_t u32;
typedef uint64_t u64;

// AICAflow plays the game's sound on the AICA (dreamcast/audio_aicaflow.c). The
// libultra synthesizer is still created by audio_init, but nothing pumps it:
// osAiSetFrequency is the only AI call it makes.

#define DC_AUDIO_RATE 22050

// Must be called early from main(), before the game makes any sound.
void dc_audio_init(void) {
    dkr_afx_init();
}

// Called once from amCreateAudioMgr with OUTPUT_RATE; the manager derives its
// frame sizes from the returned rate.
s32 osAiSetFrequency(u32 frequency) {
    (void) frequency;
    return (s32) DC_AUDIO_RATE;
}

// The game's sound state is also changed by audiosfx.c under osSetIntMask();
// dkr_afx_update holds the same lock (pc_audio_lock, reimpl.c).
extern void pc_audio_lock(void);
extern void pc_audio_unlock(void);

static void pc_audio_tick(void) {
    pc_audio_lock();
    dkr_afx_update();
    pc_audio_unlock();
}

static volatile u64 sVblTicker = 0;

static void audio_vblank_handler(u32 code, void *data) {
    (void) code;
    (void) data;
    sVblTicker++;
    genwait_wake_one((void *) &sVblTicker);
}

static void *dc_audio_thread(void *arg) {
    u64 lastTick = sVblTicker;
    u32 field = 0;

    (void) arg;
    for (;;) {
        while (sVblTicker <= lastTick) {
#if KOS_VERSION_BELOW(2, 2, 3)
            genwait_wait((void *) &sVblTicker, NULL, 5, NULL);
#else
            genwait_wait((void *) &sVblTicker, NULL, 5);
#endif
        }
        lastTick = sVblTicker;

        // 60 Hz vblank -> 30 Hz audio tick, the game's frame rate.
        if (++field & 1) {
            pc_audio_tick();
        }
    }
    return NULL;
}

// Start the vblank-driven audio thread. Called once from main() after
// dc_audio_init().
void dc_audio_start_thread(void) {
    kthread_attr_t attr = { 0 };

    thd_set_hz(300); // finer preemption so the audio thread reacts promptly

    vblank_handler_add(&audio_vblank_handler, NULL);

    attr.create_detached = 1;
    attr.stack_size = 8192;
    attr.prio = 2; // high (low number = high priority in KOS)
    attr.label = "audio";
    thd_create_ex(&attr, &dc_audio_thread, NULL);
}
