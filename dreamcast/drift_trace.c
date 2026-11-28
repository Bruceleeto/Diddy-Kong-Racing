// The drift test (DRIFT_TRACE=1): one line per second of race with every
// racer's position, heading, speed, lap and place, and a hash of all of it
// over every frame, so two runs can be compared line by line
// (dreamcast/drift_compare.py). With DRIFT_TRACE the pacer also steps the game
// a fixed time per frame, late or not, and every scene load sets the random
// seed (dreamcast/scene_gate.c), which makes most races repeat exactly; build
// once with EXACT_MATH=1 and once without to see what SH4ZAM's math changes.
#include <stdint.h>
#include <stdio.h>

#include <ultra64.h>
#include <structs.h>

#include "scene_gate.h"

#ifndef DKR_DRIFT_TRACE
#define DKR_DRIFT_TRACE 0
#endif

#if DKR_DRIFT_TRACE
extern Object **get_racer_objects(s32 *numRacers);

#define DRIFT_LINE_FRAMES 60

static unsigned int sVisit = ~0u;
static uint32_t sFrame;
static uint32_t sHash;

static void hash_bytes(const void *data, unsigned int size) {
    const uint8_t *p = (const uint8_t *) data;
    for (unsigned int i = 0; i < size; i++) {
        sHash = (sHash ^ p[i]) * 16777619u; // FNV-1a
    }
}

void pc_drift_trace_frame(void) {
    s32 count = 0;
    Object **racers = get_racer_objects(&count);

    if (pc_scene_visit() != sVisit) {
        sVisit = pc_scene_visit();
        sFrame = 0;
        sHash = 2166136261u;
    }
    if (racers == NULL || count <= 0) {
        return;
    }
    for (s32 i = 0; i < count; i++) {
        Object *obj = racers[i];
        Object_Racer *racer = obj->racer;
        hash_bytes(&obj->trans.position, sizeof(obj->trans.position));
        hash_bytes(&obj->trans.rotation, sizeof(obj->trans.rotation));
        hash_bytes(&racer->velocity, sizeof(racer->velocity));
        hash_bytes(&racer->lap, sizeof(racer->lap));
        hash_bytes(&racer->racePosition, sizeof(racer->racePosition));
    }
    if (sFrame % DRIFT_LINE_FRAMES == 0) {
        printf("DRIFT %d %u %08lx", pc_scene_level(), (unsigned) sFrame, (unsigned long) sHash);
        for (s32 i = 0; i < count; i++) {
            Object *obj = racers[i];
            Object_Racer *racer = obj->racer;
            printf(" | %.2f %.2f %.2f %d %.3f %d %d", obj->trans.x_position, obj->trans.y_position,
                   obj->trans.z_position, (int) (u16) obj->trans.rotation.y_rotation, racer->velocity,
                   (int) racer->lap, (int) racer->racePosition);
        }
        printf("\n");
    }
    sFrame++;
}
#endif
