/*
 * main.c - EUNWOO-OS DS (Nintendo DS / DSi homebrew) hardware platform layer
 *
 * Real-hardware safety architecture (identical to the DSi-verified
 * DERBY DS v1.0.1 / TREVOR PET DS v1.1.0 / TREVOR BEAT DS v1.1.2):
 *  - Both screens are MODE_5_2D + BgType_Bmp16 (256x256 16bpp, top 192
 *    rows visible).  Nothing writes to VRAM directly: os.c renders into two
 *    32-byte aligned RAM framebuffers, which are cache-flushed and pushed
 *    to VRAM with 32-bit DMA during VBlank.
 *  - Audio is the NDS PSG hardware via soundPlayPSG()/soundKill() only.
 *    Every beep request queued by the kernel (beep builtin, /dev/speaker,
 *    420 gold jingle) is popped here and played on PSG channels 8..13.
 *  - libnds v2 / calico owns hardware timers 2 and 3, so this file never
 *    touches TIMER_DATA/TIMER_CR.  The 60 Hz clock uses calico's own
 *    64-bit tickGetCount() (TICK_FREQ = SYSTEM_CLOCK/64 = 523,655 Hz),
 *    exactly like the proven reference build.
 *  - powerOn(POWER_ALL_2D) runs before any video register setup and the
 *    main loop is while (pmMainLoop()) so calico handles lid sleep, the
 *    power button and soft reset.
 *  - The SD card (libfat) is best-effort: if fatInitDefault() fails the OS
 *    still boots in RAM mode (ramfs only) and /sd reports "not mounted".
 */
#include <nds.h>
#include <fat.h>
#include <dirent.h>
#include <sys/stat.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "os.h"

#define FB_BYTES (SCREEN_W * SCREEN_H * 2)

#define VBLANK_HZ_X10000 598261ULL
#define VB_TICKS_Q8 ((u32)(((u64)TICK_FREQ * 256ULL * 10000ULL + VBLANK_HZ_X10000 / 2ULL) / VBLANK_HZ_X10000))
#define CLOCK_MAX_FRAMES 6
#define CLOCK_MAX_TICKS ((u64)(((u64)TICK_FREQ * (u64)CLOCK_MAX_FRAMES * 10000ULL + VBLANK_HZ_X10000 / 2ULL) / VBLANK_HZ_X10000))

static u16 top_fb[SCREEN_W * SCREEN_H] __attribute__((aligned(32)));
static u16 bot_fb[SCREEN_W * SCREEN_H] __attribute__((aligned(32)));

static Os os_data;

/* ------------------------------------------------------------- SD / libfat */

/* bounded string copy that always NUL-terminates (avoids snprintf truncation warnings) */
static void copy_cstr(char *dst, size_t cap, const char *src)
{
    size_t n;
    if (cap == 0) return;
    n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

static const char *sd_rel(const char *path)
{
    if (path[0] == '/') return path + 1;
    return path;
}

static int sd_read_file(void *ud, const char *path, char *buf, int max)
{
    const char *p = sd_rel(path);
    FILE *f;
    size_t n;
    (void)ud;
    if (!p[0]) return -1;
    f = fopen(p, "rb");
    if (!f) return -1;
    n = fread(buf, 1, (size_t)max, f);
    fclose(f);
    return (int)n;
}

static int sd_write_file(void *ud, const char *path, const char *data, int len, int append)
{
    const char *p = sd_rel(path);
    FILE *f;
    size_t w;
    (void)ud;
    if (!p[0]) return -1;
    f = fopen(p, append ? "ab" : "wb");
    if (!f) return -1;
    w = len > 0 ? fwrite(data, 1, (size_t)len, f) : 0;
    if (fclose(f) != 0) return -1;
    return (int)w == len ? len : -1;
}

static int sd_remove_file(void *ud, const char *path)
{
    const char *p = sd_rel(path);
    (void)ud;
    if (!p[0]) return -1;
    return remove(p) == 0 ? 0 : -1;
}

static int sd_mkdir_dir(void *ud, const char *path)
{
    const char *p = sd_rel(path);
    (void)ud;
    if (!p[0]) return -1;
    return mkdir(p, 0777) == 0 ? 0 : -1;
}

static int sd_list_dir(void *ud, const char *path, SdListCb cb, void *cbud)
{
    const char *p = sd_rel(path);
    DIR *d;
    struct dirent *e;
    int count = 0;
    (void)ud;
    d = opendir(p[0] ? p : "/");
    if (!d) return -1;
    while ((e = readdir(d)) != NULL && count < 96) {
        char full[200];
        struct stat st;
        int is_dir = 0, size = 0;
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        if (p[0]) {
            size_t pl = strlen(p);
            if (pl > sizeof(full) - 2) pl = sizeof(full) - 2;
            memcpy(full, p, pl);
            full[pl] = '/';
            copy_cstr(full + pl + 1, sizeof(full) - pl - 1, e->d_name);
        } else {
            copy_cstr(full, sizeof(full), e->d_name);
        }
        if (stat(full, &st) == 0) {
            is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
            size = (int)st.st_size;
        }
        cb(cbud, e->d_name, is_dir, size);
        count++;
    }
    closedir(d);
    return count;
}

static void sd_attach(Os *os)
{
    if (!fatInitDefault()) {
        os->k.sd.mounted = 0;
        return;
    }
    os->k.sd.mounted = 1;
    os->k.sd.ud = NULL;
    os->k.sd.read_file = sd_read_file;
    os->k.sd.write_file = sd_write_file;
    os->k.sd.remove_file = sd_remove_file;
    os->k.sd.mkdir_dir = sd_mkdir_dir;
    os->k.sd.list_dir = sd_list_dir;
}

/* ------------------------------------------------------------ PSG voices */

typedef struct {
    int active;
    int frames;
} Voice;

static Voice voices[16];

static void voice_kill(int ch)
{
    if (ch >= 8 && ch < 16 && voices[ch].active) {
        soundKill(ch);
        voices[ch].active = 0;
    }
}

static void voices_stop_all(void)
{
    int i;
    for (i = 8; i < 16; i++) voice_kill(i);
}

static void play_beep(const BeepReq *b)
{
    DutyCycle duty;
    int ch, i, worst = -1, wf = 100000;
    switch (b->duty & 3) {
        case 0: duty = DutyCycle_12; break;
        case 1: duty = DutyCycle_25; break;
        case 2: duty = DutyCycle_50; break;
        default: duty = DutyCycle_75; break;
    }
    ch = soundPlayPSG(duty, b->freq, b->vol, 64);
    if (ch < 8 || ch >= 14) {
        for (i = 8; i < 14; i++) {
            if (voices[i].active && voices[i].frames < wf) { wf = voices[i].frames; worst = i; }
        }
        if (worst >= 0) {
            voice_kill(worst);
            ch = soundPlayPSG(duty, b->freq, b->vol, 64);
        }
    }
    if (ch >= 8 && ch < 14) {
        int f = (int)b->ms * 60 / 1000 + 1;
        if (f < 2) f = 2;
        voices[ch].active = 1;
        voices[ch].frames = f;
    }
}

static void voices_update(int frames)
{
    int i;
    for (i = 8; i < 16; i++) {
        if (!voices[i].active) continue;
        voices[i].frames -= frames;
        if (voices[i].frames <= 0) voice_kill(i);
    }
}

/* --------------------------------------------------- shell sleep idle wait */

static void idle_wait_ms(void *ud, int ms)
{
    int frames = (ms * 60 + 999) / 1000;
    (void)ud;
    while (frames-- > 0) swiWaitForVBlank();
}

/* ------------------------------------------------------------------- main */

int main(void)
{
    int i;
    u64 clock_last;
    u32 clock_frac;
    touchPosition tp = { 0, 0, 0, 0 };

    /* power the 2D engines and both LCDs before programming video registers */
    powerOn(POWER_ALL_2D);

    videoSetMode(MODE_5_2D);
    videoSetModeSub(MODE_5_2D);

    vramSetBankA(VRAM_A_MAIN_BG);
    vramSetBankC(VRAM_C_SUB_BG);

    bgInit(3, BgType_Bmp16, BgSize_B16_256x256, 0, 0);
    bgInitSub(3, BgType_Bmp16, BgSize_B16_256x256, 0, 0);

    lcdMainOnTop();

    /* audio: power on the PSG mixer */
    soundEnable();
    for (i = 0; i < 16; i++) voices[i].active = 0;

    /* first VBlank must not show garbage */
    gfx_clear((uint16_t *)top_fb, PIX15(1, 3, 4));
    gfx_clear((uint16_t *)bot_fb, PIX15(1, 3, 4));
    DC_FlushRange(top_fb, FB_BYTES);
    DC_FlushRange(bot_fb, FB_BYTES);
    swiWaitForVBlank();
    dmaCopyWords(3, top_fb, BG_GFX, FB_BYTES);
    dmaCopyWords(3, bot_fb, BG_GFX_SUB, FB_BYTES);

    /* calico's own tick counter (timers 2/3 stay owned by calico) */
    tickInit();

    os_init(&os_data);
    sd_attach(&os_data);
    kernel_set_idle_hook(&os_data.k, idle_wait_ms, NULL);

    clock_last = tickGetCount();
    clock_frac = 0;

    while (pmMainLoop()) {
        uint16_t kd, kh;
        u64 now, dt;
        u32 acc;
        int elapsed;
        OsInput in;
        BeepReq b;

        /* real-time 60 Hz catch-up clock (calico ticks -> VBlank frames) */
        now = tickGetCount();
        dt = now - clock_last;
        clock_last = now;
        if (dt > CLOCK_MAX_TICKS) dt = CLOCK_MAX_TICKS;
        acc = clock_frac + (u32)dt * 256u;
        elapsed = (int)(acc / VB_TICKS_Q8);
        clock_frac = acc - (u32)elapsed * VB_TICKS_Q8;
        if (elapsed < 1) elapsed = 1;
        if (elapsed > CLOCK_MAX_FRAMES) elapsed = CLOCK_MAX_FRAMES;

        scanKeys();
        kd = (uint16_t)keysDown();
        kh = (uint16_t)keysHeld();

        memset(&in, 0, sizeof(in));
        in.keys_down = kd;
        in.keys_held = kh;
        in.touch = touchRead(&tp) ? 1 : 0;
        in.touch_down = (kd & KEY_TOUCH) ? 1 : 0;
        in.tx = (uint8_t)tp.px;
        in.ty = (uint8_t)tp.py;
        in.frames = (uint8_t)elapsed;

        os_update(&os_data, &in);

        /* play any beeps the kernel queued (beep / /dev/speaker / 420) */
        while (kernel_pop_beep(&os_data.k, &b)) {
            play_beep(&b);
            os_data.beep_seen++;
        }
        voices_update(elapsed);

        os_render_top(&os_data, (uint16_t *)top_fb);
        os_render_bottom(&os_data, (uint16_t *)bot_fb);

        DC_FlushRange(top_fb, FB_BYTES);
        DC_FlushRange(bot_fb, FB_BYTES);

        swiWaitForVBlank();
        dmaCopyWords(3, top_fb, BG_GFX, FB_BYTES);
        dmaCopyWords(3, bot_fb, BG_GFX_SUB, FB_BYTES);
    }

    voices_stop_all();
    soundDisable();
    return 0;
}
