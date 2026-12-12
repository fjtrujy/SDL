/*
  Simple DirectMedia Layer
  Copyright (C) 1997-2026 Sam Lantinga <slouken@libsdl.org>

  This software is provided 'as-is', without any express or implied
  warranty.  In no event will the authors be held liable for any damages
  arising from the use of this software.

  Permission is granted to anyone to use this software for any purpose,
  including commercial applications, and to alter it and redistribute it
  freely, subject to the following restrictions:

  1. The origin of this software must not be misrepresented; you must not
     claim that you wrote the original software. If you use this software
     in a product, an acknowledgment in the product documentation would be
     appreciated but is not required.
  2. Altered source versions must be plainly marked as such, and must not be
     misrepresented as being the original software.
  3. This notice may not be removed or altered from any source distribution.
*/
#include "../../SDL_internal.h"

#if SDL_VIDEO_RENDER_PSP

#include "../SDL_sysrender.h"
#include "SDL_hints.h"
#include "SDL_render_psp.h"

#include <sys/param.h>
#include <pspdisplay.h>
#include <pspgu.h>
#include <pspthreadman.h>
#include <psputils.h>
#include <vram.h>

#ifndef PSP_GPU_LIST_SIZE_BYTES
#define PSP_GPU_LIST_SIZE_BYTES (128 * 1024)
#endif

/* Leave room for FINISH and END. Reserve 64 GE words conservatively
 * for each draw, including texture, blend and scissor state. Clears also
 * reserve their in-list vertex storage.
 * The minimum capacity accommodates setup and a full-width fast clear. */
#define GPU_LIST_CACHE_ALIGNMENT 64u
#define GPU_LIST_STORAGE_BYTES ((PSP_GPU_LIST_SIZE_BYTES + GPU_LIST_CACHE_ALIGNMENT - 1) & ~(GPU_LIST_CACHE_ALIGNMENT - 1))
#define GPU_LIST_END_BYTES (2 * sizeof(uint32_t))
#define GPU_DRAW_BUDGET_BYTES (64 * sizeof(uint32_t))
SDL_COMPILE_TIME_ASSERT(psp_gpu_list_size, PSP_GPU_LIST_SIZE_BYTES >= 2048 && PSP_GPU_LIST_SIZE_BYTES % 16 == 0);
#define MAX_VERTICES 65535
/* Bound each detached arena and the number of submitted lists. Larger
 * arenas use synchronous completion, except after an unsuccessful fence. */
#define PSP_MAX_RETAINED_VERTEX_BYTES (256u * 1024u)
#define PSP_RETAINED_ARENAS 4
#define PSP_MAX_INFLIGHT_LISTS 4
#define PSP_MIN_LIST_SEGMENT_BYTES 2048u

typedef struct
{
    uint8_t shade; /**< GU_FLAT or GU_SMOOTH */
    SDL_BlendMode mode; /**< Current SDL blend mode. */
} PSP_BlendInfo;

typedef struct
{
    SDL_Rect viewport;
    SDL_Rect cliprect;
    SDL_bool cliprect_enabled;
    SDL_bool dirty;
    SDL_bool visible;
    int drawablew;
    int drawableh;
} PSP_DrawstateCache;

typedef struct
{
    const void *address;
    Uint32 width, height, pitch;
    int format, swizzled, filter;
    SDL_bool valid;
} PSP_TextureState;


typedef struct PSP_Texture PSP_Texture;

/* Only IDLE and SUBMITTED allow a new GU list to start. */
typedef enum
{
    PSP_LIST_IDLE,
    PSP_LIST_SUBMITTED,
    PSP_LIST_RECORDING,
    PSP_LIST_FENCE_FAILED,
    PSP_LIST_POISONED
} PSP_ListState;

typedef struct
{
    Uint8 guListStorage[GPU_LIST_STORAGE_BYTES + GPU_LIST_CACHE_ALIGNMENT - 1];
    void *guList;
    void *frontbuffer;               /**< main screen buffer */
    void *backbuffer;                /**< buffer presented to display */
    SDL_bool texture_enabled;
    PSP_BlendInfo blendInfo;         /**< current blend info */
    PSP_DrawstateCache drawstate;
    SDL_Texture *bound_target;
    SDL_bool target_dirty;
    SDL_bool screen_drawbuffer;
    size_t target_capacity;
    Uint64 texture_clock;
    Uint64 submission_id;
    uint8_t drawBufferFormat;        /**< GU_PSM_8888 or GU_PSM_5650 or GU_PSM_4444 */
    SDL_bool vsync;
    Uint8 draw_alpha;
    void *modulation_vertices;   /**< Lazily allocated, owned until GE synchronization. */
    size_t modulation_used;
    SDL_bool queue_failed;
    PSP_ListState list_state;
    /* The first retained_count slots are GPU-owned. Other slots hold
     * reusable CPU allocations; SDL owns the separate active arena. */
    void *retained_vertices[PSP_RETAINED_ARENAS];
    size_t retained_allocation[PSP_RETAINED_ARENAS];
    unsigned int retained_count;
    unsigned int list_count;
    size_t next_list_offset; /**< Aligned start of the active or next segment. */
    size_t list_capacity;   /**< Bytes remaining at the active segment start. */
    PSP_Texture *retired_textures;
} PSP_RenderData;

typedef enum
{
    PSP_TEXTURE_RAM_LINEAR,
    PSP_TEXTURE_RAM_SWIZZLED,
    PSP_TEXTURE_VRAM_LINEAR,
    PSP_TEXTURE_VRAM_SWIZZLED
} PSP_TextureStorage;

struct PSP_Texture
{
    void *data;              /**< Sole owned allocation, in the layout described by storage. */
    PSP_TextureStorage storage;
    Uint64 last_used;
    Uint64 last_submission;
    SDL_bool locked;
    uint32_t textureWidth;   /**< Texture width (power of two). */
    uint32_t textureHeight;  /**< Texture height (power of two). */
    uint32_t width;          /**< Image width. */
    uint32_t height;         /**< Image height. */
    uint32_t pitch;          /**< Image pitch. */
    uint32_t swizzledWidth;  /**< Swizzled image width. */
    uint32_t swizzledHeight; /**< Swizzled image height. */
    uint32_t swizzledPitch;  /**< Swizzled image pitch. */
    uint32_t size;           /**< Image size in bytes. */
    uint32_t swizzledSize;   /**< Swizzled image size in bytes. */
    uint8_t format;          /**< Image format - one of ::pgePixelFormat. */
    uint8_t filter;          /**< Image filter - one of GU_NEAREST or GU_LINEAR. */
    PSP_Texture *retired_next;
};

typedef struct
{
    float x, y, z;
} __attribute__((packed)) VertV;

typedef struct
{
    uint32_t col;
    float x, y, z;
} __attribute__((packed)) VertCV;

typedef struct
{
    float u, v;
    uint32_t col;
    float x, y, z;
} __attribute__((packed)) VertTCV;

typedef struct
{
    float u, v;
    float x, y, z;
} __attribute__((packed, aligned(4))) VertTV;

SDL_COMPILE_TIME_ASSERT(psp_sprite_vertex_size, sizeof(VertTV) == 5 * sizeof(float));

/* SDL_DestroyTexture is void and the SDL core frees the texture object
 * even if its GE fence fails. Keep the independent backend allocation
 * alive without allocating a new retirement node. */
static void releaseRetiredTexture(PSP_Texture *texture)
{
    if (texture->storage == PSP_TEXTURE_VRAM_LINEAR ||
        texture->storage == PSP_TEXTURE_VRAM_SWIZZLED) {
        vfree(texture->data);
    } else {
        SDL_free(texture->data);
    }
    SDL_free(texture);
}

/* Drain submitted segments at an actual resource boundary.
 * Each retained arena remains GPU-owned until a successful fence. */
static int waitPendingGPUList(PSP_RenderData *data)
{
    if (data->list_state == PSP_LIST_RECORDING || data->list_state == PSP_LIST_POISONED) {
        return SDL_SetError("PSP GU list has no trustworthy completion boundary");
    }
    if (data->list_state == PSP_LIST_SUBMITTED || data->list_state == PSP_LIST_FENCE_FAILED) {
        if (sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE) < 0) {
            data->list_state = PSP_LIST_FENCE_FAILED;
            return SDL_SetError("Couldn't retire PSP GPU list");
        }
        data->list_state = PSP_LIST_IDLE;
        data->modulation_used = 0;
        data->retained_count = 0;
        data->list_count = 0;
        data->next_list_offset = 0;
        while (data->retired_textures) {
            PSP_Texture *texture = data->retired_textures;
            data->retired_textures = texture->retired_next;
            releaseRetiredTexture(texture);
        }
    }
    return 0;
}


/* SDL2 ignores a failed command flush before target changes, readback
 * and presentation. Reject the dependent operation rather than expose
 * incomplete output or swap a partially rendered frame. Retire any
 * failed submission before allowing a subsequent operation to retry. */
static int checkQueueCompletion(PSP_RenderData *data)
{
    if (waitPendingGPUList(data) < 0) {
        return -1;
    }
    if (data->queue_failed) {
        data->queue_failed = SDL_FALSE;
        return SDL_SetError("Previous PSP render queue failed");
    }
    return 0;
}

int SDL_PSP_RenderGetProp(SDL_Renderer *r, enum SDL_PSP_RenderProps which, void **out)
{
    PSP_RenderData *rd;
    if (!r || !r->driverdata || !out) {
        return SDL_InvalidParamError("PSP framebuffer query");
    }
    rd = r->driverdata;
    if (checkQueueCompletion(rd) < 0) {
        return -1;
    }
    switch (which) {
    case SDL_PSP_RENDERPROPS_FRONTBUFFER:
        *out = rd->frontbuffer;
        return 0;
    case SDL_PSP_RENDERPROPS_BACKBUFFER:
        *out = rd->backbuffer;
        return 0;
    }
    return SDL_InvalidParamError("which");
}

/* PRIVATE METHODS */
static inline unsigned int getMemorySize(unsigned int width, unsigned int height, unsigned int psm)
{
    switch (psm) {
    case GU_PSM_T4:
        return (width * height) >> 1;

    case GU_PSM_T8:
        return width * height;

    case GU_PSM_5650:
    case GU_PSM_5551:
    case GU_PSM_4444:
    case GU_PSM_T16:
        return 2 * width * height;

    case GU_PSM_8888:
    case GU_PSM_T32:
        return 4 * width * height;

    default:
        return 0;
    }
}

static inline int pixelFormatToPSPFMT(Uint32 format)
{
    switch (format) {
    case SDL_PIXELFORMAT_BGR565:
        return GU_PSM_5650;
    case SDL_PIXELFORMAT_ABGR1555:
        return GU_PSM_5551;
    case SDL_PIXELFORMAT_ABGR4444:
        return GU_PSM_4444;
    case SDL_PIXELFORMAT_ABGR8888:
        return GU_PSM_8888;
    default:
        return GU_PSM_8888;
    }
}

static inline int calculatePitchForTextureFormat(int width, int format)
{
    switch (format) {
    case GU_PSM_5650:
    case GU_PSM_5551:
    case GU_PSM_4444:
        return (width + 7) & ~7;
    case GU_PSM_8888:
        return (width + 3) & ~3;
    default:
        return width;
    }
}

static inline int calculatePitchForTextureFormatAndAccess(int width, int format, int access)
{
    if (access == SDL_TEXTUREACCESS_TARGET) {
        // Round up to 64 bytes because it is required to be used by sceGuDrawBufferList
        return (width + 63) & ~63;
    } else {
        return calculatePitchForTextureFormat(width, format);
    }
}

static inline int calculateHeightForSwizzledTexture(int height, int format)
{
    switch (format) {
    case GU_PSM_5650:
    case GU_PSM_5551:
    case GU_PSM_4444:
        return (height + 15) & ~15;
    case GU_PSM_8888:
        return (height + 7) & ~7;
    default:
        return height;
    }
}

/* Return next power of 2 */
static inline int calculateNextPow2(int value)
{
    int i = 1;
    while (i < value) {
        i <<= 1;
    }
    return i;
}

static inline uint8_t currentDrawBufferFormat(SDL_Renderer *renderer)
{
    PSP_RenderData *data = (PSP_RenderData *)renderer->driverdata;
    if (renderer->target) {
        SDL_Texture *texture = (SDL_Texture *)renderer->target;
        PSP_Texture *psp_tex = (PSP_Texture *)texture->driverdata;
        return psp_tex->format;
    } else {
        return data->drawBufferFormat;
    }
}

static inline int spriteSliceWidth(SDL_Renderer *renderer)
{
    /* Each horizontal slice spans up to 128 bytes of framebuffer. */
    return currentDrawBufferFormat(renderer) == GU_PSM_8888 ? 32 : 64;
}

static void fillSpriteVertices(VertTV *verts, size_t slices, int sliceWidth,
                               const SDL_Rect *src, const SDL_FRect *dst)
{
    size_t i;
    float x = dst->x;
    float u = (float)src->x;
    const float ratio = slices > 1 ? (float)src->w / dst->w : 0.0f;

    for (i = 0; i < slices; ++i, verts += 2) {
        const SDL_bool last = i == slices - 1;
        const float offset = (float)(i + 1) * sliceWidth;
        const float nextX = last ? dst->x + dst->w : dst->x + offset;
        const float nextU = last ? (float)(src->x + src->w) : src->x + offset * ratio;
        verts[0].x = x;
        verts[0].y = dst->y;
        verts[0].z = 0.0f;
        verts[0].u = u;
        verts[0].v = (float)src->y;
        verts[1].x = nextX;
        verts[1].y = dst->y + dst->h;
        verts[1].z = 0.0f;
        verts[1].u = nextU;
        verts[1].v = (float)(src->y + src->h);
        x = nextX;
        u = nextU;
    }
}

/* Swizzle tiles are 16 bytes wide and 8 rows high for all formats. */
static inline void swizzle(const PSP_Texture *psp_tex, void *swizzledData)
{
    uint32_t i, j, verticalSlice, dstOffset;
    uint32_t *src, *dst, *srcBlock, *dstBlock;
    uint32_t srcWidth = psp_tex->pitch >> 2;
    uint32_t dstWidth = psp_tex->swizzledPitch >> 2;
    uint32_t srcWidthBlocks = srcWidth >> 2;
    uint8_t blockSizeBytes = 16; // 4 pixels of 32 bits

    dst = (uint32_t *)swizzledData;
    for (j = 0; j < psp_tex->height; j++) {
        src = (uint32_t *)psp_tex->data + j * srcWidth;
        verticalSlice = (((j >> 3) << 3) * dstWidth) + ((j % 8) << 2);
        for (i = 0; i < srcWidthBlocks; i++) {
            srcBlock = src + (i << 2);
            dstOffset = verticalSlice + (i << 5);
            dstBlock = dst + dstOffset;
            memcpy(dstBlock, srcBlock, blockSizeBytes);
        }
    }
}

static inline void unswizzle(const PSP_Texture *psp_tex, void *linearData)
{
    uint32_t i, j, verticalSlice, srcOffset;
    uint32_t *src, *dst, *srcBlock, *dstBlock;
    uint32_t srcWidth = psp_tex->swizzledPitch >> 2;
    uint32_t dstWidth = psp_tex->pitch >> 2;
    uint32_t dstWidthBlocks = dstWidth >> 2;
    uint8_t blockSizeBytes = 16; // 4 pixels of 32 bits

    src = (uint32_t *)psp_tex->data;
    for (j = 0; j < psp_tex->height; j++) {
        dst = (uint32_t *)linearData + j * dstWidth;
        verticalSlice = (((j >> 3) << 3) * srcWidth) + ((j % 8) << 2);
        for (i = 0; i < dstWidthBlocks; i++) {
            dstBlock = dst + (i << 2);
            srcOffset = verticalSlice + (i << 5);
            srcBlock = src + srcOffset;
            memcpy(dstBlock, srcBlock, blockSizeBytes);
        }
    }
}

static SDL_bool textureInVRAM(const PSP_Texture *psp_tex)
{
    return psp_tex->storage == PSP_TEXTURE_VRAM_LINEAR ||
           psp_tex->storage == PSP_TEXTURE_VRAM_SWIZZLED;
}

static SDL_bool textureIsSwizzled(const PSP_Texture *psp_tex)
{
    return psp_tex->storage == PSP_TEXTURE_RAM_SWIZZLED ||
           psp_tex->storage == PSP_TEXTURE_VRAM_SWIZZLED;
}

static void touchTexture(PSP_RenderData *data, PSP_Texture *psp_tex)
{
    psp_tex->last_used = ++data->texture_clock;
}

/* Preserve the layout when moving an idle texture out of VRAM. */
static int evictTexture(PSP_Texture *psp_tex)
{
    const SDL_bool swizzled = textureIsSwizzled(psp_tex);
    const size_t size = swizzled ? psp_tex->swizzledSize : psp_tex->size;
    void *ram = SDL_malloc(size);
    if (!ram) {
        return SDL_OutOfMemory();
    }
    sceKernelDcacheInvalidateRange(psp_tex->data, size);
    SDL_memcpy(ram, psp_tex->data, size);
    sceKernelDcacheWritebackRange(ram, size);
    vfree(psp_tex->data);
    psp_tex->data = ram;
    psp_tex->storage = swizzled ? PSP_TEXTURE_RAM_SWIZZLED : PSP_TEXTURE_RAM_LINEAR;
    return 0;
}

/* Optional promotions never evict. Mandatory target allocation may evict
 * after the command queue is synchronized. Prefer non-target victims,
 * then the least recently used idle target. The current target is last. */
static int makeTargetResident(SDL_Renderer *renderer, SDL_Texture *texture)
{
    PSP_RenderData *data = renderer->driverdata;
    PSP_Texture *psp_tex = texture->driverdata;
    void *vram;

    if (textureInVRAM(psp_tex)) {
        return 0;
    }
    while (vlargestblock() < psp_tex->size) {
        SDL_Texture *candidate;
        SDL_Texture *victim = NULL;
        int best_priority = 3;
        for (candidate = renderer->textures; candidate; candidate = candidate->next) {
            PSP_Texture *other = candidate->driverdata;
            int priority;
            if (candidate == texture || !other || !textureInVRAM(other) || other->locked) {
                continue;
            }
            priority = candidate == data->bound_target ? 2 : (candidate->access == SDL_TEXTUREACCESS_TARGET ? 1 : 0);
            if (!victim || priority < best_priority ||
                (priority == best_priority && other->last_used < ((PSP_Texture *)victim->driverdata)->last_used)) {
                victim = candidate;
                best_priority = priority;
            }
        }
        if (!victim || evictTexture(victim->driverdata) < 0) {
            return SDL_OutOfMemory();
        }
    }
    vram = vramalloc(psp_tex->size);
    if (!vram) {
        return SDL_OutOfMemory();
    }
    SDL_memcpy(vram, psp_tex->data, psp_tex->size);
    sceKernelDcacheWritebackRange(vram, psp_tex->size);
    SDL_free(psp_tex->data);
    psp_tex->data = vram;
    psp_tex->storage = PSP_TEXTURE_VRAM_LINEAR;
    return 0;
}

static inline void prepareTextureForUpload(SDL_Renderer *renderer, SDL_Texture *texture)
{
    PSP_RenderData *data = renderer->driverdata;
    PSP_Texture *psp_tex = (PSP_Texture *)texture->driverdata;
    void *vram;
    SDL_bool swizzled;
    size_t size;

    touchTexture(data, psp_tex);
    /* Attempt promotion only once per retirement epoch. A failed first
     * attempt may leave RAM referenced by a pending GE draw; never retry
     * while such a draw can still be in flight. */
    if (psp_tex->last_submission == data->submission_id) {
        return;
    }
    psp_tex->last_submission = data->submission_id;
    if (textureInVRAM(psp_tex) || psp_tex->locked ||
        texture->access == SDL_TEXTUREACCESS_TARGET) {
        return;
    }

    swizzled = texture->access == SDL_TEXTUREACCESS_STATIC &&
               psp_tex->swizzledPitch >= psp_tex->pitch;
    size = swizzled ? psp_tex->swizzledSize : psp_tex->size;
    vram = vramalloc(size);
    if (!vram) {
        return;
    }

    if (swizzled && !textureIsSwizzled(psp_tex)) {
        swizzle(psp_tex, vram);
    } else {
        SDL_memcpy(vram, psp_tex->data, size);
    }
    sceKernelDcacheWritebackRange(vram, size);
    SDL_free(psp_tex->data);
    psp_tex->data = vram;
    psp_tex->storage = swizzled ? PSP_TEXTURE_VRAM_SWIZZLED : PSP_TEXTURE_VRAM_LINEAR;
}

static inline int prepareTextureForDownload(SDL_Texture *texture)
{
    PSP_Texture *psp_tex = (PSP_Texture *)texture->driverdata;
    void *linearData;

    if (!textureIsSwizzled(psp_tex)) {
        if (texture->access == SDL_TEXTUREACCESS_TARGET && textureInVRAM(psp_tex)) {
            sceKernelDcacheInvalidateRange(psp_tex->data, psp_tex->size);
        }
        return 0;
    }

    linearData = SDL_malloc(psp_tex->size);
    if (!linearData) {
        return SDL_OutOfMemory();
    }

    if (textureInVRAM(psp_tex)) {
        sceKernelDcacheInvalidateRange(psp_tex->data, psp_tex->swizzledSize);
    }
    unswizzle(psp_tex, linearData);
    if (textureInVRAM(psp_tex)) {
        vfree(psp_tex->data);
    } else {
        SDL_free(psp_tex->data);
    }
    psp_tex->data = linearData;
    psp_tex->storage = PSP_TEXTURE_RAM_LINEAR;
    /* linearData was just written by the CPU; do not invalidate it. */
    return 0;
}

static int startGPUList(PSP_RenderData *data)
{
    if (data->list_state > PSP_LIST_SUBMITTED) {
        return SDL_SetError("PSP GU list has no trustworthy start boundary");
    }
    if (data->list_state == PSP_LIST_SUBMITTED &&
        (data->list_count >= PSP_MAX_INFLIGHT_LISTS ||
         data->next_list_offset > PSP_GPU_LIST_SIZE_BYTES - PSP_MIN_LIST_SEGMENT_BYTES)) {
        if (waitPendingGPUList(data) < 0) {
            return -1;
        }
    }
    data->list_capacity = PSP_GPU_LIST_SIZE_BYTES - data->next_list_offset;
    if (sceGuStart(GU_DIRECT, (Uint8 *)data->guList + data->next_list_offset) < 0) {
        return SDL_SetError("Couldn't start PSP GPU list");
    }
    ++data->list_count;
    data->list_state = PSP_LIST_RECORDING;
    return 0;
}

/* Finish may fail after emitting END but before restoring GU's parent
 * context. Do not retry Finish, or start a new list, in that state. */
static int finishGPUList(PSP_RenderData *data)
{
    int bytes;
    SDL_assert(data->list_state == PSP_LIST_RECORDING);
    bytes = sceGuFinish();
    if (bytes < 0) {
        data->list_state = PSP_LIST_POISONED;
        return SDL_SetError("Couldn't finish PSP GPU list");
    }
    data->list_state = PSP_LIST_SUBMITTED;
    if ((size_t)bytes > data->list_capacity) {
        data->next_list_offset = PSP_GPU_LIST_SIZE_BYTES;
        return SDL_SetError("PSP GPU list exceeded its capacity");
    }
    data->next_list_offset += ((size_t)bytes + GPU_LIST_CACHE_ALIGNMENT - 1) & ~(size_t)(GPU_LIST_CACHE_ALIGNMENT - 1);
    return 0;
}

static int finishAndSyncGPUList(PSP_RenderData *data)
{
    int rc = finishGPUList(data);
    if (data->list_state == PSP_LIST_SUBMITTED && waitPendingGPUList(data) < 0) {
        return -1;
    }
    return rc;
}


/* GU_DIRECT writes commands as they are emitted. Check before writing,
 * not after sceGuFinish(), which is too late to prevent an overrun. */
static int reserveGPUListSpace(PSP_RenderData *data, size_t bytes)
{
    size_t used = (size_t)sceGuCheckList();
    size_t capacity = data->list_capacity;

    if (used <= capacity && bytes + GPU_LIST_END_BYTES <= capacity - used) {
        return 0;
    }
    if (finishAndSyncGPUList(data) < 0 || startGPUList(data) < 0) {
        return -1;
    }
    used = (size_t)sceGuCheckList();
    capacity = data->list_capacity;
    if (used > capacity || bytes + GPU_LIST_END_BYTES > capacity - used) {
        finishAndSyncGPUList(data);
        return SDL_SetError("PSP GPU list too small for a render command");
    }
    return 0;
}

static inline void setShadeModel(PSP_RenderData *data, uint8_t shade)
{
    if (data->blendInfo.shade != shade) {
        sceGuShadeModel(shade);
        data->blendInfo.shade = shade;
    }
}

static inline void setBlendMode(PSP_RenderData *data, SDL_BlendMode blendMode)
{
    if (data->blendInfo.mode == blendMode) {
        return;
    }

    /* The GE blend unit updates RGB, not stencil-backed alpha.
     * Handle one-bit render-target alpha separately at submission. */
    switch (blendMode) {
    case SDL_BLENDMODE_NONE:
        sceGuDisable(GU_BLEND);
        break;
    case SDL_BLENDMODE_BLEND:
        sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
        sceGuEnable(GU_BLEND);
        break;
    case SDL_BLENDMODE_ADD:
        sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_FIX, 0, 0x00FFFFFF);
        sceGuEnable(GU_BLEND);
        break;
    case SDL_BLENDMODE_MOD:
        sceGuBlendFunc(GU_ADD, GU_FIX, GU_OTHER_COLOR, 0, 0);
        sceGuEnable(GU_BLEND);
        break;
    case SDL_BLENDMODE_MUL:
        sceGuBlendFunc(GU_ADD, GU_OTHER_COLOR, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
        sceGuEnable(GU_BLEND);
        break;
    default:
        SDL_assert(!"Unsupported PSP blend mode");
        return;
    }
    data->blendInfo.mode = blendMode;
}

static void PSP_WindowEvent(SDL_Renderer *renderer, const SDL_WindowEvent *event)
{
}

static SDL_bool PSP_SupportsBlendMode(SDL_Renderer *renderer, SDL_BlendMode blendMode)
{
    switch (blendMode) {
    case SDL_BLENDMODE_NONE:
    case SDL_BLENDMODE_BLEND:
    case SDL_BLENDMODE_ADD:
    case SDL_BLENDMODE_MOD:
    case SDL_BLENDMODE_MUL:
        return SDL_TRUE;
    default:
        return SDL_FALSE;
    }
}

static int PSP_CreateTexture(SDL_Renderer *renderer, SDL_Texture *texture)
{
    PSP_RenderData *data = renderer->driverdata;
    PSP_Texture *psp_tex = (PSP_Texture *)SDL_calloc(1, sizeof(PSP_Texture));

    if (!psp_tex) {
        return SDL_OutOfMemory();
    }

    psp_tex->format = pixelFormatToPSPFMT(texture->format);
    psp_tex->textureWidth = calculateNextPow2(texture->w);
    psp_tex->textureHeight = calculateNextPow2(texture->h);
    psp_tex->width = calculatePitchForTextureFormatAndAccess(texture->w, psp_tex->format, texture->access);
    psp_tex->height = texture->h;
    psp_tex->pitch = psp_tex->width * SDL_BYTESPERPIXEL(texture->format);
    psp_tex->swizzledWidth = psp_tex->textureWidth;
    psp_tex->swizzledHeight = calculateHeightForSwizzledTexture(texture->h, psp_tex->format);
    psp_tex->swizzledPitch = psp_tex->swizzledWidth * SDL_BYTESPERPIXEL(texture->format);
    psp_tex->size = getMemorySize(psp_tex->width, psp_tex->height, psp_tex->format);
    psp_tex->swizzledSize = getMemorySize(psp_tex->swizzledWidth, psp_tex->swizzledHeight, psp_tex->format);

    if (texture->access == SDL_TEXTUREACCESS_TARGET && psp_tex->size > data->target_capacity) {
        SDL_free(psp_tex);
        return SDL_SetError("PSP render target cannot fit in VRAM");
    }

    if (texture->access != SDL_TEXTUREACCESS_STATIC) {
        psp_tex->storage = PSP_TEXTURE_VRAM_LINEAR;
        psp_tex->data = vramalloc(psp_tex->size);
        if (psp_tex->data) {
            sceKernelDcacheInvalidateRange(psp_tex->data, psp_tex->size);
        }
    }
    if (!psp_tex->data) {
        psp_tex->storage = PSP_TEXTURE_RAM_LINEAR;
        psp_tex->data = SDL_calloc(1, psp_tex->size);
        if (!psp_tex->data) {
            SDL_free(psp_tex);
            return SDL_OutOfMemory();
        }
        sceKernelDcacheWritebackRange(psp_tex->data, psp_tex->size);
    }
    touchTexture(data, psp_tex);
    texture->driverdata = psp_tex;

    return 0;
}

static int PSP_LockTexture(SDL_Renderer *renderer, SDL_Texture *texture,
                           const SDL_Rect *rect, void **pixels, int *pitch)
{
    PSP_Texture *psp_tex = (PSP_Texture *)texture->driverdata;

    if (checkQueueCompletion(renderer->driverdata) < 0) {
        return -1;
    }

    // How a pointer to the texture data is returned it need to be unswizzled before it can be used
    if (prepareTextureForDownload(texture) < 0) {
        return -1;
    }

    *pixels =
        (void *)((Uint8 *)psp_tex->data + rect->y * psp_tex->pitch +
                 rect->x * SDL_BYTESPERPIXEL(texture->format));
    *pitch = psp_tex->pitch;
    psp_tex->locked = SDL_TRUE;

    return 0;
}

static void PSP_UnlockTexture(SDL_Renderer *renderer, SDL_Texture *texture)
{
    PSP_Texture *psp_tex = (PSP_Texture *)texture->driverdata;

    sceKernelDcacheWritebackRange(psp_tex->data, psp_tex->size);
    psp_tex->locked = SDL_FALSE;
}

static int PSP_UpdateTexture(SDL_Renderer *renderer, SDL_Texture *texture,
                             const SDL_Rect *rect, const void *pixels, int pitch)
{
    const Uint8 *src;
    Uint8 *dst;
    int row, length, dpitch;
    src = pixels;

    if (PSP_LockTexture(renderer, texture, rect, (void **)&dst, &dpitch) < 0) {
        return -1;
    }
    length = rect->w * SDL_BYTESPERPIXEL(texture->format);
    if (length == pitch && length == dpitch) {
        SDL_memcpy(dst, src, length * rect->h);
    } else {
        for (row = 0; row < rect->h; ++row) {
            SDL_memcpy(dst, src, length);
            src += pitch;
            dst += dpitch;
        }
    }

    PSP_UnlockTexture(renderer, texture);

    return 0;
}

static void PSP_SetTextureScaleMode(SDL_Renderer *renderer, SDL_Texture *texture, SDL_ScaleMode scaleMode)
{
    PSP_Texture *psp_tex = (PSP_Texture *)texture->driverdata;
    /*
     set texture filtering according to scaleMode
     suported hint values are nearest (0, default) or linear (1)
     GU scale mode is either GU_NEAREST (good for tile-map)
     or GU_LINEAR (good for scaling)
     */
    uint32_t guScaleMode = (scaleMode == SDL_ScaleModeNearest
                                ? GU_NEAREST
                                : GU_LINEAR);
    psp_tex->filter = guScaleMode;
}

/* Change the logical target immediately, but emit framebuffer state in
 * the next render list. Resident storage can remain referenced by earlier
 * submitted segments; GE execution order preserves the dependency. */
static void selectRenderTarget(PSP_RenderData *data, SDL_Texture *texture)
{
    if (texture) {
        PSP_Texture *psp_tex = (PSP_Texture *)texture->driverdata;
        data->drawstate.drawablew = texture->w;
        data->drawstate.drawableh = texture->h;
        touchTexture(data, psp_tex);
    } else {
        data->drawstate.drawablew = PSP_SCREEN_WIDTH;
        data->drawstate.drawableh = PSP_SCREEN_HEIGHT;
    }
    data->drawstate.dirty = SDL_TRUE;
    data->bound_target = texture;
    data->target_dirty = SDL_TRUE;
}

static void emitRenderTarget(PSP_RenderData *data, SDL_Texture *texture)
{
    /* sceGuDrawBuffer also updates the GU clear format. DrawBufferList
     * alone would leave sceGuClear using the wrong pixel format. */
    if (texture) {
        PSP_Texture *psp_tex = (PSP_Texture *)texture->driverdata;
        sceGuDrawBuffer(psp_tex->format, vrelptr(psp_tex->data), psp_tex->width);
    } else {
        sceGuDrawBuffer(data->drawBufferFormat, vrelptr(data->frontbuffer), PSP_FRAME_BUFFER_WIDTH);
    }
    data->screen_drawbuffer = texture == NULL;
}

static int PSP_SetRenderTarget(SDL_Renderer *renderer, SDL_Texture *texture)
{
    PSP_RenderData *data = renderer->driverdata;
    SDL_Texture *previous = data->bound_target;

    /* A resident target change only updates logical state. The previous
     * list owns its storage until the next fence. Migration and recovery
     * from a failed queue, however, require completed GPU work. */
    if (data->queue_failed || data->list_state > PSP_LIST_SUBMITTED ||
        (texture && !textureInVRAM(texture->driverdata))) {
        if (checkQueueCompletion(data) < 0) {
            renderer->target = previous;
            return -1;
        }
    }

    if (texture && makeTargetResident(renderer, texture) < 0) {
        /* SDL has already assigned renderer->target. Restore the actual
         * binding on failure, including when the old target was evicted. */
        if (previous && !textureInVRAM(previous->driverdata)) {
            if (makeTargetResident(renderer, previous) < 0) {
                /* If even recovery allocation fails, the screen is the
                 * only target whose storage is guaranteed to remain valid. */
                previous = NULL;
                renderer->viewport = renderer->viewport_backup;
                renderer->clip_rect = renderer->clip_rect_backup;
                renderer->clipping_enabled = renderer->clipping_enabled_backup;
                renderer->scale = renderer->scale_backup;
                renderer->logical_w = renderer->logical_w_backup;
                renderer->logical_h = renderer->logical_h_backup;
            }
            /* Even successful rollback may have relocated the old target. */
            selectRenderTarget(data, previous);
        }
        renderer->target = previous;
        return SDL_OutOfMemory();
    }
    selectRenderTarget(data, texture);
    return 0;
}

static int PSP_QueueSetViewport(SDL_Renderer *renderer, SDL_RenderCommand *cmd)
{
    return 0; /* nothing to do in this backend. */
}

SDL_FORCE_INLINE void *allocateVertices(SDL_Renderer *renderer, size_t count, size_t stride, size_t *offset)
{
    size_t bytes;
    /* SDL_AllocateRenderVertices grows its backing buffer by doubling.
     * Reserve alignment space and bound the count before multiplication.
     * All callers use a constant, nonzero vertex stride, so the division
     * is folded at compile time. */
    const size_t limit = SDL_SIZE_MAX / 2 + 1 - 4;
    if (count > limit / stride) {
        SDL_OutOfMemory();
        return NULL;
    }
    bytes = count * stride;
    if (renderer->vertex_data_used > limit - bytes) {
        SDL_OutOfMemory();
        return NULL;
    }
    /* Match the core allocator when the arena has room; let SDL handle growth. */
    if (renderer->vertex_data_allocation >= renderer->vertex_data_used + bytes + 4) {
        const size_t aligned = (renderer->vertex_data_used + 3) & ~(size_t)3;
        if (offset) {
            *offset = aligned;
        }
        renderer->vertex_data_used = aligned + bytes;
        return (Uint8 *)renderer->vertex_data + aligned;
    }
    return SDL_AllocateRenderVertices(renderer, bytes, 4, offset);
}

static int PSP_QueueDrawPoints(SDL_Renderer *renderer, SDL_RenderCommand *cmd, const SDL_FPoint *points, int count)
{
    VertV *verts = (VertV *)allocateVertices(renderer, count, sizeof(VertV), &cmd->data.draw.first);
    int i;

    if (!verts) {
        return -1;
    }

    cmd->data.draw.count = count;

    for (i = 0; i < count; i++, verts++, points++) {
        verts->x = points->x;
        verts->y = points->y;
        verts->z = 0.0f;
    }

    return 0;
}

static int PSP_QueueGeometry(SDL_Renderer *renderer, SDL_RenderCommand *cmd, SDL_Texture *texture,
                             const float *xy, int xy_stride, const SDL_Color *color, int color_stride, const float *uv, int uv_stride,
                             int num_vertices, const void *indices, int num_indices, int size_indices,
                             float scale_x, float scale_y)
{
    int i;
    int count = indices ? num_indices : num_vertices;

    cmd->data.draw.count = count;
    size_indices = indices ? size_indices : 0;

    if (texture) {
        VertTCV *vertices = (VertTCV *)allocateVertices(renderer, count, sizeof(VertTCV), &cmd->data.draw.first);

        if (!vertices) {
            return -1;
        }

        for (i = 0; i < count; i++) {
            int j;
            float *xy_;
            float *uv_;
            SDL_Color col_;
            if (size_indices == 4) {
                j = ((const Uint32 *)indices)[i];
            } else if (size_indices == 2) {
                j = ((const Uint16 *)indices)[i];
            } else if (size_indices == 1) {
                j = ((const Uint8 *)indices)[i];
            } else {
                j = i;
            }

            xy_ = (float *)((char *)xy + j * xy_stride);
            col_ = *(SDL_Color *)((char *)color + j * color_stride);
            uv_ = (float *)((char *)uv + j * uv_stride);

            vertices->x = xy_[0] * scale_x;
            vertices->y = xy_[1] * scale_y;
            vertices->z = 0;

            vertices->col = GU_ABGR(col_.a, col_.b, col_.g, col_.r);

            vertices->u = uv_[0] * texture->w;
            vertices->v = uv_[1] * texture->h;

            vertices++;
        }

    } else {
        VertCV *vertices = (VertCV *)allocateVertices(renderer, count, sizeof(VertCV), &cmd->data.draw.first);

        if (!vertices) {
            return -1;
        }

        for (i = 0; i < count; i++) {
            int j;
            float *xy_;
            SDL_Color col_;
            if (size_indices == 4) {
                j = ((const Uint32 *)indices)[i];
            } else if (size_indices == 2) {
                j = ((const Uint16 *)indices)[i];
            } else if (size_indices == 1) {
                j = ((const Uint8 *)indices)[i];
            } else {
                j = i;
            }

            xy_ = (float *)((char *)xy + j * xy_stride);
            col_ = *(SDL_Color *)((char *)color + j * color_stride);

            vertices->x = xy_[0] * scale_x;
            vertices->y = xy_[1] * scale_y;
            vertices->z = 0;
            vertices->col = GU_ABGR(col_.a, col_.b, col_.g, col_.r);

            vertices++;
        }
    }

    return 0;
}

static int PSP_QueueFillRects(SDL_Renderer *renderer, SDL_RenderCommand *cmd, const SDL_FRect *rects, int count)
{
    const size_t verticesCount = (size_t)count * 2;
    VertCV *verts = (VertCV *)allocateVertices(renderer, verticesCount, sizeof(VertCV), &cmd->data.draw.first);
    const Uint32 color = GU_RGBA(cmd->data.draw.r, cmd->data.draw.g, cmd->data.draw.b, cmd->data.draw.a);
    int i;

    if (verts == NULL) {
        return -1;
    }

    for (i = 0; i < count; i++, rects++) {
        verts->col = color;
        verts->x = rects->x;
        verts->y = rects->y;
        verts->z = 0.0f;
        verts++;

        verts->col = color;
        verts->x = rects->x + rects->w;
        verts->y = rects->y + rects->h;
        verts->z = 0.0f;
        verts++;
    }

    // Update the vertex count
    cmd->data.draw.count = verticesCount;

    return 0;
}

/* Submit completed, minified screen sprites early to overlap GE work with
 * CPU queue generation. Preserve batching for render-target passes and
 * native-size copies, where incremental submission can be slower. SDL
 * recycles the queue; the backend retains vertices until the GE fence. */
#define PSP_SPRITE_SUBMIT_BYTES 2048u

static int submitReadySprites(SDL_Renderer *renderer, SDL_Texture *texture,
                              const SDL_Rect *src, const SDL_FRect *dst)
{
    if (renderer->batching && renderer->vertex_data_used >= PSP_SPRITE_SUBMIT_BYTES &&
        (!renderer->target && texture->access != SDL_TEXTUREACCESS_TARGET &&
         ((float)src->w > dst->w || (float)src->h > dst->h))) {
        return SDL_RenderFlush(renderer);
    }
    return 0;
}

static int PSP_QueueCopy(SDL_Renderer *renderer, SDL_RenderCommand *cmd, SDL_Texture *texture,
                         const SDL_Rect *srcrect, const SDL_FRect *dstrect)
{
    VertTV *verts;
    const int sliceWidth = spriteSliceWidth(renderer);
    float slices;
    size_t verticesCount;

    if (!texture || !(dstrect->w > 0.0f) || !(dstrect->h > 0.0f)) {
        return SDL_SetError("Invalid PSP sprite rectangle");
    }
    /* Ordinary sprites fit in a single slice. Preserve the general
     * calculation for wider and subpixel-width rectangles. */
    if (dstrect->w >= 1.0f && dstrect->w <= (float)sliceWidth) {
        verts = allocateVertices(renderer, 2, sizeof(VertTV), &cmd->data.draw.first);
        if (!verts) {
            return -1;
        }
        fillSpriteVertices(verts, 1, sliceWidth, srcrect, dstrect);
        cmd->data.draw.count = 2;
        return submitReadySprites(renderer, texture, srcrect, dstrect);
    }
    slices = SDL_ceilf(dstrect->w / sliceWidth);
    if (!(slices >= 1.0f && slices <= (float)(SDL_SIZE_MAX / 2 / sizeof(VertTV) / 2))) {
        return SDL_OutOfMemory();
    }
    verticesCount = (size_t)slices * 2;
    verts = allocateVertices(renderer, verticesCount, sizeof(VertTV), &cmd->data.draw.first);
    if (!verts) {
        return -1;
    }
    fillSpriteVertices(verts, (size_t)slices, sliceWidth, srcrect, dstrect);
    cmd->data.draw.count = verticesCount;

    return submitReadySprites(renderer, texture, srcrect, dstrect);
}

static inline int PSP_RenderSetViewPort(SDL_Renderer *renderer, SDL_RenderCommand *cmd)
{
    PSP_RenderData *data = (PSP_RenderData *)renderer->driverdata;
    data->drawstate.viewport = cmd->data.viewport.rect;
    data->drawstate.dirty = SDL_TRUE;

    return 0;
}

static inline int PSP_RenderSetClipRect(SDL_Renderer *renderer, SDL_RenderCommand *cmd)
{
    PSP_RenderData *data = (PSP_RenderData *)renderer->driverdata;
    data->drawstate.cliprect = cmd->data.cliprect.rect;
    data->drawstate.cliprect_enabled = cmd->data.cliprect.enabled;
    data->drawstate.dirty = SDL_TRUE;

    return 0;
}

static SDL_bool PSP_SetDrawState(PSP_RenderData *data)
{
    PSP_DrawstateCache *state = &data->drawstate;
    if (state->dirty) {
        const SDL_Rect bounds = { 0, 0, state->drawablew, state->drawableh };
        SDL_Rect rect = state->viewport;
        state->visible = SDL_TRUE;

        if (state->cliprect_enabled) {
            const SDL_Rect local_viewport = { 0, 0, rect.w, rect.h };
            SDL_Rect clip;
            state->visible = SDL_IntersectRect(&local_viewport, &state->cliprect, &clip);
            if (state->visible) {
                clip.x += rect.x;
                clip.y += rect.y;
                rect = clip;
            }
        }

        if (state->visible) {
            state->visible = SDL_IntersectRect(&bounds, &rect, &rect);
        }
        if (state->visible) {
            sceGuScissor(rect.x, rect.y, rect.w, rect.h);
        }
        state->dirty = SDL_FALSE;
    }
    return state->visible;
}

/* GU_TRANSFORM_2D ignores the GU viewport. Translate the batched vertices
 * before the GE consumes them, including the cache writeback for the edits. */
#define PSP_OFFSET_VERTICES(Name, Type) \
static void Name(const PSP_DrawstateCache *state, Type *verts, size_t count) \
{ \
    size_t i; \
    if (state->viewport.x || state->viewport.y) { \
        for (i = 0; i < count; ++i) { \
            verts[i].x += state->viewport.x; \
            verts[i].y += state->viewport.y; \
        } \
        sceKernelDcacheWritebackRange(verts, count * sizeof(*verts)); \
    } \
}

PSP_OFFSET_VERTICES(PSP_OffsetVertV, VertV)
PSP_OFFSET_VERTICES(PSP_OffsetVertTV, VertTV)
PSP_OFFSET_VERTICES(PSP_OffsetVertCV, VertCV)
PSP_OFFSET_VERTICES(PSP_OffsetVertTCV, VertTCV)

static inline int PSP_RenderSetDrawColor(SDL_Renderer *renderer, SDL_RenderCommand *cmd)
{
    uint8_t colorR, colorG, colorB, colorA;

    colorR = cmd->data.color.r;
    colorG = cmd->data.color.g;
    colorB = cmd->data.color.b;
    colorA = cmd->data.color.a;
    ((PSP_RenderData *)renderer->driverdata)->draw_alpha = colorA;
    sceGuColor(GU_RGBA(colorR, colorG, colorB, colorA));

    return 0;
}

static inline int PSP_RenderClear(SDL_Renderer *renderer, SDL_RenderCommand *cmd)
{
    PSP_RenderData *data = (PSP_RenderData *)renderer->driverdata;
    uint8_t colorR, colorG, colorB, colorA;
    int flags = GU_FAST_CLEAR_BIT | GU_COLOR_BUFFER_BIT;

    colorR = cmd->data.color.r;
    colorG = cmd->data.color.g;
    colorB = cmd->data.color.b;
    colorA = cmd->data.color.a;

    /* SDL_RenderClear ignores the viewport and clipping rectangle. */
    sceGuScissor(0, 0, data->drawstate.drawablew, data->drawstate.drawableh);
    data->drawstate.dirty = SDL_TRUE;
    sceGuClearColor(GU_RGBA(colorR, colorG, colorB, colorA));
    switch (currentDrawBufferFormat(renderer)) {
    case GU_PSM_5551:
        sceGuClearStencil(colorA >> 7);
        flags |= GU_STENCIL_BUFFER_BIT;
        break;
    case GU_PSM_4444:
        sceGuClearStencil(colorA >> 4);
        flags |= GU_STENCIL_BUFFER_BIT;
        break;
    case GU_PSM_8888:
        sceGuClearStencil(colorA);
        flags |= GU_STENCIL_BUFFER_BIT;
        break;
    default:
        break;
    }
    sceGuClear(flags);

    return 0;
}

/* A 5551 render target has one destination alpha bit in stencil storage.
 * Preserve it for ADD/MOD/MUL. NONE overwrites it; BLEND accumulates it.
 * A uniform source alpha classification needs no extra RGB pass.
 * Varying alpha is written separately, using the alpha test and a RGB mask.
 */
static int classifySourceAlpha(const PSP_RenderData *data, const PSP_Texture *texture, int vtype,
                               size_t count, const Uint8 *verts, size_t stride)
{
    size_t i;
    int alpha;
    if (texture && texture->format != GU_PSM_5650) {
        return -1;
    }
    if ((vtype & GU_COLOR_BITS) != GU_COLOR_8888) {
        return data->draw_alpha >= 128;
    }
    alpha = (verts[(texture ? 8 : 0) + 3] >= 128);
    for (i = 1; i < count; ++i) {
        if ((verts[i * stride + (texture ? 8 : 0) + 3] >= 128) != alpha) {
            return -1;
        }
    }
    return alpha;
}

static void setAlphaStencil(int alpha)
{
    sceGuStencilFunc(GU_ALWAYS, alpha ? 0xff : 0, 0xff);
    sceGuStencilOp(GU_KEEP, GU_KEEP, GU_REPLACE);
    sceGuEnable(GU_STENCIL_TEST);
}

/* Nearest 5551 samples are either fully opaque or fully transparent.
 * With fully opaque vertex/material alpha, zero-alpha BLEND fragments
 * need no RGB write, and the rest set the destination stencil bit.
 */
static SDL_bool isOpaqueModulation(const PSP_RenderData *data, int vtype,
                                   size_t count, const Uint8 *verts, size_t stride)
{
    size_t i;
    if ((vtype & GU_COLOR_BITS) != GU_COLOR_8888) {
        return data->draw_alpha == 255;
    }
    for (i = 0; i < count; ++i) {
        if (verts[i * stride + 11] != 255) {
            return SDL_FALSE;
        }
    }
    return SDL_TRUE;
}

static __attribute__((noinline)) int drawAlpha5551(PSP_RenderData *data, const PSP_Texture *texture, int primitive, int vtype,
                         size_t count, const Uint8 *verts, size_t stride)
{
    const SDL_BlendMode mode = data->blendInfo.mode;
    const int alpha = classifySourceAlpha(data, texture, vtype, count, verts, stride);
    /* Reserve the entire sequence before changing state. */
    if (reserveGPUListSpace(data, GPU_DRAW_BUDGET_BYTES) < 0) {
        return -1;
    }
    if (mode == SDL_BLENDMODE_BLEND && texture &&
        texture->format == GU_PSM_5551 && texture->filter == GU_NEAREST &&
        isOpaqueModulation(data, vtype, count, verts, stride)) {
        setAlphaStencil(1);
        sceGuAlphaFunc(GU_GEQUAL, 128, 0xff);
        sceGuEnable(GU_ALPHA_TEST);
        sceGuDrawArray(primitive, vtype, (int)count, NULL, verts);
        sceGuDisable(GU_ALPHA_TEST);
        sceGuDisable(GU_STENCIL_TEST);
        return 0;
    }
    if (alpha >= 0) {
        if (mode == SDL_BLENDMODE_NONE || alpha) {
            setAlphaStencil(alpha);
        }
        sceGuDrawArray(primitive, vtype, (int)count, NULL, verts);
        sceGuDisable(GU_STENCIL_TEST);
    } else {
        /* RGB is never alpha-tested for NONE: transparent source pixels
         * still replace destination RGB. Initialize covered alpha to zero.
         */
        if (mode == SDL_BLENDMODE_NONE) {
            setAlphaStencil(0);
        }
        sceGuDrawArray(primitive, vtype, (int)count, NULL, verts);
        sceGuPixelMask(GU_RGBA(255,255,255,0));
        setAlphaStencil(1);
        sceGuAlphaFunc(GU_GEQUAL, 128, 0xff);
        sceGuEnable(GU_ALPHA_TEST);
        sceGuDrawArray(primitive, vtype, (int)count, NULL, verts);
        sceGuDisable(GU_ALPHA_TEST);
        sceGuDisable(GU_STENCIL_TEST);
        sceGuPixelMask(0);
    }
    return 0;
}

static int drawAlphaBatch(PSP_RenderData *data, const PSP_Texture *texture, int primitive, int vtype,
                          size_t count, const Uint8 *verts, size_t stride)
{
    /* BLEND alpha is monotonic. For NONE, overlapping primitives must
     * replace alpha in submission order, including transparent writes.
     */
    if (data->blendInfo.mode == SDL_BLENDMODE_NONE &&
        classifySourceAlpha(data, texture, vtype, count, verts, stride) < 0) {
        const size_t step = (primitive == GU_TRIANGLES) ? 3 :
                            ((primitive == GU_SPRITES || primitive == GU_LINES) ? 2 : 1);
        size_t i;
        SDL_assert(primitive != GU_LINE_STRIP);
        for (i = 0; i < count; i += step) {
            if (drawAlpha5551(data, texture, primitive, vtype, step, verts + i * stride, stride) < 0) {
                return -1;
            }
        }
        return 0;
    }
    return drawAlpha5551(data, texture, primitive, vtype, count, verts, stride);
}

static __attribute__((noinline)) int drawVertices5551(PSP_RenderData *data, const PSP_Texture *texture, int primitive, int vtype,
                            size_t count, const Uint8 *verts, size_t stride,
                            size_t limit, size_t overlap)
{
    while (count > limit) {
        if (drawAlphaBatch(data, texture, primitive, vtype, limit, verts, stride) < 0) {
            return -1;
        }
        verts += (limit - overlap) * stride;
        count -= limit - overlap;
    }
    return count ? drawAlphaBatch(data, texture, primitive, vtype, count, verts, stride) : 0;
}

/* PRIM encodes the vertex count in 16 bits. Split independent
 * primitives only at complete primitive boundaries; a line strip needs
 * its last vertex repeated at the start of the next chunk. The caller
 * has already reserved space for the first draw and its state changes. */
static int drawVertices(PSP_RenderData *data, int primitive, int vtype,
                        size_t count, const void *vertices, size_t stride, const PSP_Texture *texture)
{
    const Uint8 *verts = vertices;
    size_t limit = MAX_VERTICES;
    size_t overlap = 0;
    const SDL_bool alphaTarget = data->bound_target &&
        ((PSP_Texture *)data->bound_target->driverdata)->format == GU_PSM_5551 &&
        (data->blendInfo.mode == SDL_BLENDMODE_NONE || data->blendInfo.mode == SDL_BLENDMODE_BLEND);

    /* Ordinary draws fit every primitive's vertex-count limit. */
    if (!alphaTarget && count <= MAX_VERTICES - 2) {
        if (count) {
            sceGuDrawArray(primitive, vtype, (int)count, NULL, verts);
        }
        return 0;
    }

    switch (primitive) {
    case GU_SPRITES:
    case GU_LINES:
        limit -= limit % 2;
        break;
    case GU_TRIANGLES:
        limit -= limit % 3;
        break;
    case GU_LINE_STRIP:
        overlap = 1;
        break;
    default:
        break;
    }

    if (alphaTarget) {
        return drawVertices5551(data, texture, primitive, vtype, count, verts, stride, limit, overlap);
    }
    while (count > limit) {
        sceGuDrawArray(primitive, vtype, (int)limit, NULL, verts);
        verts += (limit - overlap) * stride;
        count -= limit - overlap;
        if (reserveGPUListSpace(data, GPU_DRAW_BUDGET_BYTES) < 0) {
            return -1;
        }
    }
    if (count) {
        sceGuDrawArray(primitive, vtype, (int)count, NULL, verts);
    }
    return 0;
}

/* GU state is shared by consecutive draws, including list rollovers.
 * Re-establish the image on the first sample of every SDL queue: texture
 * storage and contents may change between queues. */
static void bindTexture(PSP_RenderData *data, PSP_TextureState *state,
                        const PSP_Texture *texture, SDL_bool targetTexture)
{
    const int swizzled = textureIsSwizzled(texture);
    const Uint32 pitch = swizzled ? texture->swizzledWidth : texture->width;
    const SDL_bool mode_changed = !state->valid || state->format != texture->format ||
                                  state->swizzled != swizzled;
    const SDL_bool image_changed = !state->valid || state->address != texture->data ||
                                   state->width != texture->textureWidth ||
                                   state->height != texture->textureHeight || state->pitch != pitch;
    if (mode_changed) {
        sceGuTexMode(texture->format, 0, 0, swizzled);
        state->format = texture->format;
        state->swizzled = swizzled;
    }
    if (image_changed) {
        sceGuTexImage(0, texture->textureWidth, texture->textureHeight, pitch, texture->data);
        state->address = texture->data;
        state->width = texture->textureWidth;
        state->height = texture->textureHeight;
        state->pitch = pitch;
    } else if (!mode_changed && targetTexture) {
        /* A non-target image cannot be written by a draw in this queue.
         * CPU mutations flush queued references, and a new queue starts
         * with an invalid cache. Retain the conservative target flush. */
        sceGuTexFlush();
    }
    if (!state->valid || state->filter != texture->filter) {
        sceGuTexFilter(texture->filter, texture->filter);
        state->filter = texture->filter;
    }
    state->valid = SDL_TRUE;
    if (!data->texture_enabled) {
        sceGuEnable(GU_TEXTURE_2D);
        data->texture_enabled = SDL_TRUE;
    }
}

static inline void disableTexture(PSP_RenderData *data)
{
    if (data->texture_enabled) {
        sceGuDisable(GU_TEXTURE_2D);
        data->texture_enabled = SDL_FALSE;
    }
}


#ifndef PSP_MODULATION_SCRATCH_VERTICES
#define PSP_MODULATION_SCRATCH_VERTICES 2048
#endif
#define PSP_MODULATION_BATCH_VERTICES 256
/* Conversion is only profitable for dense color changes. */
#define PSP_MODULATION_MAX_INITIAL_VERTICES 4
#define PSP_MODULATION_MIN_TRANSITIONS 3
SDL_COMPILE_TIME_ASSERT(psp_modulation_scratch_vertices, PSP_MODULATION_SCRATCH_VERTICES >= 2 && PSP_MODULATION_SCRATCH_VERTICES <= 65534 && PSP_MODULATION_SCRATCH_VERTICES % 2 == 0);

/* Cheap bounded lookahead: reject short or sparse runs before the cold
 * converter. A prefix consists of at least four compatible color groups. */
SDL_FORCE_INLINE SDL_bool modulationPrefix(const SDL_RenderCommand *first,
                                           SDL_RenderCommand **last, size_t *vertex_count)
{
    SDL_RenderCommand *end = *last;
    SDL_RenderCommand *next = end->next;
    size_t count = *vertex_count;
    size_t group_count = count;
    unsigned transitions = 0;

    while (next) {
        SDL_RenderCommand *candidate = next;
        const SDL_bool changed = candidate->command == SDL_RENDERCMD_SETDRAWCOLOR;
        if (changed) {
            candidate = candidate->next;
        }
        if (!candidate || candidate->command != SDL_RENDERCMD_COPY ||
            candidate->data.draw.texture != first->data.draw.texture ||
            candidate->data.draw.blend != first->data.draw.blend ||
            candidate->data.draw.first != first->data.draw.first + count * sizeof(VertTV)) {
            return SDL_FALSE;
        }
        if (changed) {
            ++transitions;
            group_count = 0;
        }
        if (candidate->data.draw.count > PSP_MODULATION_MAX_INITIAL_VERTICES - group_count) {
            return SDL_FALSE;
        }
        group_count += candidate->data.draw.count;
        count += candidate->data.draw.count;
        end = candidate;
        if (transitions == PSP_MODULATION_MIN_TRANSITIONS) {
            *last = end;
            *vertex_count = count;
            return SDL_TRUE;
        }
        next = end->next;
    }
    return SDL_FALSE;
}

/* IEEE binary32: after shifting the significand according to the
 * exponent, bit 23 is the half-unit bit. Reject non-finite/out-of-range
 * coordinates and all fractional phases other than exactly one half. */
SDL_FORCE_INLINE SDL_bool spriteHalfPhase(float x)
{
    Uint32 bits;
    unsigned exponent;
    __builtin_memcpy(&bits, &x, sizeof(bits));
    exponent = (bits >> 23) & 255u;
    return exponent >= 126u && exponent <= 138u &&
           (((((bits & 0x7fffffu) | 0x800000u) << (exponent - 126u))) & 0xffffffu) == 0x800000u;
}

/* At native horizontal scale, exact half-pixel X puts the GE sample
 * on an integral U boundary. Interpolation can round below that tie,
 * including with vertical scaling. A 1/16-texel positive U bias fixes
 * the measured nearest-neighbor tie without changing geometry. The
 * final viewport must preserve the phase and native span. */
SDL_FORCE_INLINE SDL_bool spritePairNeedsBias(const VertTV *v, float dx)
{
    const float x = v[0].x;
    if (spriteHalfPhase(x)) {
        const float u = v[0].u;
        const float end = v[1].u;
        const float a = x + dx;
        const float b = v[1].x + dx;
        if (u >= 0.0f && end <= 512.0f && end > u &&
            u == (float)(int)u && end == (float)(int)end &&
            v[1].x - x == end - u && b - a == end - u &&
            spriteHalfPhase(a)) {
            return SDL_TRUE;
        }
    }
    return SDL_FALSE;
}

static __attribute__((noinline)) void biasDirectSprites(const PSP_DrawstateCache *state,
                                                       VertTV *verts, size_t count)
{
    VertTV *v = __builtin_assume_aligned(verts, 4);
    const VertTV *end = v + count;
    const float dx = (float)state->viewport.x;
    SDL_bool modified = SDL_FALSE;
    for (; v != end; v += 2) {
        if (spritePairNeedsBias(v, dx)) {
            v[0].u += 1.0f / 16.0f;
            v[1].u += 1.0f / 16.0f;
            modified = SDL_TRUE;
        }
    }
    /* The viewport translation writes back the entire range when
     * needed; otherwise publish our edits before submitting the draw. */
    if (modified && !state->viewport.x && !state->viewport.y) {
        sceKernelDcacheWritebackRange(verts, count * sizeof(*verts));
    }
}

/* Only called after a compatible dense prefix is established.
 * Do not change the command stream until a usable expansion is available. */
static __attribute__((noinline)) VertTCV *expandModulatedSprites(PSP_RenderData *data,
                                     SDL_RenderCommand *first, SDL_RenderCommand **last,
                                     size_t *vertex_count, const Uint8 *vertices)
{
    SDL_RenderCommand *end = *last;
    SDL_RenderCommand *next = end->next;
    const size_t initial_count = *vertex_count;
    size_t count = initial_count;
    size_t transitions = PSP_MODULATION_MIN_TRANSITIONS;
    size_t limit = PSP_MODULATION_SCRATCH_VERTICES;
    VertTCV *dest;
    SDL_RenderCommand *draw;
    const float dx = (float)data->drawstate.viewport.x;
    const float dy = (float)data->drawstate.viewport.y;
    VertTCV *out;
    const size_t first_offset = first->data.draw.first;
    const PSP_Texture *texture = first->data.draw.texture->driverdata;

    limit = SDL_min(limit - data->modulation_used, PSP_MODULATION_BATCH_VERTICES);
    if (count > limit) {
        return NULL;
    }
    while (next) {
        SDL_RenderCommand *candidate = next;
        const SDL_bool changed = candidate->command == SDL_RENDERCMD_SETDRAWCOLOR;
        if (changed) {
            candidate = candidate->next;
        }
        if (!candidate || candidate->command != SDL_RENDERCMD_COPY ||
            candidate->data.draw.texture != first->data.draw.texture ||
            candidate->data.draw.blend != first->data.draw.blend ||
            candidate->data.draw.first != first_offset + count * sizeof(VertTV) ||
            candidate->data.draw.count > limit - count) {
            break;
        }
        count += candidate->data.draw.count;
        transitions += changed;
        end = candidate;
        next = end->next;
    }
    if (transitions < PSP_MODULATION_MIN_TRANSITIONS ||
        count > PSP_MODULATION_MAX_INITIAL_VERTICES * (transitions + 1)) {
        return NULL;
    }

    if (!data->modulation_vertices) {
        data->modulation_vertices = SDL_malloc(PSP_MODULATION_SCRATCH_VERTICES * sizeof(*dest));
        if (!data->modulation_vertices) {
            return NULL;
        }
    }
    dest = (VertTCV *)data->modulation_vertices + data->modulation_used;
    data->modulation_used += count;
    draw = first;
    out = __builtin_assume_aligned(dest, 4);
    for (;;) {
        const VertTV *src = __builtin_assume_aligned(vertices + draw->data.draw.first, 4);
        const VertTV *stop = src + draw->data.draw.count;
        const VertTV *original = src;
        VertTCV *colored = out;
        const Uint32 color = GU_RGBA(draw->data.draw.r, draw->data.draw.g, draw->data.draw.b, draw->data.draw.a);
        if (dx != 0.0f || dy != 0.0f) {
            for (; src != stop; ++src, ++out) {
                out->u = src->u;
                out->v = src->v;
                out->col = color;
                out->x = src->x + dx;
                out->y = src->y + dy;
                out->z = src->z;
            }
        } else {
            for (; src != stop; ++src, ++out) {
                out->u = src->u;
                out->v = src->v;
                out->col = color;
                out->x = src->x;
                out->y = src->y;
                out->z = src->z;
            }
        }
        if (texture->filter == GU_NEAREST) {
            for (; original != stop; original += 2, colored += 2) {
                if (spritePairNeedsBias(original, dx)) {
                    colored[0].u += 1.0f / 16.0f;
                    colored[1].u += 1.0f / 16.0f;
                }
            }
        }
        if (draw == end) {
            break;
        }
        draw = draw->next;
        if (draw->command == SDL_RENDERCMD_SETDRAWCOLOR) {
            draw = draw->next;
        }
    }
    sceKernelDcacheWritebackRange(dest, count * sizeof(*dest));
    *last = end;
    *vertex_count = count;
    return dest;
}


static int runCommandQueue(SDL_Renderer *renderer, SDL_RenderCommand *cmd, void *vertices, size_t vertsize)
{
    PSP_RenderData *data = (PSP_RenderData *)renderer->driverdata;
    PSP_TextureState texture_state = { 0 };

    sceKernelDcacheWritebackRange(vertices, vertsize);
    if (startGPUList(data) < 0) {
        return -1;
    }
    if (data->target_dirty) {
        /* The new segment may have less than the full allocation available. */
        if (reserveGPUListSpace(data, GPU_DRAW_BUDGET_BYTES) < 0) {
            return -1;
        }
        emitRenderTarget(data, data->bound_target);
        data->target_dirty = SDL_FALSE;
    }

    while (cmd) {
        size_t budget = 0;
        switch (cmd->command) {
        case SDL_RENDERCMD_SETDRAWCOLOR:
            /* sceGuColor emits four GE words. */
            budget = 4 * sizeof(uint32_t);
            break;
        case SDL_RENDERCMD_CLEAR:
            /* GU_FAST_CLEAR_BIT uses two vertices per horizontal block.
             * Budget for 32-pixel blocks (8888), rounding each vertex up
             * to 16 bytes, plus scissor, allocation and draw commands. */
            budget = GPU_DRAW_BUDGET_BYTES + ((data->drawstate.drawablew + 31) / 32) * 2 * 16;
            break;
        case SDL_RENDERCMD_DRAW_POINTS:
        case SDL_RENDERCMD_DRAW_LINES:
        case SDL_RENDERCMD_FILL_RECTS:
        case SDL_RENDERCMD_COPY:
        case SDL_RENDERCMD_GEOMETRY:
            /* A draw with scissor, texture, shade, blend
             * and draw commands. Vertices are submitted directly. */
            budget = GPU_DRAW_BUDGET_BYTES;
            break;
        default:
            break;
        }
        if (budget && reserveGPUListSpace(data, budget) < 0) {
            return -1;
        }
        switch (cmd->command) {
        case SDL_RENDERCMD_SETVIEWPORT:
        {
            PSP_RenderSetViewPort(renderer, cmd);
            break;
        }
        case SDL_RENDERCMD_SETCLIPRECT:
        {
            PSP_RenderSetClipRect(renderer, cmd);
            break;
        }
        case SDL_RENDERCMD_SETDRAWCOLOR:
        {
            PSP_RenderSetDrawColor(renderer, cmd);
            break;
        }
        case SDL_RENDERCMD_CLEAR:
        {
            disableTexture(data);
            PSP_RenderClear(renderer, cmd);
            break;
        }
        case SDL_RENDERCMD_DRAW_POINTS:
        {
            SDL_RenderCommand *finalcmd = cmd;
            SDL_RenderCommand *nextcmd = cmd->next;
            SDL_BlendMode thisblend = cmd->data.draw.blend;
            size_t count = cmd->data.draw.count;
            VertV *verts = (VertV *)(vertices + cmd->data.draw.first);
            void *expectedNextVerts = (void *)((uintptr_t)verts + count * sizeof(VertV));

            while (nextcmd) {
                const SDL_RenderCommandType nextcmdtype = nextcmd->command;
                const size_t nextcount = nextcmd->data.draw.count;
                const SDL_BlendMode nextblend = nextcmd->data.draw.blend;
                if (nextcmdtype != SDL_RENDERCMD_DRAW_POINTS ||
                    (vertices + nextcmd->data.draw.first) != expectedNextVerts ||
                    (count + nextcount) > MAX_VERTICES ||
                    nextblend != thisblend) {
                    break; /* can't go any further on this draw call */
                }
                expectedNextVerts = (void *)((uintptr_t)expectedNextVerts + nextcount * sizeof(VertV));
                count += nextcount;
                finalcmd = nextcmd;
                nextcmd = nextcmd->next;
            }

            if (!PSP_SetDrawState(data)) {
                cmd = finalcmd;
                break;
            }
            PSP_OffsetVertV(&data->drawstate, verts, count);
            setShadeModel(data, GU_FLAT);
            setBlendMode(data, thisblend);
            disableTexture(data);
            if (drawVertices(data, GU_POINTS, GU_VERTEX_32BITF | GU_TRANSFORM_2D, count, verts, sizeof(*verts), NULL) < 0) {
                return -1;
            }
            cmd = finalcmd;

            break;
        }
        case SDL_RENDERCMD_DRAW_LINES:
        {
            SDL_RenderCommand *finalcmd = cmd;
            SDL_RenderCommand *nextcmd = cmd->next;
            SDL_BlendMode thisblend = cmd->data.draw.blend;
            size_t count = cmd->data.draw.count;
            VertV *verts = (VertV *)(vertices + cmd->data.draw.first);
            void *expectedNextVerts = (void *)((uintptr_t)verts + count * sizeof(VertV));
            uint8_t gu_primitive = count > 2 ? GU_LINE_STRIP : GU_LINES;

            while (nextcmd) {
                const SDL_RenderCommandType nextcmdtype = nextcmd->command;
                const size_t nextcount = nextcmd->data.draw.count;
                const uint8_t nextgu_primitive = nextcount > 2 ? GU_LINE_STRIP : GU_LINES;
                const SDL_BlendMode nextblend = nextcmd->data.draw.blend;
                if (nextcmdtype != SDL_RENDERCMD_DRAW_LINES ||
                    gu_primitive != GU_LINES ||
                    gu_primitive != nextgu_primitive ||
                    (vertices + nextcmd->data.draw.first) != expectedNextVerts ||
                    (count + nextcount) > MAX_VERTICES ||
                    nextblend != thisblend) {
                    break; /* can't go any further on this draw call */
                }
                expectedNextVerts = (void *)((uintptr_t)expectedNextVerts + nextcount * sizeof(VertV));
                count += nextcount;
                finalcmd = nextcmd;
                nextcmd = nextcmd->next;
            }

            if (!PSP_SetDrawState(data)) {
                cmd = finalcmd;
                break;
            }
            PSP_OffsetVertV(&data->drawstate, verts, count);
            setShadeModel(data, GU_FLAT);
            setBlendMode(data, thisblend);
            disableTexture(data);
            if (drawVertices(data, gu_primitive, GU_VERTEX_32BITF | GU_TRANSFORM_2D, count, verts, sizeof(*verts), NULL) < 0) {
                return -1;
            }
            cmd = finalcmd;

            break;
        }
        case SDL_RENDERCMD_FILL_RECTS:
        {
            SDL_RenderCommand *finalcmd = cmd;
            SDL_RenderCommand *nextcmd = cmd->next;
            SDL_RenderCommand *lastcolor = NULL;
            SDL_BlendMode thisblend = cmd->data.draw.blend;
            size_t count = cmd->data.draw.count;
            VertCV *verts = (VertCV *)(vertices + cmd->data.draw.first);
            void *expectedNextVerts = (void *)((uintptr_t)verts + count * sizeof(VertCV));

            /* Draw color is part of each vertex. Merge across color
             * commands only when the following rectangle is compatible. */
            while (nextcmd) {
                SDL_RenderCommand *colorcmd = NULL;
                SDL_RenderCommand *drawcmd = nextcmd;
                if (drawcmd->command == SDL_RENDERCMD_SETDRAWCOLOR) {
                    colorcmd = drawcmd;
                    drawcmd = drawcmd->next;
                }
                if (!drawcmd || drawcmd->command != SDL_RENDERCMD_FILL_RECTS ||
                    (vertices + drawcmd->data.draw.first) != expectedNextVerts ||
                    count > MAX_VERTICES || drawcmd->data.draw.count > MAX_VERTICES - count ||
                    drawcmd->data.draw.blend != thisblend) {
                    break;
                }
                if (colorcmd) {
                    lastcolor = colorcmd;
                }
                expectedNextVerts = (void *)((uintptr_t)expectedNextVerts + drawcmd->data.draw.count * sizeof(VertCV));
                count += drawcmd->data.draw.count;
                finalcmd = drawcmd;
                nextcmd = finalcmd->next;
            }

            if (PSP_SetDrawState(data)) {
                PSP_OffsetVertCV(&data->drawstate, verts, count);
                setShadeModel(data, GU_FLAT);
                setBlendMode(data, thisblend);
                disableTexture(data);
                if (drawVertices(data, GU_SPRITES, GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, count, verts, sizeof(*verts), NULL) < 0) {
                    return -1;
                }
            }

            /* Preserve material color for subsequent non-colored draws,
             * including when the rectangle batch was clipped away. */
            if (lastcolor) {
                if (reserveGPUListSpace(data, 4 * sizeof(uint32_t)) < 0) {
                    return -1;
                }
                PSP_RenderSetDrawColor(renderer, lastcolor);
            }
            cmd = finalcmd;

            break;
        }
        case SDL_RENDERCMD_COPY:

        {
            SDL_Texture *texture = cmd->data.draw.texture;
            SDL_RenderCommand *finalcmd = cmd;
            SDL_RenderCommand *nextcmd = cmd->next;
            SDL_BlendMode thisblend = cmd->data.draw.blend;
            VertTV *verts = (VertTV *)(vertices + cmd->data.draw.first);
            size_t count = cmd->data.draw.count;
            const size_t structSize = sizeof(VertTV);
            void *expectedNextVerts = (void *)((uintptr_t)verts + count * structSize);
            PSP_Texture *psp_tex = (PSP_Texture *)texture->driverdata;

            while (nextcmd) {
                const SDL_Texture *nexttexture = nextcmd->data.draw.texture;
                const SDL_RenderCommandType nextcmdtype = nextcmd->command;
                const size_t nextcount = nextcmd->data.draw.count;
                const SDL_BlendMode nextblend = nextcmd->data.draw.blend;

                if (nextcmdtype != SDL_RENDERCMD_COPY ||
                    texture != nexttexture ||
                    (vertices + nextcmd->data.draw.first) != expectedNextVerts ||
                    (count + nextcount) > MAX_VERTICES ||
                    nextblend != thisblend) {
                    break; /* can't go any further on this draw call */
                }

                expectedNextVerts = (void *)((uintptr_t)expectedNextVerts + nextcount * structSize);
                count += nextcount;
                finalcmd = nextcmd;
                nextcmd = nextcmd->next;
            }

            if (!PSP_SetDrawState(data)) {
                cmd = finalcmd;
                break;
            }
            if (count <= PSP_MODULATION_MAX_INITIAL_VERTICES && nextcmd &&
                nextcmd->command == SDL_RENDERCMD_SETDRAWCOLOR &&
                data->modulation_used <= PSP_MODULATION_SCRATCH_VERTICES - 2 * (PSP_MODULATION_MIN_TRANSITIONS + 1)) {
                SDL_RenderCommand *expanded_last = finalcmd;
                size_t expanded_count = count;
                VertTCV *colored = NULL;
                if (modulationPrefix(cmd, &expanded_last, &expanded_count)) {
                    colored = expandModulatedSprites(data, cmd, &expanded_last, &expanded_count, vertices);
                }
                if (colored) {
                    count = expanded_count;
                    finalcmd = expanded_last;
                    prepareTextureForUpload(renderer, texture);
                    bindTexture(data, &texture_state, psp_tex, texture->access == SDL_TEXTUREACCESS_TARGET);
                    setShadeModel(data, GU_FLAT);
                    setBlendMode(data, thisblend);
                    if (drawVertices(data, GU_SPRITES, GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, count, colored, sizeof(*colored), psp_tex) < 0) {
                        return -1;
                    }
                    if (reserveGPUListSpace(data, 4 * sizeof(uint32_t)) < 0) {
                        return -1;
                    }
                    data->draw_alpha = finalcmd->data.draw.a;
                    sceGuColor(GU_RGBA(finalcmd->data.draw.r, finalcmd->data.draw.g, finalcmd->data.draw.b, finalcmd->data.draw.a));
                    cmd = finalcmd;
                    break;
                }
            }
            if (psp_tex->filter == GU_NEAREST) {
                biasDirectSprites(&data->drawstate, verts, count);
            }
            PSP_OffsetVertTV(&data->drawstate, verts, count);
            prepareTextureForUpload(renderer, texture);

            bindTexture(data, &texture_state, psp_tex, texture->access == SDL_TEXTUREACCESS_TARGET);

            setShadeModel(data, GU_FLAT);
            setBlendMode(data, thisblend);
            if (drawVertices(data, GU_SPRITES, GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_2D, count, verts, sizeof(*verts), psp_tex) < 0) {
                return -1;
            }

            cmd = finalcmd;

            break;
        }
        case SDL_RENDERCMD_COPY_EX: /* unused */
            break;
        case SDL_RENDERCMD_GEOMETRY:
        {
            SDL_Texture *texture = cmd->data.draw.texture;
            SDL_RenderCommand *finalcmd = cmd;
            SDL_RenderCommand *nextcmd = cmd->next;
            SDL_BlendMode thisblend = cmd->data.draw.blend;
            void *verts = (void *)(vertices + cmd->data.draw.first);
            size_t count = cmd->data.draw.count;
            const size_t structSize = cmd->data.draw.texture != NULL ? sizeof(VertTCV) : sizeof(VertCV);
            int vtype = texture != NULL ?
                GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D :
                GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D;
            void *expectedNextVerts = (void *)((uintptr_t)verts + count * structSize);

            while (nextcmd) {
                const SDL_Texture *nexttexture = nextcmd->data.draw.texture;
                const SDL_RenderCommandType nextcmdtype = nextcmd->command;
                const size_t nextcount = nextcmd->data.draw.count;
                const SDL_BlendMode nextblend = nextcmd->data.draw.blend;

                if (nextcmdtype != SDL_RENDERCMD_GEOMETRY ||
                    texture != nexttexture ||
                    (vertices + nextcmd->data.draw.first) != expectedNextVerts ||
                    (count + nextcount) > MAX_VERTICES ||
                    nextblend != thisblend) {
                    break; /* can't go any further on this draw call */
                }

                expectedNextVerts = (void *)((uintptr_t)expectedNextVerts + nextcount * structSize);
                count += nextcount;
                finalcmd = nextcmd;
                nextcmd = nextcmd->next;
            }

            if (!PSP_SetDrawState(data)) {
                cmd = finalcmd;
                break;
            }
            if (texture != NULL) {
                PSP_Texture *psp_tex = (PSP_Texture *)texture->driverdata;

                PSP_OffsetVertTCV(&data->drawstate, (VertTCV *)verts, count);
                prepareTextureForUpload(renderer, texture);

                bindTexture(data, &texture_state, psp_tex, texture->access == SDL_TEXTUREACCESS_TARGET);
            } else {
                disableTexture(data);
                PSP_OffsetVertCV(&data->drawstate, (VertCV *)verts, count);
            }

            setShadeModel(data, GU_SMOOTH);
            setBlendMode(data, thisblend);
            if (drawVertices(data, GU_TRIANGLES, vtype, count, verts, structSize, texture ? (PSP_Texture *)texture->driverdata : NULL) < 0) {
                return -1;
            }

            cmd = finalcmd;

            break;
        }
        case SDL_RENDERCMD_NO_OP:
            break;
        }
        cmd = cmd->next;
    }

    if (data->texture_enabled) {
        if (reserveGPUListSpace(data, sizeof(uint32_t)) < 0) {
            return -1;
        }
        disableTexture(data);
    }
    /* Finish the SDK context on every flush, but retain list segments
     * and vertex arenas until an actual completion boundary. */
    if (renderer->batching && renderer->vertex_data_allocation <= PSP_MAX_RETAINED_VERTEX_BYTES) {
        return finishGPUList(data);
    }
    return finishAndSyncGPUList(data);
}

/* At the core return boundary SDL resets its writable vertex arena.
 * Detach any potentially referenced allocation before returning, even
 * after a failed fence. Earlier queues own their own retained slots. */
static int PSP_RunCommandQueue(SDL_Renderer *renderer, SDL_RenderCommand *cmd, void *vertices, size_t vertsize)
{
    PSP_RenderData *data = renderer->driverdata;
    int rc;
    if (data->list_state > PSP_LIST_SUBMITTED ||
        data->retained_count == PSP_RETAINED_ARENAS ||
        renderer->vertex_data_allocation > PSP_MAX_RETAINED_VERTEX_BYTES ||
        !renderer->batching || data->queue_failed) {
        if (waitPendingGPUList(data) < 0) {
            data->queue_failed = SDL_TRUE;
            return -1;
        }
    }
    /* Change the promotion epoch only at a queue boundary where no
     * prior draw can reference the old backing storage. A rollover
     * inside a queue may already have emitted draws for a texture. */
    if (data->list_state == PSP_LIST_IDLE) {
        ++data->submission_id;
    }
    rc = runCommandQueue(renderer, cmd, vertices, vertsize);
    if (rc < 0 && data->list_state == PSP_LIST_RECORDING) {
        /* Unexpected early exit from command emission. Close the list
         * once and preserve the original error result. */
        finishAndSyncGPUList(data);
        rc = -1;
    }
    if (data->list_state != PSP_LIST_IDLE && vertsize) {
        const unsigned int slot = data->retained_count++;
        void *spare = data->retained_vertices[slot];
        const size_t spare_allocation = data->retained_allocation[slot];
        SDL_assert(slot < PSP_RETAINED_ARENAS);
        data->retained_vertices[slot] = renderer->vertex_data;
        data->retained_allocation[slot] = renderer->vertex_data_allocation;
        renderer->vertex_data = spare;
        renderer->vertex_data_allocation = spare_allocation;
    }
    data->queue_failed = rc < 0;
    if (rc < 0) {
        /* Next queue re-emits target/viewport/clip state. Core queues
         * material state again after discarding a failed queue. */
        data->target_dirty = SDL_TRUE;
        data->drawstate.dirty = SDL_TRUE;
    }
    return rc;
}

static int PSP_RenderReadPixels(SDL_Renderer *renderer, const SDL_Rect *rect,
                                Uint32 format, void *pixels, int pitch)
{
    PSP_RenderData *data = renderer->driverdata;
    const Uint8 *source;
    Uint32 source_format;
    int source_pitch, width, height, psm;
    SDL_bool in_vram = SDL_TRUE;
    size_t size;

    if (checkQueueCompletion(data) < 0) {
        return -1;
    }

    /* Read the logical target, even if its binding has not yet been
     * emitted or the GU draw buffer was restored for presentation. */
    if (renderer->target) {
        PSP_Texture *texture = renderer->target->driverdata;
        if (textureIsSwizzled(texture)) {
            return SDL_SetError("Unexpected swizzled PSP render target");
        }
        source = texture->data;
        source_pitch = texture->pitch;
        width = renderer->target->w;
        height = renderer->target->h;
        psm = texture->format;
        size = texture->size;
        in_vram = textureInVRAM(texture);
    } else {
        source = data->frontbuffer;
        width = PSP_SCREEN_WIDTH;
        height = PSP_SCREEN_HEIGHT;
        psm = data->drawBufferFormat;
        source_pitch = PSP_FRAME_BUFFER_WIDTH * (psm == GU_PSM_8888 ? 4 : 2);
        size = (size_t)source_pitch * height;
    }

    switch (psm) {
    case GU_PSM_5650: source_format = SDL_PIXELFORMAT_BGR565; break;
    case GU_PSM_5551: source_format = SDL_PIXELFORMAT_ABGR1555; break;
    case GU_PSM_4444: source_format = SDL_PIXELFORMAT_ABGR4444; break;
    case GU_PSM_8888: source_format = SDL_PIXELFORMAT_ABGR8888; break;
    default: return SDL_Unsupported();
    }

    if (!pixels) {
        return SDL_InvalidParamError("pixels");
    }
    if (rect->x < 0 || rect->y < 0 || rect->w < 0 || rect->h < 0 ||
        rect->x > width || rect->y > height ||
        rect->w > width - rect->x || rect->h > height - rect->y) {
        return SDL_SetError("PSP readback rectangle outside framebuffer");
    }
    if (!rect->w || !rect->h) {
        return 0;
    }
    if (pitch <= 0 || SDL_BYTESPERPIXEL(format) == 0 ||
        (size_t)pitch < (size_t)rect->w * SDL_BYTESPERPIXEL(format)) {
        return SDL_InvalidParamError("pitch");
    }

    /* GE writes bypass the CPU cache. RAM-backed targets already contain
     * coherent data from eviction; do not invalidate CPU-owned RAM. */
    if (in_vram) {
        sceKernelDcacheInvalidateRange(source, size);
    }
    source += (size_t)rect->y * source_pitch +
              (size_t)rect->x * SDL_BYTESPERPIXEL(source_format);
    return SDL_ConvertPixels(rect->w, rect->h, source_format, source,
                             source_pitch, format, pixels, pitch);
}

/* Utility dialogs temporarily use the same GU context outside SDL.  Drain
 * SDL's queues first, bind the screen, and restore the context afterwards. */
static int PSP_RenderPresent(SDL_Renderer *renderer);

int SDL_PSP_UtilityDialog(SDL_Renderer *renderer, SDL_bool begin)
{
    PSP_RenderData *data;
    if (!renderer || renderer->RenderPresent != PSP_RenderPresent) {
        return SDL_SetError("Utility dialog requires the PSP renderer");
    }
    data = renderer->driverdata;
    if (begin) {
        if (SDL_RenderFlush(renderer) < 0 || checkQueueCompletion(data) < 0) {
            return -1;
        }
    } else {
        void *display = NULL;
        int pitch, format;
        size_t bytes = getMemorySize(PSP_FRAME_BUFFER_WIDTH, PSP_SCREEN_HEIGHT, data->drawBufferFormat);
        if (sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE) < 0) {
            return SDL_SetError("Couldn't synchronize PSP utility dialog");
        }
        sceDisplayWaitVblankStart();
        if (sceDisplayGetFrameBuf(&display, &pitch, &format, PSP_DISPLAY_SETBUF_IMMEDIATE) < 0 ||
            pitch != PSP_FRAME_BUFFER_WIDTH || format != data->drawBufferFormat) {
            return SDL_SetError("Unexpected PSP utility framebuffer format");
        }
        if (display == data->frontbuffer) {
            data->frontbuffer = data->backbuffer;
            data->backbuffer = display;
        } else if (display != data->backbuffer) {
            return SDL_SetError("Unexpected PSP utility framebuffer address");
        }
        /* The utility rendered to both buffers through the GE. */
        sceKernelDcacheInvalidateRange(data->frontbuffer, bytes);
        sceKernelDcacheInvalidateRange(data->backbuffer, bytes);
    }
    if (startGPUList(data) < 0) {
        return -1;
    }
    emitRenderTarget(data, NULL);
    sceGuDispBuffer(PSP_SCREEN_WIDTH, PSP_SCREEN_HEIGHT, vrelptr(data->backbuffer), PSP_FRAME_BUFFER_WIDTH);
    sceGuOffset(2048 - (PSP_SCREEN_WIDTH >> 1), 2048 - (PSP_SCREEN_HEIGHT >> 1));
    sceGuViewport(2048, 2048, PSP_SCREEN_WIDTH, PSP_SCREEN_HEIGHT);
    sceGuScissor(0, 0, PSP_SCREEN_WIDTH, PSP_SCREEN_HEIGHT);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuDisable(GU_DEPTH_TEST);
    sceGuDisable(GU_TEXTURE_2D);
    sceGuDisable(GU_ALPHA_TEST);
    sceGuDisable(GU_STENCIL_TEST);
    sceGuDisable(GU_BLEND);
    sceGuDisable(GU_CULL_FACE);
    sceGuDisable(GU_LIGHTING);
    sceGuDisable(GU_FOG);
    sceGuDisable(GU_COLOR_TEST);
    sceGuDisable(GU_COLOR_LOGIC_OP);
    sceGuPixelMask(0);
    sceGuShadeModel(GU_FLAT);
    sceGuTexFunc(GU_TFX_MODULATE, GU_TCC_RGBA);
    sceGuTexScale(1.0f, 1.0f);
    sceGuTexOffset(0.0f, 0.0f);
    sceGuColor(GU_RGBA(renderer->color.r, renderer->color.g, renderer->color.b, renderer->color.a));
    data->texture_enabled = SDL_FALSE;
    data->blendInfo.shade = GU_FLAT;
    data->blendInfo.mode = SDL_BLENDMODE_INVALID;
    data->draw_alpha = renderer->color.a;
    data->drawstate.dirty = SDL_TRUE;
    data->target_dirty = data->bound_target != NULL;
    return finishAndSyncGPUList(data);
}

static int PSP_RenderPresent(SDL_Renderer *renderer)
{
    PSP_RenderData *data = (PSP_RenderData *)renderer->driverdata;

    if (checkQueueCompletion(data) < 0) {
        return -1;
    }

    /* GU swap uses its cached framebuffer pointer and format. Restore
     * the screen before swapping even if the last queue drew to a target
     * and no subsequent screen commands were queued. */
    if (!data->screen_drawbuffer) {
        if (startGPUList(data) < 0) {
            return -1;
        }
        emitRenderTarget(data, NULL);
        /* The draw-buffer command is already emitted, even if its
         * fence fails. Restore the logical target on the next queue. */
        data->target_dirty = data->bound_target != NULL;
        data->drawstate.dirty = SDL_TRUE;
        if (finishAndSyncGPUList(data) < 0) {
            return -1;
        }
    }

    if (data->vsync) {
        sceDisplayWaitVblankStart();
    }

    data->backbuffer = data->frontbuffer;
    data->frontbuffer = vabsptr(sceGuSwapBuffers());

    return 0;
}

static void PSP_DestroyTexture(SDL_Renderer *renderer, SDL_Texture *texture)
{
    PSP_Texture *psp_tex = (PSP_Texture *)texture->driverdata;
    PSP_RenderData *data = (PSP_RenderData *)renderer->driverdata;

    if (!data) {
        return;
    }

    if (!psp_tex) {
        return;
    }

    /* The core ignores a failed unbind during destruction. Do not retain
     * an SDL_Texture pointer that the core is about to free. */
    if (data->bound_target == texture) {
        renderer->target = NULL;
        renderer->viewport = renderer->viewport_backup;
        renderer->clip_rect = renderer->clip_rect_backup;
        renderer->clipping_enabled = renderer->clipping_enabled_backup;
        renderer->scale = renderer->scale_backup;
        renderer->logical_w = renderer->logical_w_backup;
        renderer->logical_h = renderer->logical_h_backup;
        selectRenderTarget(data, NULL);
    }
    texture->driverdata = NULL;
    if (waitPendingGPUList(data) < 0) {
        psp_tex->retired_next = data->retired_textures;
        data->retired_textures = psp_tex;
        return;
    }
    releaseRetiredTexture(psp_tex);
}

static SDL_bool gu_quarantined;

static void PSP_DestroyRenderer(SDL_Renderer *renderer)
{
    PSP_RenderData *data = (PSP_RenderData *)renderer->driverdata;
    if (data) {
        /* Retry a transient failure at the final ownership boundary.
         * On a persistent GE failure, deliberately retain GPU-owned
         * storage instead of recycling memory that may still be read. */
        if (waitPendingGPUList(data) < 0 && waitPendingGPUList(data) < 0) {
            gu_quarantined = SDL_TRUE;
            return;
        }
        {
            unsigned int i;
            for (i = 0; i < PSP_RETAINED_ARENAS; ++i) {
                SDL_free(data->retained_vertices[i]);
            }
        }
        sceDisplayWaitVblankStart();
        sceGuDisplay(GU_FALSE);

        sceGuTerm();
        vfree(data->backbuffer);
        vfree(data->frontbuffer);
        SDL_free(data->modulation_vertices);

        SDL_free(data);
    }
}

static void PSP_UpdateVSync(PSP_RenderData *data, SDL_RendererInfo *info, int vsync)
{
    data->vsync = vsync ? SDL_TRUE : SDL_FALSE;
    if (vsync) {
        info->flags |= SDL_RENDERER_PRESENTVSYNC;
    } else {
        info->flags &= ~SDL_RENDERER_PRESENTVSYNC;
    }
}

static int PSP_SetVSync(SDL_Renderer *renderer, const int vsync)
{
    PSP_UpdateVSync(renderer->driverdata, &renderer->info, vsync);
    return 0;
}

static int PSP_CreateRenderer(SDL_Renderer *renderer, SDL_Window *window, Uint32 flags)
{
    PSP_RenderData *data;
    uint32_t bufferSize = 0;

    if (gu_quarantined) {
        return SDL_SetError("PSP GU ownership quarantined after a failed fence");
    }

    data = (PSP_RenderData *)SDL_calloc(1, sizeof(*data));
    if (!data) {
        PSP_DestroyRenderer(renderer);
        return SDL_OutOfMemory();
    }

    /* GU builds its list through the uncached alias. Isolate the list
     * from cached renderer fields and clean the allocation once, before
     * any uncached writes. Never access the list through its cached alias. */
    data->guList = (void *)(((uintptr_t)data->guListStorage + GPU_LIST_CACHE_ALIGNMENT - 1) & ~(uintptr_t)(GPU_LIST_CACHE_ALIGNMENT - 1));
    sceKernelDcacheWritebackInvalidateRange(data->guList, GPU_LIST_STORAGE_BYTES);

    // flush cache so that no stray data remains
    sceKernelDcacheWritebackAll();

    data->drawBufferFormat = pixelFormatToPSPFMT(SDL_GetWindowPixelFormat(window));
    data->screen_drawbuffer = SDL_TRUE;
    data->drawstate.drawablew = PSP_SCREEN_WIDTH;
    data->drawstate.drawableh = PSP_SCREEN_HEIGHT;
    data->drawstate.viewport.w = PSP_SCREEN_WIDTH;
    data->drawstate.viewport.h = PSP_SCREEN_HEIGHT;
    data->drawstate.dirty = SDL_TRUE;

    /* Specific GU init */
    bufferSize = getMemorySize(PSP_FRAME_BUFFER_WIDTH, PSP_SCREEN_HEIGHT, data->drawBufferFormat);
    data->frontbuffer = vramalloc(bufferSize);
    data->backbuffer = vramalloc(bufferSize);
    if (!data->frontbuffer || !data->backbuffer) {
        if (data->frontbuffer) {
            vfree(data->frontbuffer);
        }
        if (data->backbuffer) {
            vfree(data->backbuffer);
        }
        SDL_free(data);
        return SDL_OutOfMemory();
    }
    data->target_capacity = vlargestblock();

    if (sceGuInit() < 0) {
        vfree(data->backbuffer);
        vfree(data->frontbuffer);
        SDL_free(data);
        return SDL_SetError("Couldn't initialize PSP GU");
    }
    if (startGPUList(data) < 0) {
        sceGuTerm();
        vfree(data->backbuffer);
        vfree(data->frontbuffer);
        SDL_free(data);
        return -1;
    }
    sceGuDrawBuffer(data->drawBufferFormat, vrelptr(data->frontbuffer), PSP_FRAME_BUFFER_WIDTH);
    sceGuDispBuffer(PSP_SCREEN_WIDTH, PSP_SCREEN_HEIGHT, vrelptr(data->backbuffer), PSP_FRAME_BUFFER_WIDTH);

    sceGuOffset(2048 - (PSP_SCREEN_WIDTH >> 1), 2048 - (PSP_SCREEN_HEIGHT >> 1));
    sceGuViewport(2048, 2048, PSP_SCREEN_WIDTH, PSP_SCREEN_HEIGHT);

    sceGuDisable(GU_DEPTH_TEST);
    sceGuDisable(GU_TEXTURE_2D);

    sceGuScissor(0, 0, PSP_SCREEN_WIDTH, PSP_SCREEN_HEIGHT);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuDisable(GU_ALPHA_TEST);
    sceGuDisable(GU_STENCIL_TEST);
    sceGuPixelMask(0);
    sceGuShadeModel(GU_FLAT);
    data->blendInfo.shade = GU_FLAT;
    data->blendInfo.mode = SDL_BLENDMODE_INVALID;
    data->draw_alpha = 255;
    sceGuTexFunc(GU_TFX_MODULATE, GU_TCC_RGBA);

    if (finishAndSyncGPUList(data) < 0) {
        if (waitPendingGPUList(data) < 0) {
            gu_quarantined = SDL_TRUE;
            return -1; /* Keep all potentially referenced storage. */
        }
        sceGuTerm();
        vfree(data->backbuffer);
        vfree(data->frontbuffer);
        SDL_free(data);
        return -1;
    }

    sceDisplayWaitVblankStart();
    sceGuDisplay(GU_TRUE);

    renderer->WindowEvent = PSP_WindowEvent;
    renderer->SupportsBlendMode = PSP_SupportsBlendMode;
    renderer->CreateTexture = PSP_CreateTexture;
    renderer->UpdateTexture = PSP_UpdateTexture;
    renderer->LockTexture = PSP_LockTexture;
    renderer->UnlockTexture = PSP_UnlockTexture;
    renderer->SetTextureScaleMode = PSP_SetTextureScaleMode;
    renderer->SetRenderTarget = PSP_SetRenderTarget;
    renderer->QueueSetViewport = PSP_QueueSetViewport;
    renderer->QueueSetDrawColor = PSP_QueueSetViewport;
    renderer->QueueDrawPoints = PSP_QueueDrawPoints;
    renderer->QueueDrawLines = PSP_QueueDrawPoints;
    renderer->QueueGeometry = PSP_QueueGeometry;
    renderer->QueueFillRects = PSP_QueueFillRects;
    renderer->QueueCopy = PSP_QueueCopy;
    renderer->RunCommandQueue = PSP_RunCommandQueue;
    renderer->RenderReadPixels = PSP_RenderReadPixels;
    renderer->RenderPresent = PSP_RenderPresent;
    renderer->DestroyTexture = PSP_DestroyTexture;
    renderer->DestroyRenderer = PSP_DestroyRenderer;
    renderer->SetVSync = PSP_SetVSync;
    renderer->info = PSP_RenderDriver.info;
    renderer->driverdata = data;
    renderer->window = window;
    PSP_UpdateVSync(data, &renderer->info, (flags & SDL_RENDERER_PRESENTVSYNC) != 0);

    return 0;
}

SDL_RenderDriver PSP_RenderDriver = {
    .CreateRenderer = PSP_CreateRenderer,
    .info = {
        .name = "PSP",
        .flags = SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC | SDL_RENDERER_TARGETTEXTURE,
        .num_texture_formats = 4,
        .texture_formats = {
            [0] = SDL_PIXELFORMAT_BGR565,
            [1] = SDL_PIXELFORMAT_ABGR1555,
            [2] = SDL_PIXELFORMAT_ABGR4444,
            [3] = SDL_PIXELFORMAT_ABGR8888,
        },
        .max_texture_width = 512,
        .max_texture_height = 512,
    }
};

#endif /* SDL_VIDEO_RENDER_PSP */

/* vi: set ts=4 sw=4 expandtab: */
