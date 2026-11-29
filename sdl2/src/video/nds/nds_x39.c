// LGPL-2.1 License
// Powkiddy X39 / X39 Pro (Actions ATM7051, plain Linux framebuffer) support
// for steward-fu's NDS SDL2 layer. See nds_x39.h.

#if defined(POWKIDDY_X39)

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <fcntl.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <time.h>
#include <sys/syscall.h>

#include "mi_sys.h"
#include "mi_gfx.h"

#include "nds_x39.h"

#define X39_LOG(...) do { fprintf(stderr, "[x39] " __VA_ARGS__); } while (0)

//
// ATS3605 / ATM7051 display engine (DE): hardware scaler of the video layer.
// Same registers as the RetroArch sdl_powkiddy video driver. The CPU only
// rotates the 640x480 virtual screen 1:1 into the framebuffer memory, the DE
// scales it to the panel (any resolution: X39, X51, X70 ...).
//
#define DE_BASE         0xB02F0000
#define DE_MAP_SIZE     0x5000
#define DE_PATH_SIZE    0x0150  // panel size (r/o): (w-1) | (h-1) << 16
#define DE_PATH_E_COOR  0x0154  // output position: x | y << 16
#define DE_OVL_ISIZE    0x02A4  // source size: (w-1) | (h-1) << 16
#define DE_OVL_OSIZE    0x02A8  // output size: (w-1) | (h-1) << 16
#define DE_OVL_SR       0x02AC  // scale ratio src/dst, 0x2000 = 1.0
#define DE_OVL_SCOEF0   0x02B0  // 8 filter coefficient registers
#define DE_OVL_BA0      0x02D0  // source physical address
#define DE_OVL_STR      0x02E8  // source stride in 8-byte units
#define DE_SR_ONE       0x2000
#define DE_APPLY        "/sys/kernel/debug/de/path1/apply"
#define DE_REG(off)     myde.reg[(off) >> 2]

static struct {
    int on;
    int mem_fd;
    int apply_fd;
    volatile uint32_t *reg;
    int lcd_w, lcd_h;
    int pages;
    int cur;
    uint32_t phys[2];
    uint8_t *virt[2];
    int stride;             // bytes per source line
    int iw, ih;             // source (rotated) size
    int ow, oh, ox, oy;     // output rectangle on the panel
    int filter;
    uint32_t saved[6];      // BA0, STR, ISIZE, OSIZE, SR, E_COOR
    uint32_t saved_coef[8];
} myde = { .mem_fd = -1, .apply_fd = -1 };

//
// MI_SYS emulation: "physical" addresses are plain process pointers
//
MI_S32 MI_SYS_Init(void)
{
    return 0;
}

MI_S32 MI_SYS_Exit(void)
{
    return 0;
}

MI_S32 MI_SYS_MMA_Alloc(MI_U8 *name, MI_U32 size, MI_PHY *phy)
{
    void *p = NULL;

    (void)name;
    if (!phy || posix_memalign(&p, 64, size)) {
        return -1;
    }
    memset(p, 0, size);
    *phy = (MI_PHY)(uintptr_t)p;
    return 0;
}

MI_S32 MI_SYS_MMA_Free(MI_PHY phy)
{
    free((void *)(uintptr_t)phy);
    return 0;
}

MI_S32 MI_SYS_Mmap(MI_U64 phy, MI_U32 size, void **virt, MI_BOOL cache)
{
    (void)size;
    (void)cache;
    if (!virt) {
        return -1;
    }
    *virt = (void *)(uintptr_t)phy;
    return 0;
}

MI_S32 MI_SYS_Munmap(void *virt, MI_U32 size)
{
    (void)virt;
    (void)size;
    return 0;
}

MI_S32 MI_SYS_FlushInvCache(void *virt, MI_U32 len)
{
    (void)virt;
    (void)len;
    return 0;
}

MI_S32 MI_SYS_MemsetPa(MI_PHY phy, MI_U32 val, MI_U32 len)
{
    memset((void *)(uintptr_t)phy, (int)val, len);
    return 0;
}

//
// MI_GFX emulation (software blitter)
//
MI_S32 MI_GFX_Open(void)
{
    return 0;
}

MI_S32 MI_GFX_Close(void)
{
    return 0;
}

MI_S32 MI_GFX_WaitAllDone(MI_BOOL wait_all, MI_U16 fence)
{
    (void)wait_all;
    (void)fence;
    return 0;
}

static inline uint32_t rgb565_to_8888(uint16_t c)
{
    uint32_t r = (c >> 11) & 0x1f;
    uint32_t g = (c >> 5) & 0x3f;
    uint32_t b = c & 0x1f;

    r = (r << 3) | (r >> 2);
    g = (g << 2) | (g >> 4);
    b = (b << 3) | (b >> 2);
    return 0xff000000 | (r << 16) | (g << 8) | b;
}

static inline uint16_t argb_to_565(uint32_t c)
{
    return (uint16_t)(((c >> 8) & 0xf800) | ((c >> 5) & 0x07e0) | ((c >> 3) & 0x001f));
}

// Generic scaled + rotated copy. The source rectangle (sw x sh) is rotated
// clockwise by rot*90 degrees and stretched (nearest) into the destination
// rectangle (dw x dh, already expressed in destination orientation).
// Fixed point 16.16 walk: per destination row the source position moves
// linearly with the destination x.
typedef struct {
    int32_t sx0, sy0;   // source position for (dx=0) on the current row
    int32_t dsx, dsy;   // source step per destination x
    int32_t rsx, rsy;   // source step per destination row
} walk_t;

static void make_walk(walk_t *w, int rot, int sw, int sh, int dw, int dh)
{
    // step sizes along the source axes
    int32_t fx, fy;

    switch (rot & 3) {
    default:
    case 0: // dst(x,y) <- src(x*sw/dw, y*sh/dh)
        fx = (int32_t)(((int64_t)sw << 16) / dw);
        fy = (int32_t)(((int64_t)sh << 16) / dh);
        w->sx0 = fx >> 1;               w->sy0 = fy >> 1;
        w->dsx = fx;                    w->dsy = 0;
        w->rsx = 0;                     w->rsy = fy;
        break;
    case 1: // 90 cw: dst(x,y) <- src(y*sw/dh, (dw-1-x)*sh/dw)
        fx = (int32_t)(((int64_t)sw << 16) / dh);
        fy = (int32_t)(((int64_t)sh << 16) / dw);
        w->sx0 = fx >> 1;               w->sy0 = (sh << 16) - (fy >> 1) - 1;
        w->dsx = 0;                     w->dsy = -fy;
        w->rsx = fx;                    w->rsy = 0;
        break;
    case 2: // 180: dst(x,y) <- src(sw-1-x, sh-1-y)
        fx = (int32_t)(((int64_t)sw << 16) / dw);
        fy = (int32_t)(((int64_t)sh << 16) / dh);
        w->sx0 = (sw << 16) - (fx >> 1) - 1; w->sy0 = (sh << 16) - (fy >> 1) - 1;
        w->dsx = -fx;                   w->dsy = 0;
        w->rsx = 0;                     w->rsy = -fy;
        break;
    case 3: // 270 cw: dst(x,y) <- src((dh-1-y)*sw/dh, x*sh/dw)
        fx = (int32_t)(((int64_t)sw << 16) / dh);
        fy = (int32_t)(((int64_t)sh << 16) / dw);
        w->sx0 = (sw << 16) - (fx >> 1) - 1; w->sy0 = fy >> 1;
        w->dsx = 0;                     w->dsy = fy;
        w->rsx = -fx;                   w->rsy = 0;
        break;
    }
}

enum { PIX_565 = 0, PIX_8888 = 1 };

// blend: 0 copy, 1 src-over with source alpha
static void soft_blit(const uint8_t *src, int sstride, int sfmt, int sw, int sh,
                      uint8_t *dst, int dstride, int dfmt, int dw, int dh,
                      int rot, int blend)
{
    int x, y;
    walk_t w;
    int32_t rx, ry;

    if ((sw <= 0) || (sh <= 0) || (dw <= 0) || (dh <= 0) || !src || !dst) {
        return;
    }

    make_walk(&w, rot, sw, sh, dw, dh);
    rx = w.sx0;
    ry = w.sy0;

    // fast path for the screen composition: ARGB8888/RGB565 source, no rotation
    // by 90/270 (rows map to rows). The x positions are computed once and a
    // destination row that uses the same source row as the previous one is
    // simply copied.
    if (((sfmt == PIX_8888) || (sfmt == PIX_565)) && (dfmt == PIX_8888) && !blend &&
        (w.dsy == 0) && (w.rsx == 0) && (dw <= 2048))
    {
        int32_t xtab[2048];
        int32_t sx = rx;
        int prev = -1;
        const uint32_t *prev_d = NULL;
        const int plain = (w.dsx == 0x10000) && ((sx >> 16) == 0);

        for (x = 0; x < dw; x++) {
            xtab[x] = sx >> 16;
            sx += w.dsx;
        }

        for (y = 0; y < dh; y++) {
            const int row = ry >> 16;
            uint32_t *d = (uint32_t *)(dst + (y * dstride));

            if ((row == prev) && prev_d) {
                memcpy(d, prev_d, (size_t)dw * 4);
            }
            else if (sfmt == PIX_565) {
                // DraStic started with --color-depth 16
                const uint16_t *s = (const uint16_t *)(src + (row * sstride));

                for (x = 0; x < dw; x++) {
                    d[x] = rgb565_to_8888(s[xtab[x]]);
                }
            }
            else {
                const uint32_t *s = (const uint32_t *)(src + (row * sstride));

                if (plain) {
                    memcpy(d, s, (size_t)dw * 4);
                }
                else {
                    for (x = 0; x < dw; x++) {
                        d[x] = s[xtab[x]];
                    }
                }
            }
            prev = row;
            prev_d = d;
            ry += w.rsy;
        }
        return;
    }

    for (y = 0; y < dh; y++) {
        int32_t sx = rx, sy = ry;

        if ((sfmt == PIX_8888) && (dfmt == PIX_8888) && !blend) {
            uint32_t *d = (uint32_t *)(dst + (y * dstride));

            if (w.dsy == 0) {
                const uint32_t *s = (const uint32_t *)(src + ((sy >> 16) * sstride));
                for (x = 0; x < dw; x++) {
                    d[x] = s[sx >> 16];
                    sx += w.dsx;
                }
            }
            else {
                const uint32_t *s = (const uint32_t *)src + (sx >> 16);
                const int st = sstride >> 2;
                for (x = 0; x < dw; x++) {
                    d[x] = s[(sy >> 16) * st];
                    sy += w.dsy;
                }
            }
        }
        else if ((sfmt == PIX_565) && (dfmt == PIX_8888) && !blend) {
            uint32_t *d = (uint32_t *)(dst + (y * dstride));
            for (x = 0; x < dw; x++) {
                const uint16_t *s = (const uint16_t *)(src + ((sy >> 16) * sstride));
                d[x] = rgb565_to_8888(s[sx >> 16]);
                sx += w.dsx;
                sy += w.dsy;
            }
        }
        else if ((sfmt == PIX_8888) && (dfmt == PIX_565) && !blend) {
            uint16_t *d = (uint16_t *)(dst + (y * dstride));
            if (w.dsy == 0) {
                const uint32_t *s = (const uint32_t *)(src + ((sy >> 16) * sstride));
                for (x = 0; x < dw; x++) {
                    d[x] = argb_to_565(s[sx >> 16]);
                    sx += w.dsx;
                }
            }
            else {
                const uint32_t *s = (const uint32_t *)src + (sx >> 16);
                const int st = sstride >> 2;
                for (x = 0; x < dw; x++) {
                    d[x] = argb_to_565(s[(sy >> 16) * st]);
                    sy += w.dsy;
                }
            }
        }
        else if ((sfmt == PIX_565) && (dfmt == PIX_565) && !blend) {
            uint16_t *d = (uint16_t *)(dst + (y * dstride));
            for (x = 0; x < dw; x++) {
                const uint16_t *s = (const uint16_t *)(src + ((sy >> 16) * sstride));
                d[x] = s[sx >> 16];
                sx += w.dsx;
                sy += w.dsy;
            }
        }
        else if (dfmt == PIX_8888) {
            // alpha blend (used by the screen mask overlay)
            uint32_t *d = (uint32_t *)(dst + (y * dstride));
            for (x = 0; x < dw; x++) {
                uint32_t c;
                const uint8_t *row = src + ((sy >> 16) * sstride);

                if (sfmt == PIX_8888) {
                    c = ((const uint32_t *)row)[sx >> 16];
                }
                else {
                    c = rgb565_to_8888(((const uint16_t *)row)[sx >> 16]);
                }

                {
                    uint32_t a = c >> 24;
                    if (a == 0xff) {
                        d[x] = c;
                    }
                    else if (a) {
                        uint32_t o = d[x];
                        uint32_t ia = 255 - a;
                        uint32_t r = ((((c >> 16) & 0xff) * a) + (((o >> 16) & 0xff) * ia) + 128) * 257 >> 16;
                        uint32_t g = ((((c >> 8) & 0xff) * a) + (((o >> 8) & 0xff) * ia) + 128) * 257 >> 16;
                        uint32_t b = (((c & 0xff) * a) + ((o & 0xff) * ia) + 128) * 257 >> 16;
                        d[x] = 0xff000000 | (r << 16) | (g << 8) | b;
                    }
                }
                sx += w.dsx;
                sy += w.dsy;
            }
        }

        rx += w.rsx;
        ry += w.rsy;
    }
}


// 1:1 rotated copy of an ARGB8888 image (sw x sh, stride ss pixels) into a
// destination of dw x dh = rotated size (RGB565 or ARGB8888, stride dstride
// bytes). Same orientation convention as make_walk(). Works on 32x32 tiles
// so both the reads and the writes stay in the cache; RGB565 pixels are
// written two by two (32-bit stores).
#define ROT_TILE 32
static void rotate_copy_8888(const uint32_t *s, int sw, int sh, int ss, int rot,
                             void *d, int dstride, int dfmt)
{
    const int dw = (rot & 1) ? sh : sw;
    const int dh = (rot & 1) ? sw : sh;
    int tx, ty, x, y;

    for (ty = 0; ty < dh; ty += ROT_TILE) {
        const int ye = (ty + ROT_TILE < dh) ? (ty + ROT_TILE) : dh;

        for (tx = 0; tx < dw; tx += ROT_TILE) {
            const int n = ((tx + ROT_TILE < dw) ? (tx + ROT_TILE) : dw) - tx;

            for (y = ty; y < ye; y++) {
                const uint32_t *p;
                int dp;

                switch (rot & 3) {
                default:
                case 0: p = s + (y * ss) + tx;                       dp = 1;   break;
                case 1: p = s + ((sh - 1 - tx) * ss) + y;            dp = -ss; break;
                case 2: p = s + ((sh - 1 - y) * ss) + (sw - 1 - tx); dp = -1;  break;
                case 3: p = s + (tx * ss) + (sw - 1 - y);            dp = ss;  break;
                }

                if (dfmt == PIX_565) {
                    uint16_t *o = (uint16_t *)((uint8_t *)d + (y * dstride)) + tx;

                    if (!(n & 1) && !((uintptr_t)o & 3)) {
                        uint32_t *o32 = (uint32_t *)o;

                        for (x = 0; x < n; x += 2) {
                            uint32_t c0 = argb_to_565(p[0]);
                            uint32_t c1 = argb_to_565(p[dp]);

                            *o32++ = c0 | (c1 << 16);
                            p += dp * 2;
                        }
                    }
                    else {
                        for (x = 0; x < n; x++) {
                            o[x] = argb_to_565(*p);
                            p += dp;
                        }
                    }
                }
                else {
                    uint32_t *o = (uint32_t *)((uint8_t *)d + (y * dstride)) + tx;

                    for (x = 0; x < n; x++) {
                        o[x] = *p;
                        p += dp;
                    }
                }
            }
        }
    }
}

static int fmt_of(MI_GFX_ColorFmt_e f)
{
    return (f == E_MI_GFX_FMT_RGB565) ? PIX_565 : PIX_8888;
}


//
// X39_PROFILE=1: every few seconds, log in debug_drastic.log how much time is
// spent composing the screens (MI_GFX_BitBlit) and presenting them on fb0
//
static struct {
    int on;
    int period;         // seconds between reports
    uint64_t t0;        // start of the window (us)
    uint64_t blit_us;   // MI_GFX_BitBlit (composition of the NDS screens)
    uint64_t blit_px;
    uint32_t blit_n;
    uint64_t blend_px;  // part of blit_px drawn with alpha blending
    uint64_t scale_px;  // part of blit_px drawn with scaling/rotation
    uint64_t pres_us;   // rotate/scale/copy to fb0
    uint64_t vsync_us;
    uint64_t pan_us;
    uint32_t frames;
    long blit_tid, pres_tid;
    unsigned long cpu0;  // process utime+stime (ticks) at t0
} prof;

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ((uint64_t)ts.tv_sec * 1000000ULL) + (ts.tv_nsec / 1000);
}

static unsigned long proc_cpu_ticks(void)
{
    char buf[512] = { 0 };
    unsigned long ut = 0, st = 0;
    char *p = NULL;
    int fd = open("/proc/self/stat", O_RDONLY);

    if (fd < 0) {
        return 0;
    }
    if (read(fd, buf, sizeof(buf) - 1) <= 0) {
        close(fd);
        return 0;
    }
    close(fd);
    p = strrchr(buf, ')');
    if (p && (sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu", &ut, &st) == 2)) {
        return ut + st;
    }
    return 0;
}

static int read_sys_int(const char *path)
{
    char buf[32] = { 0 };
    int fd = open(path, O_RDONLY);

    if (fd < 0) {
        return -1;
    }
    if (read(fd, buf, sizeof(buf) - 1) <= 0) {
        close(fd);
        return -1;
    }
    close(fd);
    return atoi(buf);
}

static void prof_init(void)
{
    const char *v = getenv("X39_PROFILE");

    prof.on = (v && (atoi(v) > 0)) ? 1 : 0;
    prof.period = prof.on ? atoi(v) : 0;
    if (prof.period < 2) {
        prof.period = 5;
    }
    prof.t0 = now_us();
    prof.cpu0 = proc_cpu_ticks();
}

static void prof_report(uint64_t now)
{
    uint64_t span = now - prof.t0;
    unsigned long cpu = proc_cpu_ticks();
    long hz = sysconf(_SC_CLK_TCK);
    double sec = (double)span / 1000000.0;
    double fr = prof.frames ? (double)prof.frames : 1.0;
    double cpu_pct = (hz > 0) ? (100.0 * (double)(cpu - prof.cpu0) / (double)hz / sec) : 0.0;

    fprintf(stderr,
        "[x39] prof %.1fs: %.1f fps | compose %.2f ms/frame (%u blits, %llu kpx, blend %llu kpx, scaled %llu kpx, tid %ld) | "
        "present %.2f ms/frame (%s, tid %ld) vsync %.2f pan %.2f | process cpu %.0f%% | "
        "cpu0 %d MHz cpu1 %d MHz\n",
        sec, prof.frames / sec,
        (prof.blit_us / 1000.0) / fr, prof.blit_n, (unsigned long long)(prof.blit_px / 1000),
        (unsigned long long)(prof.blend_px / 1000), (unsigned long long)(prof.scale_px / 1000), prof.blit_tid,
        (prof.pres_us / 1000.0) / fr, myde.on ? "DE" : "soft", prof.pres_tid,
        (prof.vsync_us / 1000.0) / fr, (prof.pan_us / 1000.0) / fr,
        cpu_pct,
        read_sys_int("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq") / 1000,
        read_sys_int("/sys/devices/system/cpu/cpu1/cpufreq/scaling_cur_freq") / 1000);
    fflush(stderr);

    prof.t0 = now;
    prof.cpu0 = cpu;
    prof.blit_us = prof.blit_px = prof.blend_px = prof.scale_px = 0;
    prof.blit_n = 0;
    prof.pres_us = prof.vsync_us = prof.pan_us = 0;
    prof.frames = 0;
}

static int bpp_of(MI_GFX_ColorFmt_e f)
{
    return (f == E_MI_GFX_FMT_RGB565) ? 2 : 4;
}

MI_S32 MI_GFX_BitBlit(MI_GFX_Surface_t *src, MI_GFX_Rect_t *srt,
                      MI_GFX_Surface_t *dst, MI_GFX_Rect_t *drt,
                      MI_GFX_Opt_t *opt, MI_U16 *fence)
{
    int dx, dy, dw, dh;
    int sx, sy, sw, sh;
    int rot = 0;
    int blend = 0;
    const uint8_t *s = NULL;
    uint8_t *d = NULL;

    if (fence) {
        *fence = 0;
    }

    if (!src || !dst || !srt || !drt || !src->phyAddr || !dst->phyAddr) {
        return -1;
    }

    if (opt) {
        rot = (int)opt->eRotate & 3;
        blend = (opt->eDstDfbBldOp == E_MI_GFX_DFB_BLD_INVSRCALPHA) ? 1 : 0;
    }

    sx = srt->s32Xpos;
    sy = srt->s32Ypos;
    sw = (int)srt->u32Width;
    sh = (int)srt->u32Height;
    dx = drt->s32Xpos;
    dy = drt->s32Ypos;
    dw = (int)drt->u32Width;
    dh = (int)drt->u32Height;

    // the driver always keeps destination rectangles on screen; just guard
    if ((dx < 0) || (dy < 0) ||
        ((dx + dw) > (int)dst->u32Width) ||
        ((dy + dh) > (int)dst->u32Height))
    {
        if (dx < 0) { dw += dx; dx = 0; }
        if (dy < 0) { dh += dy; dy = 0; }
        if ((dx + dw) > (int)dst->u32Width) { dw = (int)dst->u32Width - dx; }
        if ((dy + dh) > (int)dst->u32Height) { dh = (int)dst->u32Height - dy; }
    }

    s = (const uint8_t *)(uintptr_t)src->phyAddr + (sy * (int)src->u32Stride) + (sx * bpp_of(src->eColorFmt));
    d = (uint8_t *)(uintptr_t)dst->phyAddr + (dy * (int)dst->u32Stride) + (dx * bpp_of(dst->eColorFmt));

    if (prof.on) {
        uint64_t t = now_us();

        soft_blit(s, (int)src->u32Stride, fmt_of(src->eColorFmt), sw, sh,
                  d, (int)dst->u32Stride, fmt_of(dst->eColorFmt), dw, dh,
                  rot, blend);
        prof.blit_us += now_us() - t;
        prof.blit_px += (uint64_t)dw * dh;
        if (blend) {
            prof.blend_px += (uint64_t)dw * dh;
        }
        if ((sw != dw) || (sh != dh) || rot) {
            prof.scale_px += (uint64_t)dw * dh;
        }
        prof.blit_n += 1;
        prof.blit_tid = (long)syscall(SYS_gettid);
        return 0;
    }

    soft_blit(s, (int)src->u32Stride, fmt_of(src->eColorFmt), sw, sh,
              d, (int)dst->u32Stride, fmt_of(dst->eColorFmt), dw, dh,
              rot, blend);
    return 0;
}

//
// Real framebuffer
//
static struct {
    int fd;
    int pages;
    int cur;
    int vsync;
    int vw, vh;
    int rot;            // total rotation applied on present (cw, *90)
    int ox, oy, ow, oh; // target rectangle on the physical screen
    int fmt;
    uint8_t *mem;
    uint8_t *tmp;       // cached buffer for the rotated image
    int direct;         // 1: rotate straight into the fb, 0: through tmp
    int rw, rh;         // virtual screen size after rotation
    size_t mem_len;
    size_t page_len;
    struct fb_var_screeninfo var;
    struct fb_var_screeninfo org_var;
    struct fb_fix_screeninfo fix;
} myfb = { .fd = -1 };

static void choose_present_method(uint8_t *dst, int dstride);

static int env_int(const char *name, int def)
{
    const char *v = getenv(name);
    return (v && *v) ? atoi(v) : def;
}

static int detect_device_rotation(int w, int h)
{
    const char *v = getenv("X39_ROTATE");

    // explicit override: 0, 90, 180, 270 (clockwise)
    if (v && *v) {
        return (atoi(v) / 90) & 3;
    }

    // same rule as the CFW (etc/startup.sh / SDL_VIDEO_FBCON_ROTATION)
    v = getenv("SDL_VIDEO_FBCON_ROTATION");
    if (v && *v) {
        if (!strcmp(v, "CW")) {
            return 1;
        }
        if (!strcmp(v, "CCW")) {
            return 3;
        }
        if (!strcmp(v, "UD")) {
            return 2;
        }
        return 0;
    }

    if (h > w) {
        return (h == 854) ? 3 : 1;
    }
    return 0;
}

static const uint32_t de_coef[6][8] = {
    // 0: nearest
    { 0x00400000, 0x00400000, 0x00400000, 0x00400000,
      0x00400000, 0x00400000, 0x00400000, 0x00400000 },
    // 1: bilinear
    { 0x00400000, 0x013A0500, 0x02340A00, 0x032E0F00,
      0x041C1C04, 0x0F2E0300, 0x0A340200, 0x053A0100 },
    // 2: sharp bilinear
    { 0x00400000, 0x023C0200, 0x04380400, 0x06340600,
      0x08300800, 0x06340600, 0x04380400, 0x023C0200 },
    // 3: bicubic
    { 0x00400000, 0x04380400, 0x08300800, 0x0C280C00,
      0x10201000, 0x0C280C00, 0x08300800, 0x04380400 },
    // 4: Catmull-Rom
    { 0x00400000, 0x02380600, 0x04320A00, 0x062A0E02,
      0x08181808, 0x0E2A0602, 0x0A320400, 0x06380200 },
    // 5: Lanczos
    { 0x00400000, 0x013E0100, 0x023C0200, 0x033A0300,
      0x04380400, 0x033A0300, 0x023C0200, 0x013E0100 },
};

static void de_apply(void)
{
    if (myde.apply_fd >= 0) {
        if (pwrite(myde.apply_fd, "1\n", 2, 0) < 0) {
            lseek(myde.apply_fd, 0, SEEK_SET);
            if (write(myde.apply_fd, "1\n", 2) < 0) {
                // nothing else to try
            }
        }
    }
}

static void de_close(void)
{
    int i;

    if (myde.on && myde.reg) {
        DE_REG(DE_OVL_BA0) = myde.saved[0];
        DE_REG(DE_OVL_STR) = myde.saved[1];
        DE_REG(DE_OVL_ISIZE) = myde.saved[2];
        DE_REG(DE_OVL_OSIZE) = myde.saved[3];
        DE_REG(DE_OVL_SR) = myde.saved[4];
        DE_REG(DE_PATH_E_COOR) = myde.saved[5];
        for (i = 0; i < 8; i++) {
            DE_REG(DE_OVL_SCOEF0 + (i * 4)) = myde.saved_coef[i];
        }
        de_apply();
    }
    myde.on = 0;

    if (myde.reg) {
        munmap((void *)myde.reg, DE_MAP_SIZE);
        myde.reg = NULL;
    }
    if (myde.apply_fd >= 0) {
        close(myde.apply_fd);
        myde.apply_fd = -1;
    }
    if (myde.mem_fd >= 0) {
        close(myde.mem_fd);
        myde.mem_fd = -1;
    }
}

static int de_open(void)
{
    uint32_t ps;
    void *m;

    myde.mem_fd = open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
    if (myde.mem_fd < 0) {
        X39_LOG("DE: cannot open /dev/mem\n");
        return -1;
    }

    m = mmap(NULL, DE_MAP_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, myde.mem_fd, DE_BASE);
    if (m == MAP_FAILED) {
        X39_LOG("DE: cannot map the registers\n");
        de_close();
        return -1;
    }
    myde.reg = (volatile uint32_t *)m;

    myde.apply_fd = open(DE_APPLY, O_WRONLY | O_CLOEXEC);
    if (myde.apply_fd < 0) {
        X39_LOG("DE: cannot open %s (debugfs not mounted?)\n", DE_APPLY);
        de_close();
        return -1;
    }

    ps = DE_REG(DE_PATH_SIZE);
    myde.lcd_w = (int)(ps & 0xffff) + 1;
    myde.lcd_h = (int)(ps >> 16) + 1;
    if ((myde.lcd_w < 64) || (myde.lcd_h < 64) || (myde.lcd_w > 4096) || (myde.lcd_h > 4096)) {
        X39_LOG("DE: unexpected panel size %dx%d\n", myde.lcd_w, myde.lcd_h);
        de_close();
        return -1;
    }
    return 0;
}

// framebuffer memory holds the (rotated) source of the DE video layer
static int de_setup(void)
{
    int i;
    const int bpp = (myfb.fmt == PIX_565) ? 2 : 4;
    const int line = myfb.rw * bpp;
    size_t buf_len, page_off;
    int scale_int;
    int fit_w, fit_h;

    myde.stride = (line <= (int)myfb.fix.line_length) ? (int)myfb.fix.line_length : ((line + 63) & ~63);
    myde.iw = myfb.rw;
    myde.ih = myfb.rh;
    buf_len = (size_t)myde.stride * myde.ih;
    page_off = (buf_len + 4095) & ~((size_t)4095);

    if ((myfb.fix.smem_start == 0) || (myfb.fix.smem_len < buf_len)) {
        X39_LOG("DE: framebuffer too small (%u bytes, need %u)\n",
            (unsigned)myfb.fix.smem_len, (unsigned)buf_len);
        return -1;
    }

    myfb.mem_len = myfb.fix.smem_len;
    myfb.mem = mmap(NULL, myfb.mem_len, PROT_READ | PROT_WRITE, MAP_SHARED, myfb.fd, 0);
    if (myfb.mem == MAP_FAILED) {
        myfb.mem = NULL;
        X39_LOG("DE: failed to mmap framebuffer\n");
        return -1;
    }

    myde.pages = 1;
    if (env_int("X39_DOUBLE_BUFFER", 1) && (myfb.fix.smem_len >= (page_off + buf_len))) {
        myde.pages = 2;
    }
    for (i = 0; i < myde.pages; i++) {
        myde.phys[i] = (uint32_t)myfb.fix.smem_start + (uint32_t)(page_off * i);
        myde.virt[i] = myfb.mem + (page_off * i);
        memset(myde.virt[i], 0, buf_len);
    }
    myde.cur = 0;

    // output rectangle: keep the aspect ratio, use the whole panel
    if (env_int("X39_STRETCH", 0)) {
        myde.ow = myde.lcd_w;
        myde.oh = myde.lcd_h;
    }
    else if (env_int("X39_INTEGER", 0) && (myde.lcd_w >= myde.iw) && (myde.lcd_h >= myde.ih)) {
        int sx = myde.lcd_w / myde.iw;
        int sy = myde.lcd_h / myde.ih;
        int sc = (sx < sy) ? sx : sy;

        myde.ow = myde.iw * sc;
        myde.oh = myde.ih * sc;
    }
    else {
        if ((myde.lcd_w * myde.ih) > (myde.lcd_h * myde.iw)) {
            fit_h = myde.lcd_h;
            fit_w = (myde.lcd_h * myde.iw) / myde.ih;
        }
        else {
            fit_w = myde.lcd_w;
            fit_h = (myde.lcd_w * myde.ih) / myde.iw;
        }
        myde.ow = fit_w;
        myde.oh = fit_h;
    }
    myde.ox = (myde.lcd_w - myde.ow) / 2;
    myde.oy = (myde.lcd_h - myde.oh) / 2;

    scale_int = ((myde.ow % myde.iw) == 0) && ((myde.oh % myde.ih) == 0);
    myde.filter = env_int("X39_DE_FILTER", scale_int ? 0 : 2);
    if ((myde.filter < 0) || (myde.filter > 5)) {
        myde.filter = 0;
    }

    // keep the current state to restore it on exit
    myde.saved[0] = DE_REG(DE_OVL_BA0);
    myde.saved[1] = DE_REG(DE_OVL_STR);
    myde.saved[2] = DE_REG(DE_OVL_ISIZE);
    myde.saved[3] = DE_REG(DE_OVL_OSIZE);
    myde.saved[4] = DE_REG(DE_OVL_SR);
    myde.saved[5] = DE_REG(DE_PATH_E_COOR);
    for (i = 0; i < 8; i++) {
        myde.saved_coef[i] = DE_REG(DE_OVL_SCOEF0 + (i * 4));
    }

    for (i = 0; i < 8; i++) {
        DE_REG(DE_OVL_SCOEF0 + (i * 4)) = de_coef[myde.filter][i];
    }
    DE_REG(DE_OVL_BA0) = myde.phys[0];
    DE_REG(DE_OVL_STR) = (uint32_t)(myde.stride / 8);
    DE_REG(DE_OVL_ISIZE) = ((uint32_t)(myde.iw - 1) & 0xffff) | ((uint32_t)(myde.ih - 1) << 16);
    DE_REG(DE_OVL_OSIZE) = ((uint32_t)(myde.ow - 1) & 0xffff) | ((uint32_t)(myde.oh - 1) << 16);
    DE_REG(DE_OVL_SR) =
        (((uint32_t)DE_SR_ONE * (uint32_t)myde.iw / (uint32_t)myde.ow) & 0xffff) |
        ((((uint32_t)DE_SR_ONE * (uint32_t)myde.ih / (uint32_t)myde.oh) & 0xffff) << 16);
    DE_REG(DE_PATH_E_COOR) = ((uint32_t)myde.ox & 0xffff) | ((uint32_t)myde.oy << 16);
    myde.on = 1;
    de_apply();

    X39_LOG("DE: panel %dx%d, source %dx%d stride=%d pages=%d phys=0x%08x, output %dx%d at %d,%d, filter %d\n",
        myde.lcd_w, myde.lcd_h, myde.iw, myde.ih, myde.stride, myde.pages,
        myde.phys[0], myde.ow, myde.oh, myde.ox, myde.oy, myde.filter);
    choose_present_method(myde.virt[myde.pages - 1], myde.stride);
    return 0;
}

// software presentation: rotation + (optional) scaling by the CPU, page
// flipping with FBIOPAN_DISPLAY
static int soft_setup(int dev_rot)
{
    int i;
    int lw, lh;     // logical (landscape) size of the screen
    int tw, th;     // target size in logical orientation
    const int vw = myfb.vw, vh = myfb.vh;

    // two pages for tear-free page flipping when the driver allows it
    myfb.pages = 1;
    if (env_int("X39_DOUBLE_BUFFER", 1)) {
        struct fb_var_screeninfo v = myfb.var;

        v.yres_virtual = v.yres * 2;
        v.yoffset = 0;
        v.activate = FB_ACTIVATE_NOW;
        if (ioctl(myfb.fd, FBIOPUT_VSCREENINFO, &v) == 0) {
            ioctl(myfb.fd, FBIOGET_VSCREENINFO, &myfb.var);
            ioctl(myfb.fd, FBIOGET_FSCREENINFO, &myfb.fix);
        }
        if ((myfb.var.yres_virtual >= (myfb.var.yres * 2)) &&
            (myfb.fix.smem_len >= (myfb.fix.line_length * myfb.var.yres * 2)))
        {
            myfb.pages = 2;
        }
    }

    myfb.page_len = (size_t)myfb.fix.line_length * myfb.var.yres;
    myfb.mem_len = myfb.fix.smem_len;
    myfb.mem = mmap(NULL, myfb.mem_len, PROT_READ | PROT_WRITE, MAP_SHARED, myfb.fd, 0);
    if (myfb.mem == MAP_FAILED) {
        X39_LOG("failed to mmap framebuffer\n");
        myfb.mem = NULL;
        return -1;
    }

    for (i = 0; i < myfb.pages; i++) {
        memset(myfb.mem + (myfb.page_len * i), 0, myfb.page_len);
    }

    if (dev_rot & 1) {
        lw = myfb.var.yres;
        lh = myfb.var.xres;
    }
    else {
        lw = myfb.var.xres;
        lh = myfb.var.yres;
    }

    // fit the virtual screen into the logical screen
    if (env_int("X39_STRETCH", 0)) {
        tw = lw;
        th = lh;
    }
    else if (!env_int("X39_UPSCALE", 0) && (lw >= vw) && (lh >= vh)) {
        tw = vw;
        th = vh;
    }
    else if ((lw * vh) > (lh * vw)) {
        th = lh;
        tw = (lh * vw) / vh;
    }
    else {
        tw = lw;
        th = (lw * vh) / vw;
    }

    if (dev_rot & 1) {
        myfb.ow = th;
        myfb.oh = tw;
    }
    else {
        myfb.ow = tw;
        myfb.oh = th;
    }
    myfb.ox = ((int)myfb.var.xres - myfb.ow) / 2;
    myfb.oy = ((int)myfb.var.yres - myfb.oh) / 2;
    myfb.cur = 0;

    X39_LOG("fb %dx%d %dbpp line=%d pages=%d, device rotation=%d, target %dx%d at %d,%d (software)\n",
        myfb.var.xres, myfb.var.yres, myfb.var.bits_per_pixel, myfb.fix.line_length,
        myfb.pages, dev_rot * 90, myfb.ow, myfb.oh, myfb.ox, myfb.oy);

    if (myfb.pages > 1) {
        myfb.var.yoffset = 0;
        ioctl(myfb.fd, FBIOPAN_DISPLAY, &myfb.var);
    }

    if ((myfb.ow == myfb.rw) && (myfb.oh == myfb.rh)) {
        const int bpp = (myfb.fmt == PIX_565) ? 2 : 4;

        choose_present_method(myfb.mem + (myfb.page_len * (myfb.pages - 1)) +
            (myfb.oy * myfb.fix.line_length) + (myfb.ox * bpp), myfb.fix.line_length);
    }
    return 0;
}

int x39_fb_init(int vw, int vh)
{
    int dev_rot;
    const char *dev = getenv("X39_FBDEV");

    if (!dev || !*dev) {
        dev = "/dev/fb0";
    }

    prof_init();
    if (prof.on) {
        fprintf(stderr, "[x39] profiling on, report every %d s\n", prof.period);
    }

    myfb.fd = open(dev, O_RDWR);
    if (myfb.fd < 0) {
        X39_LOG("failed to open %s\n", dev);
        return -1;
    }

    ioctl(myfb.fd, FBIOGET_FSCREENINFO, &myfb.fix);
    ioctl(myfb.fd, FBIOGET_VSCREENINFO, &myfb.var);
    myfb.org_var = myfb.var;

    myfb.vw = vw;
    myfb.vh = vh;
    myfb.fmt = (myfb.var.bits_per_pixel == 16) ? PIX_565 : PIX_8888;
    myfb.vsync = env_int("X39_VSYNC", 0);

    // the virtual screen is upside down (Miyoo Mini panel): undo it and
    // apply the panel rotation at the same time
    dev_rot = detect_device_rotation(myfb.var.xres, myfb.var.yres);
    myfb.rot = (2 + dev_rot) & 3;
    myfb.rw = (myfb.rot & 1) ? vh : vw;
    myfb.rh = (myfb.rot & 1) ? vw : vh;

    myfb.tmp = malloc((size_t)vw * vh * 4);
    if (!myfb.tmp) {
        close(myfb.fd);
        myfb.fd = -1;
        return -1;
    }

    X39_LOG("fb %dx%d %dbpp line=%d smem=0x%08lx+0x%x, device rotation=%d\n",
        myfb.var.xres, myfb.var.yres, myfb.var.bits_per_pixel, myfb.fix.line_length,
        (unsigned long)myfb.fix.smem_start, (unsigned)myfb.fix.smem_len, dev_rot * 90);

    if (env_int("X39_DE", 1) && (de_open() == 0)) {
        if (de_setup() == 0) {
            return 0;
        }
        de_close();
        if (myfb.mem) {
            munmap(myfb.mem, myfb.mem_len);
            myfb.mem = NULL;
        }
    }

    X39_LOG("DE not used, software scaling\n");
    if (soft_setup(dev_rot) < 0) {
        free(myfb.tmp);
        myfb.tmp = NULL;
        close(myfb.fd);
        myfb.fd = -1;
        return -1;
    }
    return 0;
}

void x39_fb_quit(void)
{
    int i;

    if (myde.on) {
        for (i = 0; i < myde.pages; i++) {
            memset(myde.virt[i], 0, (size_t)myde.stride * myde.ih);
        }
        de_close();
    }
    else if (myfb.mem) {
        for (i = 0; i < myfb.pages; i++) {
            memset(myfb.mem + (myfb.page_len * i), 0, myfb.page_len);
        }
    }

    if (myfb.mem) {
        munmap(myfb.mem, myfb.mem_len);
        myfb.mem = NULL;
    }
    if (myfb.tmp) {
        free(myfb.tmp);
        myfb.tmp = NULL;
    }

    if (myfb.fd >= 0) {
        myfb.org_var.yoffset = 0;
        ioctl(myfb.fd, FBIOPUT_VSCREENINFO, &myfb.org_var);
        ioctl(myfb.fd, FBIOPAN_DISPLAY, &myfb.org_var);
        close(myfb.fd);
        myfb.fd = -1;
    }
}

// copy the rotated image (myfb.tmp, tightly packed rw x rh) to the
// framebuffer: big sequential writes, the fb memory is not cached
static void copy_rows(uint8_t *dst, int dstride, int bpp)
{
    const int line = myfb.rw * bpp;
    const uint8_t *s = myfb.tmp;
    int y;

    if (dstride == line) {
        memcpy(dst, s, (size_t)line * myfb.rh);
        return;
    }
    for (y = 0; y < myfb.rh; y++) {
        memcpy(dst, s, line);
        dst += dstride;
        s += line;
    }
}

static void present_rotated(const uint32_t *page, uint8_t *dst, int dstride, int bpp)
{
    if (myfb.direct) {
        rotate_copy_8888(page, myfb.vw, myfb.vh, myfb.vw, myfb.rot, dst, dstride, myfb.fmt);
    }
    else {
        rotate_copy_8888(page, myfb.vw, myfb.vh, myfb.vw, myfb.rot, myfb.tmp, myfb.rw * bpp, myfb.fmt);
        copy_rows(dst, dstride, bpp);
    }
}

// choose between rotating straight into the framebuffer memory and going
// through a cached buffer + memcpy: the fastest depends on how the kernel
// maps the framebuffer (X39_PRESENT=1 direct, 2 buffered, 0 auto)
static void choose_present_method(uint8_t *dst, int dstride)
{
    const int bpp = (myfb.fmt == PIX_565) ? 2 : 4;
    int forced = env_int("X39_PRESENT", 0);
    uint64_t best[2] = { ~0ULL, ~0ULL };
    uint32_t *src = NULL;
    int m, i;

    if ((forced == 1) || (forced == 2)) {
        myfb.direct = (forced == 1);
        X39_LOG("present: %s (forced)\n", myfb.direct ? "direct" : "buffered");
        return;
    }

    src = calloc((size_t)myfb.vw * myfb.vh, 4);
    if (!src) {
        myfb.direct = 0;
        return;
    }

    for (i = 0; i < 3; i++) {
        for (m = 0; m < 2; m++) {
            uint64_t t = now_us();

            myfb.direct = m;
            present_rotated(src, dst, dstride, bpp);
            t = now_us() - t;
            if (t < best[m]) {
                best[m] = t;
            }
        }
    }
    free(src);

    myfb.direct = (best[1] < best[0]) ? 1 : 0;
    X39_LOG("present: buffered %.2f ms, direct %.2f ms -> %s\n",
        best[0] / 1000.0, best[1] / 1000.0, myfb.direct ? "direct" : "buffered");
}

int x39_fb_present(const void *page)
{
    int target = 0;
    const int bpp = (myfb.fmt == PIX_565) ? 2 : 4;
    uint64_t t0 = 0, t1 = 0, t2 = 0;

    if (!myfb.mem || !page) {
        return -1;
    }

    if (prof.on) {
        t0 = now_us();
    }

    if (myde.on) {
        if (myde.pages > 1) {
            target = myde.cur ^ 1;
        }
        present_rotated((const uint32_t *)page, myde.virt[target], myde.stride, bpp);
    }
    else {
        uint8_t *dst;

        if (myfb.pages > 1) {
            target = myfb.cur ^ 1;
        }
        dst = myfb.mem + (myfb.page_len * target) +
            (myfb.oy * myfb.fix.line_length) + (myfb.ox * bpp);

        if ((myfb.ow == myfb.rw) && (myfb.oh == myfb.rh)) {
            present_rotated((const uint32_t *)page, dst, myfb.fix.line_length, bpp);
        }
        else {
            soft_blit(page, myfb.vw * 4, PIX_8888, myfb.vw, myfb.vh,
                      dst, myfb.fix.line_length, myfb.fmt, myfb.ow, myfb.oh,
                      myfb.rot, 0);
        }
    }

    if (prof.on) {
        t1 = now_us();
    }

    if (myfb.vsync) {
        int z = 0;
        ioctl(myfb.fd, FBIO_WAITFORVSYNC, &z);
    }
    if (prof.on) {
        t2 = now_us();
    }

    if (myde.on) {
        if (myde.pages > 1) {
            DE_REG(DE_OVL_BA0) = myde.phys[target];
            de_apply();
            myde.cur = target;
        }
    }
    else if (myfb.pages > 1) {
        myfb.var.yoffset = myfb.var.yres * target;
        ioctl(myfb.fd, FBIOPAN_DISPLAY, &myfb.var);
        myfb.cur = target;
    }

    if (prof.on) {
        uint64_t t3 = now_us();

        prof.pres_us += t1 - t0;
        prof.vsync_us += t2 - t1;
        prof.pan_us += t3 - t2;
        prof.frames += 1;
        prof.pres_tid = (long)syscall(SYS_gettid);
        if ((t3 - prof.t0) >= ((uint64_t)prof.period * 1000000ULL)) {
            prof_report(t3);
        }
    }
    return 0;
}

//
// Input: every /dev/input/event* device is read, keys are remapped through
// x39_keymap (defaults below, override with $HOME/x39_keys.cfg)
//
int x39_keymap[X39_KEY_MAX] = {
    /* UP     */ KEY_UP,        // 103
    /* DOWN   */ KEY_DOWN,      // 108
    /* LEFT   */ KEY_LEFT,      // 105
    /* RIGHT  */ KEY_RIGHT,     // 106
    /* A      */ 158,
    /* B      */ 139,
    /* X      */ 308,
    /* Y      */ 352,
    /* L1     */ 407,
    /* R1     */ 412,
    /* L2     */ 313,
    /* R2     */ 312,
    /* START  */ 315,
    /* SELECT */ 314,
    /* MENU   */ 174,
    /* POWER  */ -1,            // 116 is handled by the CFW (sleep/off)
    /* VOL+   */ 115,
    /* VOL-   */ 114,
};

static const char *key_names[X39_KEY_MAX] = {
    "UP", "DOWN", "LEFT", "RIGHT", "A", "B", "X", "Y", "L1", "R1", "L2", "R2",
    "START", "SELECT", "MENU", "POWER", "VOL_UP", "VOL_DOWN"
};

#define X39_MAX_INPUT 8
static int input_fd[X39_MAX_INPUT];
static int input_cnt = 0;
static int input_rr = 0;
static int hat_x = 0;
static int hat_y = 0;
static int stick_x = 0;
static int stick_y = 0;
static int debug_keys = 0;
static int stick_dpad = 0;

static void load_keymap(void)
{
    static int loaded = 0;
    char path[512] = { 0 };
    char line[128] = { 0 };
    const char *home = getenv("HOME");
    FILE *f = NULL;

    if (loaded) {
        return;
    }
    loaded = 1;

    snprintf(path, sizeof(path), "%s/x39_keys.cfg", home ? home : ".");
    f = fopen(path, "r");
    if (!f) {
        return;
    }

    while (fgets(line, sizeof(line), f)) {
        char name[32] = { 0 };
        int code = 0;
        int i;

        if (line[0] == '#') {
            continue;
        }
        {
            char val[32] = { 0 };

            if ((sscanf(line, " HOTKEY = %31[A-Za-z]", val) == 1)) {
                x39_hotkey = (!strcasecmp(val, "MENU")) ? 0 : 1;
                continue;
            }
        }
        if (sscanf(line, " %31[A-Z0-9_] = %d", name, &code) != 2) {
            continue;
        }

        for (i = 0; i < X39_KEY_MAX; i++) {
            if (!strcmp(name, key_names[i])) {
                x39_keymap[i] = code;
                break;
            }
        }
    }
    fclose(f);
    X39_LOG("key mapping loaded from %s\n", path);
}

// hotkey: 0 MENU, 1 SELECT (HOTKEY = MENU|SELECT in x39_keys.cfg).
// SELECT by default: the X39 keypad does not report other keys while MENU
// is held, so MENU combos cannot work.
int x39_hotkey = 1;

int x39_debug_keys(void)
{
    static int v = -1;

    if (v < 0) {
        v = env_int("X39_DEBUG_KEYS", 0);
    }
    return v;
}

void x39_load_keymap(void)
{
    load_keymap();
}

void x39_input_open(void)
{
    DIR *dir = NULL;
    struct dirent *ent = NULL;

    debug_keys = env_int("X39_DEBUG_KEYS", 0);
    stick_dpad = env_int("X39_STICK_DPAD", 0);
    load_keymap();

    input_cnt = 0;
    dir = opendir("/dev/input");
    if (!dir) {
        return;
    }

    while ((ent = readdir(dir)) && (input_cnt < X39_MAX_INPUT)) {
        char path[300] = { 0 };
        int fd;

        if (strncmp(ent->d_name, "event", 5)) {
            continue;
        }

        snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);
        fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0) {
            char name[128] = "?";

            ioctl(fd, EVIOCGNAME(sizeof(name)), name);
            X39_LOG("input %s: %s\n", path, name);
            input_fd[input_cnt++] = fd;
        }
    }
    closedir(dir);
}

void x39_input_close(void)
{
    int i;

    for (i = 0; i < input_cnt; i++) {
        close(input_fd[i]);
    }
    input_cnt = 0;
}

// convert an axis value to a digital direction (-1, 0, 1); hat axes report
// -1/0/1 directly, analog sticks are thresholded around their range
static int axis_dir(int fd, int code, int value)
{
    struct input_absinfo ai;
    int mid, range;

    if (ioctl(fd, EVIOCGABS(code), &ai) < 0) {
        return (value < 0) ? -1 : ((value > 0) ? 1 : 0);
    }

    if ((ai.maximum - ai.minimum) <= 2) {
        return (value < 0) ? -1 : ((value > 0) ? 1 : 0);
    }

    mid = (ai.maximum + ai.minimum) / 2;
    range = (ai.maximum - ai.minimum) / 2;
    if (value < (mid - (range / 2))) {
        return -1;
    }
    if (value > (mid + (range / 2))) {
        return 1;
    }
    return 0;
}

static int dir_to_key(int *state, int dir, int neg_key, int pos_key, struct input_event *e)
{
    if (dir == *state) {
        return 0;
    }

    if (*state != 0) {
        // release the previous direction first (axes always cross the
        // center when the direction is reversed)
        e->type = EV_KEY;
        e->code = (*state < 0) ? neg_key : pos_key;
        e->value = 0;
        *state = 0;
        return 1;
    }

    e->type = EV_KEY;
    e->code = (dir < 0) ? neg_key : pos_key;
    e->value = 1;
    *state = dir;
    return 1;
}

int x39_get_key_code(struct input_event *e)
{
    int n;

    for (n = 0; n < input_cnt; n++) {
        int fd = input_fd[(input_rr + n) % input_cnt];

        if (read(fd, e, sizeof(*e)) != sizeof(*e)) {
            continue;
        }

        input_rr = (input_rr + n + 1) % input_cnt;

        if (debug_keys && (e->type != EV_SYN)) {
            X39_LOG("event type=%d code=%d value=%d\n", e->type, e->code, e->value);
        }

        if (e->type == EV_KEY) {
            if (e->value == 2) {
                return 0;
            }
            return 1;
        }

        if ((e->type == EV_ABS) &&
            (((e->code != ABS_X) && (e->code != ABS_Y)) || stick_dpad))
        {
            switch (e->code) {
            case ABS_HAT0X:
            case ABS_X:
                return dir_to_key(e->code == ABS_HAT0X ? &hat_x : &stick_x,
                    axis_dir(fd, e->code, e->value),
                    x39_keymap[X39_KEY_LEFT], x39_keymap[X39_KEY_RIGHT], e);
            case ABS_HAT0Y:
            case ABS_Y:
                return dir_to_key(e->code == ABS_HAT0Y ? &hat_y : &stick_y,
                    axis_dir(fd, e->code, e->value),
                    x39_keymap[X39_KEY_UP], x39_keymap[X39_KEY_DOWN], e);
            }
        }
        return 0;
    }
    return 0;
}

#endif
