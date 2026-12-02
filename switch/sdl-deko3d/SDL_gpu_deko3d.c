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

/*
  SDL_GPU on deko3d (Nintendo Switch homebrew, libnx), as SDL's "private" GPU driver (SDL_GPU_PRIVATE).
  ALTERED SOURCE VERSION: this file is not part of upstream SDL. It was written for GT3 Revisited's Nintendo
  Switch build (switch/sdl-deko3d; apply.sh copies it to src/gpu/deko3d/ of an SDL 3.4.12 source tree), and
  an SDL built with it is an altered version of SDL.

  Scope: what SDL's GPU 2D renderer and a typical 3D renderer use. Graphics only: 2D, 2D array and cube textures,
  MSAA 2x/4x/8x with resolve. Not supported: compute, storage textures/buffers, 3D textures, indirect draws,
  buffer-to-buffer copies and buffer downloads (SDL_SetError). Shaders are deko3d DKSH modules
  (SDL_GPU_SHADERFORMAT_PRIVATE), compiled from GLSL by uam: per stage, uniform buffer slot N is GLSL
  binding N and sampler slot N is GLSL binding N.

  Design:
  - Memory: a few large memory blocks per kind (images, buffers, CPU-written upload memory, CPU-read download
    memory, shader code), sub-allocated first-fit. Many small textures share a block.
  - Textures and samplers: one image descriptor set and one sampler descriptor set for the device; an object
    owns an index, a draw binds handles (image index | sampler index).
  - Uniforms: each push copies the data into the command buffer's transient memory and binds it there.
  - Lifetime: a released object (and a transfer buffer's previous contents) is kept until every command
    buffer that was in flight at release time has completed (serials + fences).
  - Coordinates: SDL_GPU's clip space has +Y up (D3D/Metal); deko3d with an upper-left origin maps it the same
    way (measured on hardware), so viewports pass through unflipped.
*/
#include "SDL_internal.h"

#ifdef SDL_GPU_PRIVATE

#include "../SDL_sysgpu.h"

#include <switch.h>
#include <deko3d.h>

#include "SDL_gpu_deko3d_blit.h" // blit shaders (apply.sh: blit/*.vert|frag -> DKSH)

// --- Limits and sizes ------------------------------------------------------------------------------------

#define DK3D_MAX_IMAGE_DESCRIPTORS   8192
#define DK3D_MAX_SAMPLER_DESCRIPTORS 512
#define DK3D_POOL_BLOCK_SIZE         (32u * 1024u * 1024u)
#define DK3D_CMD_CHUNK_SIZE          (64u * 1024u)
#define DK3D_TRANSIENT_CHUNK_SIZE    (256u * 1024u)
#define DK3D_SWAPCHAIN_IMAGES        3
// The default NWindow is 1280x720 (handheld and docked alike unless resized): swapchain images of that size.
#define DK3D_SCREEN_WIDTH            1280
#define DK3D_SCREEN_HEIGHT           720
// Submitted command buffers the GPU may still be working on (backpressure). A race frame submits several (its
// uploads, the scene, the mirror, the 2D frame): at 8 a frame with tyre smoke (two more uploads) waited up to 10 ms
// for the GPU every few frames. 16 is two frames and more; load-time bursts (hundreds) still wait.
#define DK3D_MAX_IN_FLIGHT           16
#define DK3D_STAT_PASSES             48 /* DK3D_STATS: render passes timed in a command buffer, and numbered in a frame */
// DK3D_STATS: spans timed outside the render pass's own begin/end stamps (debug groups, copy passes, blits): two
// timestamps (32 bytes) each, up to DK3D_STAT_SPANS in a command buffer (the rest are counted as dropped).
#define DK3D_STAT_SPANS              1024
#define DK3D_STAT_GROUPS             64   // kinds of debug group (name, target size, samples); more go to "other"
#define DK3D_STAT_NAME               32
enum { DK3D_SPAN_GROUP, DK3D_SPAN_COPY, DK3D_SPAN_BLIT };
typedef struct DK3D_StatSpan
{
    Uint8 kind;
    Uint32 w, h, samples;
    Uint32 draws, ops; // draw calls / transfer commands recorded inside the span
    char name[DK3D_STAT_NAME];
} DK3D_StatSpan;
#define DK3D_COPIES_PER_KICKOFF      128 // transfers recorded before a command buffer sends its first part (see EndCopyPass)

static Uint32 DK3D_AlignUp(Uint32 v, Uint32 a)
{
    return (v + a - 1) & ~(a - 1);
}

// Room for one more element in a growing array: when full, its capacity doubles (from `first`).
#define DK3D_RESERVE(array, count, capacity, first)                          \
    do {                                                                     \
        if ((count) == (capacity)) {                                         \
            (capacity) = (capacity) ? (capacity) * 2 : (first);              \
            (array) = SDL_realloc((array), (capacity) * sizeof(*(array)));   \
        }                                                                    \
    } while (0)

// --- Memory pools ----------------------------------------------------------------------------------------

typedef struct DK3D_FreeRange
{
    Uint32 offset;
    Uint32 size;
} DK3D_FreeRange;

typedef struct DK3D_Block
{
    DkMemBlock block;
    Uint32 size;
    Uint8 *cpu;
    DkGpuAddr gpu;
    DK3D_FreeRange *free_ranges;
    Uint32 free_count;
    Uint32 free_capacity;
    bool dedicated; // one allocation larger than a pool block: freed with it
} DK3D_Block;

typedef struct DK3D_Pool
{
    Uint32 flags;     // DkMemBlockFlags
    Uint32 reserve;   // bytes kept free at the end of every block (shader code)
    DK3D_Block **blocks;
    Uint32 block_count;
    Uint32 block_capacity;
} DK3D_Pool;

typedef struct DK3D_Allocation
{
    DK3D_Block *block;
    Uint32 offset;
    Uint32 size;
} DK3D_Allocation;

static void DK3D_BlockAddFree(DK3D_Block *b, Uint32 offset, Uint32 size)
{
    // Keep the ranges sorted by offset and merged with their neighbours.
    Uint32 i = 0;
    while (i < b->free_count && b->free_ranges[i].offset < offset) {
        i += 1;
    }
    bool merged_prev = false;
    if (i > 0 && b->free_ranges[i - 1].offset + b->free_ranges[i - 1].size == offset) {
        b->free_ranges[i - 1].size += size;
        merged_prev = true;
        if (i < b->free_count && b->free_ranges[i - 1].offset + b->free_ranges[i - 1].size == b->free_ranges[i].offset) {
            b->free_ranges[i - 1].size += b->free_ranges[i].size;
            SDL_memmove(&b->free_ranges[i], &b->free_ranges[i + 1], (b->free_count - i - 1) * sizeof(DK3D_FreeRange));
            b->free_count -= 1;
        }
    }
    if (merged_prev) {
        return;
    }
    if (i < b->free_count && offset + size == b->free_ranges[i].offset) {
        b->free_ranges[i].offset = offset;
        b->free_ranges[i].size += size;
        return;
    }
    DK3D_RESERVE(b->free_ranges, b->free_count, b->free_capacity, 16);
    SDL_memmove(&b->free_ranges[i + 1], &b->free_ranges[i], (b->free_count - i) * sizeof(DK3D_FreeRange));
    b->free_ranges[i].offset = offset;
    b->free_ranges[i].size = size;
    b->free_count += 1;
}

static bool DK3D_BlockTake(DK3D_Block *b, Uint32 size, Uint32 alignment, Uint32 *out_offset)
{
    for (Uint32 i = 0; i < b->free_count; i += 1) {
        DK3D_FreeRange r = b->free_ranges[i];
        Uint32 start = DK3D_AlignUp(r.offset, alignment);
        if (start < r.offset || start - r.offset + size > r.size) {
            continue;
        }
        // Split: [r.offset, start) stays free, [start, start+size) is taken, the rest stays free.
        Uint32 head = start - r.offset;
        Uint32 tail = r.size - head - size;
        if (head == 0 && tail == 0) {
            SDL_memmove(&b->free_ranges[i], &b->free_ranges[i + 1], (b->free_count - i - 1) * sizeof(DK3D_FreeRange));
            b->free_count -= 1;
        } else if (head == 0) {
            b->free_ranges[i].offset = start + size;
            b->free_ranges[i].size = tail;
        } else {
            b->free_ranges[i].size = head;
            if (tail) {
                DK3D_BlockAddFree(b, start + size, tail);
            }
        }
        *out_offset = start;
        return true;
    }
    return false;
}

// The device's queue, flushed before a memory block is created or destroyed: mapping or unmapping GPU memory
// may wait for work already submitted to the queue but not yet dispatched (deko3d batches until a flush), which
// fails the next kickoff (GT3 Revisited's Switch fork found the same: "dispatch the graphics queue before that
// unmap/allocation path"). Set by DK3D_CreateDevice; callers hold the renderer's lock.
static DkQueue dk3d_flush_queue = NULL;
// DK3D_STATS=1: a log line for every memory block created (with the time it took), so a slow frame can be matched
// with a GPU memory allocation inside it.
static bool dk3d_log_memory = false;

static void DK3D_FlushBeforeMemoryChange(void)
{
    if (dk3d_flush_queue && !dkQueueIsInErrorState(dk3d_flush_queue)) {
        dkQueueFlush(dk3d_flush_queue);
    }
}

static DK3D_Block *DK3D_CreateBlock(DkDevice device, Uint32 flags, Uint32 size, Uint32 reserve, bool dedicated)
{
    const Uint64 t0 = dk3d_log_memory ? SDL_GetTicksNS() : 0;
    DK3D_FlushBeforeMemoryChange();
    DkMemBlockMaker maker;
    dkMemBlockMakerDefaults(&maker, device, DK3D_AlignUp(size, DK_MEMBLOCK_ALIGNMENT));
    maker.flags = flags;
    DkMemBlock mem = dkMemBlockCreate(&maker);
    if (dk3d_log_memory) {
        SDL_Log("dk3d memory: new block %u KB flags 0x%x%s in %.2f ms", (unsigned)(size / 1024), (unsigned)flags,
                dedicated ? " (dedicated)" : "", (double)(SDL_GetTicksNS() - t0) / 1e6);
    }
    if (!mem) {
        SDL_SetError("deko3d: could not allocate %u bytes of GPU memory", (unsigned)size);
        return NULL;
    }
    DK3D_Block *b = (DK3D_Block *)SDL_calloc(1, sizeof(DK3D_Block));
    b->block = mem;
    b->size = dkMemBlockGetSize(mem);
    b->cpu = (Uint8 *)dkMemBlockGetCpuAddr(mem);
    b->gpu = dkMemBlockGetGpuAddr(mem);
    b->dedicated = dedicated;
    DK3D_BlockAddFree(b, 0, b->size - reserve);
    return b;
}

static bool DK3D_PoolAlloc(DkDevice device, DK3D_Pool *pool, Uint32 size, Uint32 alignment, DK3D_Allocation *out)
{
    if (size == 0) {
        size = 1;
    }
    size = DK3D_AlignUp(size, 16);
    for (Uint32 i = 0; i < pool->block_count; i += 1) {
        DK3D_Block *b = pool->blocks[i];
        if (b->dedicated) {
            continue;
        }
        Uint32 offset;
        if (DK3D_BlockTake(b, size, alignment, &offset)) {
            out->block = b;
            out->offset = offset;
            out->size = size;
            return true;
        }
    }
    const bool dedicated = size + alignment + pool->reserve > DK3D_POOL_BLOCK_SIZE;
    DK3D_Block *b = DK3D_CreateBlock(device, pool->flags, dedicated ? size + alignment + pool->reserve : DK3D_POOL_BLOCK_SIZE,
                                     pool->reserve, dedicated);
    if (!b) {
        return false;
    }
    DK3D_RESERVE(pool->blocks, pool->block_count, pool->block_capacity, 4);
    pool->blocks[pool->block_count++] = b;
    Uint32 offset = 0;
    if (!DK3D_BlockTake(b, size, alignment, &offset)) {
        SDL_SetError("deko3d: pool allocation failed");
        return false;
    }
    out->block = b;
    out->offset = offset;
    out->size = size;
    return true;
}

static void DK3D_PoolFree(DK3D_Pool *pool, DK3D_Allocation *a)
{
    if (!a->block) {
        return;
    }
    DK3D_Block *b = a->block;
    if (b->dedicated) {
        for (Uint32 i = 0; i < pool->block_count; i += 1) {
            if (pool->blocks[i] == b) {
                pool->blocks[i] = pool->blocks[--pool->block_count];
                break;
            }
        }
        DK3D_FlushBeforeMemoryChange();
        dkMemBlockDestroy(b->block);
        SDL_free(b->free_ranges);
        SDL_free(b);
    } else {
        DK3D_BlockAddFree(b, a->offset, a->size);
    }
    SDL_zerop(a);
}

static void DK3D_PoolDestroy(DK3D_Pool *pool)
{
    for (Uint32 i = 0; i < pool->block_count; i += 1) {
        dkMemBlockDestroy(pool->blocks[i]->block);
        SDL_free(pool->blocks[i]->free_ranges);
        SDL_free(pool->blocks[i]);
    }
    SDL_free(pool->blocks);
    SDL_zerop(pool);
}

static DkGpuAddr DK3D_GpuAddr(const DK3D_Allocation *a)
{
    return a->block->gpu + a->offset;
}

static Uint8 *DK3D_CpuAddr(const DK3D_Allocation *a)
{
    return a->block->cpu ? a->block->cpu + a->offset : NULL;
}

// --- Objects ---------------------------------------------------------------------------------------------

typedef struct DK3D_Renderer DK3D_Renderer;

typedef struct DK3D_Texture
{
    TextureCommonHeader common;
    DkImageLayout layout;
    DkImage image;
    DK3D_Allocation memory;
    Uint32 descriptor; // index in the image descriptor set (UINT32_MAX: none, e.g. depth or swapchain)
    bool swapchain;
    Uint64 last_use; // serial of the last command buffer that drew into, sampled or copied it (0: none yet)
    // Storage SDL's cycle flags moved it off (DK3D_CycleTexture): each taken again once its command buffers completed.
    struct DK3D_Backing
    {
        DK3D_Allocation memory;
        Uint32 descriptor;
        Uint64 last_use;
    } *spares;
    Uint32 spare_count, spare_capacity;
} DK3D_Texture;

typedef struct DK3D_Sampler
{
    DkSampler sampler;
    Uint32 descriptor;
} DK3D_Sampler;

typedef struct DK3D_Buffer
{
    DK3D_Allocation memory;
    Uint32 size;
} DK3D_Buffer;

typedef struct DK3D_TransferInstance
{
    DK3D_Allocation memory;
    Uint64 last_use; // serial of the last command buffer that read or wrote it
} DK3D_TransferInstance;

typedef struct DK3D_TransferBuffer
{
    SDL_GPUTransferBufferUsage usage;
    Uint32 size;
    DK3D_TransferInstance *instances;
    Uint32 instance_count;
    Uint32 current;
} DK3D_TransferBuffer;

typedef struct DK3D_Shader
{
    DkShader shader;
    DK3D_Allocation code;
    void *control;
    Uint32 num_samplers;
    Uint32 num_uniform_buffers;
    SDL_AtomicInt refcount; // the SDL object and every pipeline using it
} DK3D_Shader;

typedef struct DK3D_GraphicsPipeline
{
    GraphicsPipelineCommonHeader common;
    DK3D_Shader *vertex;
    DK3D_Shader *fragment;
    DkPrimitive primitive;
    DkRasterizerState rasterizer;
    DkMultisampleState multisample;
    DkColorState color;
    DkColorWriteState color_write;
    DkBlendState blend[MAX_COLOR_TARGET_BINDINGS];
    Uint32 num_blend;
    DkDepthStencilState depth_stencil;
    Uint8 stencil_compare_mask;
    Uint8 stencil_write_mask;
    float depth_bias_constant; // (used when rasterizer.depthBiasEnableMask is set)
    float depth_bias_clamp;
    float depth_bias_slope;
    DkVtxAttribState attribs[MAX_VERTEX_ATTRIBUTES];
    Uint32 num_attribs;
    DkVtxBufferState buffers[MAX_VERTEX_BUFFERS];
    Uint32 num_buffers;
} DK3D_GraphicsPipeline;

typedef struct DK3D_Fence
{
    DkFence fence;
    SDL_AtomicInt refcount;
} DK3D_Fence;

typedef struct DK3D_Window
{
    SDL_Window *window;
    DkSwapchain swapchain;
    DK3D_Allocation memory;
    DK3D_Texture textures[DK3D_SWAPCHAIN_IMAGES];
} DK3D_Window;

typedef struct DK3D_CommandBuffer
{
    CommandBufferCommonHeader common;
    DK3D_Renderer *renderer;
    DkCmdBuf cmdbuf;
    Uint64 serial;     // kept until the next acquire: transfer buffers and deferred releases compare against it
    DK3D_Fence *fence;
    bool in_flight;    // submitted, fence not yet seen signalled
    bool available;    // back in the pool (submitted or cancelled): may be acquired again once not in flight
    // Command memory chunks (from the command pool) and transient memory (uniforms), recycled on completion.
    DK3D_Allocation *chunks;
    Uint32 chunk_count;
    Uint32 chunk_capacity;
    // chunks[0 .. chunk_next) are in this recording; the rest are owned and free, handed out again before new memory.
    Uint32 chunk_next;
    DK3D_Allocation *transient;
    Uint32 transient_count;
    Uint32 transient_capacity;
    Uint32 transient_used; // bytes used in the last transient chunk
    // Presentation
    DK3D_Window *present_window;
    int present_slot;
    Uint32 copies; // transfers recorded since the last partial submission (EndCopyPass)
    // Render pass state
    DK3D_GraphicsPipeline *pipeline; // bound now: binding it again records nothing (NULL at a render pass's start and end)
    Uint8 stencil_ref; // SetStencilReference's (0 at the start of a render pass, as SDL's other drivers)
    // The last uniform data pushed per stage and slot (in this command buffer's transient memory): the same data again
    // keeps that binding. Valid for the whole recording.
    struct { const Uint8 *cpu; Uint32 length; } bound_uniform[2][MAX_UNIFORM_BUFFERS_PER_STAGE];
    // DK3D_STATS: two GPU timestamp reports (16 bytes each: value, timestamp) at the start and the end of its work.
    Uint8 *stamps;
    DkGpuAddr stamps_gpu;
    // ... and per render pass: begin and end timestamps (32 bytes a pass), what each pass is, and its draw calls.
    Uint8 *pass_stamps;
    DkGpuAddr pass_stamps_gpu;
    Uint32 pass_count, pass_draws;
    bool pass_open;
    struct { Uint32 ord, w, h, samples, draws; } pass_info[DK3D_STAT_PASSES];
    bool pass_mid;
    // ... and the spans (debug groups in a render pass, copy passes, blits): their timestamps (allocated at the first
    // span), what each is, and the transfer commands counted. At most one span is open at a time.
    Uint8 *ev_stamps;
    DkGpuAddr ev_gpu;
    DK3D_StatSpan *ev_info;
    Uint32 ev_spans, ev_ops;
    bool ev_open;
    // The render pass's resolves (store op RESOLVE / RESOLVE_AND_STORE), done at its end.
    struct {
        DK3D_Texture *src, *dst;
        Uint32 src_layer, dst_level, dst_layer;
    } resolves[MAX_COLOR_TARGET_BINDINGS];
    Uint32 resolve_count;
} DK3D_CommandBuffer;

typedef struct DK3D_Deferred
{
    Uint64 serial; // destroy once every command buffer up to this serial has completed
    int kind;
    void *object;
} DK3D_Deferred;

typedef struct DK3D_Slots // descriptor indices
{
    Uint32 *freed; // released, handed out again first
    Uint32 free_count;
    Uint32 next; // never handed out from here on
} DK3D_Slots;

enum
{
    DK3D_DEFER_TEXTURE,
    DK3D_DEFER_SAMPLER,
    DK3D_DEFER_BUFFER,
    DK3D_DEFER_TRANSFER,
    DK3D_DEFER_SHADER,
    DK3D_DEFER_PIPELINE
};

struct DK3D_Renderer
{
    SDL_GPUDevice *sdl;
    DkDevice device;
    DkQueue queue;
    SDL_Mutex *lock;

    DK3D_Pool image_pool;    // GPU-only images
    DK3D_Pool buffer_pool;   // vertex/index buffers (GPU written by copies)
    DK3D_Pool upload_pool;   // CPU write-combined, GPU read: transfer buffers (upload), uniforms, commands
    DK3D_Pool download_pool; // CPU cached, GPU write: transfer buffers (download)
    DK3D_Pool code_pool;     // shader code

    DK3D_Block *descriptors; // image descriptors, then sampler descriptors
    DK3D_Slots images, samplers;

    DK3D_CommandBuffer **command_buffers; // every command buffer object (pooled)
    Uint32 command_buffer_count;
    Uint64 next_serial;

    DK3D_Deferred *deferred;
    Uint32 deferred_count;
    Uint32 deferred_capacity;

    DK3D_Window *window; // the claimed window (the Switch has one screen)

    // Blits and mipmaps: a triangle drawn with SDL_GPU_BlitCommon (the 2D engine's blits fault on hardware).
    SDL_GPUShader *blit_vs, *blit_2d, *blit_2darray;
    SDL_GPUSampler *blit_linear, *blit_nearest;
    BlitPipelineCacheEntry *blit_pipelines;
    Uint32 blit_pipeline_count;
    Uint32 blit_pipeline_capacity;

    SDL_PropertiesID props;

    // DK3D_STATS=1 (environment): every 300 presents, the GPU's busy time per frame (from timestamps).
    bool stats;
    Uint64 stats_gpu_ns, stats_start_ns;
    Uint32 stats_presents;
    // ... and the longest gap between presents, the time the application waited inside the driver for the GPU
    // (in total and the longest wait), and the longest command buffer on the GPU.
    Uint64 stats_last_present_ns, stats_gap_max_ns, stats_wait_ns, stats_wait_max_ns, stats_cb_max_ns;
    // ... and the time a frame's swapchain image took to come (dkQueueAcquireImage blocks the CPU while every image is
    // queued for the display): the longest, and the longest gap without it (the application's own work).
    Uint64 stats_acquire_ns, stats_acquire_max_ns, stats_work_max_ns;
    Uint32 stats_waits;
    // ... and each render pass of a frame (numbered in the order they are recorded): its GPU time, how many frames it
    // was in, its target's size and samples, its draw calls.
    Uint32 stats_pass_ord;
    Uint64 pass_ns[DK3D_STAT_PASSES];
    Uint32 pass_n[DK3D_STAT_PASSES], pass_w[DK3D_STAT_PASSES], pass_h[DK3D_STAT_PASSES], pass_s[DK3D_STAT_PASSES];
    Uint64 pass_draws[DK3D_STAT_PASSES], pass_res_ns[DK3D_STAT_PASSES];
    // ... and the spans of the window: debug groups by kind (the last entry is "other"), copy passes, blits, and the
    // spans that could not be timed (no room for their timestamps).
    struct { char name[DK3D_STAT_NAME]; Uint32 w, h, samples; Uint64 ns, draws, spans; } groups[DK3D_STAT_GROUPS + 1];
    Uint32 group_count;
    bool group_overflow_logged;
    Uint64 copy_ns, copy_n, copy_ops, blit_ns, blit_n, span_dropped;

    // Direct rendering (DK3D_DIRECT=0 turns it off): SDL's 2D renderer draws into its own backbuffer and blits it into
    // the swapchain image every frame. When the frame's first use of that backbuffer overwrites all of it (a render
    // pass that clears or discards), the frame draws into the swapchain image itself (acquired at that point) and the
    // final blit is skipped. The backbuffer's real storage then lags behind: it is copied back from the picture shown
    // last (a refill) before anything that needs its content.
    DK3D_Texture *backbuffer;  // the texture the present blit reads (learnt from DK3D_Blit), NULL until seen
    bool direct_checked, direct_enabled;
    bool bb_decided;           // this frame's first use of the backbuffer has been seen
    bool bb_direct;            // ... and it draws into swapchain image bb_slot (acquired, not yet presented)
    int bb_slot;
    bool bb_stale;             // the real backbuffer is older than the picture shown last (bb_last_slot's)
    int bb_last_slot;
    Uint32 direct_frames, classic_frames, refills;
};

static void DK3D_DebugCallback(void *userData, const char *context, DkResult result, const char *message)
{
    (void)userData;
    SDL_LogError(SDL_LOG_CATEGORY_GPU, "deko3d: %s: %d: %s", context ? context : "?", (int)result, message ? message : "");
}

// --- Serials, completion and deferred destruction -------------------------------------------------------

// Looks at the fences of the submitted command buffers without waiting: those that signalled are no longer in flight.
static void DK3D_PollFences(DK3D_Renderer *r)
{
    for (Uint32 i = 0; i < r->command_buffer_count; i += 1) {
        DK3D_CommandBuffer *cb = r->command_buffers[i];
        if (cb->in_flight && dkFenceWait(&cb->fence->fence, 0) == DkResult_Success) {
            cb->in_flight = false;
        }
    }
}

static void DK3D_Defer(DK3D_Renderer *r, int kind, void *object)
{
    DK3D_RESERVE(r->deferred, r->deferred_count, r->deferred_capacity, 64);
    // Anything acquired so far may use it: serials up to next_serial (the newest command buffer, maybe still
    // recording, has serial == next_serial). Storing next_serial itself left that one out of the check in
    // DK3D_CollectGarbage: something released while it recorded could be freed, and its memory handed out
    // again, before that command buffer ran.
    r->deferred[r->deferred_count].serial = r->next_serial + 1;
    r->deferred[r->deferred_count].kind = kind;
    r->deferred[r->deferred_count].object = object;
    r->deferred_count += 1;
}

static void DK3D_DestroyNow(DK3D_Renderer *r, int kind, void *object);

static void DK3D_CollectGarbage(DK3D_Renderer *r)
{
    DK3D_PollFences(r);
    // Released while serials < d.serial existed: safe once all of those completed. A command buffer still being
    // recorded counts too: SDL_GPU lets an application release what a recording command buffer uses (SDL's 2D
    // renderer releases each upload's transfer buffer right after recording the copy), and other command buffers
    // acquired meanwhile collect garbage. So: the oldest serial in flight or recording (UINT64_MAX: none).
    Uint64 oldest_busy = UINT64_MAX;
    for (Uint32 c = 0; c < r->command_buffer_count; c += 1) {
        const DK3D_CommandBuffer *cb = r->command_buffers[c];
        if ((cb->in_flight || !cb->available) && cb->serial != 0 && cb->serial < oldest_busy) {
            oldest_busy = cb->serial;
        }
    }
    Uint32 kept = 0;
    for (Uint32 i = 0; i < r->deferred_count; i += 1) { // (re-read: destroying a pipeline defers its shaders)
        DK3D_Deferred d = r->deferred[i];
        if (oldest_busy < d.serial) {
            r->deferred[kept++] = d;
        } else {
            DK3D_DestroyNow(r, d.kind, d.object);
        }
    }
    r->deferred_count = kept;
}

// Waits until the GPU has done all that was submitted (not when the queue faulted: it never goes idle), so no command
// buffer is in flight any more. Callers that share the renderer hold its lock (the queue is not thread-safe).
static void DK3D_WaitIdle(DK3D_Renderer *r)
{
    if (!dkQueueIsInErrorState(r->queue)) {
        dkQueueWaitIdle(r->queue);
    }
    for (Uint32 i = 0; i < r->command_buffer_count; i += 1) {
        r->command_buffers[i]->in_flight = false;
    }
}

// --- Descriptors -----------------------------------------------------------------------------------------

static Uint32 DK3D_SamplerDescriptorOffset(Uint32 index)
{
    return DK3D_MAX_IMAGE_DESCRIPTORS * (Uint32)sizeof(DkImageDescriptor) + index * (Uint32)sizeof(DkSamplerDescriptor);
}

// A descriptor index: a released one, else the next never used (UINT32_MAX: all max in use).
static Uint32 DK3D_TakeSlot(DK3D_Slots *s, Uint32 max)
{
    if (s->free_count) {
        return s->freed[--s->free_count];
    }
    return s->next < max ? s->next++ : UINT32_MAX;
}

static void DK3D_GiveSlot(DK3D_Slots *s, Uint32 index)
{
    s->freed = (Uint32 *)SDL_realloc(s->freed, (s->free_count + 1) * sizeof(Uint32));
    s->freed[s->free_count++] = index;
}

// --- Format and state translation ------------------------------------------------------------------------

// (DkImageFormat_None: not supported)
static DkImageFormat DK3D_ImageFormat(SDL_GPUTextureFormat f)
{
    static const DkImageFormat formats[] = {
        [SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM] = DkImageFormat_RGBA8_Unorm,
        [SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB] = DkImageFormat_RGBA8_Unorm_sRGB,
        [SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM] = DkImageFormat_BGRA8_Unorm,
        [SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB] = DkImageFormat_BGRA8_Unorm_sRGB,
        [SDL_GPU_TEXTUREFORMAT_R8_UNORM] = DkImageFormat_R8_Unorm,
        [SDL_GPU_TEXTUREFORMAT_A8_UNORM] = DkImageFormat_R8_Unorm, // swizzled in the view
        [SDL_GPU_TEXTUREFORMAT_R8G8_UNORM] = DkImageFormat_RG8_Unorm,
        [SDL_GPU_TEXTUREFORMAT_R16_FLOAT] = DkImageFormat_R16_Float,
        [SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT] = DkImageFormat_RG16_Float,
        [SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT] = DkImageFormat_RGBA16_Float,
        [SDL_GPU_TEXTUREFORMAT_R32_FLOAT] = DkImageFormat_R32_Float,
        [SDL_GPU_TEXTUREFORMAT_R32G32_FLOAT] = DkImageFormat_RG32_Float,
        [SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT] = DkImageFormat_RGBA32_Float,
        [SDL_GPU_TEXTUREFORMAT_B5G6R5_UNORM] = DkImageFormat_RGB565_Unorm,
        [SDL_GPU_TEXTUREFORMAT_B5G5R5A1_UNORM] = DkImageFormat_BGR5A1_Unorm,
        [SDL_GPU_TEXTUREFORMAT_R10G10B10A2_UNORM] = DkImageFormat_RGB10A2_Unorm,
        [SDL_GPU_TEXTUREFORMAT_D16_UNORM] = DkImageFormat_Z16,
        [SDL_GPU_TEXTUREFORMAT_D24_UNORM] = DkImageFormat_Z24X8,
        [SDL_GPU_TEXTUREFORMAT_D32_FLOAT] = DkImageFormat_ZF32,
        [SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT] = DkImageFormat_Z24S8,
        [SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT] = DkImageFormat_ZF32_X24S8,
    };
    return (Uint32)f < SDL_arraysize(formats) ? formats[f] : DkImageFormat_None;
}

// SDL numbers these as deko3d does (checked here at both ends); out of range (INVALID): Always, Keep, Add, 1x, Repeat.
#define DK3D_SAME_ENUMS(name, a0, b0, a1, b1) SDL_COMPILE_TIME_ASSERT(name, (int)(a0) == (int)(b0) && (int)(a1) == (int)(b1))
DK3D_SAME_ENUMS(compare_op, SDL_GPU_COMPAREOP_NEVER, DkCompareOp_Never, SDL_GPU_COMPAREOP_ALWAYS, DkCompareOp_Always);
DK3D_SAME_ENUMS(stencil_op, SDL_GPU_STENCILOP_KEEP, DkStencilOp_Keep, SDL_GPU_STENCILOP_DECREMENT_AND_WRAP, DkStencilOp_DecrWrap);
DK3D_SAME_ENUMS(blend_op, SDL_GPU_BLENDOP_ADD, DkBlendOp_Add, SDL_GPU_BLENDOP_MAX, DkBlendOp_Max);
DK3D_SAME_ENUMS(sample_count, SDL_GPU_SAMPLECOUNT_1, DkMsMode_1x, SDL_GPU_SAMPLECOUNT_8, DkMsMode_8x);
DK3D_SAME_ENUMS(wrap_mode, SDL_GPU_SAMPLERADDRESSMODE_REPEAT, DkWrapMode_Repeat, SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE, DkWrapMode_ClampToEdge);
static DkCompareOp DK3D_CompareOp(SDL_GPUCompareOp op) { return op >= SDL_GPU_COMPAREOP_NEVER && op <= SDL_GPU_COMPAREOP_ALWAYS ? (DkCompareOp)op : DkCompareOp_Always; }
static DkStencilOp DK3D_StencilOp(SDL_GPUStencilOp op) { return op >= SDL_GPU_STENCILOP_KEEP && op <= SDL_GPU_STENCILOP_DECREMENT_AND_WRAP ? (DkStencilOp)op : DkStencilOp_Keep; }
static DkBlendOp DK3D_BlendOp(SDL_GPUBlendOp op) { return op >= SDL_GPU_BLENDOP_ADD && op <= SDL_GPU_BLENDOP_MAX ? (DkBlendOp)op : DkBlendOp_Add; }
static DkMsMode DK3D_MsMode(SDL_GPUSampleCount c) { return (Uint32)c <= SDL_GPU_SAMPLECOUNT_8 ? (DkMsMode)c : DkMsMode_1x; }
static DkWrapMode DK3D_WrapMode(SDL_GPUSamplerAddressMode m) { return (Uint32)m <= SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE ? (DkWrapMode)m : DkWrapMode_Repeat; }

static DkBlendFactor DK3D_BlendFactor(SDL_GPUBlendFactor f)
{
    static const DkBlendFactor factors[] = {
        [SDL_GPU_BLENDFACTOR_INVALID] = DkBlendFactor_One,
        [SDL_GPU_BLENDFACTOR_ZERO] = DkBlendFactor_Zero,
        [SDL_GPU_BLENDFACTOR_ONE] = DkBlendFactor_One,
        [SDL_GPU_BLENDFACTOR_SRC_COLOR] = DkBlendFactor_SrcColor,
        [SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_COLOR] = DkBlendFactor_InvSrcColor,
        [SDL_GPU_BLENDFACTOR_DST_COLOR] = DkBlendFactor_DstColor,
        [SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_COLOR] = DkBlendFactor_InvDstColor,
        [SDL_GPU_BLENDFACTOR_SRC_ALPHA] = DkBlendFactor_SrcAlpha,
        [SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA] = DkBlendFactor_InvSrcAlpha,
        [SDL_GPU_BLENDFACTOR_DST_ALPHA] = DkBlendFactor_DstAlpha,
        [SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_ALPHA] = DkBlendFactor_InvDstAlpha,
        [SDL_GPU_BLENDFACTOR_CONSTANT_COLOR] = DkBlendFactor_ConstColor,
        [SDL_GPU_BLENDFACTOR_ONE_MINUS_CONSTANT_COLOR] = DkBlendFactor_InvConstColor,
        [SDL_GPU_BLENDFACTOR_SRC_ALPHA_SATURATE] = DkBlendFactor_SrcAlphaSaturate,
    };
    return (Uint32)f < SDL_arraysize(factors) ? factors[f] : DkBlendFactor_One;
}

// Vertex formats: deko3d's size and type (DkVtxAttribType_None: not supported).
static const struct { DkVtxAttribSize size; DkVtxAttribType type; } dk3d_vertex_formats[] = {
    [SDL_GPU_VERTEXELEMENTFORMAT_INT] = { DkVtxAttribSize_1x32, DkVtxAttribType_Sint },
    [SDL_GPU_VERTEXELEMENTFORMAT_INT2] = { DkVtxAttribSize_2x32, DkVtxAttribType_Sint },
    [SDL_GPU_VERTEXELEMENTFORMAT_INT3] = { DkVtxAttribSize_3x32, DkVtxAttribType_Sint },
    [SDL_GPU_VERTEXELEMENTFORMAT_INT4] = { DkVtxAttribSize_4x32, DkVtxAttribType_Sint },
    [SDL_GPU_VERTEXELEMENTFORMAT_UINT] = { DkVtxAttribSize_1x32, DkVtxAttribType_Uint },
    [SDL_GPU_VERTEXELEMENTFORMAT_UINT2] = { DkVtxAttribSize_2x32, DkVtxAttribType_Uint },
    [SDL_GPU_VERTEXELEMENTFORMAT_UINT3] = { DkVtxAttribSize_3x32, DkVtxAttribType_Uint },
    [SDL_GPU_VERTEXELEMENTFORMAT_UINT4] = { DkVtxAttribSize_4x32, DkVtxAttribType_Uint },
    [SDL_GPU_VERTEXELEMENTFORMAT_FLOAT] = { DkVtxAttribSize_1x32, DkVtxAttribType_Float },
    [SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2] = { DkVtxAttribSize_2x32, DkVtxAttribType_Float },
    [SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3] = { DkVtxAttribSize_3x32, DkVtxAttribType_Float },
    [SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4] = { DkVtxAttribSize_4x32, DkVtxAttribType_Float },
    [SDL_GPU_VERTEXELEMENTFORMAT_UBYTE2] = { DkVtxAttribSize_2x8, DkVtxAttribType_Uint },
    [SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4] = { DkVtxAttribSize_4x8, DkVtxAttribType_Uint },
    [SDL_GPU_VERTEXELEMENTFORMAT_BYTE2_NORM] = { DkVtxAttribSize_2x8, DkVtxAttribType_Snorm },
    [SDL_GPU_VERTEXELEMENTFORMAT_BYTE4_NORM] = { DkVtxAttribSize_4x8, DkVtxAttribType_Snorm },
    [SDL_GPU_VERTEXELEMENTFORMAT_UBYTE2_NORM] = { DkVtxAttribSize_2x8, DkVtxAttribType_Unorm },
    [SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM] = { DkVtxAttribSize_4x8, DkVtxAttribType_Unorm },
    [SDL_GPU_VERTEXELEMENTFORMAT_SHORT2] = { DkVtxAttribSize_2x16, DkVtxAttribType_Sint },
    [SDL_GPU_VERTEXELEMENTFORMAT_SHORT4] = { DkVtxAttribSize_4x16, DkVtxAttribType_Sint },
    [SDL_GPU_VERTEXELEMENTFORMAT_SHORT2_NORM] = { DkVtxAttribSize_2x16, DkVtxAttribType_Snorm },
    [SDL_GPU_VERTEXELEMENTFORMAT_SHORT4_NORM] = { DkVtxAttribSize_4x16, DkVtxAttribType_Snorm },
    [SDL_GPU_VERTEXELEMENTFORMAT_USHORT2_NORM] = { DkVtxAttribSize_2x16, DkVtxAttribType_Unorm },
    [SDL_GPU_VERTEXELEMENTFORMAT_USHORT4_NORM] = { DkVtxAttribSize_4x16, DkVtxAttribType_Unorm },
    [SDL_GPU_VERTEXELEMENTFORMAT_HALF2] = { DkVtxAttribSize_2x16, DkVtxAttribType_Float },
    [SDL_GPU_VERTEXELEMENTFORMAT_HALF4] = { DkVtxAttribSize_4x16, DkVtxAttribType_Float },
};

static DkPrimitive DK3D_Primitive(SDL_GPUPrimitiveType p)
{
    static const DkPrimitive primitives[] = {
        [SDL_GPU_PRIMITIVETYPE_TRIANGLELIST] = DkPrimitive_Triangles,
        [SDL_GPU_PRIMITIVETYPE_TRIANGLESTRIP] = DkPrimitive_TriangleStrip,
        [SDL_GPU_PRIMITIVETYPE_LINELIST] = DkPrimitive_Lines,
        [SDL_GPU_PRIMITIVETYPE_LINESTRIP] = DkPrimitive_LineStrip,
        [SDL_GPU_PRIMITIVETYPE_POINTLIST] = DkPrimitive_Points,
    };
    return (Uint32)p < SDL_arraysize(primitives) ? primitives[p] : DkPrimitive_Triangles;
}

// --- Device ----------------------------------------------------------------------------------------------

static void DK3D_ReleaseWindow(SDL_GPURenderer *driverData, SDL_Window *window);
static void DK3D_ShaderRelease(DK3D_Renderer *r, DK3D_Shader *s);

static void DK3D_DestroyDevice(SDL_GPUDevice *device)
{
    DK3D_Renderer *r = (DK3D_Renderer *)device->driverData;
    DK3D_WaitIdle(r);
    for (Uint32 i = 0; i < r->blit_pipeline_count; i += 1) {
        DK3D_Defer(r, DK3D_DEFER_PIPELINE, r->blit_pipelines[i].pipeline);
    }
    SDL_free(r->blit_pipelines);
    SDL_GPUShader *blit_shaders[] = { r->blit_vs, r->blit_2d, r->blit_2darray };
    for (size_t i = 0; i < SDL_arraysize(blit_shaders); i += 1) {
        if (blit_shaders[i]) {
            DK3D_ShaderRelease(r, (DK3D_Shader *)blit_shaders[i]);
        }
    }
    if (r->blit_linear) {
        DK3D_Defer(r, DK3D_DEFER_SAMPLER, r->blit_linear);
    }
    if (r->blit_nearest) {
        DK3D_Defer(r, DK3D_DEFER_SAMPLER, r->blit_nearest);
    }
    if (r->window) {
        DK3D_ReleaseWindow((SDL_GPURenderer *)r, r->window->window);
    }
    DK3D_CollectGarbage(r);
    for (Uint32 i = 0; i < r->command_buffer_count; i += 1) {
        DK3D_CommandBuffer *cb = r->command_buffers[i];
        dkCmdBufDestroy(cb->cmdbuf);
        for (Uint32 c = 0; c < cb->chunk_count; c += 1) {
            DK3D_PoolFree(&r->upload_pool, &cb->chunks[c]);
        }
        for (Uint32 c = 0; c < cb->transient_count; c += 1) {
            DK3D_PoolFree(&r->upload_pool, &cb->transient[c]);
        }
        SDL_free(cb->chunks);
        SDL_free(cb->transient);
        if (cb->fence && SDL_AtomicDecRef(&cb->fence->refcount)) {
            SDL_free(cb->fence);
        }
        SDL_free(cb);
    }
    SDL_free(r->command_buffers);
    SDL_free(r->deferred);
    SDL_free(r->images.freed);
    SDL_free(r->samplers.freed);
    if (r->descriptors) {
        dkMemBlockDestroy(r->descriptors->block);
        SDL_free(r->descriptors->free_ranges);
        SDL_free(r->descriptors);
    }
    dkQueueDestroy(r->queue);
    DK3D_PoolDestroy(&r->image_pool);
    DK3D_PoolDestroy(&r->buffer_pool);
    DK3D_PoolDestroy(&r->upload_pool);
    DK3D_PoolDestroy(&r->download_pool);
    DK3D_PoolDestroy(&r->code_pool);
    dkDeviceDestroy(r->device);
    if (r->props) {
        SDL_DestroyProperties(r->props);
    }
    SDL_DestroyMutex(r->lock);
    SDL_free(r);
    SDL_free(device);
}

static SDL_PropertiesID DK3D_GetDeviceProperties(SDL_GPUDevice *device)
{
    DK3D_Renderer *r = (DK3D_Renderer *)device->driverData;
    if (!r->props) {
        r->props = SDL_CreateProperties();
        SDL_SetStringProperty(r->props, SDL_PROP_GPU_DEVICE_NAME_STRING, "NVIDIA Tegra X1");
        SDL_SetStringProperty(r->props, SDL_PROP_GPU_DEVICE_DRIVER_NAME_STRING, "deko3d");
        SDL_SetStringProperty(r->props, SDL_PROP_GPU_DEVICE_DRIVER_INFO_STRING, "deko3d (SDL private driver, GT3 Revisited)");
    }
    return r->props;
}

// --- Resources -------------------------------------------------------------------------------------------

static SDL_GPUComputePipeline *DK3D_CreateComputePipeline(SDL_GPURenderer *driverData, const SDL_GPUComputePipelineCreateInfo *createinfo) { (void)driverData; (void)createinfo; SDL_SetError("deko3d: compute pipelines are not supported"); return NULL; }

static void DK3D_ShaderRelease(DK3D_Renderer *r, DK3D_Shader *s)
{
    if (s && SDL_AtomicDecRef(&s->refcount)) {
        DK3D_Defer(r, DK3D_DEFER_SHADER, s);
    }
}

static SDL_GPUGraphicsPipeline *DK3D_CreateGraphicsPipeline(SDL_GPURenderer *driverData, const SDL_GPUGraphicsPipelineCreateInfo *info)
{
    DK3D_Renderer *r = (DK3D_Renderer *)driverData;
    DK3D_GraphicsPipeline *p = (DK3D_GraphicsPipeline *)SDL_calloc(1, sizeof(DK3D_GraphicsPipeline));
    p->vertex = (DK3D_Shader *)info->vertex_shader;
    p->fragment = (DK3D_Shader *)info->fragment_shader;
    SDL_AtomicIncRef(&p->vertex->refcount);
    SDL_AtomicIncRef(&p->fragment->refcount);
    p->common.num_vertex_samplers = p->vertex->num_samplers;
    p->common.num_vertex_uniform_buffers = p->vertex->num_uniform_buffers;
    p->common.num_fragment_samplers = p->fragment->num_samplers;
    p->common.num_fragment_uniform_buffers = p->fragment->num_uniform_buffers;
    p->primitive = DK3D_Primitive(info->primitive_type);

    // Vertex input: deko3d's attribute array is indexed by location.
    const SDL_GPUVertexInputState *vi = &info->vertex_input_state;
    for (Uint32 i = 0; i < vi->num_vertex_buffers; i += 1) {
        const SDL_GPUVertexBufferDescription *d = &vi->vertex_buffer_descriptions[i];
        if (d->slot >= MAX_VERTEX_BUFFERS) {
            continue;
        }
        p->buffers[d->slot].stride = d->pitch;
        p->buffers[d->slot].divisor = d->input_rate == SDL_GPU_VERTEXINPUTRATE_INSTANCE ? SDL_max(1u, d->instance_step_rate) : 0;
        p->num_buffers = SDL_max(p->num_buffers, d->slot + 1);
    }
    for (Uint32 i = 0; i < MAX_VERTEX_ATTRIBUTES; i += 1) {
        // Unused locations: a fixed zero.
        SDL_zero(p->attribs[i]);
        p->attribs[i].isFixed = 1;
        p->attribs[i].size = DkVtxAttribSize_1x32;
        p->attribs[i].type = DkVtxAttribType_Float;
    }
    for (Uint32 i = 0; i < vi->num_vertex_attributes; i += 1) {
        const SDL_GPUVertexAttribute *a = &vi->vertex_attributes[i];
        if (a->location >= MAX_VERTEX_ATTRIBUTES) {
            continue;
        }
        if ((Uint32)a->format >= SDL_arraysize(dk3d_vertex_formats) || dk3d_vertex_formats[a->format].type == DkVtxAttribType_None) {
            SDL_SetError("deko3d: vertex format %d is not supported", (int)a->format);
            DK3D_ShaderRelease(r, p->vertex);
            DK3D_ShaderRelease(r, p->fragment);
            SDL_free(p);
            return NULL;
        }
        DkVtxAttribState *s = &p->attribs[a->location];
        s->bufferId = a->buffer_slot;
        s->isFixed = 0;
        s->offset = a->offset;
        s->size = dk3d_vertex_formats[a->format].size;
        s->type = dk3d_vertex_formats[a->format].type;
        s->isBgra = 0;
        p->num_attribs = SDL_max(p->num_attribs, a->location + 1);
    }

    // Rasterizer
    dkRasterizerStateDefaults(&p->rasterizer);
    const SDL_GPURasterizerState *rs = &info->rasterizer_state;
    p->rasterizer.polygonModeFront = p->rasterizer.polygonModeBack =
        rs->fill_mode == SDL_GPU_FILLMODE_LINE ? DkPolygonMode_Line : DkPolygonMode_Fill;
    p->rasterizer.cullMode = rs->cull_mode == SDL_GPU_CULLMODE_FRONT ? DkFace_Front
                             : rs->cull_mode == SDL_GPU_CULLMODE_BACK ? DkFace_Back
                                                                      : DkFace_None;
    p->rasterizer.frontFace = rs->front_face == SDL_GPU_FRONTFACE_CLOCKWISE ? DkFrontFace_CW : DkFrontFace_CCW;
    p->rasterizer.depthClampEnable = rs->enable_depth_clip ? 0 : 1;
    p->rasterizer.depthBiasEnableMask = rs->enable_depth_bias ? 7 : 0;
    p->depth_bias_constant = rs->depth_bias_constant_factor;
    p->depth_bias_clamp = rs->depth_bias_clamp;
    p->depth_bias_slope = rs->depth_bias_slope_factor;

    dkMultisampleStateDefaults(&p->multisample);
    p->multisample.mode = p->multisample.rasterizerMode = DK3D_MsMode(info->multisample_state.sample_count);
    p->multisample.alphaToCoverageEnable = info->multisample_state.enable_alpha_to_coverage;
    dkMultisampleStateSetLocations(&p->multisample, NULL, 0); // the standard positions (the defaults put every sample in the pixel's centre)

    // Colour targets
    dkColorStateDefaults(&p->color);
    dkColorWriteStateDefaults(&p->color_write);
    p->color.blendEnableMask = 0;
    p->color_write.masks = 0;
    p->num_blend = info->target_info.num_color_targets;
    for (Uint32 i = 0; i < info->target_info.num_color_targets && i < MAX_COLOR_TARGET_BINDINGS; i += 1) {
        const SDL_GPUColorTargetBlendState *b = &info->target_info.color_target_descriptions[i].blend_state;
        dkBlendStateDefaults(&p->blend[i]);
        if (b->enable_blend) {
            p->color.blendEnableMask |= 1u << i;
            p->blend[i].colorBlendOp = DK3D_BlendOp(b->color_blend_op);
            p->blend[i].srcColorBlendFactor = DK3D_BlendFactor(b->src_color_blendfactor);
            p->blend[i].dstColorBlendFactor = DK3D_BlendFactor(b->dst_color_blendfactor);
            p->blend[i].alphaBlendOp = DK3D_BlendOp(b->alpha_blend_op);
            p->blend[i].srcAlphaBlendFactor = DK3D_BlendFactor(b->src_alpha_blendfactor);
            p->blend[i].dstAlphaBlendFactor = DK3D_BlendFactor(b->dst_alpha_blendfactor);
        }
        Uint32 mask = b->enable_color_write_mask ? (Uint32)b->color_write_mask : 0xFu;
        // SDL: R=1 G=2 B=4 A=8, the same bits as DkColorMask.
        p->color_write.masks |= (mask & 0xFu) << (4 * i);
    }

    // Depth and stencil
    dkDepthStencilStateDefaults(&p->depth_stencil);
    const SDL_GPUDepthStencilState *ds = &info->depth_stencil_state;
    p->depth_stencil.depthTestEnable = ds->enable_depth_test;
    p->depth_stencil.depthWriteEnable = ds->enable_depth_write;
    p->depth_stencil.depthCompareOp = DK3D_CompareOp(ds->compare_op);
    p->depth_stencil.stencilTestEnable = ds->enable_stencil_test;
    p->depth_stencil.stencilFrontFailOp = DK3D_StencilOp(ds->front_stencil_state.fail_op);
    p->depth_stencil.stencilFrontPassOp = DK3D_StencilOp(ds->front_stencil_state.pass_op);
    p->depth_stencil.stencilFrontDepthFailOp = DK3D_StencilOp(ds->front_stencil_state.depth_fail_op);
    p->depth_stencil.stencilFrontCompareOp = DK3D_CompareOp(ds->front_stencil_state.compare_op);
    p->depth_stencil.stencilBackFailOp = DK3D_StencilOp(ds->back_stencil_state.fail_op);
    p->depth_stencil.stencilBackPassOp = DK3D_StencilOp(ds->back_stencil_state.pass_op);
    p->depth_stencil.stencilBackDepthFailOp = DK3D_StencilOp(ds->back_stencil_state.depth_fail_op);
    p->depth_stencil.stencilBackCompareOp = DK3D_CompareOp(ds->back_stencil_state.compare_op);
    p->stencil_compare_mask = ds->compare_mask;
    p->stencil_write_mask = ds->write_mask;
    if (!info->target_info.has_depth_stencil_target) {
        p->depth_stencil.depthTestEnable = 0;
        p->depth_stencil.depthWriteEnable = 0;
        p->depth_stencil.stencilTestEnable = 0;
    }
    return (SDL_GPUGraphicsPipeline *)p;
}

static SDL_GPUSampler *DK3D_CreateSampler(SDL_GPURenderer *driverData, const SDL_GPUSamplerCreateInfo *info)
{
    DK3D_Renderer *r = (DK3D_Renderer *)driverData;
    SDL_LockMutex(r->lock);
    Uint32 index = DK3D_TakeSlot(&r->samplers, DK3D_MAX_SAMPLER_DESCRIPTORS);
    SDL_UnlockMutex(r->lock);
    if (index == UINT32_MAX) {
        SDL_SetError("deko3d: out of sampler descriptors");
        return NULL;
    }
    DK3D_Sampler *s = (DK3D_Sampler *)SDL_calloc(1, sizeof(DK3D_Sampler));
    s->descriptor = index;
    dkSamplerDefaults(&s->sampler);
    s->sampler.minFilter = info->min_filter == SDL_GPU_FILTER_LINEAR ? DkFilter_Linear : DkFilter_Nearest;
    s->sampler.magFilter = info->mag_filter == SDL_GPU_FILTER_LINEAR ? DkFilter_Linear : DkFilter_Nearest;
    s->sampler.mipFilter = info->mipmap_mode == SDL_GPU_SAMPLERMIPMAPMODE_LINEAR ? DkMipFilter_Linear : DkMipFilter_Nearest;
    s->sampler.wrapMode[0] = DK3D_WrapMode(info->address_mode_u);
    s->sampler.wrapMode[1] = DK3D_WrapMode(info->address_mode_v);
    s->sampler.wrapMode[2] = DK3D_WrapMode(info->address_mode_w);
    s->sampler.lodBias = info->mip_lod_bias;
    s->sampler.lodClampMin = info->min_lod;
    s->sampler.lodClampMax = info->max_lod;
    s->sampler.compareEnable = info->enable_compare;
    s->sampler.compareOp = DK3D_CompareOp(info->compare_op);
    s->sampler.maxAnisotropy = info->enable_anisotropy ? SDL_clamp(info->max_anisotropy, 1.0f, 16.0f) : 1.0f;
    DkSamplerDescriptor desc;
    dkSamplerDescriptorInitialize(&desc, &s->sampler);
    SDL_memcpy(r->descriptors->cpu + DK3D_SamplerDescriptorOffset(s->descriptor), &desc, sizeof(desc));
    return (SDL_GPUSampler *)s;
}

typedef struct DK3D_DkshHeader
{
    Uint32 magic; // "DKSH"
    Uint32 header_sz;
    Uint32 control_sz;
    Uint32 code_sz;
    Uint32 programs_off;
    Uint32 num_programs;
} DK3D_DkshHeader;

static SDL_GPUShader *DK3D_CreateShader(SDL_GPURenderer *driverData, const SDL_GPUShaderCreateInfo *info)
{
    DK3D_Renderer *r = (DK3D_Renderer *)driverData;
    if (info->format != SDL_GPU_SHADERFORMAT_PRIVATE) {
        SDL_SetError("deko3d: shaders must be DKSH modules (SDL_GPU_SHADERFORMAT_PRIVATE)");
        return NULL;
    }
    DK3D_DkshHeader hdr;
    if (info->code_size < sizeof(hdr)) {
        SDL_SetError("deko3d: shader too small");
        return NULL;
    }
    SDL_memcpy(&hdr, info->code, sizeof(hdr));
    if (hdr.magic != 0x48534B44 /* DKSH */ || (size_t)hdr.control_sz + hdr.code_sz > info->code_size) {
        SDL_SetError("deko3d: not a DKSH module");
        return NULL;
    }
    DK3D_Shader *s = (DK3D_Shader *)SDL_calloc(1, sizeof(DK3D_Shader));
    s->control = SDL_malloc(hdr.control_sz);
    SDL_memcpy(s->control, info->code, hdr.control_sz);
    SDL_LockMutex(r->lock);
    bool ok = DK3D_PoolAlloc(r->device, &r->code_pool, hdr.code_sz, DK_SHADER_CODE_ALIGNMENT, &s->code);
    SDL_UnlockMutex(r->lock);
    if (!ok) {
        SDL_free(s->control);
        SDL_free(s);
        return NULL;
    }
    SDL_memcpy(DK3D_CpuAddr(&s->code), info->code + hdr.control_sz, hdr.code_sz);
    DkShaderMaker maker;
    dkShaderMakerDefaults(&maker, s->code.block->block, s->code.offset);
    maker.control = s->control;
    maker.programId = 0;
    dkShaderInitialize(&s->shader, &maker);
    if (!dkShaderIsValid(&s->shader)) {
        SDL_SetError("deko3d: invalid shader");
        SDL_LockMutex(r->lock);
        DK3D_PoolFree(&r->code_pool, &s->code);
        SDL_UnlockMutex(r->lock);
        SDL_free(s->control);
        SDL_free(s);
        return NULL;
    }
    s->num_samplers = info->num_samplers;
    s->num_uniform_buffers = info->num_uniform_buffers;
    SDL_SetAtomicInt(&s->refcount, 1);
    return (SDL_GPUShader *)s;
}

static void DK3D_WriteImageDescriptor(DK3D_Renderer *r, DK3D_Texture *t)
{
    DkImageView view;
    dkImageViewDefaults(&view, &t->image);
    if (t->common.info.format == SDL_GPU_TEXTUREFORMAT_A8_UNORM) {
        view.swizzle[0] = DkImageSwizzle_Zero;
        view.swizzle[1] = DkImageSwizzle_Zero;
        view.swizzle[2] = DkImageSwizzle_Zero;
        view.swizzle[3] = DkImageSwizzle_Red;
    }
    DkImageDescriptor desc;
    dkImageDescriptorInitialize(&desc, &view, false, false);
    SDL_memcpy(r->descriptors->cpu + t->descriptor * sizeof(DkImageDescriptor), &desc, sizeof(desc));
}

static SDL_GPUTexture *DK3D_CreateTexture(SDL_GPURenderer *driverData, const SDL_GPUTextureCreateInfo *info)
{
    DK3D_Renderer *r = (DK3D_Renderer *)driverData;
    DkImageFormat format = DK3D_ImageFormat(info->format);
    if (format == DkImageFormat_None) {
        SDL_SetError("deko3d: texture format %d is not supported", (int)info->format);
        return NULL;
    }
    if (info->type == SDL_GPU_TEXTURETYPE_3D) {
        SDL_SetError("deko3d: 3D textures are not supported");
        return NULL;
    }
    const bool ms = info->sample_count != SDL_GPU_SAMPLECOUNT_1;
    if (ms && (info->type != SDL_GPU_TEXTURETYPE_2D || info->num_levels > 1)) {
        SDL_SetError("deko3d: multisampled textures are 2D with one level");
        return NULL;
    }
    DK3D_Texture *t = (DK3D_Texture *)SDL_calloc(1, sizeof(DK3D_Texture));
    t->common.info = *info;
    t->descriptor = UINT32_MAX;

    static const DkImageType types[] = {
        [SDL_GPU_TEXTURETYPE_2D] = DkImageType_2D,
        [SDL_GPU_TEXTURETYPE_2D_ARRAY] = DkImageType_2DArray,
        [SDL_GPU_TEXTURETYPE_CUBE] = DkImageType_Cubemap,
        [SDL_GPU_TEXTURETYPE_CUBE_ARRAY] = DkImageType_CubemapArray,
    };
    const bool depth = IsDepthFormat(info->format);
    DkImageLayoutMaker maker;
    dkImageLayoutMakerDefaults(&maker, r->device);
    maker.type = ms ? DkImageType_2DMS : (Uint32)info->type < SDL_arraysize(types) ? types[info->type] : DkImageType_2D;
    maker.format = format;
    maker.mipLevels = info->num_levels ? info->num_levels : 1;
    maker.dimensions[0] = info->width;
    maker.dimensions[1] = info->height;
    maker.dimensions[2] = maker.type == DkImageType_Cubemap ? 6 // (2D: 0, the maker's default)
                          : maker.type == DkImageType_2DArray || maker.type == DkImageType_CubemapArray ? info->layer_count_or_depth : 0;
    Uint32 flags = 0;
    if (info->usage & (SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET)) {
        flags |= DkImageFlags_UsageRender;
    }
    if (depth) {
        flags |= DkImageFlags_HwCompression;
    } else {
        flags |= DkImageFlags_Usage2DEngine; // blits, mipmap generation
    }
    // deko3d (0.5.0, dk_image.cpp) picks a tile 1.5 x the image's height tall but sizes the image with that tile
    // shrunk to the height (calcLevelOffset), while level 0's views (copies, render targets, texture descriptors)
    // keep the unshrunk tile: images 6..8 rows high got 16-row tiles, 1024 bytes of storage, and their second GOB
    // column 1024 bytes in, in the next allocation (GT3's 27 x 6 menu arrows showed their left half once the next
    // texture was uploaded over it). Ask for the shrunk tile, so the size and the views agree. (Multisampled
    // images store 2 x 1 samples a pixel at 2x, 2 x 2 at 4x, 4 x 2 at 8x: twice the rows at 4x and 8x.)
    const bool two_rows = info->sample_count == SDL_GPU_SAMPLECOUNT_4 || info->sample_count == SDL_GPU_SAMPLECOUNT_8;
    const Uint32 h = info->height * (two_rows ? 2 : 1), gobs = (h + h / 2 + 7) / 8;
    Uint32 tile = gobs >= 16 ? 4 : gobs >= 8 ? 3 : gobs >= 4 ? 2 : gobs >= 2 ? 1 : 0;
    while (tile > 0 && (8u << (tile - 1)) >= h) {
        tile -= 1;
    }
    flags |= DkImageFlags_CustomTileSize;
    maker.tileSize = (DkTileSize)tile;
    maker.msMode = DK3D_MsMode(info->sample_count);
    maker.flags = flags;
    dkImageLayoutInitialize(&t->layout, &maker);

    SDL_LockMutex(r->lock);
    bool ok = DK3D_PoolAlloc(r->device, &r->image_pool, (Uint32)dkImageLayoutGetSize(&t->layout),
                             SDL_max(dkImageLayoutGetAlignment(&t->layout), 256u), &t->memory);
    if (ok && (info->usage & SDL_GPU_TEXTUREUSAGE_SAMPLER)) {
        t->descriptor = DK3D_TakeSlot(&r->images, DK3D_MAX_IMAGE_DESCRIPTORS);
        if (t->descriptor == UINT32_MAX) {
            SDL_SetError("deko3d: out of image descriptors");
            DK3D_PoolFree(&r->image_pool, &t->memory);
            ok = false;
        }
    }
    SDL_UnlockMutex(r->lock);
    if (!ok) {
        SDL_free(t);
        return NULL;
    }
    dkImageInitialize(&t->image, &t->layout, t->memory.block->block, t->memory.offset);
    if (t->descriptor != UINT32_MAX) {
        DK3D_WriteImageDescriptor(r, t);
    }
    return (SDL_GPUTexture *)t;
}

// SDL's cycle flags (a render pass's target and resolve texture, an upload, a copy or a blit into it): when a command
// buffer that has not completed (recording or in flight) may still use the texture's storage, what follows goes to
// other storage, with its own descriptor, and what was recorded before keeps the old one (render targets and copies by
// address, samplers by descriptor index). Without it a texture drawn twice before SDL's 2D renderer submitted held
// only the second picture for both: the 2D renderer submits at the present, a View3D at once (GT3's showroom floor
// mirror showed the car itself, hidden under it). The storage left is kept as a spare and taken again once its
// command buffers completed, so a texture cycled every frame settles on two or three.
static void DK3D_CycleTexture(DK3D_CommandBuffer *cb, DK3D_Texture *t)
{
    if (t->swapchain || t->last_use == 0) {
        return;
    }
    DK3D_Renderer *r = cb->renderer;
    SDL_LockMutex(r->lock);
    DK3D_PollFences(r);
    Uint64 oldest_busy = UINT64_MAX; // (as DK3D_CollectGarbage)
    for (Uint32 c = 0; c < r->command_buffer_count; c += 1) {
        const DK3D_CommandBuffer *o = r->command_buffers[c];
        if ((o->in_flight || !o->available) && o->serial != 0 && o->serial < oldest_busy) {
            oldest_busy = o->serial;
        }
    }
    if (t->last_use < oldest_busy) { // nothing that has not completed uses it
        SDL_UnlockMutex(r->lock);
        return;
    }
    const struct DK3D_Backing old = { t->memory, t->descriptor, t->last_use };
    struct DK3D_Backing next;
    Uint32 i = 0;
    while (i < t->spare_count && t->spares[i].last_use >= oldest_busy) {
        i += 1;
    }
    if (i < t->spare_count) {
        next = t->spares[i];
        t->spares[i] = old;
    } else {
        SDL_zero(next);
        next.descriptor = UINT32_MAX;
        bool ok = DK3D_PoolAlloc(r->device, &r->image_pool, (Uint32)dkImageLayoutGetSize(&t->layout),
                                 SDL_max(dkImageLayoutGetAlignment(&t->layout), 256u), &next.memory);
        if (ok && t->descriptor != UINT32_MAX) {
            next.descriptor = DK3D_TakeSlot(&r->images, DK3D_MAX_IMAGE_DESCRIPTORS);
            if (next.descriptor == UINT32_MAX) {
                DK3D_PoolFree(&r->image_pool, &next.memory);
                ok = false;
            }
        }
        if (!ok) { // (keeps its storage: the old behaviour)
            SDL_UnlockMutex(r->lock);
            SDL_LogWarn(SDL_LOG_CATEGORY_GPU, "deko3d: no memory or descriptor to cycle a texture");
            return;
        }
        DK3D_RESERVE(t->spares, t->spare_count, t->spare_capacity, 2);
        t->spares[t->spare_count++] = old;
    }
    t->memory = next.memory;
    t->descriptor = next.descriptor;
    t->last_use = 0;
    SDL_UnlockMutex(r->lock);
    dkImageInitialize(&t->image, &t->layout, t->memory.block->block, t->memory.offset);
    if (t->descriptor != UINT32_MAX) {
        DK3D_WriteImageDescriptor(r, t);
        dkCmdBufBarrier(cb->cmdbuf, DkBarrier_None, DkInvalidateFlags_Descriptors);
    }
}

static SDL_GPUBuffer *DK3D_CreateBuffer(SDL_GPURenderer *driverData, SDL_GPUBufferUsageFlags usageFlags, Uint32 size, const char *debugName)
{
    DK3D_Renderer *r = (DK3D_Renderer *)driverData;
    (void)usageFlags;
    (void)debugName;
    DK3D_Buffer *b = (DK3D_Buffer *)SDL_calloc(1, sizeof(DK3D_Buffer));
    b->size = size;
    SDL_LockMutex(r->lock);
    bool ok = DK3D_PoolAlloc(r->device, &r->buffer_pool, size, 256, &b->memory);
    SDL_UnlockMutex(r->lock);
    if (!ok) {
        SDL_free(b);
        return NULL;
    }
    return (SDL_GPUBuffer *)b;
}

static bool DK3D_TransferNewInstance(DK3D_Renderer *r, DK3D_TransferBuffer *t)
{
    DK3D_TransferInstance inst;
    SDL_zero(inst);
    DK3D_Pool *pool = t->usage == SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD ? &r->download_pool : &r->upload_pool;
    if (!DK3D_PoolAlloc(r->device, pool, t->size, 256, &inst.memory)) {
        return false;
    }
    t->instances = (DK3D_TransferInstance *)SDL_realloc(t->instances, (t->instance_count + 1) * sizeof(DK3D_TransferInstance));
    t->instances[t->instance_count] = inst;
    t->current = t->instance_count;
    t->instance_count += 1;
    return true;
}

static SDL_GPUTransferBuffer *DK3D_CreateTransferBuffer(SDL_GPURenderer *driverData, SDL_GPUTransferBufferUsage usage, Uint32 size, const char *debugName)
{
    DK3D_Renderer *r = (DK3D_Renderer *)driverData;
    (void)debugName;
    DK3D_TransferBuffer *t = (DK3D_TransferBuffer *)SDL_calloc(1, sizeof(DK3D_TransferBuffer));
    t->usage = usage;
    t->size = size;
    SDL_LockMutex(r->lock);
    bool ok = DK3D_TransferNewInstance(r, t);
    SDL_UnlockMutex(r->lock);
    if (!ok) {
        SDL_free(t);
        return NULL;
    }
    return (SDL_GPUTransferBuffer *)t;
}

// Names and debug labels and groups: nothing to do.
static void DK3D_SetBufferName(SDL_GPURenderer *driverData, SDL_GPUBuffer *buffer, const char *text) { (void)driverData; (void)buffer; (void)text; }
static void DK3D_SetTextureName(SDL_GPURenderer *driverData, SDL_GPUTexture *texture, const char *text) { (void)driverData; (void)texture; (void)text; }
static void DK3D_InsertDebugLabel(SDL_GPUCommandBuffer *commandBuffer, const char *text) { (void)commandBuffer; (void)text; }
// DK3D_STATS only: a group is a timed span (GPU timestamps) until the next group starts, it is popped, or its render
// pass ends. Without DK3D_STATS (cb->stamps NULL) both do nothing.
static void DK3D_SpanOpen(struct DK3D_CommandBuffer *cb, Uint8 kind, const char *name);
static void DK3D_SpanClose(struct DK3D_CommandBuffer *cb);
static void DK3D_PushDebugGroup(SDL_GPUCommandBuffer *commandBuffer, const char *name)
{
    DK3D_SpanOpen((struct DK3D_CommandBuffer *)commandBuffer, DK3D_SPAN_GROUP, name);
}
static void DK3D_PopDebugGroup(SDL_GPUCommandBuffer *commandBuffer)
{
    DK3D_SpanClose((struct DK3D_CommandBuffer *)commandBuffer);
}

static void DK3D_DestroyNow(DK3D_Renderer *r, int kind, void *object)
{
    switch (kind) {
    case DK3D_DEFER_TEXTURE: {
        DK3D_Texture *t = (DK3D_Texture *)object;
        DK3D_PoolFree(&r->image_pool, &t->memory);
        if (t->descriptor != UINT32_MAX) {
            DK3D_GiveSlot(&r->images, t->descriptor);
        }
        for (Uint32 i = 0; i < t->spare_count; i += 1) {
            DK3D_PoolFree(&r->image_pool, &t->spares[i].memory);
            if (t->spares[i].descriptor != UINT32_MAX) {
                DK3D_GiveSlot(&r->images, t->spares[i].descriptor);
            }
        }
        SDL_free(t->spares);
        SDL_free(t);
        break;
    }
    case DK3D_DEFER_SAMPLER: {
        DK3D_Sampler *s = (DK3D_Sampler *)object;
        DK3D_GiveSlot(&r->samplers, s->descriptor);
        SDL_free(s);
        break;
    }
    case DK3D_DEFER_BUFFER: {
        DK3D_Buffer *b = (DK3D_Buffer *)object;
        DK3D_PoolFree(&r->buffer_pool, &b->memory);
        SDL_free(b);
        break;
    }
    case DK3D_DEFER_TRANSFER: {
        DK3D_TransferBuffer *t = (DK3D_TransferBuffer *)object;
        DK3D_Pool *pool = t->usage == SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD ? &r->download_pool : &r->upload_pool;
        for (Uint32 i = 0; i < t->instance_count; i += 1) {
            DK3D_PoolFree(pool, &t->instances[i].memory);
        }
        SDL_free(t->instances);
        SDL_free(t);
        break;
    }
    case DK3D_DEFER_SHADER: {
        DK3D_Shader *s = (DK3D_Shader *)object;
        DK3D_PoolFree(&r->code_pool, &s->code);
        SDL_free(s->control);
        SDL_free(s);
        break;
    }
    case DK3D_DEFER_PIPELINE: {
        DK3D_GraphicsPipeline *p = (DK3D_GraphicsPipeline *)object;
        DK3D_ShaderRelease(r, p->vertex);
        DK3D_ShaderRelease(r, p->fragment);
        SDL_free(p);
        break;
    }
    default:
        break;
    }
}

static void DK3D_DeferLocked(SDL_GPURenderer *driverData, int kind, void *object)
{
    DK3D_Renderer *r = (DK3D_Renderer *)driverData;
    SDL_LockMutex(r->lock);
    DK3D_Defer(r, kind, object);
    SDL_UnlockMutex(r->lock);
}

static void DK3D_ReleaseTexture(SDL_GPURenderer *driverData, SDL_GPUTexture *texture)
{
    DK3D_Renderer *r = (DK3D_Renderer *)driverData;
    if (texture == (SDL_GPUTexture *)r->backbuffer) {
        r->backbuffer = NULL;
        r->bb_stale = false;
    }
    if (!((DK3D_Texture *)texture)->swapchain) {
        DK3D_DeferLocked(driverData, DK3D_DEFER_TEXTURE, texture);
    }
}

static void DK3D_ReleaseSampler(SDL_GPURenderer *driverData, SDL_GPUSampler *sampler) { DK3D_DeferLocked(driverData, DK3D_DEFER_SAMPLER, sampler); }
static void DK3D_ReleaseBuffer(SDL_GPURenderer *driverData, SDL_GPUBuffer *buffer) { DK3D_DeferLocked(driverData, DK3D_DEFER_BUFFER, buffer); }
static void DK3D_ReleaseTransferBuffer(SDL_GPURenderer *driverData, SDL_GPUTransferBuffer *transferBuffer) { DK3D_DeferLocked(driverData, DK3D_DEFER_TRANSFER, transferBuffer); }
static void DK3D_ReleaseGraphicsPipeline(SDL_GPURenderer *driverData, SDL_GPUGraphicsPipeline *graphicsPipeline) { DK3D_DeferLocked(driverData, DK3D_DEFER_PIPELINE, graphicsPipeline); }
static void DK3D_ReleaseComputePipeline(SDL_GPURenderer *driverData, SDL_GPUComputePipeline *computePipeline) { (void)driverData; (void)computePipeline; }

static void DK3D_ReleaseShader(SDL_GPURenderer *driverData, SDL_GPUShader *shader)
{
    DK3D_Renderer *r = (DK3D_Renderer *)driverData;
    SDL_LockMutex(r->lock);
    DK3D_ShaderRelease(r, (DK3D_Shader *)shader); // (deferred once no pipeline uses it either)
    SDL_UnlockMutex(r->lock);
}

// --- Command buffers: memory -----------------------------------------------------------------------------

static void DK3D_AddCommandMemory(void *userData, DkCmdBuf cmdbuf, size_t minReqSize)
{
    DK3D_CommandBuffer *cb = (DK3D_CommandBuffer *)userData;
    DK3D_Renderer *r = cb->renderer;
    // A chunk this command buffer already owns and the recording has not reached yet (a recycled command buffer
    // records into its earlier frames' memory again: dkCmdBufClear does not rewind, so asking the pool every time
    // grew a command buffer by a chunk a frame, 1800 chunks in a five-minute race, with new GPU memory blocks).
    if (cb->chunk_next < cb->chunk_count && cb->chunks[cb->chunk_next].size >= minReqSize) {
        const DK3D_Allocation *own = &cb->chunks[cb->chunk_next++];
        dkCmdBufAddMemory(cmdbuf, own->block->block, own->offset, own->size);
        return;
    }
    Uint32 size = DK3D_AlignUp((Uint32)SDL_max(minReqSize, (size_t)DK3D_CMD_CHUNK_SIZE), DK_MEMBLOCK_ALIGNMENT);
    DK3D_Allocation a;
    SDL_LockMutex(r->lock);
    bool ok = DK3D_PoolAlloc(r->device, &r->upload_pool, size, DK_CMDMEM_ALIGNMENT, &a);
    SDL_UnlockMutex(r->lock);
    if (!ok) {
        SDL_LogError(SDL_LOG_CATEGORY_GPU, "deko3d: out of command memory");
        return;
    }
    DK3D_RESERVE(cb->chunks, cb->chunk_count, cb->chunk_capacity, 4);
    cb->chunks[cb->chunk_count++] = a;
    // (in recording order: the new chunk takes the place of the first unused one, which goes to the end)
    const DK3D_Allocation unused = cb->chunks[cb->chunk_next];
    cb->chunks[cb->chunk_next] = a;
    cb->chunks[cb->chunk_count - 1] = unused;
    cb->chunk_next += 1;
    dkCmdBufAddMemory(cmdbuf, a.block->block, a.offset, a.size);
}

// Transient memory for the command buffer's uniforms: returns a CPU pointer, *gpu its GPU address.
static Uint8 *DK3D_Transient(DK3D_CommandBuffer *cb, Uint32 size, DkGpuAddr *gpu)
{
    DK3D_Renderer *r = cb->renderer;
    size = DK3D_AlignUp(size, DK_UNIFORM_BUF_ALIGNMENT);
    if (cb->transient_count == 0 || cb->transient_used + size > cb->transient[cb->transient_count - 1].size) {
        DK3D_Allocation a;
        SDL_LockMutex(r->lock);
        bool ok = DK3D_PoolAlloc(r->device, &r->upload_pool, SDL_max(size, DK3D_TRANSIENT_CHUNK_SIZE), DK_UNIFORM_BUF_ALIGNMENT, &a);
        SDL_UnlockMutex(r->lock);
        if (!ok) {
            return NULL;
        }
        DK3D_RESERVE(cb->transient, cb->transient_count, cb->transient_capacity, 4);
        cb->transient[cb->transient_count++] = a;
        cb->transient_used = 0;
    }
    DK3D_Allocation *a = &cb->transient[cb->transient_count - 1];
    Uint8 *cpu = DK3D_CpuAddr(a) + cb->transient_used;
    *gpu = DK3D_GpuAddr(a) + cb->transient_used;
    cb->transient_used += size;
    return cpu;
}

// DK3D_STATS: starts a timed span (a timestamp now; another at DK3D_SpanClose). An open span is closed first (groups
// do not nest). A span that finds no room for its two timestamps is counted as dropped, never half recorded.
static void DK3D_SpanOpen(DK3D_CommandBuffer *cb, Uint8 kind, const char *name)
{
    if (!cb->stamps) {
        return;
    }
    if (cb->ev_open) {
        DK3D_SpanClose(cb);
    }
    DK3D_Renderer *r = cb->renderer;
    if (!cb->ev_stamps) {
        if (!cb->ev_info) {
            cb->ev_info = (DK3D_StatSpan *)SDL_malloc(DK3D_STAT_SPANS * sizeof(DK3D_StatSpan));
        }
        if (cb->ev_info) {
            cb->ev_stamps = DK3D_Transient(cb, DK3D_STAT_SPANS * 32, &cb->ev_gpu);
        }
        if (!cb->ev_stamps) {
            r->span_dropped += 1;
            return;
        }
        SDL_memset(cb->ev_stamps, 0, DK3D_STAT_SPANS * 32);
        cb->ev_spans = 0;
    }
    if (cb->ev_spans >= DK3D_STAT_SPANS) {
        r->span_dropped += 1;
        return;
    }
    DK3D_StatSpan *s = &cb->ev_info[cb->ev_spans];
    SDL_zerop(s);
    s->kind = kind;
    if (name) {
        SDL_strlcpy(s->name, name, sizeof(s->name));
    }
    if (kind == DK3D_SPAN_GROUP && cb->pass_open) {
        s->w = cb->pass_info[cb->pass_count].w, s->h = cb->pass_info[cb->pass_count].h;
        s->samples = cb->pass_info[cb->pass_count].samples;
    }
    s->draws = cb->pass_draws, s->ops = cb->ev_ops; // (the values at the start; the difference is kept at the end)
    dkCmdBufReportCounter(cb->cmdbuf, DkCounter_Timestamp, cb->ev_gpu + cb->ev_spans * 32);
    cb->ev_spans += 1;
    cb->ev_open = true;
}

static void DK3D_SpanClose(DK3D_CommandBuffer *cb)
{
    if (!cb->ev_open) {
        return;
    }
    DK3D_StatSpan *s = &cb->ev_info[cb->ev_spans - 1];
    dkCmdBufReportCounter(cb->cmdbuf, DkCounter_Timestamp, cb->ev_gpu + (cb->ev_spans - 1) * 32 + 16);
    s->draws = cb->pass_draws - s->draws, s->ops = cb->ev_ops - s->ops;
    cb->ev_open = false;
}

// The time the application waited inside the driver for the GPU (microseconds, since the last
// SDL_DK3D_TakeGpuWaitNs): what an application's dynamic resolution needs to see the GPU falling behind, as the
// waits happen here (a submission past DK3D_MAX_IN_FLIGHT, a fence) and not in presenting.
static SDL_AtomicInt dk3d_gpu_wait_us;

Uint64 SDL_DK3D_TakeGpuWaitNs(void);
Uint64 SDL_DK3D_TakeGpuWaitNs(void)
{
    return (Uint64)(Uint32)SDL_SetAtomicInt(&dk3d_gpu_wait_us, 0) * 1000u;
}

// Waits for a fence; false when the GPU faulted (the queue in its error state: the fence would never signal, and a
// wait without end froze the program). In steps of 100 ms, looking at the queue between them.
static bool DK3D_WaitFence(DK3D_Renderer *r, DkFence *fence)
{
    for (;;) {
        if (dkFenceWait(fence, 100 * 1000 * 1000) == DkResult_Success) {
            return true;
        }
        if (dkQueueIsInErrorState(r->queue)) {
            SDL_LogError(SDL_LOG_CATEGORY_GPU, "deko3d: the queue is in an error state (a GPU fault): not waiting for its work");
            return false;
        }
    }
}

static void DK3D_NoteWait(DK3D_Renderer *r, Uint64 start_ns)
{
    const Uint64 d = SDL_GetTicksNS() - start_ns;
    SDL_AddAtomicInt(&dk3d_gpu_wait_us, (int)SDL_min(d / 1000u, (Uint64)SDL_MAX_SINT32 / 4));
    if (!r->stats) {
        return;
    }
    r->stats_wait_ns += d;
    r->stats_waits += 1;
    r->stats_wait_max_ns = SDL_max(r->stats_wait_max_ns, d);
}

static void DK3D_RecycleCommandBuffer(DK3D_Renderer *r, DK3D_CommandBuffer *cb)
{
    // dkCmdBufClear drops the recorded commands but keeps writing where the last recording stopped: the command
    // chunks stay with the command buffer until it is destroyed (freeing them here let uniforms overwrite the
    // next frame's commands: a GPU hang on hardware). Recycled only once its fence signalled, so the GPU is done
    // with all of them: the recording starts again at the start of the first, and DK3D_AddCommandMemory hands out
    // the others in turn before it asks the pool.
    dkCmdBufClear(cb->cmdbuf);
    cb->chunk_next = 0;
    if (cb->chunk_count > 0) {
        dkCmdBufAddMemory(cb->cmdbuf, cb->chunks[0].block->block, cb->chunks[0].offset, cb->chunks[0].size);
        cb->chunk_next = 1;
    }
    if (cb->stamps) { // finished (recycled only when its fence signalled): its GPU time
        Uint64 t0, t1;
        SDL_memcpy(&t0, cb->stamps + 8, 8);
        SDL_memcpy(&t1, cb->stamps + 24, 8);
        if (t0 && t1 > t0) {
            const Uint64 d = dkTimestampToNs(t1) - dkTimestampToNs(t0);
            r->stats_gpu_ns += d;
            r->stats_cb_max_ns = SDL_max(r->stats_cb_max_ns, d);
        }
        cb->stamps = NULL;
    }
    if (cb->pass_stamps) {
        for (Uint32 i = 0; i < cb->pass_count; i += 1) {
            Uint64 t0, t1, tm;
            SDL_memcpy(&t0, cb->pass_stamps + i * 48 + 8, 8);
            SDL_memcpy(&t1, cb->pass_stamps + i * 48 + 24, 8);
            SDL_memcpy(&tm, cb->pass_stamps + i * 48 + 40, 8);
            const Uint32 o = cb->pass_info[i].ord;
            if (t0 && t1 > t0 && o < DK3D_STAT_PASSES) {
                r->pass_ns[o] += dkTimestampToNs(t1) - dkTimestampToNs(t0);
                r->pass_n[o] += 1;
                r->pass_w[o] = cb->pass_info[i].w, r->pass_h[o] = cb->pass_info[i].h, r->pass_s[o] = cb->pass_info[i].samples;
                r->pass_draws[o] += cb->pass_info[i].draws;
                if (tm && tm > t0 && tm < t1) {
                    r->pass_res_ns[o] += dkTimestampToNs(t1) - dkTimestampToNs(tm);
                }
            }
        }
        cb->pass_stamps = NULL;
        cb->pass_count = 0;
    }
    if (cb->ev_stamps) {
        for (Uint32 i = 0; i < cb->ev_spans; i += 1) {
            Uint64 t0, t1;
            SDL_memcpy(&t0, cb->ev_stamps + i * 32 + 8, 8);
            SDL_memcpy(&t1, cb->ev_stamps + i * 32 + 24, 8);
            const DK3D_StatSpan *s = &cb->ev_info[i];
            if (!t0 || t1 <= t0) {
                continue; // (never closed, or not run)
            }
            const Uint64 d = dkTimestampToNs(t1) - dkTimestampToNs(t0);
            if (s->kind == DK3D_SPAN_COPY) {
                r->copy_ns += d, r->copy_n += 1, r->copy_ops += s->ops;
            } else if (s->kind == DK3D_SPAN_BLIT) {
                r->blit_ns += d, r->blit_n += 1;
            } else {
                Uint32 g = 0;
                while (g < r->group_count && !(r->groups[g].w == s->w && r->groups[g].h == s->h && r->groups[g].samples == s->samples &&
                                              SDL_strcmp(r->groups[g].name, s->name) == 0)) {
                    g += 1;
                }
                if (g == r->group_count) {
                    if (r->group_count < DK3D_STAT_GROUPS) {
                        r->group_count += 1;
                        SDL_strlcpy(r->groups[g].name, s->name, sizeof(r->groups[g].name));
                        r->groups[g].w = s->w, r->groups[g].h = s->h, r->groups[g].samples = s->samples;
                    } else {
                        g = DK3D_STAT_GROUPS; // "other"
                        SDL_strlcpy(r->groups[g].name, "other", sizeof(r->groups[g].name));
                        if (!r->group_overflow_logged) {
                            r->group_overflow_logged = true;
                            SDL_Log("dk3d group: more than %d kinds in a window: the rest is summed as other", DK3D_STAT_GROUPS);
                        }
                    }
                }
                r->groups[g].ns += d, r->groups[g].draws += s->draws, r->groups[g].spans += 1;
            }
        }
        cb->ev_stamps = NULL;
        cb->ev_spans = 0;
        cb->ev_open = false;
    }
    for (Uint32 i = 0; i < cb->transient_count; i += 1) {
        DK3D_PoolFree(&r->upload_pool, &cb->transient[i]);
    }
    cb->transient_count = 0;
    cb->transient_used = 0;
}

// --- Command buffers: recording --------------------------------------------------------------------------

static SDL_GPUCommandBuffer *DK3D_AcquireCommandBuffer(SDL_GPURenderer *driverData)
{
    DK3D_Renderer *r = (DK3D_Renderer *)driverData;
    SDL_LockMutex(r->lock);
    DK3D_CollectGarbage(r);
    DK3D_CommandBuffer *cb = NULL;
    for (Uint32 i = 0; i < r->command_buffer_count; i += 1) {
        DK3D_CommandBuffer *c = r->command_buffers[i];
        if (c->available && !c->in_flight) {
            cb = c;
            break;
        }
    }
    if (!cb) {
        cb = (DK3D_CommandBuffer *)SDL_calloc(1, sizeof(DK3D_CommandBuffer));
        cb->renderer = r;
        DkCmdBufMaker maker;
        dkCmdBufMakerDefaults(&maker, r->device);
        maker.userData = cb;
        maker.cbAddMem = DK3D_AddCommandMemory;
        cb->cmdbuf = dkCmdBufCreate(&maker);
        r->command_buffers = (DK3D_CommandBuffer **)SDL_realloc(r->command_buffers, (r->command_buffer_count + 1) * sizeof(DK3D_CommandBuffer *));
        r->command_buffers[r->command_buffer_count++] = cb;
    } else {
        DK3D_RecycleCommandBuffer(r, cb);
    }
    cb->serial = ++r->next_serial;
    cb->available = false;
    // (Under the lock: other threads read the command buffers' fences and states in DK3D_CollectGarbage.)
    SDL_zero(cb->common.render_pass);
    SDL_zero(cb->common.compute_pass);
    SDL_zero(cb->common.copy_pass);
    cb->common.device = r->sdl;
    cb->common.swapchain_texture_acquired = false;
    cb->common.submitted = false;
    cb->present_window = NULL;
    cb->present_slot = -1;
    cb->pipeline = NULL;
    SDL_zeroa(cb->bound_uniform);
    cb->copies = 0;
    if (cb->fence && SDL_AtomicDecRef(&cb->fence->refcount)) {
        SDL_free(cb->fence);
    }
    cb->fence = (DK3D_Fence *)SDL_calloc(1, sizeof(DK3D_Fence));
    SDL_SetAtomicInt(&cb->fence->refcount, 1);
    SDL_UnlockMutex(r->lock);

    // The device-wide descriptor sets; descriptors may have been written since the last command buffer.
    dkCmdBufBindImageDescriptorSet(cb->cmdbuf, r->descriptors->gpu, DK3D_MAX_IMAGE_DESCRIPTORS);
    dkCmdBufBindSamplerDescriptorSet(cb->cmdbuf, r->descriptors->gpu + DK3D_SamplerDescriptorOffset(0), DK3D_MAX_SAMPLER_DESCRIPTORS);
    dkCmdBufBarrier(cb->cmdbuf, DkBarrier_None, DkInvalidateFlags_Descriptors);
    cb->stamps = NULL;
    cb->ev_stamps = NULL, cb->ev_spans = 0, cb->ev_ops = 0, cb->ev_open = false;
    if (r->stats) {
        DkGpuAddr gpu;
        cb->stamps = DK3D_Transient(cb, 32, &gpu);
        if (cb->stamps) {
            SDL_memset(cb->stamps, 0, 32);
            dkCmdBufReportCounter(cb->cmdbuf, DkCounter_Timestamp, gpu);
            cb->stamps_gpu = gpu;
        }
        cb->pass_stamps = DK3D_Transient(cb, DK3D_STAT_PASSES * 48, &cb->pass_stamps_gpu);
        if (cb->pass_stamps) {
            SDL_memset(cb->pass_stamps, 0, DK3D_STAT_PASSES * 48);
        }
        cb->pass_count = 0;
        cb->pass_open = false;
    }
    return (SDL_GPUCommandBuffer *)cb;
}

static void DK3D_ImageViewFor(DK3D_Texture *t, Uint32 level, Uint32 layer, DkImageView *view)
{
    dkImageViewDefaults(view, &t->image);
    view->mipLevelOffset = (uint8_t)level;
    view->mipLevelCount = 1;
    const SDL_GPUTextureType type = t->common.info.type; // (multisampled and swapchain textures: 2D)
    if (type == SDL_GPU_TEXTURETYPE_2D_ARRAY || type == SDL_GPU_TEXTURETYPE_CUBE || type == SDL_GPU_TEXTURETYPE_CUBE_ARRAY) {
        view->type = DkImageType_2D;
        view->layerOffset = (uint16_t)layer;
        view->layerCount = 1;
    }
}

// --- Direct rendering (see DK3D_Renderer::backbuffer) ----------------------------------------------------

// dkQueueAcquireImage: the queue waits for the image before anything submitted after this.
static bool DK3D_AcquireSlot(DK3D_Renderer *r, DK3D_Window *w, int *slot)
{
    SDL_LockMutex(r->lock); // the queue is shared with other threads' submissions
    const Uint64 a0 = SDL_GetTicksNS();
    *slot = dkQueueAcquireImage(r->queue, w->swapchain);
    const Uint64 acquired = SDL_GetTicksNS() - a0;
    r->stats_acquire_ns += acquired;
    r->stats_acquire_max_ns = SDL_max(r->stats_acquire_max_ns, acquired);
    SDL_UnlockMutex(r->lock);
    return *slot >= 0 && *slot < DK3D_SWAPCHAIN_IMAGES;
}

// The picture shown last (the swapchain image it went to) into the real backbuffer.
static void DK3D_RefillBackbuffer(DK3D_CommandBuffer *cb)
{
    DK3D_Renderer *r = cb->renderer;
    DK3D_Texture *src = &r->window->textures[r->bb_last_slot];
    DK3D_Texture *dst = r->backbuffer;
    src->last_use = dst->last_use = cb->serial;
    DK3D_SpanOpen(cb, DK3D_SPAN_BLIT, "blit");
    dkCmdBufBarrier(cb->cmdbuf, DkBarrier_Full, DkInvalidateFlags_Image);
    DkImageView sv, dv;
    DK3D_ImageViewFor(src, 0, 0, &sv);
    DK3D_ImageViewFor(dst, 0, 0, &dv);
    DkImageRect rect = { 0, 0, 0, DK3D_SCREEN_WIDTH, DK3D_SCREEN_HEIGHT, 1 };
    dkCmdBufBlitImage(cb->cmdbuf, &sv, &rect, &dv, &rect, DkBlitFlag_FilterNearest, 0);
    dkCmdBufBarrier(cb->cmdbuf, DkBarrier_Full, DkInvalidateFlags_Image);
    DK3D_SpanClose(cb);
    r->bb_stale = false;
    r->refills += 1;
}

// Every reference to a texture that may be the backbuffer goes through here and gets the texture to use. `fresh`: a
// render pass target that is cleared or discarded (all of it is overwritten). The frame's first use decides: fresh
// -> direct (this frame's swapchain image stands in for the backbuffer until the present); else the real backbuffer,
// refilled first when the last frame was direct.
static DK3D_Texture *DK3D_UseBackbuffer(DK3D_CommandBuffer *cb, DK3D_Texture *t, bool fresh)
{
    DK3D_Renderer *r = cb->renderer;
    if (!t || t != r->backbuffer || !r->window) {
        return t;
    }
    if (r->bb_direct) {
        return &r->window->textures[r->bb_slot];
    }
    if (!r->bb_decided) {
        r->bb_decided = true;
        int slot;
        if (fresh && r->direct_enabled && DK3D_AcquireSlot(r, r->window, &slot)) {
            r->bb_direct = true;
            r->bb_slot = slot;
            r->direct_frames += 1;
            return &r->window->textures[slot];
        }
        r->classic_frames += 1;
        if (fresh) {
            r->bb_stale = false; // (all of it is overwritten)
        } else if (r->bb_stale) {
            DK3D_RefillBackbuffer(cb);
        }
    }
    return t;
}

static void DK3D_SetViewportInternal(DK3D_CommandBuffer *cb, float x, float y, float w, float h, float mn, float mx)
{
    // SDL_GPU: +Y up in clip space, the origin top-left. deko3d with DkDeviceFlags_OriginUpperLeft already maps
    // clip +Y to the top row (measured on hardware): no flip. (A negative height would also empty deko3d's
    // viewport clip rectangle: nothing drawn.)
    DkViewport vp = { x, y, w, h, mn, mx };
    dkCmdBufSetViewports(cb->cmdbuf, 0, &vp, 1);
}

static void DK3D_BeginRenderPass(SDL_GPUCommandBuffer *commandBuffer, const SDL_GPUColorTargetInfo *colorTargetInfos,
                                 Uint32 numColorTargets, const SDL_GPUDepthStencilTargetInfo *depthStencilTargetInfo)
{
    DK3D_CommandBuffer *cb = (DK3D_CommandBuffer *)commandBuffer;
    DkImageView color_views[MAX_COLOR_TARGET_BINDINGS];
    const DkImageView *color_ptrs[MAX_COLOR_TARGET_BINDINGS];
    DkImageView depth_view;
    Uint32 w = 0, h = 0;

    // The backbuffer of SDL's 2D renderer may be this frame's swapchain image (DK3D_UseBackbuffer): the targets go
    // through a copy with it in its place. A target that starts with LOAD needs the content (a refill first).
    SDL_GPUColorTargetInfo targets[MAX_COLOR_TARGET_BINDINGS];
    if (numColorTargets > MAX_COLOR_TARGET_BINDINGS) {
        numColorTargets = MAX_COLOR_TARGET_BINDINGS;
    }
    SDL_memcpy(targets, colorTargetInfos, numColorTargets * sizeof(targets[0]));
    for (Uint32 i = 0; i < numColorTargets; i += 1) {
        targets[i].texture = (SDL_GPUTexture *)DK3D_UseBackbuffer(cb, (DK3D_Texture *)targets[i].texture, targets[i].load_op != SDL_GPU_LOADOP_LOAD);
        targets[i].resolve_texture = (SDL_GPUTexture *)DK3D_UseBackbuffer(cb, (DK3D_Texture *)targets[i].resolve_texture, false);
    }
    colorTargetInfos = targets;

    // Earlier passes and copies may have written what this pass samples.
    dkCmdBufBarrier(cb->cmdbuf, DkBarrier_Fragments, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    cb->pipeline = NULL;
    cb->stencil_ref = 0;

    // SDL's cycle flags (DK3D_CycleTexture; a loaded target keeps its storage, as in SDL's other drivers), then what
    // this command buffer uses.
    for (Uint32 i = 0; i < numColorTargets; i += 1) {
        const SDL_GPUColorTargetInfo *ct = &colorTargetInfos[i];
        DK3D_Texture *t = (DK3D_Texture *)ct->texture;
        if (ct->cycle && ct->load_op != SDL_GPU_LOADOP_LOAD) {
            DK3D_CycleTexture(cb, t);
        }
        t->last_use = cb->serial;
        if ((ct->store_op == SDL_GPU_STOREOP_RESOLVE || ct->store_op == SDL_GPU_STOREOP_RESOLVE_AND_STORE) && ct->resolve_texture) {
            DK3D_Texture *rt = (DK3D_Texture *)ct->resolve_texture;
            if (ct->cycle_resolve_texture) {
                DK3D_CycleTexture(cb, rt);
            }
            rt->last_use = cb->serial;
        }
    }
    if (depthStencilTargetInfo) {
        DK3D_Texture *t = (DK3D_Texture *)depthStencilTargetInfo->texture;
        if (depthStencilTargetInfo->cycle && depthStencilTargetInfo->load_op != SDL_GPU_LOADOP_LOAD &&
            depthStencilTargetInfo->stencil_load_op != SDL_GPU_LOADOP_LOAD) {
            DK3D_CycleTexture(cb, t);
        }
        t->last_use = cb->serial;
    }

    for (Uint32 i = 0; i < numColorTargets; i += 1) {
        DK3D_Texture *t = (DK3D_Texture *)colorTargetInfos[i].texture;
        DK3D_ImageViewFor(t, colorTargetInfos[i].mip_level, colorTargetInfos[i].layer_or_depth_plane, &color_views[i]);
        color_ptrs[i] = &color_views[i];
        w = SDL_max(1u, t->common.info.width >> colorTargetInfos[i].mip_level);
        h = SDL_max(1u, t->common.info.height >> colorTargetInfos[i].mip_level);
    }
    const DkImageView *depth_ptr = NULL;
    if (depthStencilTargetInfo) {
        DK3D_Texture *t = (DK3D_Texture *)depthStencilTargetInfo->texture;
        const Uint32 level = depthStencilTargetInfo->mip_level; // (SDL 3.4: the level and layer drawn into)
        DK3D_ImageViewFor(t, level, depthStencilTargetInfo->layer, &depth_view);
        depth_ptr = &depth_view;
        if (!numColorTargets) {
            w = SDL_max(1u, t->common.info.width >> level);
            h = SDL_max(1u, t->common.info.height >> level);
        }
    }
    dkCmdBufBindRenderTargets(cb->cmdbuf, color_ptrs, numColorTargets, depth_ptr);
    if (cb->pass_stamps && cb->pass_count < DK3D_STAT_PASSES) {
        dkCmdBufReportCounter(cb->cmdbuf, DkCounter_Timestamp, cb->pass_stamps_gpu + cb->pass_count * 48);
        cb->pass_info[cb->pass_count].ord = cb->renderer->stats_pass_ord++;
        cb->pass_info[cb->pass_count].w = w, cb->pass_info[cb->pass_count].h = h;
        cb->pass_info[cb->pass_count].samples = numColorTargets ? 1u << (Uint32)((DK3D_Texture *)colorTargetInfos[0].texture)->common.info.sample_count : 1u;
        cb->pass_info[cb->pass_count].draws = 0;
        cb->pass_open = true;
    }
    DK3D_SetViewportInternal(cb, 0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f);
    DkScissor sc = { 0, 0, w, h };
    dkCmdBufSetScissors(cb->cmdbuf, 0, &sc, 1);

    cb->resolve_count = 0;
    for (Uint32 i = 0; i < numColorTargets; i += 1) {
        const SDL_GPUColorTargetInfo *ct = &colorTargetInfos[i];
        if ((ct->store_op == SDL_GPU_STOREOP_RESOLVE || ct->store_op == SDL_GPU_STOREOP_RESOLVE_AND_STORE) && ct->resolve_texture) {
            cb->resolves[cb->resolve_count].src = (DK3D_Texture *)ct->texture;
            cb->resolves[cb->resolve_count].src_layer = ct->layer_or_depth_plane;
            cb->resolves[cb->resolve_count].dst = (DK3D_Texture *)ct->resolve_texture;
            cb->resolves[cb->resolve_count].dst_level = ct->resolve_mip_level;
            cb->resolves[cb->resolve_count].dst_layer = ct->resolve_layer;
            cb->resolve_count += 1;
        }
    }
    for (Uint32 i = 0; i < numColorTargets; i += 1) {
        if (colorTargetInfos[i].load_op == SDL_GPU_LOADOP_CLEAR) {
            SDL_FColor c = colorTargetInfos[i].clear_color;
            dkCmdBufClearColorFloat(cb->cmdbuf, i, DkColorMask_RGBA, c.r, c.g, c.b, c.a);
        } else if (colorTargetInfos[i].load_op == SDL_GPU_LOADOP_DONT_CARE) {
            dkCmdBufDiscardColor(cb->cmdbuf, i);
        }
    }
    if (depthStencilTargetInfo) {
        const bool clear_depth = depthStencilTargetInfo->load_op == SDL_GPU_LOADOP_CLEAR;
        const bool clear_stencil = depthStencilTargetInfo->stencil_load_op == SDL_GPU_LOADOP_CLEAR &&
                                   IsStencilFormat(((DK3D_Texture *)depthStencilTargetInfo->texture)->common.info.format);
        if (clear_depth || clear_stencil) {
            dkCmdBufClearDepthStencil(cb->cmdbuf, clear_depth, depthStencilTargetInfo->clear_depth,
                                      clear_stencil ? 0xFF : 0, depthStencilTargetInfo->clear_stencil);
        } else if (depthStencilTargetInfo->load_op == SDL_GPU_LOADOP_DONT_CARE) {
            dkCmdBufDiscardDepthStencil(cb->cmdbuf);
        }
    }
}

static void DK3D_BindGraphicsPipeline(SDL_GPUCommandBuffer *commandBuffer, SDL_GPUGraphicsPipeline *graphicsPipeline)
{
    DK3D_CommandBuffer *cb = (DK3D_CommandBuffer *)commandBuffer;
    DK3D_GraphicsPipeline *p = (DK3D_GraphicsPipeline *)graphicsPipeline;
    if (p == cb->pipeline) { // (its state is still bound: nothing in between changes it)
        return;
    }
    cb->pipeline = p;
    const DkShader *shaders[2] = { &p->vertex->shader, &p->fragment->shader };
    dkCmdBufBindShaders(cb->cmdbuf, DkStageFlag_GraphicsMask, shaders, 2);
    dkCmdBufBindRasterizerState(cb->cmdbuf, &p->rasterizer);
    dkCmdBufBindMultisampleState(cb->cmdbuf, &p->multisample);
    dkCmdBufBindColorState(cb->cmdbuf, &p->color);
    dkCmdBufBindColorWriteState(cb->cmdbuf, &p->color_write);
    if (p->num_blend) {
        dkCmdBufBindBlendStates(cb->cmdbuf, 0, p->blend, p->num_blend);
    }
    dkCmdBufBindDepthStencilState(cb->cmdbuf, &p->depth_stencil);
    if (p->depth_stencil.stencilTestEnable) { // (the reference the pass set: SDL keeps it across pipelines)
        dkCmdBufSetStencil(cb->cmdbuf, DkFace_FrontAndBack, p->stencil_write_mask, cb->stencil_ref, p->stencil_compare_mask);
    }
    if (p->rasterizer.depthBiasEnableMask) {
        dkCmdBufSetDepthBias(cb->cmdbuf, p->depth_bias_constant, p->depth_bias_clamp, p->depth_bias_slope);
    }
    dkCmdBufBindVtxAttribState(cb->cmdbuf, p->attribs, p->num_attribs ? p->num_attribs : 1);
    if (p->num_buffers) {
        dkCmdBufBindVtxBufferState(cb->cmdbuf, p->buffers, p->num_buffers);
    }
}

static void DK3D_SetViewport(SDL_GPUCommandBuffer *commandBuffer, const SDL_GPUViewport *viewport)
{
    DK3D_SetViewportInternal((DK3D_CommandBuffer *)commandBuffer, viewport->x, viewport->y, viewport->w, viewport->h,
                             viewport->min_depth, viewport->max_depth);
}

static void DK3D_SetScissor(SDL_GPUCommandBuffer *commandBuffer, const SDL_Rect *scissor)
{
    DK3D_CommandBuffer *cb = (DK3D_CommandBuffer *)commandBuffer;
    Sint32 x = SDL_max(0, scissor->x), y = SDL_max(0, scissor->y);
    Sint32 w = SDL_max(0, scissor->x + scissor->w - x), h = SDL_max(0, scissor->y + scissor->h - y);
    DkScissor sc = { (uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h };
    dkCmdBufSetScissors(cb->cmdbuf, 0, &sc, 1);
}

static void DK3D_SetBlendConstants(SDL_GPUCommandBuffer *commandBuffer, SDL_FColor blendConstants)
{
    DK3D_CommandBuffer *cb = (DK3D_CommandBuffer *)commandBuffer;
    dkCmdBufSetBlendConst(cb->cmdbuf, blendConstants.r, blendConstants.g, blendConstants.b, blendConstants.a);
}

static void DK3D_SetStencilReference(SDL_GPUCommandBuffer *commandBuffer, Uint8 reference)
{
    DK3D_CommandBuffer *cb = (DK3D_CommandBuffer *)commandBuffer;
    cb->stencil_ref = reference; // (BindGraphicsPipeline sets the masks again with it)
    Uint8 write_mask = cb->pipeline ? cb->pipeline->stencil_write_mask : 0xFF;
    Uint8 compare_mask = cb->pipeline ? cb->pipeline->stencil_compare_mask : 0xFF;
    dkCmdBufSetStencil(cb->cmdbuf, DkFace_FrontAndBack, write_mask, reference, compare_mask);
}

static void DK3D_BindVertexBuffers(SDL_GPUCommandBuffer *commandBuffer, Uint32 firstSlot, const SDL_GPUBufferBinding *bindings, Uint32 numBindings)
{
    DK3D_CommandBuffer *cb = (DK3D_CommandBuffer *)commandBuffer;
    DkBufExtents ext[MAX_VERTEX_BUFFERS];
    for (Uint32 i = 0; i < numBindings && i < MAX_VERTEX_BUFFERS; i += 1) {
        DK3D_Buffer *b = (DK3D_Buffer *)bindings[i].buffer;
        ext[i].addr = DK3D_GpuAddr(&b->memory) + bindings[i].offset;
        ext[i].size = b->size - bindings[i].offset;
    }
    dkCmdBufBindVtxBuffers(cb->cmdbuf, firstSlot, ext, numBindings);
}

static void DK3D_BindIndexBuffer(SDL_GPUCommandBuffer *commandBuffer, const SDL_GPUBufferBinding *binding, SDL_GPUIndexElementSize indexElementSize)
{
    DK3D_CommandBuffer *cb = (DK3D_CommandBuffer *)commandBuffer;
    DK3D_Buffer *b = (DK3D_Buffer *)binding->buffer;
    const bool index_32 = indexElementSize == SDL_GPU_INDEXELEMENTSIZE_32BIT;
    dkCmdBufBindIdxBuffer(cb->cmdbuf, index_32 ? DkIdxFormat_Uint32 : DkIdxFormat_Uint16, DK3D_GpuAddr(&b->memory) + binding->offset);
}

static void DK3D_BindSamplers(DK3D_CommandBuffer *cb, DkStage stage, Uint32 firstSlot, const SDL_GPUTextureSamplerBinding *bindings, Uint32 numBindings)
{
    DkResHandle handles[MAX_TEXTURE_SAMPLERS_PER_STAGE];
    for (Uint32 i = 0; i < numBindings; i += 1) { // (SDL: first_slot + num_bindings <= MAX_TEXTURE_SAMPLERS_PER_STAGE)
        DK3D_Texture *t = (DK3D_Texture *)bindings[i].texture;
        DK3D_Sampler *s = (DK3D_Sampler *)bindings[i].sampler;
        t = DK3D_UseBackbuffer(cb, t, false);
        if (t->descriptor == UINT32_MAX && t->swapchain) { // (SDL's 2D renderer never samples its backbuffer)
            SDL_LogError(SDL_LOG_CATEGORY_GPU, "deko3d: the direct backbuffer was bound as a sampler (no descriptor)");
        }
        t->last_use = cb->serial;
        handles[i] = dkMakeTextureHandle(t->descriptor, s->descriptor);
    }
    dkCmdBufBindTextures(cb->cmdbuf, stage, firstSlot, handles, numBindings);
}

static void DK3D_BindVertexSamplers(SDL_GPUCommandBuffer *commandBuffer, Uint32 firstSlot, const SDL_GPUTextureSamplerBinding *textureSamplerBindings, Uint32 numBindings)
{
    DK3D_BindSamplers((DK3D_CommandBuffer *)commandBuffer, DkStage_Vertex, firstSlot, textureSamplerBindings, numBindings);
}

static void DK3D_BindFragmentSamplers(SDL_GPUCommandBuffer *commandBuffer, Uint32 firstSlot, const SDL_GPUTextureSamplerBinding *textureSamplerBindings, Uint32 numBindings)
{
    DK3D_BindSamplers((DK3D_CommandBuffer *)commandBuffer, DkStage_Fragment, firstSlot, textureSamplerBindings, numBindings);
}

// Storage textures and buffers: not supported.
static void DK3D_BindVertexStorageTextures(SDL_GPUCommandBuffer *commandBuffer, Uint32 firstSlot, SDL_GPUTexture *const *storageTextures, Uint32 numBindings) { (void)commandBuffer; (void)firstSlot; (void)storageTextures; (void)numBindings; }
static void DK3D_BindVertexStorageBuffers(SDL_GPUCommandBuffer *commandBuffer, Uint32 firstSlot, SDL_GPUBuffer *const *storageBuffers, Uint32 numBindings) { (void)commandBuffer; (void)firstSlot; (void)storageBuffers; (void)numBindings; }
static void DK3D_BindFragmentStorageTextures(SDL_GPUCommandBuffer *commandBuffer, Uint32 firstSlot, SDL_GPUTexture *const *storageTextures, Uint32 numBindings) { (void)commandBuffer; (void)firstSlot; (void)storageTextures; (void)numBindings; }
static void DK3D_BindFragmentStorageBuffers(SDL_GPUCommandBuffer *commandBuffer, Uint32 firstSlot, SDL_GPUBuffer *const *storageBuffers, Uint32 numBindings) { (void)commandBuffer; (void)firstSlot; (void)storageBuffers; (void)numBindings; }

static void DK3D_PushUniform(DK3D_CommandBuffer *cb, DkStage stage, Uint32 slot, const void *data, Uint32 length)
{
    const int st = stage == DkStage_Vertex ? 0 : 1; // (SDL: slot < MAX_UNIFORM_BUFFERS_PER_STAGE)
    if (cb->bound_uniform[st][slot].cpu && cb->bound_uniform[st][slot].length == length &&
        SDL_memcmp(cb->bound_uniform[st][slot].cpu, data, length) == 0) {
        return; // (the bound data is the same: keep it)
    }
    DkGpuAddr gpu;
    Uint8 *cpu = DK3D_Transient(cb, length, &gpu);
    if (!cpu) {
        return;
    }
    SDL_memcpy(cpu, data, length);
    cb->bound_uniform[st][slot].cpu = cpu, cb->bound_uniform[st][slot].length = length;
    dkCmdBufBindUniformBuffer(cb->cmdbuf, stage, slot, gpu, DK3D_AlignUp(length, DK_UNIFORM_BUF_ALIGNMENT));
}

static void DK3D_PushVertexUniformData(SDL_GPUCommandBuffer *commandBuffer, Uint32 slotIndex, const void *data, Uint32 length)
{
    DK3D_PushUniform((DK3D_CommandBuffer *)commandBuffer, DkStage_Vertex, slotIndex, data, length);
}

static void DK3D_PushFragmentUniformData(SDL_GPUCommandBuffer *commandBuffer, Uint32 slotIndex, const void *data, Uint32 length)
{
    DK3D_PushUniform((DK3D_CommandBuffer *)commandBuffer, DkStage_Fragment, slotIndex, data, length);
}

static void DK3D_DrawIndexedPrimitives(SDL_GPUCommandBuffer *commandBuffer, Uint32 numIndices, Uint32 numInstances, Uint32 firstIndex, Sint32 vertexOffset, Uint32 firstInstance)
{
    DK3D_CommandBuffer *cb = (DK3D_CommandBuffer *)commandBuffer;
    cb->pass_draws += 1;
    dkCmdBufDrawIndexed(cb->cmdbuf, cb->pipeline ? cb->pipeline->primitive : DkPrimitive_Triangles, numIndices, numInstances, firstIndex, vertexOffset, firstInstance);
}

static void DK3D_DrawPrimitives(SDL_GPUCommandBuffer *commandBuffer, Uint32 numVertices, Uint32 numInstances, Uint32 firstVertex, Uint32 firstInstance)
{
    DK3D_CommandBuffer *cb = (DK3D_CommandBuffer *)commandBuffer;
    cb->pass_draws += 1;
    dkCmdBufDraw(cb->cmdbuf, cb->pipeline ? cb->pipeline->primitive : DkPrimitive_Triangles, numVertices, numInstances, firstVertex, firstInstance);
}

// Indirect draws: not supported.
static void DK3D_DrawPrimitivesIndirect(SDL_GPUCommandBuffer *commandBuffer, SDL_GPUBuffer *buffer, Uint32 offset, Uint32 drawCount) { (void)commandBuffer; (void)buffer; (void)offset; (void)drawCount; SDL_SetError("deko3d: indirect draws are not supported"); }
static void DK3D_DrawIndexedPrimitivesIndirect(SDL_GPUCommandBuffer *commandBuffer, SDL_GPUBuffer *buffer, Uint32 offset, Uint32 drawCount) { (void)commandBuffer; (void)buffer; (void)offset; (void)drawCount; SDL_SetError("deko3d: indirect draws are not supported"); }

static void DK3D_EndRenderPass(SDL_GPUCommandBuffer *commandBuffer)
{
    DK3D_CommandBuffer *cb = (DK3D_CommandBuffer *)commandBuffer;
    cb->pipeline = NULL;
    DK3D_SpanClose(cb); // (an open debug group ends with its pass, before the resolve)
    if (cb->pass_open) {
        dkCmdBufReportCounter(cb->cmdbuf, DkCounter_Timestamp, cb->pass_stamps_gpu + cb->pass_count * 48 + 32);
    }
    if (cb->resolve_count) {
        // The multisampled pictures into their resolve textures (deko3d averages the samples with the 2D engine).
        dkCmdBufBarrier(cb->cmdbuf, DkBarrier_Fragments, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
        for (Uint32 i = 0; i < cb->resolve_count; i += 1) {
            DkImageView src, dst;
            DK3D_ImageViewFor(cb->resolves[i].src, 0, cb->resolves[i].src_layer, &src);
            DK3D_ImageViewFor(cb->resolves[i].dst, cb->resolves[i].dst_level, cb->resolves[i].dst_layer, &dst);
            dkCmdBufResolveImage(cb->cmdbuf, &src, &dst);
        }
        dkCmdBufBarrier(cb->cmdbuf, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
        cb->resolve_count = 0;
    }
    if (cb->pass_open) {
        dkCmdBufReportCounter(cb->cmdbuf, DkCounter_Timestamp, cb->pass_stamps_gpu + cb->pass_count * 48 + 16);
        cb->pass_info[cb->pass_count].draws = cb->pass_draws;
        cb->pass_draws = 0;
        cb->pass_count += 1;
        cb->pass_open = false;
    }
}

// Compute: not supported (SDL validates the pipeline before any of these are reached).
static void DK3D_BeginComputePass(SDL_GPUCommandBuffer *commandBuffer, const SDL_GPUStorageTextureReadWriteBinding *storageTextureBindings, Uint32 numStorageTextureBindings, const SDL_GPUStorageBufferReadWriteBinding *storageBufferBindings, Uint32 numStorageBufferBindings) { (void)commandBuffer; (void)storageTextureBindings; (void)numStorageTextureBindings; (void)storageBufferBindings; (void)numStorageBufferBindings; }
static void DK3D_BindComputePipeline(SDL_GPUCommandBuffer *commandBuffer, SDL_GPUComputePipeline *computePipeline) { (void)commandBuffer; (void)computePipeline; }
static void DK3D_BindComputeSamplers(SDL_GPUCommandBuffer *commandBuffer, Uint32 firstSlot, const SDL_GPUTextureSamplerBinding *textureSamplerBindings, Uint32 numBindings) { (void)commandBuffer; (void)firstSlot; (void)textureSamplerBindings; (void)numBindings; }
static void DK3D_BindComputeStorageTextures(SDL_GPUCommandBuffer *commandBuffer, Uint32 firstSlot, SDL_GPUTexture *const *storageTextures, Uint32 numBindings) { (void)commandBuffer; (void)firstSlot; (void)storageTextures; (void)numBindings; }
static void DK3D_BindComputeStorageBuffers(SDL_GPUCommandBuffer *commandBuffer, Uint32 firstSlot, SDL_GPUBuffer *const *storageBuffers, Uint32 numBindings) { (void)commandBuffer; (void)firstSlot; (void)storageBuffers; (void)numBindings; }
static void DK3D_PushComputeUniformData(SDL_GPUCommandBuffer *commandBuffer, Uint32 slotIndex, const void *data, Uint32 length) { (void)commandBuffer; (void)slotIndex; (void)data; (void)length; }
static void DK3D_DispatchCompute(SDL_GPUCommandBuffer *commandBuffer, Uint32 groupcountX, Uint32 groupcountY, Uint32 groupcountZ) { (void)commandBuffer; (void)groupcountX; (void)groupcountY; (void)groupcountZ; }
static void DK3D_DispatchComputeIndirect(SDL_GPUCommandBuffer *commandBuffer, SDL_GPUBuffer *buffer, Uint32 offset) { (void)commandBuffer; (void)buffer; (void)offset; }
static void DK3D_EndComputePass(SDL_GPUCommandBuffer *commandBuffer) { (void)commandBuffer; }

// --- Transfers -------------------------------------------------------------------------------------------

static bool DK3D_InstanceBusy(DK3D_Renderer *r, const DK3D_TransferInstance *inst)
{
    if (inst->last_use == 0) {
        return false;
    }
    for (Uint32 i = 0; i < r->command_buffer_count; i += 1) {
        DK3D_CommandBuffer *cb = r->command_buffers[i];
        if (cb->serial == inst->last_use && (cb->in_flight || !cb->available)) {
            if (cb->in_flight && dkFenceWait(&cb->fence->fence, 0) == DkResult_Success) {
                cb->in_flight = false;
                return false;
            }
            return true;
        }
    }
    return false;
}

static void *DK3D_MapTransferBuffer(SDL_GPURenderer *device, SDL_GPUTransferBuffer *transferBuffer, bool cycle)
{
    DK3D_Renderer *r = (DK3D_Renderer *)device;
    DK3D_TransferBuffer *t = (DK3D_TransferBuffer *)transferBuffer;
    SDL_LockMutex(r->lock);
    DK3D_TransferInstance *inst = &t->instances[t->current];
    if (DK3D_InstanceBusy(r, inst)) {
        if (cycle) {
            // Another instance that is idle, else a new one.
            bool found = false;
            for (Uint32 i = 0; i < t->instance_count; i += 1) {
                if (!DK3D_InstanceBusy(r, &t->instances[i])) {
                    t->current = i;
                    found = true;
                    break;
                }
            }
            if (!found && !DK3D_TransferNewInstance(r, t)) {
                SDL_UnlockMutex(r->lock);
                return NULL;
            }
        } else {
            DK3D_WaitIdle(r);
            DK3D_CollectGarbage(r);
        }
        inst = &t->instances[t->current];
    }
    SDL_UnlockMutex(r->lock);
    Uint8 *cpu = DK3D_CpuAddr(&inst->memory);
    if (t->usage == SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD) {
        // The GPU wrote it: drop stale CPU cache lines before the caller reads.
        dkMemBlockFlushCpuCache(inst->memory.block->block, inst->memory.offset, inst->memory.size);
    }
    return cpu;
}

static void DK3D_UnmapTransferBuffer(SDL_GPURenderer *device, SDL_GPUTransferBuffer *transferBuffer) { (void)device; (void)transferBuffer; }

static DK3D_TransferInstance *DK3D_UseTransfer(DK3D_CommandBuffer *cb, SDL_GPUTransferBuffer *transferBuffer)
{
    DK3D_TransferBuffer *t = (DK3D_TransferBuffer *)transferBuffer;
    DK3D_TransferInstance *inst = &t->instances[t->current];
    inst->last_use = cb->serial;
    return inst;
}

static void DK3D_BeginCopyPass(SDL_GPUCommandBuffer *commandBuffer)
{
    DK3D_CommandBuffer *cb = (DK3D_CommandBuffer *)commandBuffer;
    DK3D_SpanOpen(cb, DK3D_SPAN_COPY, "copy");
    // Copies may overwrite what earlier draws read or wrote.
    dkCmdBufBarrier(cb->cmdbuf, DkBarrier_Full, 0);
}

static void DK3D_UploadToTexture(SDL_GPUCommandBuffer *commandBuffer, const SDL_GPUTextureTransferInfo *source, const SDL_GPUTextureRegion *destination, bool cycle)
{
    DK3D_CommandBuffer *cb = (DK3D_CommandBuffer *)commandBuffer;
    cb->copies += 1;
    cb->ev_ops += 1;
    DK3D_Texture *t = DK3D_UseBackbuffer(cb, (DK3D_Texture *)destination->texture, false);
    if (cycle) {
        DK3D_CycleTexture(cb, t);
    }
    t->last_use = cb->serial;
    DK3D_TransferInstance *inst = DK3D_UseTransfer(cb, source->transfer_buffer);
    const Uint32 bpp = SDL_GPUTextureFormatTexelBlockSize(t->common.info.format);
    const Uint32 pixels_per_row = source->pixels_per_row ? source->pixels_per_row : destination->w;
    const Uint32 rows_per_layer = source->rows_per_layer ? source->rows_per_layer : destination->h;
    const Uint32 pitch = pixels_per_row * bpp;
    DkCopyBuf src = { DK3D_GpuAddr(&inst->memory) + source->offset, pitch, rows_per_layer };
    if ((pitch % DK_IMAGE_LINEAR_STRIDE_ALIGNMENT) != 0 || (source->offset % DK_IMAGE_LINEAR_STRIDE_ALIGNMENT) != 0) {
        // deko3d copies from linear memory with rows aligned to DK_IMAGE_LINEAR_STRIDE_ALIGNMENT (32 bytes);
        // other pitches make the GPU channel refuse the submission ("gpu channel kickoff failed", measured on
        // hardware with 265..350-pixel-wide RGBA menu labels). Repack the rows into the command buffer's
        // transient memory (the transfer buffer is final once mapped data is uploaded).
        const Uint32 row_bytes = destination->w * bpp;
        const Uint32 aligned = DK3D_AlignUp(row_bytes, DK_IMAGE_LINEAR_STRIDE_ALIGNMENT);
        DkGpuAddr gpu;
        Uint8 *dst = DK3D_Transient(cb, aligned * destination->h, &gpu);
        const Uint8 *from = DK3D_CpuAddr(&inst->memory);
        if (!dst || !from) {
            SDL_LogError(SDL_LOG_CATEGORY_GPU, "deko3d: texture upload: no memory to realign rows");
            return;
        }
        from += source->offset;
        for (Uint32 y = 0; y < destination->h; y += 1) {
            SDL_memcpy(dst + y * aligned, from + y * pitch, row_bytes);
        }
        src.addr = gpu;
        src.rowLength = aligned;
        src.imageHeight = destination->h;
    }
    DkImageView view;
    DK3D_ImageViewFor(t, destination->mip_level, destination->layer, &view);
    DkImageRect rect = { destination->x, destination->y, 0, destination->w, destination->h, 1 };
    dkCmdBufCopyBufferToImage(cb->cmdbuf, &src, &view, &rect, 0);
}

static void DK3D_UploadToBuffer(SDL_GPUCommandBuffer *commandBuffer, const SDL_GPUTransferBufferLocation *source, const SDL_GPUBufferRegion *destination, bool cycle)
{
    DK3D_CommandBuffer *cb = (DK3D_CommandBuffer *)commandBuffer;
    cb->copies += 1;
    cb->ev_ops += 1;
    (void)cycle;
    DK3D_TransferInstance *inst = DK3D_UseTransfer(cb, source->transfer_buffer);
    DK3D_Buffer *b = (DK3D_Buffer *)destination->buffer;
    dkCmdBufCopyBuffer(cb->cmdbuf, DK3D_GpuAddr(&inst->memory) + source->offset, DK3D_GpuAddr(&b->memory) + destination->offset, destination->size);
}

static void DK3D_CopyTextureToTexture(SDL_GPUCommandBuffer *commandBuffer, const SDL_GPUTextureLocation *source, const SDL_GPUTextureLocation *destination, Uint32 w, Uint32 h, Uint32 d, bool cycle)
{
    DK3D_CommandBuffer *cb = (DK3D_CommandBuffer *)commandBuffer;
    cb->copies += 1;
    cb->ev_ops += 1;
    DK3D_Texture *src = DK3D_UseBackbuffer(cb, (DK3D_Texture *)source->texture, false);
    DK3D_Texture *dst = DK3D_UseBackbuffer(cb, (DK3D_Texture *)destination->texture, false);
    if (cycle) {
        DK3D_CycleTexture(cb, dst);
    }
    src->last_use = dst->last_use = cb->serial;
    DkImageView sv, dv;
    DK3D_ImageViewFor(src, source->mip_level, source->layer, &sv);
    DK3D_ImageViewFor(dst, destination->mip_level, destination->layer, &dv);
    DkImageRect sr = { source->x, source->y, 0, w, h, d };
    DkImageRect dr = { destination->x, destination->y, 0, w, h, d };
    dkCmdBufCopyImage(cb->cmdbuf, &sv, &sr, &dv, &dr, 0);
}

static void DK3D_CopyBufferToBuffer(SDL_GPUCommandBuffer *commandBuffer, const SDL_GPUBufferLocation *source, const SDL_GPUBufferLocation *destination, Uint32 size, bool cycle) { (void)commandBuffer; (void)source; (void)destination; (void)size; (void)cycle; SDL_SetError("deko3d: buffer-to-buffer copies are not supported"); }

static void DK3D_BlitDraw(SDL_GPUCommandBuffer *commandBuffer, const SDL_GPUBlitInfo *info);
static int DK3D_SwapInterval(SDL_GPUPresentMode mode);

static void DK3D_GenerateMipmaps(SDL_GPUCommandBuffer *commandBuffer, SDL_GPUTexture *texture)
{
    DK3D_Texture *t = (DK3D_Texture *)texture;
    const SDL_GPUTextureType type = t->common.info.type; // (a cube array: its first layer only)
    const Uint32 layers = type == SDL_GPU_TEXTURETYPE_CUBE ? 6 : type == SDL_GPU_TEXTURETYPE_2D_ARRAY ? t->common.info.layer_count_or_depth : 1;
    for (Uint32 level = 1; level < t->common.info.num_levels; level += 1) {
        for (Uint32 layer = 0; layer < layers; layer += 1) {
            SDL_GPUBlitInfo bi;
            SDL_zero(bi);
            bi.source.texture = texture;
            bi.source.mip_level = level - 1;
            bi.source.layer_or_depth_plane = layer;
            bi.source.w = SDL_max(1u, t->common.info.width >> (level - 1));
            bi.source.h = SDL_max(1u, t->common.info.height >> (level - 1));
            bi.destination.texture = texture;
            bi.destination.mip_level = level;
            bi.destination.layer_or_depth_plane = layer;
            bi.destination.w = SDL_max(1u, t->common.info.width >> level);
            bi.destination.h = SDL_max(1u, t->common.info.height >> level);
            bi.load_op = SDL_GPU_LOADOP_DONT_CARE;
            bi.filter = SDL_GPU_FILTER_LINEAR;
            DK3D_BlitDraw(commandBuffer, &bi);
        }
    }
}

static void DK3D_DownloadFromTexture(SDL_GPUCommandBuffer *commandBuffer, const SDL_GPUTextureRegion *source, const SDL_GPUTextureTransferInfo *destination)
{
    DK3D_CommandBuffer *cb = (DK3D_CommandBuffer *)commandBuffer;
    cb->copies += 1;
    cb->ev_ops += 1;
    DK3D_Texture *t = DK3D_UseBackbuffer(cb, (DK3D_Texture *)source->texture, false);
    t->last_use = cb->serial;
    DK3D_TransferInstance *inst = DK3D_UseTransfer(cb, destination->transfer_buffer);
    const Uint32 bpp = SDL_GPUTextureFormatTexelBlockSize(t->common.info.format);
    const Uint32 pixels_per_row = destination->pixels_per_row ? destination->pixels_per_row : source->w;
    const Uint32 rows_per_layer = destination->rows_per_layer ? destination->rows_per_layer : source->h;
    DkCopyBuf dst = { DK3D_GpuAddr(&inst->memory) + destination->offset, pixels_per_row * bpp, rows_per_layer };
    DkImageView view;
    DK3D_ImageViewFor(t, source->mip_level, source->layer, &view);
    DkImageRect rect = { source->x, source->y, 0, source->w, source->h, source->d ? source->d : 1 };
    dkCmdBufCopyImageToBuffer(cb->cmdbuf, &view, &rect, &dst, 0);
}

static void DK3D_DownloadFromBuffer(SDL_GPUCommandBuffer *commandBuffer, const SDL_GPUBufferRegion *source, const SDL_GPUTransferBufferLocation *destination) { (void)commandBuffer; (void)source; (void)destination; SDL_SetError("deko3d: buffer downloads are not supported"); }

static void DK3D_EndCopyPass(SDL_GPUCommandBuffer *commandBuffer)
{
    DK3D_CommandBuffer *cb = (DK3D_CommandBuffer *)commandBuffer;
    // What was copied is read next by draws (vertices, indices, textures) or by the CPU.
    dkCmdBufBarrier(cb->cmdbuf, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Shader | DkInvalidateFlags_L2Cache);
    DK3D_SpanClose(cb);
    if (cb->copies >= DK3D_COPIES_PER_KICKOFF) {
        // Each transfer switches GPU engines, which adds GPFIFO entries; ~500 transfers in one command list
        // exceed what one kickoff takes ("gpu channel kickoff failed", measured on hardware with GT3's Arcade menu:
        // 520 texture uploads in a frame). Send what is recorded so far; the rest follows in later lists of the
        // same command buffer (deko3d command buffers can be finished several times; memory stays until cleared).
        DK3D_Renderer *r = cb->renderer;
        DkCmdList part = dkCmdBufFinishList(cb->cmdbuf);
        SDL_LockMutex(r->lock);
        dkQueueSubmitCommands(r->queue, part);
        dkQueueFlush(r->queue);
        SDL_UnlockMutex(r->lock);
        // The next part starts a new list: bind the device's descriptor sets again (other command buffers' lists
        // may run in between).
        dkCmdBufBindImageDescriptorSet(cb->cmdbuf, r->descriptors->gpu, DK3D_MAX_IMAGE_DESCRIPTORS);
        dkCmdBufBindSamplerDescriptorSet(cb->cmdbuf, r->descriptors->gpu + DK3D_SamplerDescriptorOffset(0), DK3D_MAX_SAMPLER_DESCRIPTORS);
        dkCmdBufBarrier(cb->cmdbuf, DkBarrier_None, DkInvalidateFlags_Descriptors);
        cb->copies = 0;
    }
}

// A draw into the destination sampling the source (SDL's common blit): mipmap generation (a texture's levels).
static void DK3D_BlitDraw(SDL_GPUCommandBuffer *commandBuffer, const SDL_GPUBlitInfo *info)
{
    DK3D_CommandBuffer *cb = (DK3D_CommandBuffer *)commandBuffer;
    DK3D_Renderer *r = cb->renderer;
    SDL_GPU_BlitCommon(commandBuffer, info, r->blit_linear, r->blit_nearest, r->blit_vs, r->blit_2d,
                       r->blit_2darray, NULL /* no 3D textures */, r->blit_2darray, r->blit_2darray,
                       &r->blit_pipelines, &r->blit_pipeline_count, &r->blit_pipeline_capacity);
}

// SDL_BlitGPUTexture: the 2D engine (what SDL's 2D renderer uses every frame for its backbuffer -> swapchain).
static void DK3D_Blit(SDL_GPUCommandBuffer *commandBuffer, const SDL_GPUBlitInfo *info)
{
    DK3D_CommandBuffer *cb = (DK3D_CommandBuffer *)commandBuffer;
    DK3D_Renderer *r = cb->renderer;
    DK3D_Texture *src = (DK3D_Texture *)info->source.texture;
    DK3D_Texture *dst = (DK3D_Texture *)info->destination.texture;
    // The 2D renderer's present: its backbuffer (the whole of one texture) into the whole of a swapchain image.
    if (dst->swapchain && !src->swapchain && src != r->backbuffer &&
        src->common.info.type == SDL_GPU_TEXTURETYPE_2D && src->common.info.format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM &&
        (src->common.info.usage & SDL_GPU_TEXTUREUSAGE_COLOR_TARGET) && src->common.info.sample_count == SDL_GPU_SAMPLECOUNT_1 &&
        src->common.info.num_levels == 1 && src->common.info.width == DK3D_SCREEN_WIDTH && src->common.info.height == DK3D_SCREEN_HEIGHT &&
        info->source.mip_level == 0 && info->source.layer_or_depth_plane == 0 && info->source.x == 0 && info->source.y == 0 &&
        info->source.w == DK3D_SCREEN_WIDTH && info->source.h == DK3D_SCREEN_HEIGHT &&
        info->destination.mip_level == 0 && info->destination.layer_or_depth_plane == 0 && info->destination.x == 0 && info->destination.y == 0 &&
        info->destination.w == DK3D_SCREEN_WIDTH && info->destination.h == DK3D_SCREEN_HEIGHT && info->flip_mode == SDL_FLIP_NONE) {
        if (!r->direct_checked) {
            r->direct_checked = true;
            const char *v = SDL_getenv("DK3D_DIRECT");
            r->direct_enabled = !(v && SDL_strcmp(v, "0") == 0);
        }
        r->backbuffer = src;
        r->bb_stale = false;
    }
    src = DK3D_UseBackbuffer(cb, src, false);
    dst = DK3D_UseBackbuffer(cb, dst, false);
    if (src == dst && src->swapchain && info->source.x == info->destination.x && info->source.y == info->destination.y &&
        info->source.w == info->destination.w && info->source.h == info->destination.h) {
        return; // (the backbuffer was drawn into this swapchain image: nothing to copy)
    }
    if (info->cycle && info->load_op != SDL_GPU_LOADOP_LOAD) {
        DK3D_CycleTexture(cb, dst);
    }
    src->last_use = dst->last_use = cb->serial;
    DK3D_SpanOpen(cb, DK3D_SPAN_BLIT, "blit");
    dkCmdBufBarrier(cb->cmdbuf, DkBarrier_Full, DkInvalidateFlags_Image);
    DkImageView sv, dv;
    DK3D_ImageViewFor(src, info->source.mip_level, info->source.layer_or_depth_plane, &sv);
    DK3D_ImageViewFor(dst, info->destination.mip_level, info->destination.layer_or_depth_plane, &dv);
    DkImageRect sr = { info->source.x, info->source.y, 0, info->source.w, info->source.h, 1 };
    DkImageRect dr = { info->destination.x, info->destination.y, 0, info->destination.w, info->destination.h, 1 };
    Uint32 flags = info->filter == SDL_GPU_FILTER_LINEAR ? DkBlitFlag_FilterLinear : DkBlitFlag_FilterNearest;
    if (info->flip_mode & SDL_FLIP_HORIZONTAL) {
        flags |= DkBlitFlag_FlipX;
    }
    if (info->flip_mode & SDL_FLIP_VERTICAL) {
        flags |= DkBlitFlag_FlipY;
    }
    dkCmdBufBlitImage(cb->cmdbuf, &sv, &sr, &dv, &dr, flags, 0);
    dkCmdBufBarrier(cb->cmdbuf, DkBarrier_Full, DkInvalidateFlags_Image);
    DK3D_SpanClose(cb);
}

// --- Windows and swapchains ------------------------------------------------------------------------------

// (DK3D_SCREEN_WIDTH, DK3D_SCREEN_HEIGHT: the swapchain images' size, defined at the top)

static DK3D_Window *DK3D_FindWindow(DK3D_Renderer *r, SDL_Window *window)
{
    return r->window && r->window->window == window ? r->window : NULL;
}

static bool DK3D_SupportsSwapchainComposition(SDL_GPURenderer *driverData, SDL_Window *window, SDL_GPUSwapchainComposition swapchainComposition)
{
    (void)driverData;
    (void)window;
    return swapchainComposition == SDL_GPU_SWAPCHAINCOMPOSITION_SDR;
}

static bool DK3D_SupportsPresentMode(SDL_GPURenderer *driverData, SDL_Window *window, SDL_GPUPresentMode presentMode)
{
    (void)driverData;
    (void)window;
    return presentMode == SDL_GPU_PRESENTMODE_VSYNC || presentMode == SDL_GPU_PRESENTMODE_IMMEDIATE;
}

static bool DK3D_ClaimWindow(SDL_GPURenderer *driverData, SDL_Window *window)
{
    DK3D_Renderer *r = (DK3D_Renderer *)driverData;
    if (DK3D_FindWindow(r, window)) {
        return SDL_SetError("deko3d: window already claimed");
    }
    if (r->window) {
        return SDL_SetError("deko3d: the Switch has one screen (one window)");
    }
    DK3D_Window *w = (DK3D_Window *)SDL_calloc(1, sizeof(DK3D_Window));
    w->window = window;

    DkImageLayoutMaker maker;
    dkImageLayoutMakerDefaults(&maker, r->device);
    // Usage2DEngine: SDL's 2D renderer blits its backbuffer here every frame (DK3D_Blit, the 2D engine).
    maker.flags = DkImageFlags_UsageRender | DkImageFlags_UsagePresent | DkImageFlags_Usage2DEngine;
    maker.format = DkImageFormat_RGBA8_Unorm;
    maker.dimensions[0] = DK3D_SCREEN_WIDTH;
    maker.dimensions[1] = DK3D_SCREEN_HEIGHT;
    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &maker);
    const Uint32 align = dkImageLayoutGetAlignment(&layout);
    const Uint32 image_size = DK3D_AlignUp((Uint32)dkImageLayoutGetSize(&layout), align);
    SDL_LockMutex(r->lock);
    bool ok = DK3D_PoolAlloc(r->device, &r->image_pool, image_size * DK3D_SWAPCHAIN_IMAGES, SDL_max(align, 256u), &w->memory);
    SDL_UnlockMutex(r->lock);
    if (!ok) {
        SDL_free(w);
        return false;
    }
    const DkImage *images[DK3D_SWAPCHAIN_IMAGES];
    for (Uint32 i = 0; i < DK3D_SWAPCHAIN_IMAGES; i += 1) {
        DK3D_Texture *t = &w->textures[i];
        t->layout = layout;
        dkImageInitialize(&t->image, &t->layout, w->memory.block->block, w->memory.offset + i * image_size);
        t->descriptor = UINT32_MAX;
        t->swapchain = true;
        t->common.info.type = SDL_GPU_TEXTURETYPE_2D;
        t->common.info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        t->common.info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
        t->common.info.width = DK3D_SCREEN_WIDTH;
        t->common.info.height = DK3D_SCREEN_HEIGHT;
        t->common.info.layer_count_or_depth = 1;
        t->common.info.num_levels = 1;
        t->common.info.sample_count = SDL_GPU_SAMPLECOUNT_1;
        images[i] = &t->image;
    }
    DkSwapchainMaker sm;
    dkSwapchainMakerDefaults(&sm, r->device, nwindowGetDefault(), images, DK3D_SWAPCHAIN_IMAGES);
    w->swapchain = dkSwapchainCreate(&sm);
    if (!w->swapchain) {
        SDL_LockMutex(r->lock);
        DK3D_PoolFree(&r->image_pool, &w->memory);
        SDL_UnlockMutex(r->lock);
        SDL_free(w);
        return SDL_SetError("deko3d: could not create the swapchain");
    }
    dkSwapchainSetSwapInterval(w->swapchain, DK3D_SwapInterval(SDL_GPU_PRESENTMODE_VSYNC));
    r->window = w;
    return true;
}

static void DK3D_ReleaseWindow(SDL_GPURenderer *driverData, SDL_Window *window)
{
    DK3D_Renderer *r = (DK3D_Renderer *)driverData;
    DK3D_Window *w = DK3D_FindWindow(r, window);
    if (!w) {
        return;
    }
    SDL_LockMutex(r->lock);
    DK3D_WaitIdle(r);
    r->bb_decided = r->bb_direct = r->bb_stale = false;
    dkSwapchainDestroy(w->swapchain);
    DK3D_PoolFree(&r->image_pool, &w->memory);
    r->window = NULL;
    SDL_UnlockMutex(r->lock);
    SDL_free(w);
}

// DK3D_VSYNC=0 (an environment variable; GT3 Revisited takes --env DK3D_VSYNC=0 through nxlink): no wait for the
// display whatever the application asks, to measure how far past 60 fps a frame could go.
static int DK3D_SwapInterval(SDL_GPUPresentMode mode)
{
    const char *v = SDL_getenv("DK3D_VSYNC");
    if (v && SDL_strcmp(v, "0") == 0) {
        return 0;
    }
    return mode == SDL_GPU_PRESENTMODE_IMMEDIATE ? 0 : 1;
}

static bool DK3D_SetSwapchainParameters(SDL_GPURenderer *driverData, SDL_Window *window, SDL_GPUSwapchainComposition swapchainComposition, SDL_GPUPresentMode presentMode)
{
    DK3D_Renderer *r = (DK3D_Renderer *)driverData;
    DK3D_Window *w = DK3D_FindWindow(r, window);
    if (!w) {
        return SDL_SetError("deko3d: window not claimed");
    }
    if (swapchainComposition != SDL_GPU_SWAPCHAINCOMPOSITION_SDR) {
        return SDL_SetError("deko3d: only SDR swapchains");
    }
    if (presentMode == SDL_GPU_PRESENTMODE_MAILBOX) {
        return SDL_SetError("deko3d: no mailbox present mode");
    }
    dkSwapchainSetSwapInterval(w->swapchain, DK3D_SwapInterval(presentMode));
    return true;
}

static bool DK3D_SetAllowedFramesInFlight(SDL_GPURenderer *driverData, Uint32 allowedFramesInFlight) { (void)driverData; (void)allowedFramesInFlight; return true; }
static SDL_GPUTextureFormat DK3D_GetSwapchainTextureFormat(SDL_GPURenderer *driverData, SDL_Window *window) { (void)driverData; (void)window; return SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM; }

static bool DK3D_AcquireSwapchainTexture(SDL_GPUCommandBuffer *commandBuffer, SDL_Window *window, SDL_GPUTexture **swapchainTexture, Uint32 *swapchainTextureWidth, Uint32 *swapchainTextureHeight)
{
    DK3D_CommandBuffer *cb = (DK3D_CommandBuffer *)commandBuffer;
    DK3D_Renderer *r = cb->renderer;
    DK3D_Window *w = DK3D_FindWindow(r, window);
    *swapchainTexture = NULL;
    if (!w) {
        return SDL_SetError("deko3d: window not claimed");
    }
    int slot;
    if (r->bb_direct && r->window == w) {
        slot = r->bb_slot; // (acquired when the frame's first pass began; presented with this command buffer)
    } else if (!DK3D_AcquireSlot(r, w, &slot)) {
        return SDL_SetError("deko3d: could not acquire a swapchain image");
    }
    cb->present_window = w;
    cb->present_slot = slot;
    *swapchainTexture = (SDL_GPUTexture *)&w->textures[slot];
    if (swapchainTextureWidth) {
        *swapchainTextureWidth = DK3D_SCREEN_WIDTH;
    }
    if (swapchainTextureHeight) {
        *swapchainTextureHeight = DK3D_SCREEN_HEIGHT;
    }
    return true;
}

static bool DK3D_WaitForSwapchain(SDL_GPURenderer *driverData, SDL_Window *window) { (void)driverData; (void)window; return true; }

#define DK3D_WaitAndAcquireSwapchainTexture DK3D_AcquireSwapchainTexture // (ASSIGN_DRIVER pastes DK3D_##func, then expands it)

// --- Submission and fences -------------------------------------------------------------------------------

static bool DK3D_Submit(SDL_GPUCommandBuffer *commandBuffer)
{
    DK3D_CommandBuffer *cb = (DK3D_CommandBuffer *)commandBuffer;
    DK3D_Renderer *r = cb->renderer;
    if (cb->present_window) {
        // Rendering to the swapchain image must be finished before presentation reads it.
        dkCmdBufBarrier(cb->cmdbuf, DkBarrier_Fragments, 0);
    }
    if (cb->stamps) {
        dkCmdBufReportCounter(cb->cmdbuf, DkCounter_Timestamp, cb->stamps_gpu + 16);
    }
    dkCmdBufSignalFence(cb->cmdbuf, &cb->fence->fence, true);
    DkCmdList list = dkCmdBufFinishList(cb->cmdbuf);
    SDL_LockMutex(r->lock);
    // Backpressure: a burst of submissions (GT3's read-ahead uploads hundreds of textures, one command buffer
    // each) outruns the GPU and fills the kernel's GPFIFO ring: the kickoff then fails ("gpu channel kickoff failed,
    // but no error was reported", measured on hardware). Keep at most DK3D_MAX_IN_FLIGHT submissions in flight.
    for (;;) {
        DK3D_PollFences(r);
        DK3D_CommandBuffer *oldest = NULL;
        Uint32 in_flight = 0;
        for (Uint32 i = 0; i < r->command_buffer_count; i += 1) {
            DK3D_CommandBuffer *c = r->command_buffers[i];
            if (c->in_flight) {
                in_flight += 1;
                if (!oldest || c->serial < oldest->serial) {
                    oldest = c;
                }
            }
        }
        if (in_flight < DK3D_MAX_IN_FLIGHT || !oldest) {
            break;
        }
        const Uint64 w0 = SDL_GetTicksNS();
        const bool done = DK3D_WaitFence(r, &oldest->fence->fence);
        DK3D_NoteWait(r, w0);
        oldest->in_flight = false;
        if (!done) {
            break; // (a GPU fault: what is in flight never completes; the submission below goes to a dead queue)
        }
    }
    dkQueueSubmitCommands(r->queue, list);
    if (cb->present_window) {
        // (read at every present: GT3 Revisited sets it from its arguments after the device exists)
        const char *st = SDL_getenv("DK3D_STATS");
        r->stats = st && SDL_strcmp(st, "1") == 0;
        dk3d_log_memory = r->stats;
        if (r->stats) {
            const Uint64 now = SDL_GetTicksNS();
            if (r->stats_presents == 0) {
                r->stats_start_ns = now;
                r->stats_gpu_ns = 0;
            } else {
                const Uint64 gap = now - r->stats_last_present_ns;
                r->stats_gap_max_ns = SDL_max(r->stats_gap_max_ns, gap);
                r->stats_work_max_ns = SDL_max(r->stats_work_max_ns, gap > r->stats_acquire_ns ? gap - r->stats_acquire_ns : 0);
            }
            r->stats_acquire_ns = 0;
            r->stats_pass_ord = 0;
            r->stats_last_present_ns = now;
            // (DK3D_STATS_FRAMES=<n>: a line every n presents instead of 300, to see a short heavy stretch on its own)
            const char *sf = SDL_getenv("DK3D_STATS_FRAMES");
            const Uint32 window = sf && SDL_atoi(sf) >= 10 ? (Uint32)SDL_atoi(sf) : 300u;
            if (++r->stats_presents >= window + 1) {
                const double frames = (double)window, wall = (double)(now - r->stats_start_ns) / 1e6;
                SDL_Log("dk3d stats: %.2f ms a frame (longest gap %.2f), GPU busy %.2f ms a frame (%.0f%%, longest command buffer %.2f), "
                        "waited for the GPU %u times, %.2f ms a frame (longest %.2f); swapchain image wait longest %.2f, "
                        "longest gap without it %.2f",
                        wall / frames, (double)r->stats_gap_max_ns / 1e6, (double)r->stats_gpu_ns / 1e6 / frames,
                        100.0 * (double)r->stats_gpu_ns / 1e6 / wall, (double)r->stats_cb_max_ns / 1e6, (unsigned)r->stats_waits,
                        (double)r->stats_wait_ns / 1e6 / frames, (double)r->stats_wait_max_ns / 1e6,
                        (double)r->stats_acquire_max_ns / 1e6, (double)r->stats_work_max_ns / 1e6);
                for (Uint32 o = 0; o < DK3D_STAT_PASSES; o += 1) {
                    if (r->pass_n[o]) {
                        SDL_Log("dk3d pass %u: %ux%u x%u samples: %.2f ms a frame (in %.0f%% of the frames), %.0f draw calls, "
                                "of it the resolve and what follows the draws %.2f ms",
                                o, r->pass_w[o], r->pass_h[o], r->pass_s[o], (double)r->pass_ns[o] / 1e6 / frames,
                                100.0 * (double)r->pass_n[o] / frames, (double)r->pass_draws[o] / (double)r->pass_n[o],
                                (double)r->pass_res_ns[o] / 1e6 / frames);
                    }
                }
                // The debug groups (by time, the largest first), then the GPU time outside the render passes.
                {
                    Uint32 order[DK3D_STAT_GROUPS + 1], n = 0;
                    for (Uint32 g = 0; g <= DK3D_STAT_GROUPS; g += 1) {
                        if (r->groups[g].spans) {
                            order[n++] = g;
                        }
                    }
                    for (Uint32 a = 0; a < n; a += 1) { // (selection sort: at most 65)
                        Uint32 best = a;
                        for (Uint32 b = a + 1; b < n; b += 1) {
                            if (r->groups[order[b]].ns > r->groups[order[best]].ns) {
                                best = b;
                            }
                        }
                        const Uint32 t = order[a];
                        order[a] = order[best], order[best] = t;
                        const typeof(r->groups[0]) *e = &r->groups[order[a]];
                        SDL_Log("dk3d group %s @%ux%u x%u: %.2f ms a frame, %.1f draw calls a frame, %.1f spans a frame",
                                e->name, e->w, e->h, e->samples, (double)e->ns / 1e6 / frames, (double)e->draws / frames,
                                (double)e->spans / frames);
                    }
                    if (r->span_dropped) {
                        SDL_Log("dk3d group: %llu spans dropped in the window (no room for their timestamps)", (unsigned long long)r->span_dropped);
                    }
                    Uint64 passes_ns = 0;
                    for (Uint32 o = 0; o < DK3D_STAT_PASSES; o += 1) {
                        passes_ns += r->pass_ns[o];
                    }
                    const double busy = (double)r->stats_gpu_ns, rest = busy - (double)passes_ns - (double)r->copy_ns - (double)r->blit_ns;
                    SDL_Log("dk3d outside copy: %.2f ms a frame (%.1f copy passes a frame, %.1f transfer commands a frame)",
                            (double)r->copy_ns / 1e6 / frames, (double)r->copy_n / frames, (double)r->copy_ops / frames);
                    SDL_Log("dk3d outside blit: %.2f ms a frame (%.1f a frame)", (double)r->blit_ns / 1e6 / frames, (double)r->blit_n / frames);
                    SDL_Log("dk3d direct: %u direct, %u classic, %u refills", (unsigned)r->direct_frames, (unsigned)r->classic_frames, (unsigned)r->refills);
                    r->direct_frames = r->classic_frames = r->refills = 0;
                    SDL_Log("dk3d outside rest: %.2f ms a frame (GPU busy %.2f - render passes %.2f - copy - blit)", rest / 1e6 / frames,
                            busy / 1e6 / frames, (double)passes_ns / 1e6 / frames);
                    SDL_memset(r->groups, 0, sizeof(r->groups));
                    r->group_count = 0;
                    r->copy_ns = r->copy_n = r->copy_ops = r->blit_ns = r->blit_n = r->span_dropped = 0;
                }
                SDL_memset(r->pass_ns, 0, sizeof(r->pass_ns)), SDL_memset(r->pass_n, 0, sizeof(r->pass_n));
                SDL_memset(r->pass_draws, 0, sizeof(r->pass_draws)), SDL_memset(r->pass_res_ns, 0, sizeof(r->pass_res_ns));
                r->stats_presents = 1;
                r->stats_start_ns = now;
                r->stats_gpu_ns = r->stats_gap_max_ns = r->stats_wait_ns = r->stats_wait_max_ns = r->stats_cb_max_ns = 0;
                r->stats_acquire_max_ns = r->stats_work_max_ns = 0;
                r->stats_waits = 0;
            }
        }
        dkQueuePresentImage(r->queue, cb->present_window->swapchain, cb->present_slot);
        // The frame is over: a direct one left the picture in the swapchain image only.
        if (r->bb_direct) {
            r->bb_stale = true;
            r->bb_last_slot = cb->present_slot;
        } else if (r->bb_decided) {
            r->bb_stale = false;
        }
        r->bb_direct = r->bb_decided = false;
    } else {
        dkQueueFlush(r->queue);
    }
    cb->in_flight = true;
    // The command buffer object goes back to the pool; AcquireCommandBuffer recycles its memory once its
    // fence has signalled (in_flight false). Its serial stays: what it used is busy until then.
    cb->available = true;
    cb->common.submitted = true;
    if (dkQueueIsInErrorState(r->queue)) {
        SDL_LogError(SDL_LOG_CATEGORY_GPU, "deko3d: the queue is in an error state (a GPU fault) after command buffer %llu",
                     (unsigned long long)cb->serial);
    }
    DK3D_CollectGarbage(r);
    SDL_UnlockMutex(r->lock);
    return true;
}

static SDL_GPUFence *DK3D_SubmitAndAcquireFence(SDL_GPUCommandBuffer *commandBuffer)
{
    DK3D_Fence *fence = ((DK3D_CommandBuffer *)commandBuffer)->fence;
    SDL_AtomicIncRef(&fence->refcount);
    DK3D_Submit(commandBuffer);
    return (SDL_GPUFence *)fence;
}

static bool DK3D_Cancel(SDL_GPUCommandBuffer *commandBuffer)
{
    DK3D_CommandBuffer *cb = (DK3D_CommandBuffer *)commandBuffer;
    DK3D_Renderer *r = cb->renderer;
    SDL_LockMutex(r->lock);
    DK3D_RecycleCommandBuffer(r, cb);
    cb->in_flight = false;
    cb->available = true;
    SDL_UnlockMutex(r->lock);
    return true;
}

static bool DK3D_Wait(SDL_GPURenderer *driverData)
{
    DK3D_Renderer *r = (DK3D_Renderer *)driverData;
    SDL_LockMutex(r->lock);
    const Uint64 w0 = SDL_GetTicksNS();
    DK3D_WaitIdle(r);
    DK3D_NoteWait(r, w0);
    DK3D_CollectGarbage(r);
    SDL_UnlockMutex(r->lock);
    return true;
}

static bool DK3D_WaitForFences(SDL_GPURenderer *driverData, bool waitAll, SDL_GPUFence *const *fences, Uint32 numFences)
{
    DK3D_Renderer *r = (DK3D_Renderer *)driverData;
    if (waitAll) {
        const Uint64 w0 = SDL_GetTicksNS();
        bool ok = true;
        for (Uint32 i = 0; i < numFences && ok; i += 1) {
            ok = DK3D_WaitFence(r, &((DK3D_Fence *)fences[i])->fence);
        }
        DK3D_NoteWait(r, w0);
        return ok;
    }
    for (;;) {
        for (Uint32 i = 0; i < numFences; i += 1) {
            if (dkFenceWait(&((DK3D_Fence *)fences[i])->fence, 0) == DkResult_Success) {
                return true;
            }
        }
        if (dkQueueIsInErrorState(r->queue)) {
            return SDL_SetError("deko3d: the queue is in an error state (a GPU fault)");
        }
        SDL_Delay(0);
    }
}

static bool DK3D_QueryFence(SDL_GPURenderer *driverData, SDL_GPUFence *fence)
{
    (void)driverData;
    return dkFenceWait(&((DK3D_Fence *)fence)->fence, 0) == DkResult_Success;
}

static void DK3D_ReleaseFence(SDL_GPURenderer *driverData, SDL_GPUFence *fence)
{
    (void)driverData;
    DK3D_Fence *f = (DK3D_Fence *)fence;
    if (SDL_AtomicDecRef(&f->refcount)) {
        SDL_free(f);
    }
}

// --- Capabilities ----------------------------------------------------------------------------------------

static bool DK3D_SupportsTextureFormat(SDL_GPURenderer *driverData, SDL_GPUTextureFormat format, SDL_GPUTextureType type, SDL_GPUTextureUsageFlags usage)
{
    (void)driverData;
    if (type == SDL_GPU_TEXTURETYPE_3D || DK3D_ImageFormat(format) == DkImageFormat_None) {
        return false;
    }
    if (usage & (SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_READ | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE |
                 SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_SIMULTANEOUS_READ_WRITE | SDL_GPU_TEXTUREUSAGE_GRAPHICS_STORAGE_READ)) {
        return false;
    }
    return true;
}

static bool DK3D_SupportsSampleCount(SDL_GPURenderer *driverData, SDL_GPUTextureFormat format, SDL_GPUSampleCount desiredSampleCount)
{
    (void)driverData;
    (void)format;
    return (Uint32)desiredSampleCount <= SDL_GPU_SAMPLECOUNT_8; // (1, 2, 4 and 8)
}

// --- Bootstrap -------------------------------------------------------------------------------------------

static bool DK3D_PrepareDriver(SDL_VideoDevice *_this, SDL_PropertiesID props)
{
    (void)_this;
    return SDL_GetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_PRIVATE_BOOLEAN, false);
}

static SDL_GPUDevice *DK3D_CreateDevice(bool debugMode, bool preferLowPower, SDL_PropertiesID props)
{
    (void)preferLowPower;
    (void)props;
    DK3D_Renderer *r = (DK3D_Renderer *)SDL_calloc(1, sizeof(DK3D_Renderer));
    r->lock = SDL_CreateMutex();

    DkDeviceMaker dm;
    dkDeviceMakerDefaults(&dm);
    dm.flags = DkDeviceFlags_DepthZeroToOne | DkDeviceFlags_OriginUpperLeft;
    // Always: deko3d reports its errors (and GPU faults found at a flush) here instead of aborting silently.
    (void)debugMode;
    dm.cbDebug = DK3D_DebugCallback;
    r->device = dkDeviceCreate(&dm);
    if (!r->device) {
        SDL_DestroyMutex(r->lock);
        SDL_free(r);
        SDL_SetError("deko3d: could not create the device");
        return NULL;
    }
    DkQueueMaker qm;
    dkQueueMakerDefaults(&qm, r->device);
    qm.flags = DkQueueFlags_Graphics | DkQueueFlags_MediumPrio | DkQueueFlags_EnableZcull;
    r->queue = dkQueueCreate(&qm);

    dk3d_flush_queue = r->queue;

    r->image_pool.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    r->buffer_pool.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    r->upload_pool.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    r->download_pool.flags = DkMemBlockFlags_CpuCached | DkMemBlockFlags_GpuCached;
    r->code_pool.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code;
    r->code_pool.reserve = DK_SHADER_CODE_UNUSABLE_SIZE;

    const Uint32 descriptor_bytes = DK3D_MAX_IMAGE_DESCRIPTORS * (Uint32)sizeof(DkImageDescriptor) +
                                    DK3D_MAX_SAMPLER_DESCRIPTORS * (Uint32)sizeof(DkSamplerDescriptor);
    r->descriptors = DK3D_CreateBlock(r->device, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, descriptor_bytes, 0, true);
    if (!r->descriptors) {
        dkQueueDestroy(r->queue);
        dkDeviceDestroy(r->device);
        SDL_DestroyMutex(r->lock);
        SDL_free(r);
        return NULL;
    }
    SDL_memset(r->descriptors->cpu, 0, descriptor_bytes);

    SDL_GPUDevice *result = (SDL_GPUDevice *)SDL_calloc(1, sizeof(SDL_GPUDevice));
    ASSIGN_DRIVER(DK3D)
    result->driverData = (SDL_GPURenderer *)r;
    result->shader_formats = SDL_GPU_SHADERFORMAT_PRIVATE;
    r->sdl = result;

    // Blit resources (SDL_GPU_BlitCommon): the shaders and a linear and a nearest clamping sampler.
    SDL_GPUShaderCreateInfo si;
    SDL_zero(si);
    si.format = SDL_GPU_SHADERFORMAT_PRIVATE;
    si.entrypoint = "main";
    si.stage = SDL_GPU_SHADERSTAGE_VERTEX;
    si.code = blit_vert_dksh;
    si.code_size = sizeof(blit_vert_dksh);
    r->blit_vs = DK3D_CreateShader((SDL_GPURenderer *)r, &si);
    si.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
    si.num_samplers = 1;
    si.num_uniform_buffers = 1;
    si.code = blit_2d_frag_dksh;
    si.code_size = sizeof(blit_2d_frag_dksh);
    r->blit_2d = DK3D_CreateShader((SDL_GPURenderer *)r, &si);
    si.code = blit_2darray_frag_dksh;
    si.code_size = sizeof(blit_2darray_frag_dksh);
    r->blit_2darray = DK3D_CreateShader((SDL_GPURenderer *)r, &si);
    SDL_GPUSamplerCreateInfo smp;
    SDL_zero(smp);
    smp.address_mode_u = smp.address_mode_v = smp.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    smp.max_lod = 1000.0f;
    smp.min_filter = smp.mag_filter = SDL_GPU_FILTER_LINEAR;
    r->blit_linear = DK3D_CreateSampler((SDL_GPURenderer *)r, &smp);
    smp.min_filter = smp.mag_filter = SDL_GPU_FILTER_NEAREST;
    r->blit_nearest = DK3D_CreateSampler((SDL_GPURenderer *)r, &smp);
    if (!r->blit_vs || !r->blit_2d || !r->blit_2darray ||!r->blit_linear || !r->blit_nearest) {
        SDL_LogError(SDL_LOG_CATEGORY_GPU, "deko3d: blit resources: %s", SDL_GetError());
    }
    return result;
}

SDL_GPUBootstrap PrivateGPUDriver = {
    "deko3d",
    DK3D_PrepareDriver,
    DK3D_CreateDevice
};

#endif // SDL_GPU_PRIVATE
