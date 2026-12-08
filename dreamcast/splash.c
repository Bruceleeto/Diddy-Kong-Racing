#include "audio_aicaflow.h"

#if DKR_SPLASH
#include <aicaflow/splash.h>
#include <kos.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>

extern void pc_assets_preload(void);   // dreamcast/reimpl.c
extern void pc_gfx_after_splash(void); // dreamcast/gfx.c

static atomic_bool sAssetsLoaded;

static bool assets_loaded(void *user) {
    (void) user;
    return atomic_load(&sAssetsLoaded);
}

// Reads files only: AICAflow belongs to the splash until it returns.
static void *assets_load(void *arg) {
    (void) arg;
    pc_assets_preload();
    atomic_store(&sAssetsLoaded, true);
    return NULL;
}

// AICAflow's splash screen, once at boot: after afx_init and before DKR loads
// its sounds and DSP room, as the splash needs. Meanwhile a thread opens the
// asset files and reads the resident sections (about 1.3 MB), and the logo
// stays up until it is done.
void dkr_splash(void) {
    afx_splash_options_t options = AFX_SPLASH_DEFAULTS;
    kthread_t *loader = thd_create(0, assets_load, NULL);
    int result;

    if (loader != NULL) options.ready = assets_loaded;
    result = afx_splash_run(&options);
    if (result) printf("splash: played without sound (%d)\n", result);
    if (loader != NULL) thd_join(loader, NULL);
    pc_gfx_after_splash();
}
#endif
