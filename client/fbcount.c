/* Framebuffer cache. DXVK creates the same VkFramebuffer (same render pass, size and views) again and
 * again (about 99.9% of calls repeat an earlier request) and each call waits for the server. Here an
 * identical request is answered from a cache: the real framebuffer is shared by reference counting, and
 * after the game destroys the last reference it is kept (up to FB_IDLE_MAX) for the next identical request.
 * Entries are dropped for real when their image view or render pass is destroyed.
 * One line about every 10 s in the client log. */
#define _GNU_SOURCE
#include "vkb_client.h"
#include "gen/vkb_client_gen.h"

#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#define FB_MAX 1024
#define FB_ATT 16
#define FB_IDLE_MAX 256

struct fbe {
    int used, stale;
    uint32_t refs;
    VkDevice dev;
    VkFramebuffer fb;
    VkRenderPass rp;
    VkFramebufferCreateFlags flags;
    uint32_t w, h, layers, n;
    VkImageView v[FB_ATT];
    uint64_t tick;
};

static struct fbe fb_tab[FB_MAX];
static pthread_mutex_t fb_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t fb_tick, fb_calls, fb_reused, fb_created, fb_bypass, fb_last_ns;

static struct fbe *fb_find(VkDevice dev, const VkFramebufferCreateInfo *ci)
{
    for (int i = 0; i < FB_MAX; i++) {
        struct fbe *e = &fb_tab[i];
        if (!e->used || e->stale || e->dev != dev || e->rp != ci->renderPass || e->flags != ci->flags ||
            e->w != ci->width || e->h != ci->height || e->layers != ci->layers || e->n != ci->attachmentCount)
            continue;
        if (memcmp(e->v, ci->pAttachments, ci->attachmentCount * sizeof(VkImageView)) == 0) return e;
    }
    return NULL;
}

static void fb_stats(int force)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    uint64_t calls = 0, reused = 0, created = 0, bypass = 0, idle = 0;
    int say = 0;
    pthread_mutex_lock(&fb_lock);
    if (force || now - fb_last_ns > 10000000000ull) {
        fb_last_ns = now;
        say = 1;
        calls = fb_calls;
        reused = fb_reused;
        created = fb_created;
        bypass = fb_bypass;
        for (int i = 0; i < FB_MAX; i++)
            if (fb_tab[i].used && !fb_tab[i].stale && fb_tab[i].refs == 0) idle++;
    }
    pthread_mutex_unlock(&fb_lock);
    if (say)
        vkb_log_info_always("vkCreateFramebuffer: %llu calls so far, %llu answered from the cache, %llu created, %llu not cacheable, %llu kept idle",
                            (unsigned long long)calls, (unsigned long long)reused, (unsigned long long)created,
                            (unsigned long long)bypass, (unsigned long long)idle);
}

VkResult vkb_fb_create(VkDevice device, const VkFramebufferCreateInfo *ci, const VkAllocationCallbacks *pAllocator,
                       VkFramebuffer *pFramebuffer)
{
    int cacheable = ci->pNext == NULL && !(ci->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) && ci->pAttachments &&
                    ci->attachmentCount > 0 && ci->attachmentCount <= FB_ATT;
    pthread_mutex_lock(&fb_lock);
    fb_calls++;
    if (cacheable) {
        struct fbe *e = fb_find(device, ci);
        if (e) {
            e->refs++;
            e->tick = ++fb_tick;
            fb_reused++;
            *pFramebuffer = e->fb;
            pthread_mutex_unlock(&fb_lock);
            fb_stats(0);
            return VK_SUCCESS;
        }
    } else {
        fb_bypass++;
    }
    pthread_mutex_unlock(&fb_lock);

    VkResult r = vkb_wire_vkCreateFramebuffer(device, ci, pAllocator, pFramebuffer);

    if (r == VK_SUCCESS && cacheable) {
        pthread_mutex_lock(&fb_lock);
        fb_created++;
        struct fbe *slot = NULL;
        for (int i = 0; i < FB_MAX; i++)
            if (!fb_tab[i].used) { slot = &fb_tab[i]; break; }
        if (slot) {
            memset(slot, 0, sizeof(*slot));
            slot->used = 1;
            slot->refs = 1;
            slot->dev = device;
            slot->fb = *pFramebuffer;
            slot->rp = ci->renderPass;
            slot->flags = ci->flags;
            slot->w = ci->width;
            slot->h = ci->height;
            slot->layers = ci->layers;
            slot->n = ci->attachmentCount;
            memcpy(slot->v, ci->pAttachments, ci->attachmentCount * sizeof(VkImageView));
            slot->tick = ++fb_tick;
        } else {
            fb_bypass++;
        }
        pthread_mutex_unlock(&fb_lock);
    }
    fb_stats(0);
    return r;
}

void vkb_fb_destroy(VkDevice device, VkFramebuffer fb, const VkAllocationCallbacks *pAllocator)
{
    int pass = 1;
    VkFramebuffer kill = VK_NULL_HANDLE, trim = VK_NULL_HANDLE;
    pthread_mutex_lock(&fb_lock);
    for (int i = 0; i < FB_MAX; i++) {
        struct fbe *e = &fb_tab[i];
        if (!e->used || e->dev != device || e->fb != fb) continue;
        pass = 0;
        if (e->refs) e->refs--;
        if (e->refs == 0) {
            if (e->stale) {
                kill = e->fb;
                e->used = 0;
            } else {
                e->tick = ++fb_tick;
                int idle = 0;
                struct fbe *oldest = NULL;
                for (int j = 0; j < FB_MAX; j++) {
                    struct fbe *o = &fb_tab[j];
                    if (!o->used || o->stale || o->refs) continue;
                    idle++;
                    if (!oldest || o->tick < oldest->tick) oldest = o;
                }
                if (idle > FB_IDLE_MAX && oldest) {
                    trim = oldest->fb;
                    oldest->used = 0;
                }
            }
        }
        break;
    }
    pthread_mutex_unlock(&fb_lock);
    if (pass) {
        vkb_wire_vkDestroyFramebuffer(device, fb, pAllocator);
        return;
    }
    if (kill != VK_NULL_HANDLE) vkb_wire_vkDestroyFramebuffer(device, kill, NULL);
    if (trim != VK_NULL_HANDLE) vkb_wire_vkDestroyFramebuffer(device, trim, NULL);
}

/* kind 0: an image view is going away; kind 1: a render pass is going away. */
static void fb_drop(VkDevice device, int kind, VkImageView view, VkRenderPass rp)
{
    VkFramebuffer dead[FB_MAX];
    int nd = 0;
    pthread_mutex_lock(&fb_lock);
    for (int i = 0; i < FB_MAX; i++) {
        struct fbe *e = &fb_tab[i];
        if (!e->used || e->dev != device) continue;
        int hit = 0;
        if (kind == 1) {
            hit = e->rp == rp;
        } else {
            for (uint32_t k = 0; k < e->n; k++)
                if (e->v[k] == view) { hit = 1; break; }
        }
        if (!hit) continue;
        if (e->refs == 0) {
            dead[nd++] = e->fb;
            e->used = 0;
        } else {
            e->stale = 1;
        }
    }
    pthread_mutex_unlock(&fb_lock);
    for (int i = 0; i < nd; i++) vkb_wire_vkDestroyFramebuffer(device, dead[i], NULL);
}

void vkb_fb_view_gone(VkDevice device, VkImageView view)
{
    fb_drop(device, 0, view, VK_NULL_HANDLE);
}

void vkb_fb_rp_gone(VkDevice device, VkRenderPass rp)
{
    fb_drop(device, 1, VK_NULL_HANDLE, rp);
}
