/* vkCreateFramebuffer with a counter: how many calls, and how many of them repeat a request
 * seen before (same render pass, size and views). One line about every 10 s in the client log.
 * It changes nothing for the game: the call goes to the server as before. */
#define _GNU_SOURCE
#include "vkb_client.h"
#include "gen/vkb_client_gen.h"

#include <pthread.h>
#include <stdint.h>
#include <time.h>

#define FB_SLOTS 65536u

static uint64_t fb_seen[FB_SLOTS];
static uint64_t fb_total, fb_repeat, fb_last_ns;
static pthread_mutex_t fb_lock = PTHREAD_MUTEX_INITIALIZER;

static uint64_t fb_key(const VkFramebufferCreateInfo *ci)
{
    uint64_t h = 1469598103934665603ull;
#define FB_MIX(v) h = (h ^ (uint64_t)(v)) * 1099511628211ull
    FB_MIX(ci->flags);
    FB_MIX(ci->renderPass);
    FB_MIX(ci->width);
    FB_MIX(ci->height);
    FB_MIX(ci->layers);
    FB_MIX(ci->attachmentCount);
    if (!(ci->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) && ci->pAttachments)
        for (uint32_t i = 0; i < ci->attachmentCount; i++) FB_MIX(ci->pAttachments[i]);
#undef FB_MIX
    return h | 1;
}

VKAPI_ATTR VkResult VKAPI_CALL vkb_ep_vkCreateFramebuffer(VkDevice device, const VkFramebufferCreateInfo *pCreateInfo,
                                                          const VkAllocationCallbacks *pAllocator, VkFramebuffer *pFramebuffer)
{
    uint64_t k = fb_key(pCreateInfo);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    uint64_t total = 0, repeat = 0;
    int say = 0;
    pthread_mutex_lock(&fb_lock);
    uint32_t i = (uint32_t)(k >> 7) & (FB_SLOTS - 1);
    int seen = 0;
    for (uint32_t n = 0; n < 64; n++, i = (i + 1) & (FB_SLOTS - 1)) {
        if (fb_seen[i] == k) { seen = 1; break; }
        if (!fb_seen[i]) { fb_seen[i] = k; break; }
    }
    fb_total++;
    if (seen) fb_repeat++;
    if (now - fb_last_ns > 10000000000ull) {
        fb_last_ns = now;
        say = 1;
        total = fb_total;
        repeat = fb_repeat;
    }
    pthread_mutex_unlock(&fb_lock);
    if (say)
        vkb_log_info_always("vkCreateFramebuffer: %llu calls so far, %llu of them repeat an earlier request",
                 (unsigned long long)total, (unsigned long long)repeat);
    return vkb_wire_vkCreateFramebuffer(device, pCreateInfo, pAllocator, pFramebuffer);
}
