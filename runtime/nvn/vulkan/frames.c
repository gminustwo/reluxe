// More pictures than the game draws: 90, 120, 144, 165 or 240 a second from New Super Mario Bros. U Deluxe's 60, the
// display's own rate, or as many as the computer has time for (Video tab, Frame rate).
//
// The game itself goes on exactly as it was made, to the frame: nothing in it runs faster or is told another time step.
// What's added are the pictures in between. exec.c notes each frame the game draws - its command lists, and each draw's
// constant buffers as they were when it drew - and as the game presents it, draws it again a few times with each draw's
// constant buffers part of the way from the same draw's a frame earlier (the camera, the characters' bones, the HUD:
// what moves). Each picture is copied into an image kept here, which a thread of its own puts on the screen at exact
// times (presenter). The picture is that much later: what's shown moves from the last frame to this one while the
// game works on the next. A cut to another scene isn't blended: that frame is shown once, as it is.
//
// The game's thread and the presenter take turns at the renderer (vk_render_lock: every NVN call holds it, and so
// does each picture the presenter shows).
#include <math.h>
#include <stdio.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>

#include "../../hle.h"
#include "../../platform.h"
#include "../../settings.h"
#include "vk.h"

extern _Atomic bool g_fg_noting;
bool fg_frame_pair(uint32_t *paired, uint32_t *ndraw);
void fg_draw_again(float t);
void fg_frame_next(void);
void vk_render_lock(void);
void vk_render_unlock(void);
void backend_present_window(NvnTexture *t);  // device.c: the window's part of backend_present
void renderer_submit(void);
extern __thread uint64_t g_blocked_ns;  // kernel.c
uint64_t vk_idle_ns(void);              // exec.c, both
bool vk_busy_ns(uint64_t *render, uint64_t *gpu);

// ------------------------------------------------------------------ images, and the thread that shows them
typedef struct WorldImg WorldImg;
WorldImg *vk_world_new(void);
void vk_world_attach(TexBackend *b, WorldImg *to);  // exec.c: HDR, the world without the HUD
void vk_world_free(WorldImg *w);

typedef struct {
    VkImage image;
    VmaAllocation mem;
    NvnTexture tex;
    TexBackend back;
    WorldImg *world;
    bool busy;      // being drawn, or waiting to be shown
    uint64_t seen;  // the submission that showed it last
} Pic;
#define PICS 26
#define PER_FRAME 11  // (FPS_MOST's 10, and one more when they fall so)
#define FPS_MOST 600
#define JOBS 3
static Pic g_pic[PICS];
static int g_npic;
static uint32_t g_pic_w, g_pic_h;
static VkFormat g_pic_format;

typedef struct { int n, pic[PER_FRAME]; uint64_t at[PER_FRAME]; } Job;
static Job g_job[JOBS];
static int g_jobs, g_first;
static bool g_showing, g_thread;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
static _Atomic uint32_t g_late, g_restarts;  // pictures over 2 ms late; frames of the game too late for their place
static _Atomic uint64_t g_latest;

// (test) LARECOMP_FRAMES_SHOTS=<game frame>:<count>:<name>,...: that many pictures in a row from there on, as
// build/<name>_00.png, _01, ...
static void test_shots(void) {
    static const char *e = (const char *)1;
    static int n;
    if (e == (const char *)1) e = getenv("LARECOMP_FRAMES_SHOTS");
    long from, count;
    char name[64];
    if (!e || sscanf(e, "%ld:%ld:%63[^,]", &from, &count, name) != 3) return;
    extern uint64_t renderer_present_count(void);
    extern char g_window_shot_request[256];
    if ((long)renderer_present_count() < from) return;
    snprintf(g_window_shot_request, 256, "build/%s_%02d.png", name, n++);
    if (n >= count) n = 0, e = strchr(e, ','), e = e ? e + 1 : NULL;
}

static void *presenter(void *arg) {
    (void)arg;
    plat_thread_realtime(1000000000ull / 120);
    pthread_mutex_lock(&g_lock);
    for (;;) {
        while (!g_jobs) pthread_cond_wait(&g_cond, &g_lock);
        Job j = g_job[g_first];
        g_first = (g_first + 1) % JOBS, g_jobs--;
        g_showing = true;
        pthread_cond_broadcast(&g_cond);
        for (int i = 0; i < j.n; i++) {
            Pic *p = &g_pic[j.pic[i]];
            pthread_mutex_unlock(&g_lock);
            plat_sleep_until_ns(j.at[i]);
            const uint64_t off = plat_now_ns() - j.at[i];
            if (off > 2000000) g_late++;
            if (off > g_latest) g_latest = off;
            vk_render_lock();
            uint64_t seq = vk_pending_seq();
            test_shots();
            backend_present_window(&p->tex);
            p->seen = seq;
            vk_render_unlock();
            pthread_mutex_lock(&g_lock);
            p->busy = false;
            pthread_cond_broadcast(&g_cond);
        }
        g_showing = false;
        pthread_cond_broadcast(&g_cond);
    }
    return NULL;
}

// Every picture waiting has been shown (held: the caller holds the renderer, which the presenter's next picture waits
// for - let go of meanwhile)
static void drain_(bool held) {
    if (!g_thread) return;
    if (held) vk_render_unlock();
    const uint64_t t0 = plat_now_ns();
    pthread_mutex_lock(&g_lock);
    while (g_jobs || g_showing) pthread_cond_wait(&g_cond, &g_lock);
    pthread_mutex_unlock(&g_lock);
    g_blocked_ns += plat_now_ns() - t0;  // (idle, not work)
    if (held) vk_render_lock();
}
static void drain(void) { drain_(true); }

static void pic_wrap(Pic *p, VkFormat format, uint32_t w, uint32_t h) {
    TexBackend *b = &p->back;
    memset(b, 0, sizeof *b);
    b->image = p->image, b->mem = p->mem, b->format = format, b->base_type = VK_IMAGE_VIEW_TYPE_2D;
    b->width = w, b->height = h, b->depth = b->layers = b->levels = b->samples = 1;
    b->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    b->gpu_owned = b->uploaded = true;
    b->sx = b->sy = 1;
    b->refs = 1;
    // (its image is this file's: keep() gives it the game image's scale, and shown after the resolution, the shape or
    // HDR changed, the renderer took it for a stale render target and made it a new image - this one's freed twice,
    // or the new one shown: crashes in the graphics driver, at 120 fps, on changing those in the menu, 2026-12-18)
    b->owned = true;
    memset(&p->tex, 0, sizeof p->tex);
    p->tex.target = 1;  // NVN_TEXTURE_TARGET_2D
    p->tex.depth = p->tex.levels = 1;
    p->tex.backend = b;
    snprintf(p->tex.label, sizeof p->tex.label, "in-between frame");
}

// A free image for a picture of this size and format (all made again when that changes)
static int pic_free(VkFormat format, uint32_t w, uint32_t h) {
    if (g_npic && (g_pic_w != w || g_pic_h != h || g_pic_format != format)) {
        drain();
        extern void backend_forget_presented(void);
        backend_forget_presented();
        renderer_submit();
        vk_queue_lock();
        vkDeviceWaitIdle(g_vk.dev);
        vk_queue_unlock();
        for (int i = 0; i < g_npic; i++)
            vk_views_forget(&g_pic[i].back), vmaDestroyImage(g_vk.vma, g_pic[i].image, g_pic[i].mem), vk_world_free(g_pic[i].world);
        memset(g_pic, 0, sizeof g_pic);
        g_npic = 0;
    }
    g_pic_w = w, g_pic_h = h, g_pic_format = format;
    pthread_mutex_lock(&g_lock);
    int got = -1;
    for (;;) {
        for (int i = 0; i < g_npic && got < 0; i++) if (!g_pic[i].busy) got = i;
        if (got >= 0 || g_npic < PICS) break;
        vk_render_unlock();  // (the presenter needs the renderer to show one)
        const uint64_t t0 = plat_now_ns();
        pthread_cond_wait(&g_cond, &g_lock);
        pthread_mutex_unlock(&g_lock);
        g_blocked_ns += plat_now_ns() - t0;  // (idle, not work)
        vk_render_lock();
        pthread_mutex_lock(&g_lock);
    }
    if (got < 0) got = g_npic;
    Pic *p = &g_pic[got];
    p->busy = true;
    pthread_mutex_unlock(&g_lock);
    if (got < g_npic) return got;  // (the copy into it comes after the presenter's read of it on the same queue)
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
                            .imageType = VK_IMAGE_TYPE_2D, .format = format, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                     VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO, .flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT};
    if (vmaCreateImage(g_vk.vma, &ii, &ai, &p->image, &p->mem, NULL) != VK_SUCCESS) {
        ii.usage &= ~VK_IMAGE_USAGE_STORAGE_BIT;  // (a format without storage use)
        VK_CHECK(vmaCreateImage(g_vk.vma, &ii, &ai, &p->image, &p->mem, NULL));
    }
    pic_wrap(p, format, w, h);
    g_npic++;
    return got;
}

// The game's window texture as it is now, into a picture: its image's size, the game's size and scale, its HDR-ness
static void keep(NvnTexture *from, TexBackend *src, Pic *p) {
    VkCommandBuffer cb = vk_cmd();
    vk_end_pass();
    vk_full_barrier(cb);
    VkImageMemoryBarrier m = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_READ_BIT,
                              .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                              .newLayout = VK_IMAGE_LAYOUT_GENERAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                              .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = p->image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &m);
    const VkImageCopy r = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                           .extent = {src->width, src->height, 1}};
    vkCmdCopyImage(cb, src->image, VK_IMAGE_LAYOUT_GENERAL, p->image, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
    vk_full_barrier(cb);
    p->tex.width = from->width, p->tex.height = from->height, p->tex.format = from->format;
    p->back.sx = src->sx, p->back.sy = src->sy, p->back.hdr = src->hdr, p->back.scalable = src->scalable;
    if (!p->world) p->world = vk_world_new();
    vk_world_attach(&p->back, p->world);
}

// ------------------------------------------------------------------ when
static struct { uint64_t start, next_out, last; int vsyncs, odd; } g_clock;  // the last frame's time on the screen, the next picture's

// The refresh rate of the display the window is on, in thousandths of a Hz (device.c ui_run: SDL's displays are the
// event loop's to ask about; once a second, as the window can move and the desktop's settings change)
static _Atomic uint32_t g_display_mhz;
void fg_display_rate(SDL_Window *w) {
    static uint64_t next;
    const uint64_t now = SDL_GetTicksNS();
    if (now < next) return;
    next = now + 1000000000ull;
    const SDL_DisplayMode *m = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(w));
    if (!m || !(m->refresh_rate > 1)) return;
    const uint32_t mhz = m->refresh_rate_numerator > 0 && m->refresh_rate_denominator > 0
        ? (uint32_t)((uint64_t)m->refresh_rate_numerator * 1000 / (uint64_t)m->refresh_rate_denominator)
        : (uint32_t)lround((double)m->refresh_rate * 1000);
    if (mhz == g_display_mhz) return;
    LOG("[frames] the display shows %.2f pictures a second\n", mhz / 1000.0);
    g_display_mhz = mhz;
}

// As many as the computer has time for (Match display and Uncapped; a number chosen stays that number): a picture in
// between costs the graphics card about what the game's own frame does, and this thread the time it takes to record it
// again. Every half second: what the frames cost, so how many pictures fit in 85% of the time between two of them.
// More only once they've fit for a while, fewer at once - too many, and the game itself would slow down. And should the
// game's frames come slower than they do for a second all the same (the graphics card doesn't tell its time, or other
// programs want it too), fewer as well - not under 120: a stall that has nothing to do with this would take it to nothing.
static struct {
    uint32_t mhz;               // the most that fit (0: not known yet)
    uint32_t frames, again;     // of this half second: the game's frames, the pictures drawn in between
    uint64_t t0, render, gpu, again_ns;
    double again_ms;            // recording one picture, lately
    int more, slow, hold;       // half seconds: that more have fit, that the game was slow, before more are tried
    int slowed;                 // times it was slow (more are tried 10 s later, then 20, 40, ... up to 160)
} g_room;

static void room_measure(void) {
    const uint64_t now = plat_now_ns();
    if (++g_room.frames < 30 && g_room.t0) return;
    uint64_t render, gpu;
    const bool timed = vk_busy_ns(&render, &gpu);
    const uint32_t n = g_room.frames, vsyncs = g_clock.vsyncs ? (uint32_t)g_clock.vsyncs : 1;
    const double period = 1000.0 / 60 * vsyncs, took = (double)(now - g_room.t0) / 1e6 / n;
    if (g_room.again) g_room.again_ms = (double)g_room.again_ns / 1e6 / g_room.again;
    // (not loading; and with nothing drawn in between - fast-forward - only when that's for want of time)
    if (g_room.t0 && took < period * 1.5 && render > g_room.render && (g_room.again || (g_room.mhz && g_room.mhz < 85000))) {
        const double share = (double)g_room.again / n, budget = period * 0.85;  // (pictures drawn again, a frame)
        const double cpu = (double)(render - g_room.render) / 1e6 / n, card = (double)(gpu - g_room.gpu) / 1e6 / n;
        double fit = FPS_MOST / 60.0 * vsyncs;
        if (g_room.again_ms > 0) fit = fmin(fit, 1 + (budget - (cpu - share * g_room.again_ms)) / g_room.again_ms);
        if (timed && card > 0) fit = fmin(fit, budget / (card / (1 + share)));
        uint32_t mhz = fit < 1 ? 60000 / vsyncs : (uint32_t)(fit * 60000 / vsyncs);
        if (!g_room.mhz) g_room.mhz = mhz < 120000 ? mhz : 120000;
        const uint32_t was = g_room.mhz;
        if (g_room.hold > 0) g_room.hold--;
        g_room.slow = took > period * 1.05 ? g_room.slow + 1 : 0;
        const bool slow = g_room.slow >= 2 && was > 120000 && mhz > 120000;
        if (slow) {
            g_room.mhz = was - was / 4 > 120000 ? was - was / 4 : 120000;
            g_room.hold = 20 << g_room.slowed, g_room.slowed += g_room.slowed < 4, g_room.more = g_room.slow = 0;
        }
        else if (mhz < was - was / 14) g_room.mhz = mhz, g_room.more = 0;
        else if (mhz > was + was / 10 && !g_room.hold) {
            if (++g_room.more >= 3) g_room.mhz = mhz < was + was / 2 ? mhz : was + was / 2, g_room.more = 0;
        } else g_room.more = 0;
        static int said;
        if (g_room.mhz != was && said++ < 60)
            LOG("[frames] there's time for %u pictures a second (was %u): a frame of the game takes the graphics card %.1f ms, "
                "this thread %.1f ms and %.2f ms for each in between%s\n", g_room.mhz / 1000, was / 1000,
                timed ? card / (1 + share) : -1.0, cpu - share * g_room.again_ms, g_room.again_ms,
                slow ? "; the game's frames came late" : "");
    }
    g_room.frames = g_room.again = 0;
    g_room.again_ns = 0;
    g_room.t0 = now, g_room.render = render, g_room.gpu = gpu;
}

// The pictures kept for the presenter, two and a half frames' worth, take at most an eighth of the graphics memory
static uint32_t memory_mhz(uint32_t w, uint32_t h) {
    static uint64_t card;
    if (!card) {
        VkPhysicalDeviceMemoryProperties m;
        vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &m);
        card = 1;
        for (uint32_t i = 0; i < m.memoryHeapCount; i++)
            if (m.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT && m.memoryHeaps[i].size > card) card = m.memoryHeaps[i].size;
    }
    const double pics = (double)card / 8 / ((double)w * h * 8), a_frame = pics / 2.5;
    return a_frame * 60 > FPS_MOST ? FPS_MOST * 1000 : a_frame < 2 ? 120000 : (uint32_t)(a_frame * 60000);
}

// How many pictures a second, in thousandths (0: only the game's own). `automatic`: as many as fit
static uint32_t rate_wanted(const TexBackend *b, bool *automatic) {
    extern _Atomic int g_game_turbo;  // game.c: fast-forward (the game's frames come fast enough)
    static int env = -100;            // (test) LARECOMP_FRAMES=<n>: that many a second (-1, -2: settings.h FPS_*)
    if (env == -100) env = getenv("LARECOMP_FRAMES") ? atoi(getenv("LARECOMP_FRAMES")) : 0;
    const int fps = env ? env : g_settings.frame_rate;
    *automatic = fps < 0;
    if (g_game_turbo) return 0;
    if (fps >= 0) return fps > 60 ? (uint32_t)fps * 1000 : 0;
    const uint32_t display = g_display_mhz;
    // (V-Sync on: more than the display shows would only be thrown away)
    uint32_t r = fps == FPS_UNCAPPED && !g_settings.vsync ? FPS_MOST * 1000 : display;
    if (r > FPS_MOST * 1000) r = FPS_MOST * 1000;
    const uint32_t mem = memory_mhz(b->width, b->height);
    if (r > mem) r = mem;
    if (g_room.mhz && r > g_room.mhz) r = g_room.mhz;
    else if (!g_room.mhz && r > 120000) r = 120000;
    // (a 60 Hz display's 60.0 or 59.94 are the game's own; on again only with room to spare)
    return r < 61000 || (!atomic_load(&g_fg_noting) && g_room.mhz && g_room.mhz < 85000) ? 0 : r;
}

// When the frame that has just come is shown: `period` long, from start on
static uint64_t schedule(uint64_t now, uint64_t *period) {
    const uint64_t vsync = 1000000000ull / 60;
    int k = g_clock.last ? (int)((now - g_clock.last + vsync / 2) / vsync) : 1;
    g_clock.last = now;
    if (k < 1) k = 1;
    if (k > 3) k = g_clock.vsyncs ? g_clock.vsyncs : 1;  // (loading)
    // (a game changes between 30 and 60 now and then; a frame that's late or early once hasn't)
    if (k == g_clock.vsyncs) g_clock.odd = 0;
    else if (!g_clock.vsyncs || ++g_clock.odd >= 3) g_clock.vsyncs = k, g_clock.odd = 0;
    *period = vsync * (uint64_t)g_clock.vsyncs;
    const uint64_t margin = 3000000;
    uint64_t start = g_clock.start;
    static uint64_t spare = ~0ull;  // how early the frames have come lately, at least
    static int seen;
    if (start < now + margin / 2 || start > now + *period * 3 / 2) start = now + margin, spare = ~0ull, seen = 0, g_restarts++;
    else {
        if (start - now < spare) spare = start - now;
        if (++seen == 60) {  // (later than need be: nearer, a little at a time)
            if (spare > 2 * margin) start -= spare - margin > 500000 ? 500000 : spare - margin;
            spare = ~0ull, seen = 0;
        }
    }
    g_clock.start = start + *period;
    return start;
}

// ------------------------------------------------------------------ a frame of the game presented
static bool g_on;
static struct { uint32_t frames, pics, cuts; uint64_t ns; } g_stat;

// (device.c backend_present) The game's frame in its window texture w: shown here, with the pictures before it -
// false when the in-between frames are off (shown as before)
bool fg_present(NvnTexture *w) {
    bool automatic;
    TexBackend *wb = vk_tex(w, true);
    const uint32_t mhz = rate_wanted(wb, &automatic);
    if (automatic) room_measure();
    if (!mhz) {
        if (g_on) {
            g_on = false;
            atomic_store(&g_fg_noting, false);
            drain();
            fg_frame_next();
            LOG("[frames] in-between frames off\n");
        }
        return false;
    }
    if (!g_on) {  // (noted from the next frame on; this one as it is)
        g_on = true;
        atomic_store(&g_fg_noting, true);
        fg_frame_next();
        memset(&g_clock, 0, sizeof g_clock);
        LOG("[frames] %.5g pictures a second: the game's 60 and those in between%s\n", mhz / 1000.0,
            !automatic ? "" : g_settings.frame_rate == FPS_DISPLAY ? " (Match display)" : " (Uncapped)");
        if (!g_thread) {
            pthread_t t;
            g_thread = true;
            pthread_create(&t, NULL, presenter, NULL);
            pthread_detach(t);
        }
        return false;
    }
    const uint64_t now = plat_now_ns(), out = 1000000000000ull / mhz;
    uint64_t period, start = schedule(now, &period);
    // The pictures due while this frame is the latest, and how far along each is
    float t[PER_FRAME];
    Job j = {0};
    if (g_clock.next_out + out < start || g_clock.next_out > start + 2 * out) g_clock.next_out = start + out;
    while (g_clock.next_out <= start + period + out / 8 && j.n < PER_FRAME) {
        float at = g_clock.next_out > start ? (float)((double)(g_clock.next_out - start) / (double)period) : 0;
        t[j.n] = at > 0.99f ? 1.0f : at;
        j.at[j.n++] = g_clock.next_out;
        g_clock.next_out += out;
    }
    bool again = false;
    for (int i = 0; i < j.n; i++) again |= t[i] < 1;
    uint32_t paired = 0, ndraw = 0;
    const bool same = fg_frame_pair(&paired, &ndraw);  // (also when nothing's in between: the next frame's blend looks back
    const bool cut = again && !same;                   // two frames, at this one's pairs)
    if (cut) {  // (nothing in between: this frame as it is, once)
        if (j.n > 1) j.n = 1;
        if (j.n) t[0] = 1, j.at[0] = j.at[j.n - 1];
        if (ENV("LARECOMP_FRAMES_LOG")) {
            static int said;
            if (said++ < 60) LOG("[frames] frame not blended: %u of %u draws paired\n", paired, ndraw);
        }
    }
    for (int pass = 0; pass < 2; pass++)  // the game's own picture first: drawing it again goes over it
        for (int i = 0; i < j.n; i++) {
            if ((t[i] < 1) != (pass == 1)) continue;
            uint64_t t0 = plat_now_ns(), idle = vk_idle_ns();
            if (pass) fg_draw_again(t[i]);
            j.pic[i] = pic_free(wb->format, wb->width, wb->height);
            keep(w, wb, &g_pic[j.pic[i]]);
            if (pass) g_room.again++, g_room.again_ns += plat_now_ns() - t0 - (vk_idle_ns() - idle);
        }
    if (j.n) {
        renderer_submit();
        pthread_mutex_lock(&g_lock);
        while (g_jobs == JOBS) {
            pthread_mutex_unlock(&g_lock);
            drain();
            pthread_mutex_lock(&g_lock);
        }
        g_job[(g_first + g_jobs++) % JOBS] = j;
        pthread_cond_broadcast(&g_cond);
        pthread_mutex_unlock(&g_lock);
    }
    fg_frame_next();
    g_stat.frames++, g_stat.pics += (uint32_t)j.n, g_stat.cuts += cut, g_stat.ns += plat_now_ns() - now;
    if (g_stat.frames == 600) {
        LOG("[frames] %u pictures of %u frames (%u not blended), %.2f ms a frame; the last: %u draws, %u paired; %u late "
            "(the worst %.1f ms), %u out of step\n", g_stat.pics, g_stat.frames, g_stat.cuts, g_stat.ns / 600 / 1e6, ndraw,
            paired, atomic_exchange(&g_late, 0), (double)atomic_exchange(&g_latest, 0) / 1e6, atomic_exchange(&g_restarts, 0));
        memset(&g_stat, 0, sizeof g_stat);
    }
    return true;
}

RT_ON_RESET(fg_reset) {
    if (g_on) {
        g_on = false;
        atomic_store(&g_fg_noting, false);
        drain_(false);
        fg_frame_next();
    }
    memset(&g_clock, 0, sizeof g_clock);
}
