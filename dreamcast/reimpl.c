#include "dkr_asset_mount.h"
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <kos.h>
#include <sh4zam/shz_sh4zam.h>
#include <enDjinn/enj_vmu.h>

#include "input.h"

typedef signed char s8;
typedef signed int s32;
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

// ---------------------------------------------------------------------------
// RSP microcode blobs (task-submission code references these; replaced by the
// HLE renderer / audio interpreter later)
// ---------------------------------------------------------------------------
u64 rspbootTextStart[1] = { 0 };
u64 rspbootTextEnd[1] = { 0 };
u64 aspMainTextStart[1] = { 0 };
u64 aspMainDataStart[1] = { 0 };
u64 rspF3DDKRXbusStart[1] = { 0 };
u64 rspF3DDKRDataXbusStart[1] = { 0 };
u64 rspF3DDKRFifoStart[1] = { 0 };
u64 rspF3DDKRDataFifoStart[1] = { 0 };

// ---------------------------------------------------------------------------
// Linker-script symbols (placed by the N64 linker script; static here)
// ---------------------------------------------------------------------------
// Becomes the real asset LUT/data location once the PC asset loader exists.
u8 __ASSETS_LUT_START[1] = { 0 };
u8 __ASSETS_LUT_END[1] = { 0 };
u8 *__ROM_END; // cheat-menu checksum bound
u8 *main_BSS_START[1] = { 0 };

// N64: the main heap is [end of BSS .. RAM_END], carved out by the linker.
// PC: a static pool. memory.c's "ramEnd - (s32)&gMainMemoryPool" sizing math
// still needs TARGET_PC surgery to use this pool's real size instead.
// Storage lives in memory.c, which has MemoryPoolSlot in scope; its size
// comes from -DPC_MAIN_POOL_BYTES in the platform makefile.

// ---------------------------------------------------------------------------
// Asset "DMA" — the DKR equivalent of the OoT port's DmaMgr_DmaRomToRam.
// On N64 the asset LUT and asset data sit in cart ROM right after the code,
// bracketed by __ASSETS_LUT_START/__ASSETS_LUT_END. On PC the same bytes live
// in the files the N64 build already produces (assets/assets.lut.bin and
// assets/assets.bin); dmacopy addresses are translated back to file offsets
// relative to the two stub symbols above.
// The LUT is an array of big-endian u32s — byteswapped once at load. Asset
// *contents* are left big-endian; each parse site gets fixed as it comes up.
// ---------------------------------------------------------------------------

#ifdef TARGET_DC
#define ASSET_DIR DKR_ASSET_MOUNT "/assets/"
#else
#define ASSET_DIR "assets/"
#endif

static u8 *sAssetLut = NULL;
static u32 sAssetLutSize = 0;
static u32 sAssetsBinSize = 0;
#if DKR_ASSET_RESIDENT
// ASSET_RESIDENT=1: the whole image in RAM, as a cart is to the N64.
static u8 *sAssetsBin = NULL;
#else
// assets.bin stays on disc and each "DMA" reads it there. What a scene needs
// while it plays should come from its bundle, so reads in that window are
// counted (pc_asset_play_report).
#include "scene_gate.h"

static file_t sAssetsFile = FILEHND_INVALID;
static mutex_t sAssetsLock = MUTEX_INITIALIZER; // audio and loader threads share the handle

// Regions bnkf.c asked to have byte-swapped (RAW16 samples), applied to every
// read that overlaps them, since there is no resident image to swap once.
#define SWAP16_MAX 512
static u32 sSwap16Lo[SWAP16_MAX], sSwap16Hi[SWAP16_MAX];
static u32 sSwap16Count;

static u32 sPlayReads, sPlayBytes, sPlayMaxUs;

// Sections kept in RAM from boot, because scenes read them while they play:
// every small one (tables, headers, text: about 0.4 MB) and the 2D textures
// (0.9 MB: HUD, menu and sprite images, loaded and freed as screens change).
// The large sections are read only while a scene loads: level and object
// models, animations and 3D textures, which the scene bundles hold; the N64
// sound banks are never read, since AICAflow has its own.
#include "asset_enums.h"
#define RESIDENT_SMALL_MAX (128u * 1024u)
#define RESIDENT_RANGES_MAX 16

// The scene's pack (build/dc/assetscenes/LEVEL.dsp, dreamcast/build_asset_scenes.py):
// the ranges of assets.bin the scene reads, found from its level and recorded
// in dreamcast/assets.scenes. The gate reads it in one pass when the scene
// starts loading; it is dropped when the next one does.
#define SCENE_PACK_MAGIC 0x4B505344u /* DSPK */
static u8 *sScenePack;
static const u32 *sScenePackTable; // offset, size, file position per range
static u32 sScenePackRanges;

static u8 *sResidentBuf;
static u32 sResidentLo[RESIDENT_RANGES_MAX], sResidentHi[RESIDENT_RANGES_MAX], sResidentAt[RESIDENT_RANGES_MAX];
static u32 sResidentRanges;
#endif

static u8 *pc_load_file(const char *path, u32 *sizeOut) {
    FILE *f = fopen(path, "rb");
    long size;
    u8 *buf;

    if (f == NULL) {
        fprintf(stderr, "ASSETS: cannot open %s (run from the repo root, and build the N64 assets first)\n", path);
        exit(1);
    }
    // Make file reading faster
    setvbuf(f, NULL, _IONBF, 0);

    if (fseek(f, 0, SEEK_END) || (size = ftell(f)) <= 0 ||
        fseek(f, 0, SEEK_SET)) {
        printf("ASSETS: cannot determine size of %s\n", path);
        fclose(f);
        exit(1);
    }
    buf = malloc(size);
    if (!buf) {
        printf("ASSETS: allocation failed for %s (%ld bytes)\n", path, size);
        fclose(f);
        exit(1);
    }
    /* Bound each /pc transaction without a second staging buffer. */
    for (size_t offset = 0; offset < (size_t)size;) {
        size_t count = (size_t)size - offset;
        if (count > 32768) count = 32768;
        if (fread(buf + offset, 1, count, f) != count) {
            fprintf(stderr, "ASSETS: short read on %s at %zu\n", path, offset);
            exit(1);
        }
        offset += count;
    }
    fclose(f);
    *sizeOut = (u32) size;
    return buf;
}

#if !DKR_ASSET_RESIDENT
static void assets_read(u32 offset, u8 *dst, u32 numBytes);

/** Reads the resident sections into RAM, adjacent ones as one range. */
static void assets_resident_init(void) {
    const u32 *lut = (const u32 *) sAssetLut;
    u32 sections = sAssetLutSize / 4u - 2u; // the count, then each section's start and the end
    u32 total = 0, s, i;

    for (s = 0; s < sections; s++) {
        u32 lo = lut[s + 1], hi = lut[s + 2];

        if (hi <= lo || (hi - lo > RESIDENT_SMALL_MAX && s != ASSET_TEXTURES_2D)) {
            continue;
        }
        if (sResidentRanges > 0 && sResidentHi[sResidentRanges - 1] == lo) {
            sResidentHi[sResidentRanges - 1] = hi;
        } else if (sResidentRanges < RESIDENT_RANGES_MAX) {
            sResidentLo[sResidentRanges] = lo;
            sResidentHi[sResidentRanges] = hi;
            sResidentRanges++;
        } else {
            continue;
        }
        total += hi - lo;
    }
    sResidentBuf = malloc(total);
    if (sResidentBuf == NULL) {
        printf("ASSETS: no room for the resident sections (%lu KB)\n", (unsigned long) (total / 1024u));
        sResidentRanges = 0;
        return;
    }
    for (i = 0, total = 0; i < sResidentRanges; i++) {
        sResidentAt[i] = total;
        total += sResidentHi[i] - sResidentLo[i];
    }
    // Published only once filled, so a read meanwhile goes to the file.
    s = sResidentRanges;
    sResidentRanges = 0;
    for (i = 0; i < s; i++) {
        assets_read(sResidentLo[i], sResidentBuf + sResidentAt[i], sResidentHi[i] - sResidentLo[i]);
    }
    sResidentRanges = s;
    printf("ASSETS: %lu KB resident in %lu ranges, the rest read from disc\n", (unsigned long) (total / 1024u),
           (unsigned long) s);
}

/** Copies a read the resident sections cover; 0 if they do not cover all of it. */
static int resident_read(u32 offset, u8 *dst, u32 numBytes) {
    u32 i;

    for (i = 0; i < sResidentRanges; i++) {
        if (offset >= sResidentLo[i] && offset + numBytes <= sResidentHi[i]) {
            shz_memcpy(dst, sResidentBuf + sResidentAt[i] + (offset - sResidentLo[i]), numBytes);
            return 1;
        }
    }
    return 0;
}

/** Copies a read the scene's pack covers; 0 if it does not cover all of it. */
static int scene_pack_read(u32 offset, u8 *dst, u32 numBytes) {
    u32 lo = 0, hi;
    int covered = 0;

    mutex_lock(&sAssetsLock); // the audio thread reads too
    hi = sScenePackRanges;
    // The last range starting at or before offset.
    while (hi - lo > 1) {
        u32 mid = (lo + hi) / 2;

        if (sScenePackTable[mid * 3] <= offset) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    if (sScenePackRanges != 0) {
        const u32 *r = &sScenePackTable[lo * 3];

        if (r[0] <= offset && offset + numBytes <= r[0] + r[1]) {
            shz_memcpy(dst, sScenePack + r[2] + (offset - r[0]), numBytes);
            covered = 1;
        }
    }
    mutex_unlock(&sAssetsLock);
    return covered;
}

void pc_asset_scene_release(void) {
    u8 *pack;

    mutex_lock(&sAssetsLock);
    pack = sScenePack;
    sScenePack = NULL;
    sScenePackTable = NULL;
    sScenePackRanges = 0;
    mutex_unlock(&sAssetsLock);
    free(pack);
}

void pc_asset_scene_load(int level) {
    char path[96];
    u64 started = timer_us_gettime64();
    file_t file;
    u32 size, done = 0;
    u8 *pack;

    pc_asset_scene_release();
    if (level < 0) {
        return;
    }
    snprintf(path, sizeof(path), DKR_ASSET_MOUNT "/build/dc/assetscenes/%d.dsp", level);
    file = fs_open(path, O_RDONLY);
    if (file == FILEHND_INVALID) {
        return;
    }
    size = (u32) fs_total(file);
    pack = memalign(32, size);
    if (pack == NULL) {
        printf("ASSETS: no room for scene %d's pack (%lu KB)\n", level, (unsigned long) (size / 1024u));
        fs_close(file);
        return;
    }
    // Bounded transactions, as /pc wants them.
    while (done < size) {
        u32 count = size - done > 32768u ? 32768u : size - done;
        ssize_t got = fs_read(file, pack + done, count);

        if (got <= 0) {
            break;
        }
        done += (u32) got;
    }
    fs_close(file);
    if (done != size || size < 16u || ((u32 *) pack)[0] != SCENE_PACK_MAGIC || ((u32 *) pack)[1] != 1u ||
        16u + 12u * ((u32 *) pack)[2] > size) {
        printf("ASSETS: %s is not a version 1 scene pack\n", path);
        free(pack);
        return;
    }
    mutex_lock(&sAssetsLock);
    sScenePack = pack;
    sScenePackTable = (const u32 *) (pack + 16);
    sScenePackRanges = ((u32 *) pack)[2];
    mutex_unlock(&sAssetsLock);
    printf("ASSETS: scene %d pack, %lu ranges, %lu KB, read in %lu ms\n", level, (unsigned long) sScenePackRanges,
           (unsigned long) (size / 1024u), (unsigned long) ((timer_us_gettime64() - started) / 1000u));
}
#else
void pc_asset_scene_release(void) {
}

void pc_asset_scene_load(int level) {
    (void) level;
}
#endif

static void pc_assets_init(void) {
    u32 i;

    if (sAssetLut != NULL) {
        return;
    }
    sAssetLut = pc_load_file(ASSET_DIR "assets.lut.bin", &sAssetLutSize);
#if DKR_ASSET_RESIDENT
    sAssetsBin = pc_load_file(ASSET_DIR "assets.bin", &sAssetsBinSize);
#else
    sAssetsFile = fs_open(ASSET_DIR "assets.bin", O_RDONLY);
    if (sAssetsFile == FILEHND_INVALID) {
        printf("ASSETS: cannot open %s\n", ASSET_DIR "assets.bin");
        exit(1);
    }
    sAssetsBinSize = (u32) fs_total(sAssetsFile);
#endif

    // LUT: entry count followed by offsets, all big-endian u32 — swap in place.
    for (i = 0; i + 3 < sAssetLutSize; i += 4) {
        u8 *p = &sAssetLut[i];
        u8 t0 = p[0], t1 = p[1];
        p[0] = p[3];
        p[1] = p[2];
        p[2] = t1;
        p[3] = t0;
    }
    printf("ASSETS: lut %u bytes, data %u bytes\n", sAssetLutSize, sAssetsBinSize);
#if !DKR_ASSET_RESIDENT
    assets_resident_init();
#endif
}

/** Opens the asset files and reads the resident sections now; the splash's
 * loader thread (dreamcast/splash.c) calls it while the logo plays. */
void pc_assets_preload(void) {
    pc_assets_init();
}

u32 pc_asset_lut_size(void) {
    pc_assets_init();
    return sAssetLutSize;
}

// Byteswap a buffer of big-endian u32s in place (asset offset tables etc.).
// Endianness of asset *contents* is handled per parse site — this is the
// helper those sites share.
void pc_swap32_buf(void *buf, u32 numBytes) {
    u8 *p = buf;
    u32 i;

    for (i = 0; i + 3 < numBytes; i += 4) {
        u8 t0 = p[i + 0], t1 = p[i + 1];
        p[i + 0] = p[i + 3];
        p[i + 1] = p[i + 2];
        p[i + 2] = t1;
        p[i + 3] = t0;
    }
}

// Same, for buffers of big-endian u16s.
void pc_swap16_buf(void *buf, u32 numBytes) {
    u8 *p = buf;
    u32 i;

    for (i = 0; i + 1 < numBytes; i += 2) {
        u8 t = p[i];
        p[i] = p[i + 1];
        p[i + 1] = t;
    }
}

// Byteswap a region of the loaded asset image in place, addressed the way the
// game addresses ROM. Audio's RAW16 sample data is big-endian s16 and is DMA'd
// straight out of this image on demand by __amDMA — which has no idea what type
// of wave it is serving — so the swap has to happen once, here, at the source.
// (ADPCM waves are a byte stream and must NOT come through this. See bnkf.c.)
void pc_asset_swap16_region(u32 romOffset, u32 numBytes) {
    u32 offset;

    pc_assets_init();

    if (romOffset < (u32) (uintptr_t) __ASSETS_LUT_END) {
        fprintf(stderr, "AUDIO: raw16 swap outside the asset image (0x%X) — skipped\n", romOffset);
        return;
    }
    offset = romOffset - (u32) (uintptr_t) __ASSETS_LUT_END;
    if (offset + numBytes > sAssetsBinSize) {
        fprintf(stderr, "AUDIO: raw16 swap past end of assets (0x%X + 0x%X) — skipped\n", offset, numBytes);
        return;
    }
#if DKR_ASSET_RESIDENT
    pc_swap16_buf(sAssetsBin + offset, numBytes);
#else
    {
        u32 i;

        for (i = 0; i < sSwap16Count; i++) {
            if (sSwap16Lo[i] == offset) {
                return; // the same wave, from a bank loaded again
            }
        }
        if (sSwap16Count == SWAP16_MAX) {
            fprintf(stderr, "AUDIO: too many raw16 regions — 0x%X left unswapped\n", offset);
            return;
        }
        sSwap16Lo[sSwap16Count] = offset;
        sSwap16Hi[sSwap16Count] = offset + numBytes;
        sSwap16Count++;
    }
#endif
}

#if !DKR_ASSET_RESIDENT
/** Read [offset, offset + numBytes) of assets.bin into dst. */
static void assets_read(u32 offset, u8 *dst, u32 numBytes) {
    u64 t0 = timer_us_gettime64();
    u32 done = 0;
    u32 i;

    mutex_lock(&sAssetsLock);
    if (fs_seek(sAssetsFile, (off_t) offset, SEEK_SET) != (off_t) offset) {
        fprintf(stderr, "ASSETS: seek to 0x%X failed\n", offset);
    }
    // Bounded transactions, as /pc wants them.
    while (done < numBytes) {
        u32 count = numBytes - done;
        ssize_t got;

        if (count > 32768u) count = 32768u;
        got = fs_read(sAssetsFile, dst + done, count);
        if (got <= 0) {
            fprintf(stderr, "ASSETS: short read at 0x%X\n", offset + done);
            memset(dst + done, 0, numBytes - done);
            break;
        }
        done += (u32) got;
    }
    mutex_unlock(&sAssetsLock);

    for (i = 0; i < sSwap16Count; i++) {
        u32 lo = sSwap16Lo[i] > offset ? sSwap16Lo[i] : offset;
        u32 hi = sSwap16Hi[i] < offset + numBytes ? sSwap16Hi[i] : offset + numBytes;

        if (((lo - sSwap16Lo[i]) & 1u) != 0) {
            lo++; // keep the pairs the wave's own
        }
        if (hi > lo) {
            pc_swap16_buf(dst + (lo - offset), (hi - lo) & ~1u);
        }
    }

    if (pc_scene_is_ready() && pc_scene_level() >= 0) { // not before the first scene
        u32 us = (u32) (timer_us_gettime64() - t0);

        sPlayReads++;
        sPlayBytes += numBytes;
        if (us > sPlayMaxUs) sPlayMaxUs = us;
    }
#if DKR_TEX_TRACE
    // What the scene's pack missed, loading or playing, for
    // dreamcast/record_scenes.py to merge into dreamcast/assets.scenes.
    if (pc_scene_level() >= 0) {
        printf("ASSETUSE level=%d id=%lx:%lx\n", pc_scene_level(), (unsigned long) offset, (unsigned long) numBytes);
    }
#endif
}
#endif

/** Reads of assets.bin made while a scene was playing, since the last report. */
void pc_asset_play_report(void) {
#if !DKR_ASSET_RESIDENT
    if (sPlayReads > 0) {
        printf("ASSET PLAY %lu reads from disc while playing, %lu KB, longest %lu us\n",
               (unsigned long) sPlayReads, (unsigned long) (sPlayBytes / 1024u), (unsigned long) sPlayMaxUs);
    }
    sPlayReads = sPlayBytes = sPlayMaxUs = 0;
#endif
}

#if DKR_ASSET_TRACE
// ASSET_TRACE=1: which parts of assets.bin a run reads, per asset section, and
// how much of it while a scene is playing rather than loading. Answers how much
// of the image has to be resident and what could be read from disc on demand.
#include "scene_gate.h"

#define TRACE_PAGE 4096u
#define TRACE_PAGES ((12u * 1024u * 1024u) / TRACE_PAGE)
#define TRACE_SECTIONS 64

static u8 sTracePage[TRACE_PAGES / 8];   // read at all
static u8 sTracePlay[TRACE_PAGES / 8];   // read while a scene was playing
static u32 sTraceCalls[TRACE_SECTIONS][2], sTraceBytes[TRACE_SECTIONS][2];

static s32 trace_section(u32 offset) {
    // The LUT is an entry count, then each section's start in assets.bin.
    const u32 *lut = (const u32 *) sAssetLut;
    u32 count = sAssetLutSize / 4u - 1u;
    u32 i;

    for (i = 1; i < count; i++) {
        if (offset < lut[i + 1]) {
            return (s32) (i - 1) < TRACE_SECTIONS ? (s32) (i - 1) : TRACE_SECTIONS - 1;
        }
    }
    return TRACE_SECTIONS - 1;
}

static void trace_read(u32 offset, u32 numBytes) {
    int playing = pc_scene_is_ready();
    s32 section = trace_section(offset);
    u32 p;

    sTraceCalls[section][playing]++;
    sTraceBytes[section][playing] += numBytes;
    for (p = offset / TRACE_PAGE; p <= (offset + numBytes - 1u) / TRACE_PAGE && p < TRACE_PAGES; p++) {
        sTracePage[p >> 3] |= (u8) (1u << (p & 7u));
        if (playing) {
            sTracePlay[p >> 3] |= (u8) (1u << (p & 7u));
        }
    }
}

void pc_asset_trace_report(void) {
    const u32 *lut = (const u32 *) sAssetLut;
    u32 count = sAssetLutSize / 4u - 1u;
    u32 i, p, all = 0, play = 0;

    if (lut == NULL) {
        return;
    }
    for (i = 1; i < count; i++) {
        u32 lo = lut[i], hi = lut[i + 1], s = i - 1;
        u32 pages = 0, playPages = 0;

        for (p = lo / TRACE_PAGE; p < (hi + TRACE_PAGE - 1u) / TRACE_PAGE && p < TRACE_PAGES; p++) {
            pages += (sTracePage[p >> 3] >> (p & 7u)) & 1u;
            playPages += (sTracePlay[p >> 3] >> (p & 7u)) & 1u;
        }
        if (hi > lo) {
            printf("ASSET TRACE section %lu size %lu KB touched %lu KB (playing %lu KB) | loading %lu calls %lu KB, "
                   "playing %lu calls %lu KB\n", (unsigned long) s, (unsigned long) ((hi - lo) / 1024u),
                   (unsigned long) (pages * 4u), (unsigned long) (playPages * 4u),
                   (unsigned long) sTraceCalls[s][0], (unsigned long) (sTraceBytes[s][0] / 1024u),
                   (unsigned long) sTraceCalls[s][1], (unsigned long) (sTraceBytes[s][1] / 1024u));
        }
    }
    for (p = 0; p < TRACE_PAGES; p++) {
        all += (sTracePage[p >> 3] >> (p & 7u)) & 1u;
        play += (sTracePlay[p >> 3] >> (p & 7u)) & 1u;
    }
    printf("ASSET TRACE total %lu KB of %lu KB touched, %lu KB while playing\n", (unsigned long) (all * 4u),
           (unsigned long) (sAssetsBinSize / 1024u), (unsigned long) (play * 4u));
}
#endif

void pc_dmacopy(u32 romOffset, u32 ramAddress, s32 numBytes) {
    pc_assets_init();

    if (romOffset == (u32) (uintptr_t) __ASSETS_LUT_START) {
        if ((u32) numBytes > sAssetLutSize) {
            numBytes = sAssetLutSize;
        }
        shz_memcpy((void *) (uintptr_t) ramAddress, sAssetLut, numBytes);
        return;
    }

    if (romOffset >= (u32) (uintptr_t) __ASSETS_LUT_END) {
        u32 offset = romOffset - (u32) (uintptr_t) __ASSETS_LUT_END;
        if (offset < sAssetsBinSize) {
            if (offset + numBytes > sAssetsBinSize) {
                fprintf(stderr, "ASSETS: read past end (offset 0x%X + 0x%X > 0x%X), clamped\n", offset, numBytes,
                        sAssetsBinSize);
                numBytes = sAssetsBinSize - offset;
            }
#if DKR_ASSET_TRACE
            if (numBytes > 0) {
                trace_read(offset, (u32) numBytes);
            }
#endif
#if DKR_ASSET_RESIDENT
            shz_memcpy((void *) (uintptr_t) ramAddress, sAssetsBin + offset, numBytes);
#else
            if (numBytes > 0 && !resident_read(offset, (u8 *) (uintptr_t) ramAddress, (u32) numBytes) &&
                !scene_pack_read(offset, (u8 *) (uintptr_t) ramAddress, (u32) numBytes)) {
                assets_read(offset, (u8 *) (uintptr_t) ramAddress, (u32) numBytes);
            }
#endif
            return;
        }
    }

    fprintf(stderr, "ASSETS: dmacopy from unknown ROM address 0x%X (%d bytes) — zero-filled\n", romOffset, numBytes);
    memset((void *) (uintptr_t) ramAddress, 0, numBytes);
}

// ---------------------------------------------------------------------------
// Boot globals (normally set up by the PIF/boot code)
// ---------------------------------------------------------------------------
void *osRomBase = (void *) 0xB0000000;
s32 osTvType = 1; // 0 = PAL, 1 = NTSC, 2 = MPAL
s32 osResetType = 0; // cold boot
s32 osAppNMIBuffer[16] = { 0 };

// Anti-piracy check: camera.c reads this raw cart-domain address and expects
// the low half to be 0x8965; anything else triggers the piracy path.
s32 D_B0000578 = 0x8965;

// ---------------------------------------------------------------------------
// Math library data (was libultra/src/gu/libm_vals.s)
// ---------------------------------------------------------------------------
float __libm_qnan_f = __builtin_nanf("");

// ---------------------------------------------------------------------------
// SI bus — controllers, EEPROM saves, controller paks, rumble.
// The N64 talks to all of these through PIF-RAM DMA over the Serial Interface
// (the libultra cont*/pfs*/eeprom*/motor files, dropped from the PC build).
// Here the controllers come from dreamcast/input.c, the EEPROM is kept on the
// VMU, a Puru Puru pack stands in for the Rumble Pak, and there are no
// controller paks.
// ---------------------------------------------------------------------------
#define PC_CONT_TYPE_NORMAL 0x0005
#define PC_CONT_NO_RESPONSE 0x8
#define PC_PFS_ERR_NOPACK 1
#define PC_MAXCONTROLLERS 4

typedef struct {
    u16 type;
    u8 status;
    u8 error;
} PCContStatus;

typedef struct {
    u16 button;
    s8 stick_x;
    s8 stick_y;
    u8 error;
} PCContPad;

extern s32 osSendMesg(void *mq, void *msg, s32 flags);

s32 osContInit(void *mq, u8 *bitpattern, PCContStatus *status) {
    s32 i;

    // Every port with a pad in it, as the PIF would report.
    input_host_poll();
    *bitpattern = 0;
    for (i = 0; i < PC_MAXCONTROLLERS; i++) {
        unsigned short button;
        signed char x, y;
        s32 present = input_host_read(i, &button, &x, &y);

        *bitpattern |= present ? (1 << i) : 0;
        status[i].type = present ? PC_CONT_TYPE_NORMAL : 0;
        status[i].status = 0;
        status[i].error = present ? 0 : PC_CONT_NO_RESPONSE;
    }
    // The game counts port 0 as its controller; keep it so with none plugged in.
    *bitpattern |= 1;
    status[0].type = PC_CONT_TYPE_NORMAL;
    status[0].error = 0;
    return 0;
}

s32 osContStartReadData(void *mq) {
    // The game calls this right after rumble_update: the frame's motor states are in.
    input_rumble_flush();
    // Poll "completes" instantly: post the done-message the game waits for.
    osSendMesg(mq, NULL, 0 /* OS_MESG_NOBLOCK */);
    return 0;
}

void osContGetReadData(PCContPad *pads) {
    s32 i;

    for (i = 0; i < PC_MAXCONTROLLERS; i++) {
        pads[i].button = 0;
        pads[i].stick_x = 0;
        pads[i].stick_y = 0;
        pads[i].error = (i == 0) ? 0 : PC_CONT_NO_RESPONSE;
    }

    input_host_poll();
    for (i = 0; i < PC_MAXCONTROLLERS; i++) {
        if (input_host_read(i, &pads[i].button, &pads[i].stick_x, &pads[i].stick_y)) {
            pads[i].error = 0;
        }
    }
    pads[0].error = 0;
}

// EEPROM_TYPE_4K is 512 bytes / 64 eight-byte blocks, kept in RAM and saved to
// the first VMU as DKR_SAVE through enDjinn's VMU saves, with the game's own
// Diddy portrait as its icon (dreamcast/build_vmu_icon.py makes it from the
// ROM). It is read once at boot. A write only marks it changed; enDjinn's
// low-priority saver writes it half a second after the last change, so the
// maple transfers never hold up the game thread. Build with -DEEPROM_PRESET_100
// to start from a 100%-completion image when no save is found.
#define PC_EEPROM_BLOCKS 64
#define PC_EEPROM_BYTES (PC_EEPROM_BLOCKS * 8)
#define VMU_SAVE_DELAY_MS 500 // after the last change, so a burst of writes saves once

#ifdef EEPROM_PRESET_100
#include "eeprom_preset.h"
#endif
#include "vmu_icon.h"

static u8 gEeprom[PC_EEPROM_BYTES] __attribute__((aligned(32)));
static s32 gEepromReady = 0;
static enj_vmu_save_t sVmuSave = {
    .name = "DKR_SAVE",
    .desc_short = "DiddyKongRacing",
    .desc_long = "Diddy Kong Racing save",
    .app_id = "DKR",
    .icon_palette = sDkrVmuIconPal,
    .icon_frames = sDkrVmuIconData,
    .icon_frame_count = 1,
    .data = gEeprom,
    .size = PC_EEPROM_BYTES,
};

static void eeprom_init(void) {
    if (gEepromReady) {
        return;
    }
    gEepromReady = 1;
    enj_vmu_load_e loaded = enj_vmu_save_load(&sVmuSave);
    switch (loaded) {
        case ENJ_VMU_LOADED:
            printf("VMU: save read\n");
            break;
        case ENJ_VMU_NO_SAVE:
            printf("VMU: no save yet; one is written when the game first saves\n");
            break;
        case ENJ_VMU_NO_DEVICE:
            printf("VMU: none plugged in; the game saves when one is\n");
            break;
        case ENJ_VMU_UNREADABLE:
            printf("VMU: DKR_SAVE is not a save this game can read; starting afresh\n");
            break;
    }
    if (loaded != ENJ_VMU_LOADED) {
#ifdef EEPROM_PRESET_100
        shz_memcpy(gEeprom, gEepromPreset, PC_EEPROM_BYTES);
#else
        shz_memset8(gEeprom, 0xFFFFFFFFFFFFFFFFull, PC_EEPROM_BYTES); // erased
#endif
    }
    enj_vmu_save_start(&sVmuSave, VMU_SAVE_DELAY_MS);
}

/**
 * The reset button: if the save has changes, enDjinn's saver writes them and
 * then exits, instead of the maple callback doing file I/O. Returns 1 if it will.
 */
s32 pc_save_exit_after_flush(void) {
    return enj_vmu_save_exit_after_flush();
}

s32 osEepromProbe(void *mq) {
    eeprom_init();
    return 1; // EEPROM_TYPE_4K — present
}

s32 osEepromRead(void *mq, u8 address, u8 *buffer) {
    eeprom_init();
    if (address >= PC_EEPROM_BLOCKS) {
        shz_memset8(buffer, 0xFFFFFFFFFFFFFFFFull, 8);
        return 0;
    }
    enj_vmu_save_lock();
    shz_memcpy(buffer, &gEeprom[address * 8], 8);
    enj_vmu_save_unlock();
    return 0;
}

s32 osEepromWrite(void *mq, u8 address, u8 *buffer) {
    eeprom_init();
    if (address < PC_EEPROM_BLOCKS && memcmp(&gEeprom[address * 8], buffer, 8) != 0) {
        enj_vmu_save_lock();
        shz_memcpy(&gEeprom[address * 8], buffer, 8);
        enj_vmu_save_unlock();
        enj_vmu_save_changed();
    }
    return 0;
}

// A Rumble Pak answers the file system's init with PFS_ERR_ID_FATAL, which is
// how the game tells one at boot (src/save_data.c).
#define PC_PFS_ERR_ID_FATAL 10

s32 osPfsInit(void *mq, void *pfs, s32 channel) {
    return input_rumble_present(channel) ? PC_PFS_ERR_ID_FATAL : PC_PFS_ERR_NOPACK;
}

// Only rumble packs are reported plugged in; there are no controller paks.
s32 osPfsIsPlug(void *mq, u8 *pattern) {
    s32 i;

    *pattern = 0;
    for (i = 0; i < PC_MAXCONTROLLERS; i++) {
        *pattern |= input_rumble_present(i) ? (1 << i) : 0;
    }
    return 0;
}

s32 osPfsFileState(void *pfs, s32 fileNo, void *state) {
    return PC_PFS_ERR_NOPACK;
}

s32 osPfsReadWriteFile(void *pfs, s32 fileNo, u8 flag, s32 offset, s32 size, u8 *data) {
    return PC_PFS_ERR_NOPACK;
}

s32 osPfsNumFiles(void *pfs, s32 *maxFiles, s32 *filesUsed) {
    return PC_PFS_ERR_NOPACK;
}

s32 osPfsFreeBlocks(void *pfs, s32 *bytesNotUsed) {
    return PC_PFS_ERR_NOPACK;
}

s32 osPfsReFormat(void *pfs, void *mq, s32 channel) {
    return PC_PFS_ERR_NOPACK;
}

s32 osPfsFindFile(void *pfs, u16 companyCode, u32 gameCode, u8 *gameName, u8 *extName, s32 *fileNo) {
    return PC_PFS_ERR_NOPACK;
}

s32 osPfsDeleteFile(void *pfs, u16 companyCode, u32 gameCode, u8 *gameName, u8 *extName) {
    return PC_PFS_ERR_NOPACK;
}

s32 osPfsChecker(void *pfs) {
    return PC_PFS_ERR_NOPACK;
}

s32 osPfsAllocateFile(void *pfs, u16 companyCode, u32 gameCode, u8 *gameName, u8 *extName, s32 size, s32 *fileNo) {
    return PC_PFS_ERR_NOPACK;
}

// The head of libultra's OSPfs, up to the channel the motor calls need.
typedef struct {
    int status;
    void *queue;
    int channel;
} PCPfsHead;

// The Rumble Pak is a Puru Puru pack in the same controller (dreamcast/input.c).
s32 osMotorInit(void *mq, void *pfs, s32 channel) {
    ((PCPfsHead *) pfs)->channel = channel;
    return input_rumble_present(channel) ? 0 : PC_PFS_ERR_NOPACK;
}

s32 osMotorStart(void *pfs) {
    input_rumble_motor(((PCPfsHead *) pfs)->channel, 1);
    return 0;
}

s32 osMotorStop(void *pfs) {
    input_rumble_motor(((PCPfsHead *) pfs)->channel, 0);
    return 0;
}

// ---------------------------------------------------------------------------
// Debug printing (was src/isv_print.c writing to the IS-Viewer MMIO device at
// 0xB3FF0000 — the game's stubbed_printf channel; goes to stdout here)
// ---------------------------------------------------------------------------
void isv_printf(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
#if DKR_GFX_PROFILE
    {
        // A profile run counts late frames, and a printf over dcload is a
        // round trip to the host: while a scene plays, into the profile's log.
        extern int pc_scene_is_ready(void);
        extern void pc_prof_vlog(const char *format, va_list args);

        if (pc_scene_is_ready()) {
            pc_prof_vlog(fmt, args);
            va_end(args);
            return;
        }
    }
#endif
    vprintf(fmt, args);
    va_end(args);
    // Flush every line: this is the port's only debug channel, and on a crash or
    // an ASan abort a buffered stdout swallows exactly the lines that say why.
    fflush(stdout);
}

// ---------------------------------------------------------------------------
// Cache management (no caches to manage on the host)
// ---------------------------------------------------------------------------
void osWritebackDCache(void *vaddr, s32 size) {}
void osWritebackDCacheAll(void) {}
void osInvalDCache(void *vaddr, s32 size) {}
void osInvalICache(void *vaddr, s32 size) {}

// ---------------------------------------------------------------------------
// Interrupt management
//
// __osDisableInt/__osRestoreInt guard the libultra message-queue layer
// (osSendMesg/osRecvMesg). Those stay no-ops: the queue traffic is not shared
// across the host's threads in a way that races.
//
// osSetIntMask is different. On N64 it is used by ONE subsystem — audiosfx.c —
// and only there, to fence the game thread's sound-effect state against the
// audio thread that consumes it (7 balanced OS_IM_NONE..restore pairs). Now
// that DKR's audio manager runs on its own KOS thread again (dreamcast/audio.c),
// that fence has to be real mutual exclusion, not a no-op. Back it with a
// recursive mutex the audio thread also holds while it runs the synth, so a
// game-thread SFX post can't tear state out from under __amHandleFrameMsg.
// ---------------------------------------------------------------------------
#define PC_OS_IM_NONE 0x00000001u

static mutex_t sAudioMutex = RECURSIVE_MUTEX_INITIALIZER;

// Held by the audio thread across am_audio_frame_pc(); see dreamcast/audio.c.
void pc_audio_lock(void) {
    mutex_lock(&sAudioMutex);
}
void pc_audio_unlock(void) {
    mutex_unlock(&sAudioMutex);
}

s32 __osDisableInt(void) {
    return 0;
}
void __osRestoreInt(s32 mask) {}

u32 osSetIntMask(u32 mask) {
    // osSetIntMask(OS_IM_NONE) enters a critical section; the paired call passes
    // back the saved mask (our 0) to leave it. Only unlock when this thread is
    // actually the holder, so a stray "enable" that was never paired with an
    // OS_IM_NONE can't underflow the mutex.
    if (mask == PC_OS_IM_NONE) {
        mutex_lock(&sAudioMutex);
    } else if (sAudioMutex.holder == thd_get_current()) {
        mutex_unlock(&sAudioMutex);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Timer / CP0 / FPU registers
// ---------------------------------------------------------------------------
// The N64 Count register ticks at 46.875 MHz (CPU clock / 2).
// 46875000 ticks/sec over 1e9 ns/sec = exactly 3/64 ticks per nanosecond.
u32 osGetCount(void) {
    u64 ns = timer_ns_gettime64();
    return (u32) (ns * 3 / 64);
}

u64 pc_uptime_ns(void) {
    return timer_ns_gettime64();
}
void __osSetCompare(u32 value) {}
u32 __osGetSR(void) {
    return 0;
}
void __osSetSR(u32 value) {}
u32 __osSetFpcCsr(u32 value) {
    return 0;
}

// ---------------------------------------------------------------------------
// TLB (host has a real MMU; virtual==physical as far as the game cares)
// ---------------------------------------------------------------------------
u32 __osProbeTLB(void *vaddr) {
    return 0;
}
void osMapTLBRdb(void) {}

// ---------------------------------------------------------------------------
// Exception / hardware-interrupt plumbing (was exceptasm.s data)
// ---------------------------------------------------------------------------
typedef struct {
    unsigned int inst1;
    unsigned int inst2;
    unsigned int inst3;
    unsigned int inst4;
} __osExceptionVector;
__osExceptionVector __osExceptionPreamble[1] = { { 0, 0, 0, 0 } };

// Pre-2.0J layout (both PC targets build VERSION_G): a plain array of
// handlers, with no stack frame.
s32 (*__osHwIntTable[8])(void) = { 0 };

// ---------------------------------------------------------------------------
// Thread context switching (was exceptasm.s code).
// Empty stubs for now.
// ---------------------------------------------------------------------------
void __osEnqueueThread(void **queue, void *thread) {}
void __osEnqueueAndYield(void **queue) {}
void *__osPopThread(void **queue) {
    return 0;
}
void __osDispatchThread(void) {}
void __osCleanupThread(void) {}
