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
#include "SDL_render_psp_c.h"

#include <sys/param.h>
#include <pspdisplay.h>
#include <pspgu.h>
/* Opt in with an SDK providing the sceGup packet recorder. */
#ifdef SDL_PSP_USE_GUP
#include <pspgup.h>
#endif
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
#define PSP_MAX_RETIRED_PALETTE_VERSIONS 8
#define PSP_MAX_INFLIGHT_LISTS 4
#define PSP_MIN_LIST_SEGMENT_BYTES 2048u

static inline Uint8 quantizeColor(float value, float scale)
{
    const float scaled = value * scale;
    if (!(scaled > 0.0f)) {
        return 0;
    }
    if (scaled >= 1.0f) {
        return 255;
    }
    /* Exact positive round-to-nearest, ties away from zero. Avoid the
     * out-of-line libm roundf call and the unsigned float conversion.
     * Adding 0.5f directly can misround near a half-integer. */
    const float channel = scaled * 255.0f;
    const int whole = (int)channel;
    return (Uint8)(whole + (channel - (float)whole >= 0.5f));
}

static inline Uint32 packColor(const SDL_FColor *color, float scale)
{
    return GU_RGBA(quantizeColor(color->r, scale), quantizeColor(color->g, scale),
                   quantizeColor(color->b, scale), quantizeColor(color->a, 1.0f));
}

static inline bool sameSampling(const SDL_RenderCommand *a, const SDL_RenderCommand *b)
{
    return a->data.draw.texture_scale_mode == b->data.draw.texture_scale_mode &&
           a->data.draw.texture_address_mode_u == b->data.draw.texture_address_mode_u &&
           a->data.draw.texture_address_mode_v == b->data.draw.texture_address_mode_v;
}

typedef struct
{
    uint8_t shade; /**< GU_FLAT or GU_SMOOTH */
    SDL_BlendMode mode; /**< Current SDL blend mode. */
} PSP_BlendInfo;

typedef struct
{
    SDL_Rect viewport;
    SDL_Rect cliprect;
    bool cliprect_enabled;
    bool dirty;
    bool visible;
    int drawablew;
    int drawableh;
} PSP_DrawstateCache;

typedef struct
{
    const void *address;
    Uint32 width, height, pitch;
    int format, swizzled, filter, wrap_u, wrap_v;
    bool valid;
} PSP_TextureState;


typedef struct PSP_Texture PSP_Texture;

typedef struct PSP_PaletteVersion
{
    struct PSP_PaletteVersion *retired_next;
    Uint64 last_fence_epoch;
    Uint32 colors[256] __attribute__((aligned(64)));
} PSP_PaletteVersion;

typedef struct PSP_Palette
{
    PSP_PaletteVersion *current;
} PSP_Palette;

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
    bool texture_enabled;
    PSP_BlendInfo blendInfo;         /**< current blend info */
    PSP_DrawstateCache drawstate;
    SDL_Texture *bound_target;
    bool target_dirty;
    bool screen_drawbuffer;
    size_t target_capacity;
    Uint64 texture_clock;
    Uint64 submission_id;
    uint8_t drawBufferFormat;        /**< GU_PSM_8888 or GU_PSM_5650 or GU_PSM_4444 */
    bool queued_axis_quads;
    bool vsync;
    bool present_vcount_valid;
    unsigned int present_vcount;
    Uint8 draw_alpha;
    int draw_filter;
    void *modulation_vertices;   /**< Lazily allocated, owned until GE synchronization. */
    size_t modulation_used;
    bool queue_failed;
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
    PSP_PaletteVersion *bound_palette; /* Last CLUTLOAD in the ordered GE stream. */
    PSP_PaletteVersion *retired_palettes;
    Uint64 palette_fence_epoch;
    unsigned int retired_palette_count;
    PSP_PaletteVersion *spare_palettes;
    unsigned int spare_palette_count;

    /* PSP-only: the generic object-validation path performs a locked hash
     * lookup per public render call. The PSP backend owns GE submission and
     * already validates its own state, so it requests the fast parameter
     * check level unless the application explicitly chose a level. The hint
     * is reset on renderer destruction so no later renderer is affected. */
    bool lowered_param_checks;  /**< true if we lowered the hint on create. */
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
    bool locked;
    SDL_Rect locked_rect;
    bool border_dirty;
    bool full_writeback;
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
    PSP_Texture *retired_next;
    PSP_Palette *palette;
};

typedef struct
{
    float x, y, z;
} VertV;

typedef struct
{
    uint32_t col;
    float x, y, z;
} VertCV;

typedef struct
{
    float u, v;
    uint32_t col;
    float x, y, z;
} VertTCV;

typedef struct
{
    float u, v;
    float x, y, z;
} VertTV;

/* Vertices are written to four-byte-aligned arenas. Keep natural alignment
 * for word stores while asserting the exact GE vertex layouts. */

SDL_COMPILE_TIME_ASSERT(psp_position_vertex_size, sizeof(VertV) == 12);
SDL_COMPILE_TIME_ASSERT(psp_color_vertex_size, sizeof(VertCV) == 16);
SDL_COMPILE_TIME_ASSERT(psp_textured_color_vertex_size, sizeof(VertTCV) == 24);
SDL_COMPILE_TIME_ASSERT(psp_color_vertex_offsets, offsetof(VertCV, x) == 4);
SDL_COMPILE_TIME_ASSERT(psp_textured_color_vertex_offsets, offsetof(VertTCV, col) == 8 && offsetof(VertTCV, x) == 12);
SDL_COMPILE_TIME_ASSERT(psp_vertex_alignment, _Alignof(VertV) == 4 && _Alignof(VertCV) == 4 && _Alignof(VertTCV) == 4 && _Alignof(VertTV) == 4);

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
        return (SDL_SetError("PSP GU list has no trustworthy completion boundary"), -1);
    }
    if (data->list_state == PSP_LIST_SUBMITTED || data->list_state == PSP_LIST_FENCE_FAILED) {
        if (sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE) < 0) {
            data->bound_palette = NULL;
            data->list_state = PSP_LIST_FENCE_FAILED;
            return (SDL_SetError("Couldn't retire PSP GPU list"), -1);
        }
        data->list_state = PSP_LIST_IDLE;
        ++data->palette_fence_epoch;
        data->modulation_used = 0;
        data->retained_count = 0;
        data->list_count = 0;
        data->next_list_offset = 0;
        while (data->retired_textures) {
            PSP_Texture *texture = data->retired_textures;
            data->retired_textures = texture->retired_next;
            releaseRetiredTexture(texture);
        }
        while (data->retired_palettes) {
            PSP_PaletteVersion *palette = data->retired_palettes;
            data->retired_palettes = palette->retired_next;
            if (data->spare_palette_count < PSP_MAX_RETIRED_PALETTE_VERSIONS) {
                palette->retired_next = data->spare_palettes;
                data->spare_palettes = palette;
                ++data->spare_palette_count;
            } else {
                SDL_aligned_free(palette);
            }
        }
        data->retired_palette_count = 0;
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
        data->queue_failed = false;
        return (SDL_SetError("Previous PSP render queue failed"), -1);
    }
    return 0;
}

static bool PSP_RenderPresent(SDL_Renderer *renderer);

int SDL_PSP_RenderGetProp(SDL_Renderer *r, enum SDL_PSP_RenderProps which, void **out)
{
    PSP_RenderData *rd;
    if (!r || r->RenderPresent != PSP_RenderPresent || !r->internal || !out) {
        return (SDL_InvalidParamError("PSP framebuffer query"), -1);
    }
    rd = r->internal;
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
    return (SDL_InvalidParamError("which"), -1);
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
    case SDL_PIXELFORMAT_INDEX8:
        return GU_PSM_T8;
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
    case GU_PSM_T8:
        return (width + 15) & ~15;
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
    case GU_PSM_T8:
        return (height + 7) & ~7;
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
    PSP_RenderData *data = (PSP_RenderData *)renderer->internal;
    if (renderer->target) {
        SDL_Texture *texture = (SDL_Texture *)renderer->target;
        PSP_Texture *psp_tex = (PSP_Texture *)texture->internal;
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
                               const SDL_FRect *src, const SDL_FRect *dst)
{
    size_t i;
    float x = dst->x;
    float u = (float)src->x;
    const float ratio = slices > 1 ? (float)src->w / dst->w : 0.0f;

    for (i = 0; i < slices; ++i, verts += 2) {
        const bool last = i == slices - 1;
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

static bool textureInVRAM(const PSP_Texture *psp_tex)
{
    return psp_tex->storage == PSP_TEXTURE_VRAM_LINEAR ||
           psp_tex->storage == PSP_TEXTURE_VRAM_SWIZZLED;
}

static bool textureIsSwizzled(const PSP_Texture *psp_tex)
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
    const bool swizzled = textureIsSwizzled(psp_tex);
    const size_t size = swizzled ? psp_tex->swizzledSize : psp_tex->size;
    void *ram = SDL_malloc(size);
    if (!ram) {
        return (SDL_OutOfMemory(), -1);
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
    PSP_RenderData *data = renderer->internal;
    PSP_Texture *psp_tex = texture->internal;
    void *vram;

    if (textureInVRAM(psp_tex)) {
        return 0;
    }
    while (vlargestblock() < psp_tex->size) {
        SDL_Texture *candidate;
        SDL_Texture *victim = NULL;
        int best_priority = 3;
        for (candidate = renderer->textures; candidate; candidate = candidate->next) {
            PSP_Texture *other = candidate->internal;
            int priority;
            if (candidate == texture || !other || !textureInVRAM(other) || other->locked) {
                continue;
            }
            priority = candidate == data->bound_target ? 2 : (candidate->access == SDL_TEXTUREACCESS_TARGET ? 1 : 0);
            if (!victim || priority < best_priority ||
                (priority == best_priority && other->last_used < ((PSP_Texture *)victim->internal)->last_used)) {
                victim = candidate;
                best_priority = priority;
            }
        }
        if (!victim || evictTexture(victim->internal) < 0) {
            return (SDL_OutOfMemory(), -1);
        }
    }
    vram = vramalloc(psp_tex->size);
    if (!vram) {
        return (SDL_OutOfMemory(), -1);
    }
    SDL_memcpy(vram, psp_tex->data, psp_tex->size);
    sceKernelDcacheWritebackRange(vram, psp_tex->size);
    SDL_free(psp_tex->data);
    psp_tex->data = vram;
    psp_tex->storage = PSP_TEXTURE_VRAM_LINEAR;
    psp_tex->border_dirty = true;
    return 0;
}

static inline void prepareTextureForUpload(SDL_Renderer *renderer, SDL_Texture *texture)
{
    PSP_RenderData *data = renderer->internal;
    PSP_Texture *psp_tex = (PSP_Texture *)texture->internal;
    void *vram;
    bool swizzled;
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
    PSP_Texture *psp_tex = (PSP_Texture *)texture->internal;
    void *linearData;

    if (!textureIsSwizzled(psp_tex)) {
        if (texture->access == SDL_TEXTUREACCESS_TARGET && textureInVRAM(psp_tex)) {
            sceKernelDcacheInvalidateRange(psp_tex->data, psp_tex->size);
        }
        return 0;
    }

    linearData = SDL_malloc(psp_tex->size);
    if (!linearData) {
        return (SDL_OutOfMemory(), -1);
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
        return (SDL_SetError("PSP GU list has no trustworthy start boundary"), -1);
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
        return (SDL_SetError("Couldn't start PSP GPU list"), -1);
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
        data->bound_palette = NULL;
        data->list_state = PSP_LIST_POISONED;
        return (SDL_SetError("Couldn't finish PSP GPU list"), -1);
    }
    data->list_state = PSP_LIST_SUBMITTED;
    if ((size_t)bytes > data->list_capacity) {
        data->next_list_offset = PSP_GPU_LIST_SIZE_BYTES;
        return (SDL_SetError("PSP GPU list exceeded its capacity"), -1);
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
        return (SDL_SetError("PSP GPU list too small for a render command"), -1);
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
    case SDL_BLENDMODE_BLEND_PREMULTIPLIED:
        sceGuBlendFunc(GU_ADD, GU_FIX, GU_ONE_MINUS_SRC_ALPHA, 0x00FFFFFF, 0);
        sceGuEnable(GU_BLEND);
        break;
    case SDL_BLENDMODE_ADD:
        sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_FIX, 0, 0x00FFFFFF);
        sceGuEnable(GU_BLEND);
        break;
    case SDL_BLENDMODE_ADD_PREMULTIPLIED:
        sceGuBlendFunc(GU_ADD, GU_FIX, GU_FIX, 0x00FFFFFF, 0x00FFFFFF);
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

static bool PSP_SupportsBlendMode(SDL_Renderer *renderer, SDL_BlendMode blendMode)
{
    switch (blendMode) {
    case SDL_BLENDMODE_NONE:
    case SDL_BLENDMODE_BLEND:
    case SDL_BLENDMODE_BLEND_PREMULTIPLIED:
    case SDL_BLENDMODE_ADD:
    case SDL_BLENDMODE_ADD_PREMULTIPLIED:
    case SDL_BLENDMODE_MOD:
    case SDL_BLENDMODE_MUL:
        return true;
    default:
        return false;
    }
}

/* Palette versions are immutable while a GE CLUTLOAD may read them.
 * Fence epochs change at every successful completion, including list
 * rollovers within a queue. Only a CLUTLOAD references the backing bytes. */
static PSP_PaletteVersion *createPaletteVersion(PSP_RenderData *data)
{
    PSP_PaletteVersion *version = data->spare_palettes;
    if (version) {
        data->spare_palettes = version->retired_next;
        --data->spare_palette_count;
        version->retired_next = NULL;
    } else {
        version = SDL_aligned_alloc_zero(64, sizeof(*version));
    }
    if (version) {
        version->last_fence_epoch = SDL_MAX_UINT64;
    }
    return version;
}

static void retirePaletteVersion(PSP_RenderData *data, PSP_PaletteVersion *version)
{
    if (data->bound_palette == version) {
        data->bound_palette = NULL;
    }
    version->retired_next = data->retired_palettes;
    data->retired_palettes = version;
    ++data->retired_palette_count;
}

static bool PSP_CreatePalette(SDL_Renderer *renderer, SDL_TexturePalette *palette)
{
    PSP_Palette *psp_palette = SDL_calloc(1, sizeof(*psp_palette));
    if (!psp_palette) {
        return false;
    }
    psp_palette->current = createPaletteVersion(renderer->internal);
    if (!psp_palette->current) {
        SDL_free(psp_palette);
        return false;
    }
    palette->internal = psp_palette;
    return true;
}

static bool PSP_UpdatePalette(SDL_Renderer *renderer, SDL_TexturePalette *palette, int ncolors, SDL_Color *colors)
{
    PSP_RenderData *data = renderer->internal;
    PSP_Palette *psp_palette = palette->internal;
    PSP_PaletteVersion *version;
    int i;
    if (!psp_palette || ncolors < 0 || ncolors > 256) {
        return SDL_InvalidParamError("palette");
    }
    if (data->list_state > PSP_LIST_SUBMITTED || data->queue_failed) {
        if (checkQueueCompletion(data) < 0) {
            return false;
        }
    }
    version = psp_palette->current;
    if (data->list_state == PSP_LIST_SUBMITTED && version->last_fence_epoch == data->palette_fence_epoch) {
        PSP_PaletteVersion *replacement = NULL;
        /* Bound extra storage across all live palettes, not per texture.
         * On allocation pressure, use the original synchronous path. */
        if (data->retired_palette_count < PSP_MAX_RETIRED_PALETTE_VERSIONS) {
            replacement = createPaletteVersion(data);
        }
        if (replacement) {
            retirePaletteVersion(data, version);
            psp_palette->current = version = replacement;
        } else {
            if (checkQueueCompletion(data) < 0) {
                return false;
            }
        }
    }
    if (data->bound_palette == version) {
        data->bound_palette = NULL;
    }
    for (i = 0; i < ncolors; ++i) {
        version->colors[i] = GU_RGBA(colors[i].r, colors[i].g, colors[i].b, colors[i].a);
    }
    SDL_memset(version->colors + ncolors, 0, (256 - ncolors) * sizeof(Uint32));
    sceKernelDcacheWritebackRange(version->colors, sizeof(version->colors));
    return true;
}

static void PSP_DestroyPalette(SDL_Renderer *renderer, SDL_TexturePalette *palette)
{
    PSP_RenderData *data = renderer->internal;
    PSP_Palette *psp_palette = palette->internal;
    SDL_Texture *texture;
    palette->internal = NULL;
    if (!psp_palette) {
        return;
    }
    for (texture = renderer->textures; texture; texture = texture->next) {
        PSP_Texture *psp_tex = texture->internal;
        if (psp_tex && psp_tex->palette == psp_palette) {
            psp_tex->palette = NULL;
        }
    }
    if (data->bound_palette == psp_palette->current) {
        data->bound_palette = NULL;
    }
    if (waitPendingGPUList(data) < 0) {
        retirePaletteVersion(data, psp_palette->current);
    } else {
        SDL_aligned_free(psp_palette->current);
    }
    SDL_free(psp_palette);
}

/* The core changes texture->palette before calling this hook. If the
 * previous palette is shared, it need not have flushed the texture's
 * queued draws. Keep the old backend binding until those draws submit.
 * A detached palette cannot queue new draws until another is assigned. */
static bool PSP_ChangeTexturePalette(SDL_Renderer *renderer, SDL_Texture *texture)
{
    PSP_Texture *psp_tex = texture->internal;
    PSP_Palette *palette = texture->palette ? texture->palette->internal : NULL;
    bool result = true;
    if (psp_tex->palette != palette && texture->last_command_generation == renderer->render_command_generation) {
        result = SDL_FlushRenderer(renderer);
    }
    psp_tex->palette = palette;
    return result;
}

static bool PSP_CreateTexture(SDL_Renderer *renderer, SDL_Texture *texture, SDL_PropertiesID create_props)
{
    PSP_RenderData *data = renderer->internal;
    PSP_Texture *psp_tex = (PSP_Texture *)SDL_calloc(1, sizeof(PSP_Texture));

    if (!psp_tex) {
        return SDL_OutOfMemory();
    }

    psp_tex->format = pixelFormatToPSPFMT(texture->format);
    psp_tex->textureWidth = calculateNextPow2(texture->w);
    psp_tex->textureHeight = calculateNextPow2(texture->h);
    /* Replicate the logical edge for linear filtering of NPOT textures. */
    psp_tex->width = calculatePitchForTextureFormatAndAccess(texture->w + (texture->w < psp_tex->textureWidth), psp_tex->format, texture->access);
    psp_tex->height = texture->h + (texture->h < psp_tex->textureHeight);
    if (texture->access == SDL_TEXTUREACCESS_TARGET &&
        getMemorySize(psp_tex->width, psp_tex->height, psp_tex->format) > data->target_capacity) {
        /* Preserve the original admission limit. Prefer the inexpensive
         * bottom row over an extra 64-pixel draw-buffer pitch. */
        psp_tex->width = calculatePitchForTextureFormatAndAccess(texture->w, psp_tex->format, texture->access);
        if (getMemorySize(psp_tex->width, psp_tex->height, psp_tex->format) > data->target_capacity) {
            psp_tex->height = texture->h;
        }
    }
    psp_tex->border_dirty = texture->access == SDL_TEXTUREACCESS_TARGET;
    psp_tex->pitch = psp_tex->width * SDL_BYTESPERPIXEL(texture->format);
    psp_tex->swizzledWidth = psp_tex->format == GU_PSM_T8 ? SDL_max(psp_tex->textureWidth, psp_tex->width) : psp_tex->textureWidth;
    psp_tex->swizzledHeight = calculateHeightForSwizzledTexture(psp_tex->height, psp_tex->format);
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
    texture->internal = psp_tex;

    return true;
}

static __attribute__((noinline))
bool lockTextureStorage(SDL_Renderer *renderer, SDL_Texture *texture,
                        const SDL_Rect *rect, void **pixels, int *pitch)
{
    PSP_Texture *psp_tex = (PSP_Texture *)texture->internal;

    if (!rect || !pixels || !pitch) {
        return SDL_SetError("Invalid PSP texture lock arguments");
    }
    if (rect->x < 0 || rect->y < 0 || rect->w <= 0 || rect->h <= 0 ||
        rect->w > texture->w || rect->h > texture->h ||
        rect->x > texture->w - rect->w || rect->y > texture->h - rect->h) {
        return SDL_SetError("PSP texture lock rectangle is out of bounds");
    }
    if (psp_tex->locked) {
        return SDL_SetError("PSP texture is already locked");
    }

    if (checkQueueCompletion(renderer->internal) < 0) {
        return false;
    }

    const bool was_swizzled = textureIsSwizzled(psp_tex);
    if (prepareTextureForDownload(texture) < 0) {
        return false;
    }

    *pixels =
        (void *)((Uint8 *)psp_tex->data + rect->y * psp_tex->pitch +
                 rect->x * SDL_BYTESPERPIXEL(texture->format));
    *pitch = psp_tex->pitch;
    psp_tex->locked_rect = *rect;
    psp_tex->full_writeback = was_swizzled;
    psp_tex->locked = true;

    return true;
}

/* Preserve the screen binding across a successful internal flush.
 * A public flush still invalidates it for external GE users. */
static __attribute__((noinline, section(".psp_swizzled_update")))
bool submitScreenQueue(SDL_Renderer *renderer)
{
    if (!SDL_FlushRenderer(renderer)) {
        return false;
    }
    ((PSP_RenderData *)renderer->internal)->target_dirty = false;
    return true;
}

static __attribute__((noinline, optimize("Os"), section(".psp_swizzled_update")))
bool PSP_LockTexture(SDL_Renderer *renderer, SDL_Texture *texture,
                     const SDL_Rect *rect, void **pixels, int *pitch)
{
    PSP_Texture *psp_tex = texture->internal;
    if (!lockTextureStorage(renderer, texture, rect, pixels, pitch)) {
        return false;
    }
    /* A lone screen clear cannot sample the locked texture. Let the GE
     * run it while the CPU fills the streaming image. */
    if (texture->access == SDL_TEXTUREACCESS_STREAMING && psp_tex->format != GU_PSM_T8 &&
        !renderer->target && renderer->render_commands &&
        renderer->render_commands == renderer->render_commands_tail &&
        renderer->render_commands->command == SDL_RENDERCMD_CLEAR &&
        !submitScreenQueue(renderer)) {
        psp_tex->locked = false;
        *pixels = NULL;
        return false;
    }

    return true;
}

static void PSP_UnlockTexture(SDL_Renderer *renderer, SDL_Texture *texture)
{
    PSP_Texture *psp_tex = texture->internal;
    if (!psp_tex->locked) {
        return;
    }
    const int bpp = SDL_BYTESPERPIXEL(texture->format);
    const SDL_Rect *rect = &psp_tex->locked_rect;
    Uint8 *pixels = psp_tex->data;
    const size_t first = rect->y * psp_tex->pitch + rect->x * bpp;
    size_t last = (rect->y + rect->h - 1) * psp_tex->pitch + (rect->x + rect->w) * bpp;
    if (texture->access != SDL_TEXTUREACCESS_TARGET) {
        const bool right_edge = texture->w < psp_tex->textureWidth && rect->x + rect->w == texture->w;
        if (right_edge) {
            Uint8 *right = pixels + rect->y * psp_tex->pitch + texture->w * bpp;
            switch (bpp) {
            case 1:
                for (int y = 0; y < rect->h; ++y, right += psp_tex->pitch) right[0] = right[-1];
                break;
            case 2:
                for (int y = 0; y < rect->h; ++y, right += psp_tex->pitch) SDL_memcpy(right, right - 2, 2);
                break;
            case 4:
                for (int y = 0; y < rect->h; ++y, right += psp_tex->pitch) SDL_memcpy(right, right - 4, 4);
                break;
            }
            last += bpp;
        }
        if (texture->h < psp_tex->textureHeight && rect->y + rect->h == texture->h) {
            Uint8 *bottom = pixels + texture->h * psp_tex->pitch + rect->x * bpp;
            SDL_memcpy(bottom, bottom - psp_tex->pitch, (rect->w + right_edge) * bpp);
            last += psp_tex->pitch;
        }
    } else {
        psp_tex->border_dirty = true;
    }
    /* A newly unswizzled allocation is entirely CPU-written. All other
     * mutations own only the touched rectangle and its replicated edges. */
    if (psp_tex->full_writeback) {
        sceKernelDcacheWritebackRange(pixels, psp_tex->size);
    } else {
        sceKernelDcacheWritebackRange(pixels + first, last - first);
    }
    psp_tex->locked = false;
}

/* The GE only samples static textures. Retire queued samples before
 * updating tiles in place, keeping the existing allocation.
 * The PSP linker places this uncommon path after the main text section. */
static __attribute__((noinline, optimize("Os"), section(".psp_swizzled_update")))
void writeSwizzledRow(Uint8 *tiles, int pitch, int y, int x,
                      const Uint8 *pixels, int length)
{
    Uint8 *row = tiles + (y & ~7) * pitch + (y & 7) * 16;
    /* Finish a leading partial tile before entering the fixed-stride loop. */
    while (x & 15) {
        row[(x & ~15) * 8 + (x & 15)] = *pixels++;
        ++x;
        if (--length == 0) {
            return;
        }
    }
    /* Adjacent 16-byte segments start 128 bytes apart in tile order. */
    const int whole = length & ~15;
    Uint8 *dst = row + x * 8;
    if (((uintptr_t)pixels & 3) == 0) {
        for (int i = 0; i != whole; i += 16) {
            memcpy(__builtin_assume_aligned(dst + i * 8, 4), __builtin_assume_aligned(pixels + i, 4), 16);
        }
    } else {
        for (int i = 0; i != whole; i += 16) {
            memcpy(__builtin_assume_aligned(dst + i * 8, 4), pixels + i, 16);
        }
    }
    for (int i = whole; i < length; ++i) {
        dst[whole * 8 + (i - whole)] = pixels[i];
    }
}

static __attribute__((noinline, optimize("O2"), section(".psp_swizzled_update")))
bool updateSwizzledTexture(SDL_Renderer *renderer, SDL_Texture *texture,
                           const SDL_Rect *rect, const Uint8 *pixels, int pitch)
{
    PSP_Texture *psp_tex = texture->internal;
    if (!rect) {
        return SDL_SetError("Invalid PSP texture lock arguments");
    }
    if (rect->x < 0 || rect->y < 0 || rect->w <= 0 || rect->h <= 0 ||
        rect->w > texture->w || rect->h > texture->h ||
        rect->x > texture->w - rect->w || rect->y > texture->h - rect->h) {
        return SDL_SetError("PSP texture lock rectangle is out of bounds");
    }
    if (psp_tex->locked) {
        return SDL_SetError("PSP texture is already locked");
    }
    if (checkQueueCompletion(renderer->internal) < 0) {
        return false;
    }

    const int bpp = SDL_BYTESPERPIXEL(texture->format);
    const int x = rect->x * bpp;
    const int length = rect->w * bpp;
    const bool right = rect->x + rect->w == texture->w && texture->w < psp_tex->textureWidth;
    const bool bottom = rect->y + rect->h == texture->h && texture->h < psp_tex->textureHeight;
    const int end_y = rect->y + rect->h + bottom;
    const int tile_pitch = psp_tex->swizzledPitch;
    Uint8 *tiles = psp_tex->data;
    const int tile_x = x >> 4;
    const int last_tile_x = (x + length + (right ? bpp : 0) - 1) >> 4;
    for (int y = rect->y; y < end_y; ++y) {
        const int source_y = SDL_min(y - rect->y, rect->h - 1);
        const Uint8 *row = pixels + source_y * pitch;
        writeSwizzledRow(tiles, tile_pitch, y, x, row, length);
        if (right) {
            writeSwizzledRow(tiles, tile_pitch, y, x + length, row + length - bpp, bpp);
        }
    }
    for (int y = rect->y & ~7; y < end_y; y += 8) {
        sceKernelDcacheWritebackRange(tiles + y * tile_pitch + tile_x * 128,
                                     (last_tile_x - tile_x + 1) * 128);
    }
    if (psp_tex->storage == PSP_TEXTURE_RAM_LINEAR) {
        psp_tex->storage = PSP_TEXTURE_RAM_SWIZZLED;
    }
    return true;
}

static __attribute__((noinline)) bool PSP_UpdateTexture(SDL_Renderer *renderer, SDL_Texture *texture,
                             const SDL_Rect *rect, const void *pixels, int pitch)
{
    const Uint8 *src;
    Uint8 *dst;
    int row, length, dpitch;
    src = pixels;

    if (!PSP_LockTexture(renderer, texture, rect, (void **)&dst, &dpitch)) {
        return false;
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

    return true;
}

static __attribute__((section(".psp_swizzled_update")))
bool PSP_UpdateTextureSwizzled(SDL_Renderer *renderer, SDL_Texture *texture,
                              const SDL_Rect *rect, const void *pixels, int pitch)
{
    PSP_Texture *psp_tex = texture->internal;
    /* Only convert a linear allocation when the upload covers every tile.
     * Matching widths excludes narrow rows padded to a 16-byte pitch.
     * The writer validates the rectangle and retires GE reads first. */
    if (texture->access == SDL_TEXTUREACCESS_STATIC &&
        (textureIsSwizzled(psp_tex) ||
         (psp_tex->storage == PSP_TEXTURE_RAM_LINEAR && psp_tex->format == GU_PSM_8888 &&
          rect && rect->w == psp_tex->swizzledWidth && rect->h == psp_tex->swizzledHeight &&
          psp_tex->width == psp_tex->swizzledWidth))) {
        return updateSwizzledTexture(renderer, texture, rect, pixels, pitch);
    }
    return PSP_UpdateTexture(renderer, texture, rect, pixels, pitch);
}

/* Change the logical target immediately, but emit framebuffer state in
 * the next render list. Resident storage can remain referenced by earlier
 * submitted segments; GE execution order preserves the dependency. */
static void selectRenderTarget(PSP_RenderData *data, SDL_Texture *texture)
{
    if (texture) {
        PSP_Texture *psp_tex = (PSP_Texture *)texture->internal;
        data->drawstate.drawablew = texture->w;
        data->drawstate.drawableh = texture->h;
        touchTexture(data, psp_tex);
    } else {
        data->drawstate.drawablew = PSP_SCREEN_WIDTH;
        data->drawstate.drawableh = PSP_SCREEN_HEIGHT;
    }
    data->drawstate.dirty = true;
    data->bound_target = texture;
    data->target_dirty = true;
}

static void emitRenderTarget(PSP_RenderData *data, SDL_Texture *texture)
{
    /* sceGuDrawBuffer also updates the GU clear format. DrawBufferList
     * alone would leave sceGuClear using the wrong pixel format. */
    if (texture) {
        PSP_Texture *psp_tex = (PSP_Texture *)texture->internal;
        sceGuDrawBuffer(psp_tex->format, vrelptr(psp_tex->data), psp_tex->width);
    } else {
        sceGuDrawBuffer(data->drawBufferFormat, vrelptr(data->frontbuffer), PSP_FRAME_BUFFER_WIDTH);
    }
    data->screen_drawbuffer = texture == NULL;
}

static bool PSP_SetRenderTarget(SDL_Renderer *renderer, SDL_Texture *texture)
{
    PSP_RenderData *data = renderer->internal;
    SDL_Texture *previous = data->bound_target;

    /* A resident target change only updates logical state. The previous
     * list owns its storage until the next fence. Migration and recovery
     * from a failed queue, however, require completed GPU work. */
    if (data->queue_failed || data->list_state > PSP_LIST_SUBMITTED ||
        (texture && !textureInVRAM(texture->internal))) {
        if (checkQueueCompletion(data) < 0) {
            renderer->target = previous;
            renderer->view = previous ? &previous->view : &renderer->main_view;
            renderer->current_colorspace = previous ? previous->colorspace : renderer->output_colorspace;
            SDL_SetRenderColorScale(renderer, renderer->desired_color_scale);
            return false;
        }
    }

    if (texture && makeTargetResident(renderer, texture) < 0) {
        /* SDL has already assigned renderer->target. Restore the actual
         * binding on failure, including when the old target was evicted. */
        if (previous && !textureInVRAM(previous->internal)) {
            if (makeTargetResident(renderer, previous) < 0) {
                /* If even recovery allocation fails, the screen is the
                 * only target whose storage is guaranteed to remain valid. */
                previous = NULL;
            }
            /* Even successful rollback may have relocated the old target. */
            selectRenderTarget(data, previous);
        }
        renderer->target = previous;
        renderer->view = previous ? &previous->view : &renderer->main_view;
        renderer->current_colorspace = previous ? previous->colorspace : renderer->output_colorspace;
        SDL_SetRenderColorScale(renderer, renderer->desired_color_scale);
        return SDL_OutOfMemory();
    }
    selectRenderTarget(data, texture);
    return true;
}

static bool PSP_QueueSetViewport(SDL_Renderer *renderer, SDL_RenderCommand *cmd)
{
    return true; /* nothing to do in this backend. */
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

static bool PSP_QueueDrawPoints(SDL_Renderer *renderer, SDL_RenderCommand *cmd, const SDL_FPoint *points, int count)
{
    VertV *verts = (VertV *)allocateVertices(renderer, count, sizeof(VertV), &cmd->data.draw.first);
    int i;

    if (!verts) {
        return false;
    }

    cmd->data.draw.count = count;

    for (i = 0; i < count; i++, verts++, points++) {
        verts->x = points->x;
        verts->y = points->y;
        verts->z = 0.0f;
    }

    return true;
}

/* SDL's affine, flipped and tiled helpers submit a four-corner quad
 * with one constant color and the canonical rectangle index order.
 * Axis-aligned rectangles can use two GE vertices instead of six.
 * Keep fractional coordinates, linear filtering and general geometry
 * on the original triangle path. COPY_EX is a private queue tag here:
 * this backend does not expose a QueueCopyEx callback. */
static bool isIntegralSpriteCoordinate(float x)
{
    return x >= -2048.0f && x <= 2048.0f && x == (float)(int)x;
}

static bool isAxisAlignedQuad(const SDL_RenderCommand *cmd,
                              const SDL_Texture *texture, const float *xy, int xy_stride,
                              int color_stride, const float *uv, int uv_stride,
                              int num_vertices, const void *indices, int num_indices,
                              int size_indices, float scale_x, float scale_y)
{
    float x[4], y[4], u[4], v[4];
    const int *order = indices;
    int i, a, b;
    if (!texture || color_stride != 0 || num_vertices != 4 || !indices ||
        num_indices != 6 || size_indices != sizeof(int) ||
        cmd->data.draw.texture_scale_mode != SDL_SCALEMODE_NEAREST ||
        order[0] != 0 || order[1] != 1 || order[2] != 2 ||
        order[3] != 0 || order[4] != 2 || order[5] != 3) {
        return false;
    }
    for (i = 0; i < 4; ++i) {
        const float *pos = (const float *)((const char *)xy + i * xy_stride);
        const float *tex = (const float *)((const char *)uv + i * uv_stride);
        x[i] = pos[0] * scale_x;
        y[i] = pos[1] * scale_y;
        u[i] = tex[0] * texture->w;
        v[i] = tex[1] * texture->h;
        if (!isIntegralSpriteCoordinate(x[i]) || !isIntegralSpriteCoordinate(y[i]) ||
            !isIntegralSpriteCoordinate(u[i]) || !isIntegralSpriteCoordinate(v[i])) {
            return false;
        }
    }
    if (x[0] != x[3] || x[1] != x[2] || y[0] != y[1] || y[2] != y[3] ||
        u[0] != u[3] || u[1] != u[2] || v[0] != v[1] || v[2] != v[3] ||
        x[0] == x[2] || y[0] == y[2]) {
        return false;
    }
    a = x[0] < x[2] ? (y[0] < y[2] ? 0 : 3) : (y[0] < y[2] ? 1 : 2);
    b = (a + 2) & 3;
    /* GE sprite and triangle interpolation may choose opposite texels
     * at nearest-sampling ties on mirrored, nonintegral scale ratios.
     * Restrict to exact integer magnification (including 1:1). */
    const int du = SDL_abs((int)(u[b] - u[a]));
    const int dv = SDL_abs((int)(v[b] - v[a]));
    if (!du || !dv || (int)(x[b] - x[a]) % du || (int)(y[b] - y[a]) % dv) {
        return false;
    }
    return true;
}

/* Indexed triangles often share two corners. Convert each shared vertex
 * once, then duplicate the exact packed vertex. Preserve triangle order,
 * vertex layout, interpolation, and sampling; no rasterizer substitution. */
typedef struct
{
    const Uint8 *xy, *color, *uv;
    int xy_stride, color_stride, uv_stride;
    float sx, sy, tw, th, scale;
    Uint32 uniform;
    bool constant_color;
} PSP_GeometryInput;

SDL_FORCE_INLINE Uint32 geometryColor(const PSP_GeometryInput *g, int index)
{
    if (g->constant_color) {
        return g->uniform;
    }
    return packColor((const SDL_FColor *)(g->color + index * g->color_stride), g->scale);
}

SDL_FORCE_INLINE void convertCV(VertCV *v, const PSP_GeometryInput *g, int index)
{
    const float *p = (const float *)(g->xy + index * g->xy_stride);
    v->x = p[0] * g->sx;
    v->y = p[1] * g->sy;
    v->z = 0.0f;
    v->col = geometryColor(g, index);
}

SDL_FORCE_INLINE void convertTCV(VertTCV *v, const PSP_GeometryInput *g, int index)
{
    const float *p = (const float *)(g->xy + index * g->xy_stride);
    const float *t = (const float *)(g->uv + index * g->uv_stride);
    v->x = p[0] * g->sx;
    v->y = p[1] * g->sy;
    v->z = 0.0f;
    v->col = geometryColor(g, index);
    v->u = t[0] * g->tw;
    v->v = t[1] * g->th;
}

/* Index width is selected outside the hot loop. The common 32-bit
 * index path recognizes two triangles sharing vertices 0 and 2. */
#define PSP_CONVERT_GEOMETRY(V, CONVERT)                                           \
    do {                                                                          \
        V *v = (V *)allocateVertices(renderer, count, sizeof(V),                   \
                                      &cmd->data.draw.first);                      \
        if (!v) { return false; }                                                 \
        if (size_indices == 4) {                                                  \
            const Uint32 *ix = indices;                                           \
            int i = 0, next_triangle = 3;                                         \
            while (i < count) {                                                   \
                CONVERT(v + i, &g, ix[i]);                                         \
                ++i;                                                              \
                if (i == next_triangle && i < count) {                             \
                    next_triangle += 3;                                           \
                    if (i + 2 < count && ix[i - 3] == ix[i] &&                     \
                        ix[i - 1] == ix[i + 1]) {                                  \
                        v[i] = v[i - 3];                                          \
                        v[i + 1] = v[i - 1];                                      \
                        i += 2;                                                   \
                    }                                                             \
                }                                                                 \
            }                                                                     \
        } else {                                                                  \
            for (int i = 0; i < count; ++i) {                                     \
                int index = i;                                                    \
                if (size_indices == 2) index = ((const Uint16 *)indices)[i];       \
                else if (size_indices == 1) index = ((const Uint8 *)indices)[i];    \
                CONVERT(v + i, &g, index);                                        \
            }                                                                     \
        }                                                                         \
    } while (0)

static int queueOpaqueScreenQuad(SDL_Renderer *renderer, SDL_RenderCommand *cmd,
                                 const float *xy, const SDL_FColor *color, bool append)
{
    if (((PSP_RenderData *)renderer->internal)->bound_target ||
        cmd->data.draw.blend != SDL_BLENDMODE_NONE || color->a != 1.0f) {
        return 0;
    }

    const float *b = (const float *)((const Uint8 *)xy + sizeof(SDL_Vertex));
    const float *c = (const float *)((const Uint8 *)xy + 2 * sizeof(SDL_Vertex));
    const float *d = (const float *)((const Uint8 *)xy + 3 * sizeof(SDL_Vertex));
    const float x0 = xy[0], y0 = xy[1], x1 = c[0], y1 = c[1];
    if (!(x0 >= 0.0f && x1 <= 512.0f && x0 < x1 &&
          y0 >= 0.0f && y1 <= 512.0f && y0 < y1) ||
        b[0] != x1 || b[1] != y0 || d[0] != x0 || d[1] != y1 ||
        x0 != (float)(int)x0 || y0 != (float)(int)y0 ||
        x1 != (float)(int)x1 || y1 != (float)(int)y1) {
        return 0;
    }

    Uint32 first[4], second[4], third[4], fourth[4];
    // These are float-aligned color records separated by SDL_Vertex strides.
    const Uint8 *colors = __builtin_assume_aligned(color, sizeof(float));
    __builtin_memcpy(first, colors, sizeof(first));
    __builtin_memcpy(second, colors + sizeof(SDL_Vertex), sizeof(second));
    __builtin_memcpy(third, colors + 2 * sizeof(SDL_Vertex), sizeof(third));
    __builtin_memcpy(fourth, colors + 3 * sizeof(SDL_Vertex), sizeof(fourth));
    Uint32 difference = 0;
    for (int channel = 0; channel < 4; ++channel) {
        difference |= (first[channel] ^ second[channel]) |
                      (first[channel] ^ third[channel]) |
                      (first[channel] ^ fourth[channel]);
    }
    if (difference) {
        return 0;
    }

    VertCV *out = (VertCV *)allocateVertices(renderer, 2, sizeof(*out),
                                             append ? NULL : &cmd->data.draw.first);
    if (!out) {
        return -1;
    }
    const Uint32 rgba = packColor(color, renderer->color_scale);
    out[0].col = out[1].col = rgba;
    out[0].x = x0;
    out[0].y = y0;
    out[1].x = x1;
    out[1].y = y1;
    out[0].z = out[1].z = 0.0f;
    if (append) {
        cmd->data.draw.count += 2;
    } else {
        cmd->data.draw.count = 2;
        cmd->command = SDL_RENDERCMD_FILL_RECTS;
    }
    return 1;
}

static int PSP_AppendOpaqueQuad(SDL_Renderer *renderer, const float *xy,
                                const SDL_FColor *color)
{
    SDL_RenderCommand *tail = renderer->render_commands_tail;
    if (!tail || tail->command != SDL_RENDERCMD_FILL_RECTS ||
        !renderer->viewport_queued || !renderer->cliprect_queued ||
        tail->data.draw.blend != renderer->blendMode ||
        tail->data.draw.gpu_render_state != renderer->gpu_render_state ||
        tail->data.draw.count > MAX_VERTICES - 2 ||
        tail->data.draw.first + tail->data.draw.count * sizeof(VertCV) != renderer->vertex_data_used) {
        return 0;
    }
    return queueOpaqueScreenQuad(renderer, tail, xy, color, true);
}

static __attribute__((noinline)) Uint32 packFlipColor(const SDL_FColor *mod, float scale)
{
    if (mod->r == mod->g && mod->g == mod->b) {
        if (mod->a >= 1.0f && mod->r * scale >= 1.0f) {
            return 0xffffffffu;
        }
        const Uint32 gray = quantizeColor(mod->r, scale);
        return (gray * 0x010101u) | ((Uint32)quantizeColor(mod->a, 1.0f) << 24);
    }
    return packColor(mod, scale);
}

static bool PSP_QueueFullTextureFlip(SDL_Renderer *renderer, SDL_RenderCommand *cmd,
                                     SDL_Texture *texture, float x0, float y0, float x1, float y1)
{
    VertTCV *verts = allocateVertices(renderer, 6, sizeof(*verts), &cmd->data.draw.first);
    if (!verts) {
        return false;
    }

    const float u = (float)texture->w, v = (float)texture->h;
    const Uint32 color = packFlipColor(&cmd->data.draw.color, cmd->data.draw.color_scale);
    verts[0] = (VertTCV){ .u = 0, .v = 0, .col = color, .x = x0, .y = y0, .z = 0 };
    verts[1] = (VertTCV){ .u = u, .v = 0, .col = color, .x = x1, .y = y0, .z = 0 };
    verts[2] = (VertTCV){ .u = u, .v = v, .col = color, .x = x1, .y = y1, .z = 0 };
    verts[3] = verts[0];
    verts[4] = verts[2];
    verts[5] = (VertTCV){ .u = 0, .v = v, .col = color, .x = x0, .y = y1, .z = 0 };
    cmd->data.draw.count = 6;

    // Keep the existing batch compaction rules for exact nearest magnification.
    if (cmd->data.draw.texture_scale_mode == SDL_SCALEMODE_NEAREST &&
        texture->w > 0 && texture->h > 0 &&
        (int)(x1 - x0) % texture->w == 0 && (int)(y1 - y0) % texture->h == 0) {
        PSP_RenderData *data = renderer->internal;
        cmd->command = SDL_RENDERCMD_COPY_EX;
        data->queued_axis_quads = true;
    }
    return true;
}

static bool PSP_QueueGeometry(SDL_Renderer *renderer, SDL_RenderCommand *cmd, SDL_Texture *texture,
                             const float *xy, int xy_stride, const SDL_FColor *color, int color_stride, const float *uv, int uv_stride,
                             int num_vertices, const void *indices, int num_indices, int size_indices,
                             float scale_x, float scale_y)
{
    if (!texture && num_vertices == 4 && num_indices == 6 && indices &&
        size_indices == sizeof(Uint32) && xy_stride == sizeof(SDL_Vertex) &&
        color_stride == sizeof(SDL_Vertex) && scale_x == 1.0f && scale_y == 1.0f) {
        const Uint32 *order = indices;
        if (order[0] == 0 && order[1] == 1 && order[2] == 2 &&
            order[3] == 0 && order[4] == 2 && order[5] == 3) {
            const int result = queueOpaqueScreenQuad(renderer, cmd, xy, color, false);
            if (result != 0) {
                return result > 0;
            }
        }
    }
    const int count = indices ? num_indices : num_vertices;
    if (isAxisAlignedQuad(cmd, texture, xy, xy_stride, color_stride,
                          uv, uv_stride, num_vertices, indices, num_indices,
                          size_indices, scale_x, scale_y)) {
        PSP_RenderData *data = renderer->internal;
        cmd->command = SDL_RENDERCMD_COPY_EX;
        data->queued_axis_quads = true;
    }
    cmd->data.draw.count = count;
    size_indices = indices ? size_indices : 0;
    PSP_GeometryInput g = {
        .xy = (const Uint8 *)xy, .color = (const Uint8 *)color, .uv = (const Uint8 *)uv,
        .xy_stride = xy_stride, .color_stride = color_stride, .uv_stride = uv_stride,
        .sx = scale_x, .sy = scale_y, .tw = texture ? texture->w : 0.0f,
        .th = texture ? texture->h : 0.0f, .scale = cmd->data.draw.color_scale,
        .constant_color = color_stride == 0
    };
    if (g.constant_color) {
        g.uniform = packColor(color, g.scale);
    }
    if (texture) {
        PSP_CONVERT_GEOMETRY(VertTCV, convertTCV);
    } else {
        PSP_CONVERT_GEOMETRY(VertCV, convertCV);
    }
    return true;
}
#undef PSP_CONVERT_GEOMETRY

static inline void writeRectVertices(VertCV *verts, const SDL_FRect *rect, Uint32 color)
{
    verts[0].col = color;
    verts[0].x = rect->x;
    verts[0].y = rect->y;
    verts[0].z = 0.0f;

    verts[1].col = color;
    verts[1].x = rect->x + rect->w;
    verts[1].y = rect->y + rect->h;
    verts[1].z = 0.0f;
}

static bool PSP_QueueFillRects(SDL_Renderer *renderer, SDL_RenderCommand *cmd, const SDL_FRect *rects, int count)
{
    const size_t verticesCount = (size_t)count * 2;
    VertCV *verts = (VertCV *)allocateVertices(renderer, verticesCount, sizeof(VertCV), &cmd->data.draw.first);
    const Uint32 color = packColor(&cmd->data.draw.color, cmd->data.draw.color_scale);

    if (!verts) {
        return false;
    }

    for (int i = 0; i < count; ++i) {
        writeRectVertices(verts + 2 * i, &rects[i], color);
    }
    cmd->data.draw.count = verticesCount;
    return true;
}

static int PSP_AppendFillRect(SDL_Renderer *renderer, const SDL_FRect *rect)
{
    SDL_RenderCommand *tail = renderer->render_commands_tail;
    if (!tail || tail->command != SDL_RENDERCMD_FILL_RECTS ||
        !renderer->viewport_queued || !renderer->cliprect_queued ||
        tail->data.draw.blend != renderer->blendMode ||
        tail->data.draw.gpu_render_state != renderer->gpu_render_state ||
        tail->data.draw.count > MAX_VERTICES - 2 ||
        tail->data.draw.first + tail->data.draw.count * sizeof(VertCV) != renderer->vertex_data_used) {
        return 0;
    }

    VertCV *verts = (VertCV *)allocateVertices(renderer, 2, sizeof(VertCV), NULL);
    if (!verts) {
        return -1;
    }

    // Quantizing a normalized byte at unit scale recovers the original byte.
    const Uint32 color = renderer->draw_color_is_rgba8 && renderer->color_scale == 1.0f
                             ? renderer->draw_color_rgba8
                             : packColor(&renderer->color, renderer->color_scale);
    writeRectVertices(verts, rect, color);
    tail->data.draw.count += 2;
    return 1;
}

/* Let the GE start screen batches while the CPU queues more sprites.
 * Keep render-target passes together. SDL recycles the command queue
 * while the backend retains submitted vertices until the GE fence. */
#define PSP_SPRITE_SUBMIT_BYTES 2560u
#define PSP_SPRITE_EARLY_BYTES (40 * 2 * sizeof(VertTV))

#ifdef SDL_PSP_USE_GUP
__attribute__((noinline, section(".psp_sprite_submit")))
#endif
static int submitReadySprites(SDL_Renderer *renderer, SDL_Texture *texture,
                              const SDL_FRect *src, const SDL_FRect *dst)
{
    const size_t used = renderer->vertex_data_used;
    /* Start screen-wide backgrounds while the CPU queues the foreground.
     * Streaming and pixel-art copies get one earlier submission point.
     * Mixed batches that skip it still use the normal upper bound. */
    if ((dst->w >= PSP_SCREEN_WIDTH || used >= PSP_SPRITE_SUBMIT_BYTES ||
         (used == PSP_SPRITE_EARLY_BYTES &&
          (texture->access == SDL_TEXTUREACCESS_STREAMING || texture->scaleMode == SDL_SCALEMODE_PIXELART))) &&
        (src->w >= dst->w || src->h >= dst->h) &&
        !renderer->target && texture->access != SDL_TEXTUREACCESS_TARGET) {
        return submitScreenQueue(renderer) ? 0 : -1;
    }
    return 0;
}

#ifdef SDL_PSP_USE_GUP
static __attribute__((noinline, section(".psp_sprite_submit")))
bool queueSlicedCopy(SDL_Renderer *renderer, SDL_RenderCommand *cmd, SDL_Texture *texture,
                     const SDL_FRect *srcrect, const SDL_FRect *dstrect)
{
    VertTV *verts;
    const int sliceWidth = spriteSliceWidth(renderer);
    float slices;
    size_t verticesCount;

    slices = SDL_ceilf(dstrect->w / sliceWidth);
    if (!(slices >= 1.0f && slices <= (float)(SDL_SIZE_MAX / 2 / sizeof(VertTV) / 2))) {
        return SDL_OutOfMemory();
    }
    verticesCount = (size_t)slices * 2;
    verts = allocateVertices(renderer, verticesCount, sizeof(VertTV), &cmd->data.draw.first);
    if (!verts) {
        return false;
    }
    fillSpriteVertices(verts, (size_t)slices, sliceWidth, srcrect, dstrect);
    cmd->data.draw.count = verticesCount;
    return submitReadySprites(renderer, texture, srcrect, dstrect) == 0;
}

static bool PSP_QueueCopy(SDL_Renderer *renderer, SDL_RenderCommand *cmd, SDL_Texture *texture,
                         const SDL_FRect *srcrect, const SDL_FRect *dstrect)
{
    if (!texture || !(dstrect->h > 0.0f)) {
        return SDL_SetError("Invalid PSP sprite rectangle");
    }
    /* Positive binary32 widths sort in unsigned order. Only [1,32]
     * fits a single slice unconditionally in both framebuffer depths.
     * Check all other widths, including NaNs, before slicing. */
    Uint32 width;
    __builtin_memcpy(&width, &dstrect->w, sizeof(width));
    if (width - 0x3f800000u > 0x42000000u - 0x3f800000u) {
        if (!(dstrect->w > 0.0f)) {
            return SDL_SetError("Invalid PSP sprite rectangle");
        }
        return queueSlicedCopy(renderer, cmd, texture, srcrect, dstrect);
    }
    VertTV *verts = allocateVertices(renderer, 2, sizeof(VertTV), &cmd->data.draw.first);
    if (!verts) {
        return false;
    }
    fillSpriteVertices(verts, 1, 32, srcrect, dstrect);
    cmd->data.draw.count = 2;

    /* A single slice cannot cover the screen. Only the two byte
     * thresholds can trigger early submission for these copies. */
    const size_t used = renderer->vertex_data_used;
    if (used < PSP_SPRITE_SUBMIT_BYTES && used != PSP_SPRITE_EARLY_BYTES) {
        return true;
    }
    return submitReadySprites(renderer, texture, srcrect, dstrect) == 0;
}

#else
static bool PSP_QueueCopy(SDL_Renderer *renderer, SDL_RenderCommand *cmd, SDL_Texture *texture,
                         const SDL_FRect *srcrect, const SDL_FRect *dstrect)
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
            return false;
        }
        fillSpriteVertices(verts, 1, sliceWidth, srcrect, dstrect);
        cmd->data.draw.count = 2;
    } else {
        slices = SDL_ceilf(dstrect->w / sliceWidth);
        if (!(slices >= 1.0f && slices <= (float)(SDL_SIZE_MAX / 2 / sizeof(VertTV) / 2))) {
            return SDL_OutOfMemory();
        }
        verticesCount = (size_t)slices * 2;
        verts = allocateVertices(renderer, verticesCount, sizeof(VertTV), &cmd->data.draw.first);
        if (!verts) {
            return false;
        }
        fillSpriteVertices(verts, (size_t)slices, sliceWidth, srcrect, dstrect);
        cmd->data.draw.count = verticesCount;
    }
    return submitReadySprites(renderer, texture, srcrect, dstrect) == 0;
}

#endif

static inline int PSP_RenderSetViewPort(SDL_Renderer *renderer, SDL_RenderCommand *cmd)
{
    PSP_RenderData *data = (PSP_RenderData *)renderer->internal;
    data->drawstate.viewport = cmd->data.viewport.rect;
    data->drawstate.dirty = true;

    return 0;
}

static inline int PSP_RenderSetClipRect(SDL_Renderer *renderer, SDL_RenderCommand *cmd)
{
    PSP_RenderData *data = (PSP_RenderData *)renderer->internal;
    data->drawstate.cliprect = cmd->data.cliprect.rect;
    data->drawstate.cliprect_enabled = cmd->data.cliprect.enabled;
    data->drawstate.dirty = true;

    return 0;
}

static bool PSP_SetDrawState(PSP_RenderData *data)
{
    PSP_DrawstateCache *state = &data->drawstate;
    if (state->dirty) {
        const SDL_Rect bounds = { 0, 0, state->drawablew, state->drawableh };
        SDL_Rect rect = state->viewport;
        state->visible = true;

        if (state->cliprect_enabled) {
            const SDL_Rect local_viewport = { 0, 0, rect.w, rect.h };
            SDL_Rect clip;
            state->visible = SDL_GetRectIntersection(&local_viewport, &state->cliprect, &clip);
            if (state->visible) {
                clip.x += rect.x;
                clip.y += rect.y;
                rect = clip;
            }
        }

        if (state->visible) {
            state->visible = SDL_GetRectIntersection(&bounds, &rect, &rect);
        }
        if (state->visible) {
            sceGuScissor(rect.x, rect.y, rect.w, rect.h);
        }
        state->dirty = false;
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

    colorR = quantizeColor(cmd->data.color.color.r, cmd->data.color.color_scale);
    colorG = quantizeColor(cmd->data.color.color.g, cmd->data.color.color_scale);
    colorB = quantizeColor(cmd->data.color.color.b, cmd->data.color.color_scale);
    colorA = quantizeColor(cmd->data.color.color.a, 1.0f);
    ((PSP_RenderData *)renderer->internal)->draw_alpha = colorA;
    sceGuColor(GU_RGBA(colorR, colorG, colorB, colorA));

    return 0;
}

static inline int PSP_RenderClear(SDL_Renderer *renderer, SDL_RenderCommand *cmd)
{
    PSP_RenderData *data = (PSP_RenderData *)renderer->internal;
    uint8_t colorR, colorG, colorB, colorA;
    int flags = GU_FAST_CLEAR_BIT | GU_COLOR_BUFFER_BIT;

    colorR = quantizeColor(cmd->data.color.color.r, cmd->data.color.color_scale);
    colorG = quantizeColor(cmd->data.color.color.g, cmd->data.color.color_scale);
    colorB = quantizeColor(cmd->data.color.color.b, cmd->data.color.color_scale);
    colorA = quantizeColor(cmd->data.color.color.a, 1.0f);

    /* SDL_RenderClear ignores the viewport and clipping rectangle. */
    sceGuScissor(0, 0, data->drawstate.drawablew, data->drawstate.drawableh);
    data->drawstate.dirty = true;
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
static bool isOpaqueModulation(const PSP_RenderData *data, int vtype,
                                   size_t count, const Uint8 *verts, size_t stride)
{
    size_t i;
    if ((vtype & GU_COLOR_BITS) != GU_COLOR_8888) {
        return data->draw_alpha == 255;
    }
    for (i = 0; i < count; ++i) {
        if (verts[i * stride + 11] != 255) {
            return false;
        }
    }
    return true;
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
        texture->format == GU_PSM_5551 && data->draw_filter == GU_NEAREST &&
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
    const bool alphaTarget = data->bound_target &&
        ((PSP_Texture *)data->bound_target->internal)->format == GU_PSM_5551 &&
        (data->blendInfo.mode == SDL_BLENDMODE_NONE || data->blendInfo.mode == SDL_BLENDMODE_BLEND ||
         data->blendInfo.mode == SDL_BLENDMODE_BLEND_PREMULTIPLIED);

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
/* Same-buffer GE transfers copy the logical edge into the next texel.
 * Reserve the transfer sequence AND the following draw state budget.
 * Targets never use swizzled storage. No CPU readback or extra fence. */
static int prepareTargetBorder(PSP_RenderData *data, SDL_Texture *texture, const SDL_RenderCommand *cmd)
{
    PSP_Texture *t = texture->internal;
    if (texture->access != SDL_TEXTUREACCESS_TARGET ||
        cmd->data.draw.texture_scale_mode != SDL_SCALEMODE_LINEAR ||
        !t->border_dirty) {
        return 0;
    }
    const int w = texture->w, h = texture->h;
    const bool right = w < t->textureWidth && w < t->width;
    const bool bottom = h < t->textureHeight && h < t->height;
    if (right || bottom) {
        if (reserveGPUListSpace(data, 2 * GPU_DRAW_BUDGET_BYTES) < 0) {
            return -1;
        }
        if (right) {
            sceGuCopyImage(t->format, w - 1, 0, 1, h, t->width, t->data,
                           w, 0, t->width, t->data);
        }
        if (bottom) {
            sceGuCopyImage(t->format, 0, h - 1, w + right, 1, t->width, t->data,
                           0, h, t->width, t->data);
        }
        sceGuTexSync();
        sceGuTexFlush();
    }
    t->border_dirty = false;
    return 0;
}
static void invalidateTargetBorders(SDL_Renderer *renderer)
{
    for (SDL_Texture *t = renderer->textures; t; t = t->next) {
        if (t->access == SDL_TEXTUREACCESS_TARGET && t->internal) {
            ((PSP_Texture *)t->internal)->border_dirty = true;
        }
    }
}

static void bindTexture(PSP_RenderData *data, PSP_TextureState *state,
                        const PSP_Texture *texture, bool targetTexture, const SDL_RenderCommand *cmd)
{
    const int filter = cmd->data.draw.texture_scale_mode == SDL_SCALEMODE_LINEAR ? GU_LINEAR : GU_NEAREST;
    const int wrap_u = cmd->data.draw.texture_address_mode_u == SDL_TEXTURE_ADDRESS_WRAP ? GU_REPEAT : GU_CLAMP;
    const int wrap_v = cmd->data.draw.texture_address_mode_v == SDL_TEXTURE_ADDRESS_WRAP ? GU_REPEAT : GU_CLAMP;
    const int swizzled = textureIsSwizzled(texture);
    const Uint32 pitch = swizzled ? texture->swizzledWidth : texture->width;
    const bool mode_changed = !state->valid || state->format != texture->format ||
                                  state->swizzled != swizzled;
    const bool image_changed = !state->valid || state->address != texture->data ||
                                   state->width != texture->textureWidth ||
                                   state->height != texture->textureHeight || state->pitch != pitch;
    if (texture->format == GU_PSM_T8) {
        PSP_PaletteVersion *palette = texture->palette->current;
        if (data->bound_palette != palette) {
            sceGuClutMode(GU_PSM_8888, 0, 0xff, 0);
            sceGuClutLoad(32, palette->colors);
            palette->last_fence_epoch = data->palette_fence_epoch;
            data->bound_palette = palette;
        }
    }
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
    if (!state->valid || state->filter != filter) {
        sceGuTexFilter(filter, filter);
        state->filter = filter;
    }
    if (!state->valid || state->wrap_u != wrap_u || state->wrap_v != wrap_v) {
        sceGuTexWrap(wrap_u, wrap_v);
        state->wrap_u = wrap_u;
        state->wrap_v = wrap_v;
    }
    data->draw_filter = filter;
    state->valid = true;
    if (!data->texture_enabled) {
        sceGuEnable(GU_TEXTURE_2D);
        data->texture_enabled = true;
    }
}

static inline void disableTexture(PSP_RenderData *data)
{
    if (data->texture_enabled) {
        sceGuDisable(GU_TEXTURE_2D);
        data->texture_enabled = false;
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
SDL_FORCE_INLINE bool modulationPrefix(const SDL_RenderCommand *first,
                                           SDL_RenderCommand **last, size_t *vertex_count)
{
    SDL_RenderCommand *end = *last;
    SDL_RenderCommand *next = end->next;
    size_t count = *vertex_count;
    size_t group_count = count;
    unsigned transitions = 0;

    while (next) {
        SDL_RenderCommand *candidate = next;
        const bool changed = candidate->command == SDL_RENDERCMD_SETDRAWCOLOR;
        if (changed) {
            candidate = candidate->next;
        }
        if (!candidate || candidate->command != SDL_RENDERCMD_COPY ||
            candidate->data.draw.texture != first->data.draw.texture ||
            candidate->data.draw.blend != first->data.draw.blend ||
            !sameSampling(candidate, first) ||
            candidate->data.draw.first != first->data.draw.first + count * sizeof(VertTV)) {
            return false;
        }
        if (changed) {
            ++transitions;
            group_count = 0;
        }
        if (candidate->data.draw.count > PSP_MODULATION_MAX_INITIAL_VERTICES - group_count) {
            return false;
        }
        group_count += candidate->data.draw.count;
        count += candidate->data.draw.count;
        end = candidate;
        if (transitions == PSP_MODULATION_MIN_TRANSITIONS) {
            *last = end;
            *vertex_count = count;
            return true;
        }
        next = end->next;
    }
    return false;
}

/* IEEE binary32: after shifting the significand according to the
 * exponent, bit 23 is the half-unit bit. Reject non-finite/out-of-range
 * coordinates and all fractional phases other than exactly one half. */
SDL_FORCE_INLINE bool spriteHalfPhase(float x)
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
SDL_FORCE_INLINE bool spritePairNeedsBias(const VertTV *v, float dx)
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
            return true;
        }
    }
    return false;
}

static __attribute__((noinline)) void biasDirectSprites(const PSP_DrawstateCache *state,
                                                       VertTV *verts, size_t count)
{
    VertTV *v = __builtin_assume_aligned(verts, 4);
    const VertTV *end = v + count;
    const float dx = (float)state->viewport.x;
    bool modified = false;
    for (; v != end; v += 2) {
        if (spritePairNeedsBias(v, dx)) {
            v[0].u += 1.0f / 16.0f;
            v[1].u += 1.0f / 16.0f;
            modified = true;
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

    limit = SDL_min(limit - data->modulation_used, PSP_MODULATION_BATCH_VERTICES);
    if (count > limit) {
        return NULL;
    }
    while (next) {
        SDL_RenderCommand *candidate = next;
        const bool changed = candidate->command == SDL_RENDERCMD_SETDRAWCOLOR;
        if (changed) {
            candidate = candidate->next;
        }
        if (!candidate || candidate->command != SDL_RENDERCMD_COPY ||
            candidate->data.draw.texture != first->data.draw.texture ||
            candidate->data.draw.blend != first->data.draw.blend ||
            !sameSampling(candidate, first) ||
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
        const Uint32 color = packColor(&draw->data.draw.color, draw->data.draw.color_scale);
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
        if (first->data.draw.texture_scale_mode != SDL_SCALEMODE_LINEAR) {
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


/* Keep the original six vertices until the compatible batch is known.
 * Compact only all-quad batches, so mixing a general triangle with a
 * rectangle cannot increase the number of GE draws. Compact in place
 * before the initial cache writeback, retaining the original arena. */
static size_t compactAxisAlignedQuads(SDL_RenderCommand *cmd, void *vertices, size_t vertsize)
{
    while (cmd) {
        if ((cmd->command == SDL_RENDERCMD_COPY_EX || cmd->command == SDL_RENDERCMD_GEOMETRY) && cmd->data.draw.texture) {
            SDL_RenderCommand *end = cmd;
            size_t count = cmd->data.draw.count;
            bool all_quads = cmd->command == SDL_RENDERCMD_COPY_EX;
            size_t first = cmd->data.draw.first;
            while (end->next) {
                SDL_RenderCommand *next = end->next;
                if ((next->command != SDL_RENDERCMD_COPY_EX && next->command != SDL_RENDERCMD_GEOMETRY) ||
                    next->data.draw.texture != cmd->data.draw.texture ||
                    next->data.draw.blend != cmd->data.draw.blend || !sameSampling(cmd, next) ||
                    next->data.draw.first != first + count * sizeof(VertTCV) ||
                    count + next->data.draw.count > MAX_VERTICES) {
                    break;
                }
                all_quads = all_quads && next->command == SDL_RENDERCMD_COPY_EX;
                count += next->data.draw.count;
                end = next;
            }
            if (all_quads) {
                VertTCV *base = (VertTCV *)((Uint8 *)vertices + first);
                size_t used = 0;
                SDL_RenderCommand *q = cmd;
                for (;;) {
                    VertTCV *v = (VertTCV *)((Uint8 *)vertices + q->data.draw.first);
                    const int a = v[0].x < v[2].x ? (v[0].y < v[2].y ? 0 : 5) : (v[0].y < v[2].y ? 1 : 2);
                    const int b = a == 0 ? 2 : a == 2 ? 0 : a == 1 ? 5 : 1;
                    const VertTCV top_left = v[a];
                    const VertTCV bottom_right = v[b];
                    base[used] = top_left;
                    base[used + 1] = bottom_right;
                    q->data.draw.first = first + used * sizeof(VertTCV);
                    q->data.draw.count = 2;
                    used += 2;
                    if (q == end) {
                        break;
                    }
                    q = q->next;
                }
                if (first + count * sizeof(VertTCV) == vertsize) {
                    vertsize = first + used * sizeof(VertTCV);
                }
            } else {
                SDL_RenderCommand *q = cmd;
                for (;;) {
                    q->command = SDL_RENDERCMD_GEOMETRY;
                    if (q == end) {
                        break;
                    }
                    q = q->next;
                }
            }
            cmd = end->next;
        } else {
            cmd = cmd->next;
        }
    }
    return vertsize;
}

#ifdef SDL_PSP_USE_GUP
/* Leave the first draw on GU_DIRECT so the GE can start immediately.
 * Record consecutive indexed images with the same CLUT and sampler in
 * the current list segment. The segment stays alive until its GE fence. */
static __attribute__((noinline, section(".psp_indexed_copy")))
SDL_RenderCommand *submitIndexedRun(SDL_Renderer *renderer, SDL_RenderCommand *previous, Uint8 *vertices)
{
    PSP_RenderData *data = renderer->internal;
    SDL_RenderCommand *first = previous->next;
    const size_t budget = GPU_DRAW_BUDGET_BYTES;
    if (data->bound_target || first->data.draw.count != 2) {
        return previous;
    }
    PSP_Texture *initial = first->data.draw.texture->internal;
    if (initial->format != GU_PSM_T8) {
        return previous;
    }
    SDL_RenderCommand *end = first;
    unsigned int n = 0;
    for (SDL_RenderCommand *cmd = first->next; cmd && n < 64; cmd = cmd->next) {
        if (cmd->command != SDL_RENDERCMD_COPY || cmd->data.draw.count != 2 ||
            cmd->data.draw.texture == end->data.draw.texture ||
            cmd->data.draw.blend != first->data.draw.blend || !sameSampling(first, cmd)) {
            break;
        }
        SDL_Texture *texture = cmd->data.draw.texture;
        PSP_Texture *t = texture->internal;
        if (t->format != GU_PSM_T8 || texture->access != SDL_TEXTUREACCESS_STREAMING ||
            t->palette->current != initial->palette->current) {
            break;
        }
        end = cmd;
        ++n;
    }
    if (n < 4) {
        return previous;
    }

    /* Let the GE begin each group while the CPU records the next.
     * Reserve eight words per copy plus RET, alignment, jump and call
     * per group before committing any draw. */
    const unsigned int group = 16;
    const unsigned int groups = (n + group - 1) / group;
    const unsigned int required = 8 * n * sizeof(Uint32) + groups * 36;
    const size_t used = sceGuCheckList();
    if (used > data->list_capacity || budget + required + GPU_LIST_END_BYTES > data->list_capacity - used) {
        return previous;
    }
    if (!PSP_SetDrawState(data)) {
        return end;
    }
    PSP_TextureState state = { 0 };
    VertTV *start = (VertTV *)(vertices + first->data.draw.first);
    if (first->data.draw.texture_scale_mode != SDL_SCALEMODE_LINEAR) {
        biasDirectSprites(&data->drawstate, start, 2);
    }
    PSP_OffsetVertTV(&data->drawstate, start, 2);
    prepareTextureForUpload(renderer, first->data.draw.texture);
    bindTexture(data, &state, initial, false, first);
    setShadeModel(data, GU_FLAT);
    setBlendMode(data, first->data.draw.blend);
    sceGuDrawArray(GU_SPRITES, GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2, NULL, start);
    SDL_RenderCommand *cmd = first;
    while (n) {
        const unsigned int count = SDL_min(n, group);
        const unsigned int bytes = (8 * count + 1) * sizeof(Uint32);
        void *base = sceGuGetMemory(bytes + 12);
        if (!base) {
            return (SDL_SetError("PSP indexed packet allocation failed"), NULL);
        }
        void *list = (void *)(((uintptr_t)base + 15) & ~(uintptr_t)15);
        SceGupContext packet;
        sceGupStartUncached(&packet, list, bytes);
        for (unsigned int i = 0; i < count; ++i) {
            cmd = cmd->next;
            SDL_Texture *texture = cmd->data.draw.texture;
            PSP_Texture *t = texture->internal;
            VertTV *v = (VertTV *)(vertices + cmd->data.draw.first);
            if (state.filter != GU_LINEAR) {
                biasDirectSprites(&data->drawstate, v, 2);
            }
            PSP_OffsetVertTV(&data->drawstate, v, 2);
            prepareTextureForUpload(renderer, texture);
            sceGupTexImage(&packet, 0, t->textureWidth, t->textureHeight, t->width, t->data);
            sceGupDrawArray(&packet, GU_SPRITES, GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2, NULL, v);
        }
        sceGupPutRet(&packet);
        if (sceGupEnd(&packet) < 0 || sceGuCallList(list) < 0) {
            return (SDL_SetError("PSP indexed packet submission failed"), NULL);
        }
        n -= count;
    }
    return end;
}
#endif

static int runCommandQueue(SDL_Renderer *renderer, SDL_RenderCommand *cmd, void *vertices, size_t vertsize)
{
    PSP_RenderData *data = (PSP_RenderData *)renderer->internal;
    PSP_TextureState texture_state = { 0 };

    if (data->queued_axis_quads) {
        vertsize = compactAxisAlignedQuads(cmd, vertices, vertsize);
        data->queued_axis_quads = false;
    }
    sceKernelDcacheWritebackRange(vertices, vertsize);
    if (startGPUList(data) < 0) {
        return -1;
    }
    if (data->bound_target) {
        ((PSP_Texture *)data->bound_target->internal)->border_dirty = true;
    }
    if (data->target_dirty) {
        /* The new segment may have less than the full allocation available. */
        if (reserveGPUListSpace(data, GPU_DRAW_BUDGET_BYTES) < 0) {
            return -1;
        }
        emitRenderTarget(data, data->bound_target);
        data->target_dirty = false;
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
        case SDL_RENDERCMD_COPY_EX:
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

#ifdef SDL_PSP_USE_GUP
            /* The core queues clip state before the first draw. Consume
             * an indexed run here without touching ordinary copy dispatch. */
            if (cmd->next && cmd->next->command == SDL_RENDERCMD_COPY &&
                cmd->next->data.draw.texture->access == SDL_TEXTUREACCESS_STREAMING) {
                SDL_RenderCommand *last = submitIndexedRun(renderer, cmd, vertices);
                if (!last) {
                    return -1;
                }
                if (last != cmd) {
                    texture_state.valid = false;
                    cmd = last;
                }
            }
#endif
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
            SDL_BlendMode thisblend = cmd->data.draw.blend;
            size_t count = cmd->data.draw.count;
            VertCV *verts = (VertCV *)(vertices + cmd->data.draw.first);
            void *expectedNextVerts = (void *)((uintptr_t)verts + count * sizeof(VertCV));

            while (nextcmd) {
                if (nextcmd->command != SDL_RENDERCMD_FILL_RECTS ||
                    (vertices + nextcmd->data.draw.first) != expectedNextVerts ||
                    count > MAX_VERTICES || nextcmd->data.draw.count > MAX_VERTICES - count ||
                    nextcmd->data.draw.blend != thisblend) {
                    break;
                }
                expectedNextVerts = (void *)((uintptr_t)expectedNextVerts + nextcmd->data.draw.count * sizeof(VertCV));
                count += nextcmd->data.draw.count;
                finalcmd = nextcmd;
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
            PSP_Texture *psp_tex = (PSP_Texture *)texture->internal;

            while (nextcmd) {
                const SDL_Texture *nexttexture = nextcmd->data.draw.texture;
                const SDL_RenderCommandType nextcmdtype = nextcmd->command;
                const size_t nextcount = nextcmd->data.draw.count;
                const SDL_BlendMode nextblend = nextcmd->data.draw.blend;

                if (nextcmdtype != SDL_RENDERCMD_COPY ||
                    texture != nexttexture ||
                    (texture && !sameSampling(cmd, nextcmd)) ||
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
                    if (prepareTargetBorder(data, texture, cmd) < 0) { return -1; }
                    bindTexture(data, &texture_state, psp_tex, texture->access == SDL_TEXTUREACCESS_TARGET, cmd);
                    setShadeModel(data, GU_FLAT);
                    setBlendMode(data, thisblend);
                    if (drawVertices(data, GU_SPRITES, GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, count, colored, sizeof(*colored), psp_tex) < 0) {
                        return -1;
                    }
                    if (reserveGPUListSpace(data, 4 * sizeof(uint32_t)) < 0) {
                        return -1;
                    }
                    data->draw_alpha = quantizeColor(finalcmd->data.draw.color.a, 1.0f);
                    sceGuColor(packColor(&finalcmd->data.draw.color, finalcmd->data.draw.color_scale));
                    cmd = finalcmd;
                    break;
                }
            }
            if (cmd->data.draw.texture_scale_mode != SDL_SCALEMODE_LINEAR) {
                biasDirectSprites(&data->drawstate, verts, count);
            }
            PSP_OffsetVertTV(&data->drawstate, verts, count);
            prepareTextureForUpload(renderer, texture);
            if (prepareTargetBorder(data, texture, cmd) < 0) { return -1; }

            bindTexture(data, &texture_state, psp_tex, texture->access == SDL_TEXTUREACCESS_TARGET, cmd);

            setShadeModel(data, GU_FLAT);
            setBlendMode(data, thisblend);
            if (drawVertices(data, GU_SPRITES, GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_2D, count, verts, sizeof(*verts), psp_tex) < 0) {
                return -1;
            }

            cmd = finalcmd;

            break;
        }
        case SDL_RENDERCMD_COPY_EX: /* Colored axis-aligned quads. */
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

                if (nextcmdtype != cmd->command ||
                    texture != nexttexture ||
                    (texture && !sameSampling(cmd, nextcmd)) ||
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
                PSP_Texture *psp_tex = (PSP_Texture *)texture->internal;

                PSP_OffsetVertTCV(&data->drawstate, (VertTCV *)verts, count);
                prepareTextureForUpload(renderer, texture);
                if (prepareTargetBorder(data, texture, cmd) < 0) { return -1; }

                bindTexture(data, &texture_state, psp_tex, texture->access == SDL_TEXTUREACCESS_TARGET, cmd);
            } else {
                disableTexture(data);
                PSP_OffsetVertCV(&data->drawstate, (VertCV *)verts, count);
            }

            setShadeModel(data, cmd->command == SDL_RENDERCMD_COPY_EX ? GU_FLAT : GU_SMOOTH);
            setBlendMode(data, thisblend);
            if (drawVertices(data, cmd->command == SDL_RENDERCMD_COPY_EX ? GU_SPRITES : GU_TRIANGLES, vtype, count, verts, structSize, texture ? (PSP_Texture *)texture->internal : NULL) < 0) {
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
    if (renderer->vertex_data_allocation <= PSP_MAX_RETAINED_VERTEX_BYTES) {
        return finishGPUList(data);
    }
    return finishAndSyncGPUList(data);
}

/* At the core return boundary SDL resets its writable vertex arena.
 * Detach any potentially referenced allocation before returning, even
 * after a failed fence. Earlier queues own their own retained slots. */
static bool PSP_RunCommandQueue(SDL_Renderer *renderer, SDL_RenderCommand *cmd, void *vertices, size_t vertsize)
{
    PSP_RenderData *data = renderer->internal;
    int rc;
    if (data->list_state > PSP_LIST_SUBMITTED ||
        data->retained_count == PSP_RETAINED_ARENAS ||
        renderer->vertex_data_allocation > PSP_MAX_RETAINED_VERTEX_BYTES ||
        data->queue_failed) {
        if (waitPendingGPUList(data) < 0) {
            data->queue_failed = true;
            return false;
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
        invalidateTargetBorders(renderer);
        data->bound_palette = NULL;
        /* Next queue re-emits target/viewport/clip state. Core queues
         * material state again after discarding a failed queue. */
        data->target_dirty = true;
        data->drawstate.dirty = true;
    }
    return rc == 0;
}

static int readPixelsInternal(SDL_Renderer *renderer, const SDL_Rect *rect,
                                Uint32 format, void *pixels, int pitch)
{
    PSP_RenderData *data = renderer->internal;
    const Uint8 *source;
    Uint32 source_format;
    int source_pitch, width, height, psm;
    bool in_vram = true;
    size_t size;

    if (checkQueueCompletion(data) < 0) {
        return -1;
    }

    /* Read the logical target, even if its binding has not yet been
     * emitted or the GU draw buffer was restored for presentation. */
    if (renderer->target) {
        PSP_Texture *texture = renderer->target->internal;
        if (textureIsSwizzled(texture)) {
            return (SDL_SetError("Unexpected swizzled PSP render target"), -1);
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
    default: return (SDL_Unsupported(), -1);
    }

    if (!pixels) {
        return (SDL_InvalidParamError("pixels"), -1);
    }
    if (rect->x < 0 || rect->y < 0 || rect->w < 0 || rect->h < 0 ||
        rect->x > width || rect->y > height ||
        rect->w > width - rect->x || rect->h > height - rect->y) {
        return (SDL_SetError("PSP readback rectangle outside framebuffer"), -1);
    }
    if (!rect->w || !rect->h) {
        return 0;
    }
    if (pitch <= 0 || SDL_BYTESPERPIXEL(format) == 0 ||
        (size_t)pitch < (size_t)rect->w * SDL_BYTESPERPIXEL(format)) {
        return (SDL_InvalidParamError("pitch"), -1);
    }

    /* GE writes bypass the CPU cache. RAM-backed targets already contain
     * coherent data from eviction; do not invalidate CPU-owned RAM. */
    if (in_vram) {
        sceKernelDcacheInvalidateRange(source, size);
    }
    source += (size_t)rect->y * source_pitch +
              (size_t)rect->x * SDL_BYTESPERPIXEL(source_format);
    return SDL_ConvertPixels(rect->w, rect->h, source_format, source,
                             source_pitch, format, pixels, pitch) ? 0 : -1;
}

/* Utility dialogs temporarily use the same GU context outside SDL.  Drain
 * SDL's queues first, bind the screen, and restore the context afterwards. */

int SDL_PSP_UtilityDialog(SDL_Renderer *renderer, bool begin)
{
    PSP_RenderData *data;
    if (!renderer || renderer->RenderPresent != PSP_RenderPresent) {
        return (SDL_SetError("Utility dialog requires the PSP renderer"), -1);
    }
    data = renderer->internal;
    data->bound_palette = NULL;
    data->present_vcount_valid = false;
    if (begin) {
        if (!SDL_FlushRenderer(renderer) || checkQueueCompletion(data) < 0) {
            return -1;
        }
    } else {
        void *display = NULL;
        int pitch, format;
        size_t bytes = getMemorySize(PSP_FRAME_BUFFER_WIDTH, PSP_SCREEN_HEIGHT, data->drawBufferFormat);
        if (sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE) < 0) {
            return (SDL_SetError("Couldn't synchronize PSP utility dialog"), -1);
        }
        sceDisplayWaitVblankStart();
        if (sceDisplayGetFrameBuf(&display, &pitch, &format, PSP_DISPLAY_SETBUF_IMMEDIATE) < 0 ||
            pitch != PSP_FRAME_BUFFER_WIDTH || format != data->drawBufferFormat) {
            return (SDL_SetError("Unexpected PSP utility framebuffer format"), -1);
        }
        if (display == data->frontbuffer) {
            data->frontbuffer = data->backbuffer;
            data->backbuffer = display;
        } else if (display != data->backbuffer) {
            return (SDL_SetError("Unexpected PSP utility framebuffer address"), -1);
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
    sceGuColor(packColor(&renderer->color, renderer->color_scale));
    data->texture_enabled = false;
    data->blendInfo.shade = GU_FLAT;
    data->blendInfo.mode = SDL_BLENDMODE_INVALID;
    data->draw_alpha = quantizeColor(renderer->color.a, 1.0f);
    data->drawstate.dirty = true;
    data->target_dirty = data->bound_target != NULL;
    return finishAndSyncGPUList(data);
}

static bool PSP_RenderPresent(SDL_Renderer *renderer)
{
    PSP_RenderData *data = (PSP_RenderData *)renderer->internal;

    if (checkQueueCompletion(data) < 0) {
        return false;
    }

    /* GU swap uses its cached framebuffer pointer and format. Restore
     * the screen before swapping even if the last queue drew to a target
     * and no subsequent screen commands were queued. */
    if (!data->screen_drawbuffer) {
        if (startGPUList(data) < 0) {
            return false;
        }
        emitRenderTarget(data, NULL);
        /* The draw-buffer command is already emitted, even if its
         * fence fails. Restore the logical target on the next queue. */
        data->target_dirty = data->bound_target != NULL;
        data->drawstate.dirty = true;
        if (finishAndSyncGPUList(data) < 0) {
            return false;
        }
    }

    /* If rendering already crossed a VBlank, avoid waiting an extra
     * refresh. Sample after each swap so time spent outside presentation
     * counts towards the next frame, without owning an interrupt slot. */
    if (data->vsync && (!data->present_vcount_valid ||
                        sceDisplayGetVcount() == data->present_vcount)) {
        if (sceDisplayWaitVblankStart() < 0) {
            return SDL_SetError("Couldn't wait for PSP VBlank");
        }
    }

    data->backbuffer = data->frontbuffer;
    data->frontbuffer = vabsptr(sceGuSwapBuffers());
    if (data->vsync) {
        data->present_vcount = sceDisplayGetVcount();
        data->present_vcount_valid = true;
    }

    return true;
}

static void PSP_DestroyTexture(SDL_Renderer *renderer, SDL_Texture *texture)
{
    PSP_Texture *psp_tex = (PSP_Texture *)texture->internal;
    PSP_RenderData *data = (PSP_RenderData *)renderer->internal;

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
        renderer->view = &renderer->main_view;
        renderer->current_colorspace = renderer->output_colorspace;
        selectRenderTarget(data, NULL);
    }
    texture->internal = NULL;
    if (waitPendingGPUList(data) < 0) {
        psp_tex->retired_next = data->retired_textures;
        data->retired_textures = psp_tex;
        return;
    }
    releaseRetiredTexture(psp_tex);
}

static bool gu_quarantined;

static void PSP_DestroyRenderer(SDL_Renderer *renderer)
{
    PSP_RenderData *data = (PSP_RenderData *)renderer->internal;
    if (data) {
        /* Retry a transient failure at the final ownership boundary.
         * On a persistent GE failure, deliberately retain GPU-owned
         * storage instead of recycling memory that may still be read. */
        if (waitPendingGPUList(data) < 0 && waitPendingGPUList(data) < 0) {
            gu_quarantined = true;
            return;
        }
        {
            unsigned int i;
            for (i = 0; i < PSP_RETAINED_ARENAS; ++i) {
                SDL_free(data->retained_vertices[i]);
            }
        }
        while (data->spare_palettes) {
            PSP_PaletteVersion *version = data->spare_palettes;
            data->spare_palettes = version->retired_next;
            SDL_aligned_free(version);
        }
        sceDisplayWaitVblankStart();
        sceGuDisplay(GU_FALSE);

        sceGuTerm();
        vfree(data->backbuffer);
        vfree(data->frontbuffer);
        SDL_free(data->modulation_vertices);

        /* Restore the parameter check level if the PSP backend lowered it.
         * Reset the hint so a subsequent renderer (possibly on another
         * platform) is not affected by this PSP-only optimization. */
        if (data->lowered_param_checks) {
            SDL_ResetHint(SDL_HINT_INVALID_PARAM_CHECKS);
        }

        SDL_free(data);
    }
}

static bool PSP_SetVSync(SDL_Renderer *renderer, int vsync)
{
    PSP_RenderData *data = renderer->internal;
    if (vsync != 0 && vsync != 1) {
        return SDL_Unsupported();
    }
    if (data->vsync != (vsync != 0)) {
        data->present_vcount_valid = false;
        data->vsync = vsync != 0;
    }
    return true;
}

static SDL_Surface *PSP_RenderReadPixels(SDL_Renderer *renderer, const SDL_Rect *rect)
{
    SDL_Surface *surface = SDL_CreateSurface(rect->w, rect->h, SDL_PIXELFORMAT_ABGR8888);
    if (!surface) {
        return NULL;
    }
    if (readPixelsInternal(renderer, rect, surface->format, surface->pixels, surface->pitch) < 0) {
        SDL_DestroySurface(surface);
        return NULL;
    }
    return surface;
}

static void PSP_InvalidateCachedState(SDL_Renderer *renderer)
{
    // Public flush may precede external GE commands: forget CLUT state.
    // SDL_FlushRenderer also serves the early sprite submission path. Keep
    // its GE ownership asynchronous; the next queue re-emits target/clip.
    PSP_RenderData *data = renderer->internal;
    data->bound_palette = NULL;
    if (data->bound_target) {
        ((PSP_Texture *)data->bound_target->internal)->border_dirty = true;
    }
    data->drawstate.dirty = true;
    data->target_dirty = true;
}

static bool PSP_CreateRenderer(SDL_Renderer *renderer, SDL_Window *window, SDL_PropertiesID create_props)
{
    PSP_RenderData *data;
    uint32_t bufferSize = 0;

    SDL_SetupRendererColorspace(renderer, create_props);
    if (renderer->output_colorspace != SDL_COLORSPACE_SRGB) {
        return SDL_SetError("Unsupported output colorspace");
    }
    if (gu_quarantined) {
        return SDL_SetError("PSP GU ownership quarantined after a failed fence");
    }

    if (!SDL_AddSupportedTextureFormat(renderer, SDL_PIXELFORMAT_BGR565) ||
        !SDL_AddSupportedTextureFormat(renderer, SDL_PIXELFORMAT_ABGR1555) ||
        !SDL_AddSupportedTextureFormat(renderer, SDL_PIXELFORMAT_ABGR4444) ||
        !SDL_AddSupportedTextureFormat(renderer, SDL_PIXELFORMAT_ABGR8888) ||
        !SDL_AddSupportedTextureFormat(renderer, SDL_PIXELFORMAT_INDEX8) ||
        !SDL_SetNumberProperty(SDL_GetRendererProperties(renderer), SDL_PROP_RENDERER_MAX_TEXTURE_SIZE_NUMBER, 512)) {
        return false;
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
    data->screen_drawbuffer = true;
    data->drawstate.drawablew = PSP_SCREEN_WIDTH;
    data->drawstate.drawableh = PSP_SCREEN_HEIGHT;
    data->drawstate.viewport.w = PSP_SCREEN_WIDTH;
    data->drawstate.viewport.h = PSP_SCREEN_HEIGHT;
    data->drawstate.dirty = true;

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
        return false;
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
            gu_quarantined = true;
            return false; /* Keep all potentially referenced storage. */
        }
        sceGuTerm();
        vfree(data->backbuffer);
        vfree(data->frontbuffer);
        SDL_free(data);
        return false;
    }

    sceDisplayWaitVblankStart();
    sceGuDisplay(GU_TRUE);

    renderer->WindowEvent = PSP_WindowEvent;
    renderer->SupportsBlendMode = PSP_SupportsBlendMode;
    renderer->CreateTexture = PSP_CreateTexture;
    renderer->CreatePalette = PSP_CreatePalette;
    renderer->UpdatePalette = PSP_UpdatePalette;
    renderer->DestroyPalette = PSP_DestroyPalette;
    renderer->ChangeTexturePalette = PSP_ChangeTexturePalette;
    renderer->UpdateTexture = PSP_UpdateTextureSwizzled;
    renderer->LockTexture = PSP_LockTexture;
    renderer->UnlockTexture = PSP_UnlockTexture;
    renderer->SetRenderTarget = PSP_SetRenderTarget;
    renderer->QueueSetViewport = PSP_QueueSetViewport;
    renderer->QueueSetDrawColor = PSP_QueueSetViewport;
    renderer->QueueDrawPoints = PSP_QueueDrawPoints;
    renderer->QueueDrawLines = PSP_QueueDrawPoints;
    renderer->QueueGeometry = PSP_QueueGeometry;
    renderer->QueueFullTextureFlip = PSP_QueueFullTextureFlip;
    renderer->QueueFillRects = PSP_QueueFillRects;
    // Rectangle vertices carry their own color and leave material color alone.
    renderer->fill_rects_use_vertex_color = true;
    renderer->AppendFillRect = PSP_AppendFillRect;
    renderer->AppendOpaqueQuad = PSP_AppendOpaqueQuad;
    renderer->QueueCopy = PSP_QueueCopy;
    renderer->RunCommandQueue = PSP_RunCommandQueue;
    renderer->RenderReadPixels = PSP_RenderReadPixels;
    renderer->RenderPresent = PSP_RenderPresent;
    renderer->DestroyTexture = PSP_DestroyTexture;
    renderer->DestroyRenderer = PSP_DestroyRenderer;
    renderer->SetVSync = PSP_SetVSync;
    renderer->name = PSP_RenderDriver.name;
    renderer->npot_texture_wrap_unsupported = true;
    renderer->InvalidateCachedState = PSP_InvalidateCachedState;
    renderer->internal = data;
    renderer->window = window;

    /* PSP-only performance mechanism. The generic object-validation path
     * performs a locked hash lookup for every public render call. The PSP
     * backend owns GE submission and validates its own renderer/texture
     * state, so request the fast parameter check level unless the application
     * explicitly chose a level. SDL_HINT_NORMAL wins over an unset or
     * SDL_HINT_DEFAULT value but yields to an application-set NORMAL or
     * OVERRIDE value, so a deliberate application choice is never overridden
     * and no behavior outside this renderer is changed. The hint is reset on
     * destruction so a later renderer is unaffected. */
    {
        const char *existing = SDL_GetHint(SDL_HINT_INVALID_PARAM_CHECKS);
        if (!existing || *existing == '\0') {
            if (SDL_SetHintWithPriority(SDL_HINT_INVALID_PARAM_CHECKS, "1", SDL_HINT_NORMAL)) {
                data->lowered_param_checks = true;
            }
        }
    }

    return true;
}

SDL_RenderDriver PSP_RenderDriver = {
    PSP_CreateRenderer, "PSP"
};

#endif /* SDL_VIDEO_RENDER_PSP */

/* vi: set ts=4 sw=4 expandtab: */
