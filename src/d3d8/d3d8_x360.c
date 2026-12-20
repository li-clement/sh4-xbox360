/* Direct3D 8 on Xbox 360 Xenos (xenosworks/xsdk):
 * 完整实现 IDirect3D8 / IDirect3DDevice8 / 纹理上传（含原生 B8G8R8A8 与 DXT1/3/5）/
 * CPU vs_1_1 顶点求值 + Xenos 通用 VS/PS 硬件光栅化 + 双缓冲写合并顶点/索引环形缓冲 +
 * eDRAM Resolve 与 VdSwap 呈现管线（兼容实机与 macXenos）。 */
#ifdef __XBOX360__
#include "../runtime/rt.h"
#include "../game/cheats.h"
#include "sh4-x360_shaders.h"
#include <xsdk/gpu.h>
#include <xsdk/kernel.h>
#include <xsdk/present.h>
#include <xsdk/shader.h>
#include <xsdk/texture.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

extern uint32_t rt_res_w, rt_res_h;
extern float sh4_get_hud_scale(void);

enum {
    D3DERR_INVALIDCALL = 0x8876086Cu,
    D3DERR_NOTAVAILABLE = 0x8876086Au,
    D3DERR_NOTFOUND = 0x88760870u,
    E_NOINTERFACE = 0x80004002u,
};

/* D3DFORMAT */
enum {
    FMT_R8G8B8 = 20, FMT_A8R8G8B8 = 21, FMT_X8R8G8B8 = 22, FMT_R5G6B5 = 23, FMT_X1R5G5B5 = 24,
    FMT_A1R5G5B5 = 25, FMT_A4R4G4B4 = 26, FMT_A8 = 28, FMT_X4R4G4B4 = 30, FMT_P8 = 41, FMT_L8 = 50,
    FMT_A8L8 = 51, FMT_A4L4 = 52, FMT_V8U8 = 60, FMT_D16_LOCKABLE = 70, FMT_D32 = 71, FMT_D15S1 = 73,
    FMT_D24S8 = 75, FMT_D24X8 = 77, FMT_D24X4S4 = 79, FMT_D16 = 80, FMT_VERTEXDATA = 100, FMT_INDEX16 = 101,
    FMT_INDEX32 = 102,
    FMT_DXT1 = 0x31545844, FMT_DXT2 = 0x32545844, FMT_DXT3 = 0x33545844,
    FMT_DXT4 = 0x34545844, FMT_DXT5 = 0x35545844,
};

enum { RES_TEXTURE = 1, RES_CUBE, RES_SURFACE, RES_VB, RES_IB };
#define RS_COUNT 256
#define TSS_COUNT 32
#define MAX_STAGES 8
#define MAX_RES (1u << 16)

typedef struct XRes {
    int kind;
    uint32_t obj;
    int refs;
    uint32_t fmt, usage, pool;
    uint32_t w, h, levels;
    uint32_t pitch, size;
    uint32_t mem;           /* 访客影子内存 */
    int mem_shared;
    int dirty;
    uint32_t pal_gen;
    uint32_t last_used_frame;
    int is_rt, is_depth;
    struct XRes *parent;
    int level, face;
    uint32_t surf[6][14];
    /* Xenos GPU 纹理对象 */
    XsdkTexture gpu_tex;
    int gpu_ready;
    /* GPU 静态顶点/索引缓冲缓存（避免每帧 CPU 拷贝与刚体光照计算） */
    uint32_t gpu_buf_off;
    uint32_t gpu_buf_size;
    uint32_t gpu_buf_stride;
    uint32_t gpu_buf_sig;
    uint32_t gpu_buf_nverts;
    uint8_t  gpu_buf_valid;
    uint8_t  gpu_buf_dynamic;
    uint16_t lock_count;
} XRes;

typedef struct {
    float f[4];
} __attribute__((aligned(16))) Vec4;

typedef struct {
    float vsc[96][4] __attribute__((aligned(16)));
    float psc[8][4] __attribute__((aligned(16)));
    uint32_t obj;
    uint32_t rs[RS_COUNT];
    uint32_t tss[MAX_STAGES][TSS_COUNT];
    float world[4][16], view[16], proj[16], texm[MAX_STAGES][16];
    float vp_x, vp_y, vp_w, vp_h, vp_minz, vp_maxz;
    uint32_t tex[MAX_STAGES];
    uint32_t stream[16], stride[16];
    uint32_t ib, base_vertex;
    uint32_t vs, ps;
    uint32_t rt, ds, backbuffer, autodepth;
    uint32_t bb_w, bb_h;
    uint32_t palette[256][256];
    uint32_t cur_palette;
    uint32_t pal_gen;
    float material[17];
    uint32_t light_raw[8][26];
    int light_on[8];
} XDev;

static uint32_t d3d_obj;
static XDev *xdev;
static XRes *res_table[MAX_RES];
static XRes *video_texs[8];
static uint32_t next_res_slot = 1;
static uint32_t vt_tex, vt_cube, vt_surf, vt_vb, vt_ib;

void d3d8_mark_video_textures_dirty(void) {
    for (int i = 0; i < 8; i++)
        if (video_texs[i]) video_texs[i]->dirty = 1;
}

/* ---- 顶点着色器结构 ---- */
typedef struct {
    int stream, off, type;
} XVsIn;

typedef struct {
    uint8_t op, n_src, dst_slot, dst_mask; /* dst_slot: 0..11=r, 12=oPos, 13=oD0, 14=oT0, 15=a0 */
    uint8_t src_type[3], src_swz[3], src_mode[3], src_rel[3];
    uint16_t src_idx[3];
} XVsInst;

typedef struct {
    int used, has_func, has_consts;
    XVsIn in[16];
    uint8_t active_regs[16];
    int n_active_in;
    int max_r;
    int max_c;
    float consts[96][4];
    uint8_t const_set[96];
    XVsInst *insts;
    int n_insts;
    int pos_off, pos_type;
    int diff_off;
    int tex_off;
    uint8_t fast_kind;   /* 0=interp, 1=VS_FAST_MVP, 2=VS_FAST_OPOS, 3=VS_FAST_SKIN_LIT, 4=VS_FAST_RIGID_LIT, 5=VS_FAST_SKIN_UNLIT */
    uint8_t has_rel;
    uint8_t skin_bones, skin_pts, skin_rim;
    uint8_t rigid_dirs, rigid_pts, rigid_tail;
    int8_t pos_reg;
    int8_t mvp_base;
    int8_t col_kind;     /* 0=white(1,1,1,1), 1=v[col_reg], 2=c[col_reg] */
    int8_t col_reg;
    int8_t tex_kind;     /* 0=zero(0,0,0,1), 1=v[tex_reg], 2=c[tex_reg] */
    int8_t tex_reg;
    int16_t opos_inst;
    uint32_t prof_verts;
    uint32_t prof_draws;
} XVS;

static XVS vs_table[1024];
#define VS_BASE 0xF0000001u

static XVS *vs_of(uint32_t h) {
    return (h >= VS_BASE && h - VS_BASE < 1024 && vs_table[h - VS_BASE].used) ? &vs_table[h - VS_BASE] : NULL;
}

/* 像素着色器分类（识别 SH4 玻璃/反光/窗口半透明覆盖层使用的 c0.w 常量透明着色器） */
enum { PS_DEFAULT = 0, PS_CONST_ALPHA = 1, PS_MUL_CONST_ALPHA = 2 };
static uint8_t ps_kind[256];
static uint32_t ps_seq = 1;

/* ---- Xenos GPU 全局状态 ---- */
typedef struct {
    float x, y, z, w;
    float r, g, b, a;
    float u, v;
} X360Vtx;

static const XsdkVertexElement x360_vtx_layout[] = {
    { .usage = XSDK_USAGE_POSITION, .format = XSDK_VERTEX_FLOAT4, .offset_bytes = 0 },
    { .usage = XSDK_USAGE_COLOR,    .format = XSDK_VERTEX_FLOAT4, .offset_bytes = 16 },
    { .usage = XSDK_USAGE_TEXCOORD, .format = XSDK_VERTEX_FLOAT2, .offset_bytes = 32 },
};

/* GPU 常驻刚体顶点格式（48 字节，供 sh4_x360_rigid.vert 硬件变换+光照） */
typedef struct {
    float x, y, z;
    float r, g, b, a;
    float u, v;
    float nx, ny, nz;
} X360RigidVtx;

static const XsdkVertexElement x360_rigid_layout[] = {
    { .usage = XSDK_USAGE_POSITION, .usage_index = 0, .format = XSDK_VERTEX_FLOAT3, .offset_bytes = 0 },
    { .usage = XSDK_USAGE_COLOR,    .usage_index = 0, .format = XSDK_VERTEX_FLOAT4, .offset_bytes = 12 },
    { .usage = XSDK_USAGE_TEXCOORD, .usage_index = 0, .format = XSDK_VERTEX_FLOAT2, .offset_bytes = 28 },
    { .usage = XSDK_USAGE_TEXCOORD, .usage_index = 1, .format = XSDK_VERTEX_FLOAT3, .offset_bytes = 36 },
};

typedef struct {
    float mvp[16];
    float amb[4];
    float ddir[3][4];
    float dcol[3][4];
    float ppos[4][4];
    float pcol[4][4];
    float patt[4][4];
    float tail_mul[4];
    float lw_ctrl[4];
    float col_fix[4];
    float col_mask[4];
} X360RigidPC;

static int xenos_ready = 0;
static int xenos_headless = 0;
static int emu_present = 0;
static volatile uint32_t *emu_fb[2];
static uint32_t emu_fb_addr[2];
static uint32_t emu_fb_idx = 0;
/* xsdk 内部导出的 VdSwap 与 band resolve 封装 */
extern bool xsdk_gpu_swap(volatile const uint32_t *front_buffer, uint32_t width, uint32_t height, void *shown);
extern void xsdk_gpu_resolve_band(uint32_t target, const XsdkTexture *texture, const float clear_rgba[4],
                                  uint32_t top, uint32_t rows, bool clear_color, bool clear_depth);
static uint32_t disp_w = 1280, disp_h = 720;
static uint32_t cur_rt_w = 1280, cur_rt_h = 720;
static uint32_t log_rt_w = 1280, log_rt_h = 720;
static int cur_rt_no_depth = 0;
static int target_bound = 0;
static int rt_dirty = 0;
static int bb_dirty_in_edram = 0;
static int bb_saved = 0;
static int bb_backup_ready = 0;
static int dbg_draw_extra_frame = -1;
static uint32_t last_clear_argb = 0xFF000000u;

static XsdkShader sh_vs, sh_vs_rigid, sh_ps;
static int sh_vs_rigid_ready = 0;
static XsdkTexture white_tex;
static XsdkTexture bb_backup_tex;
static XsdkSamplerState point_clamp_sampler;

/* 双缓冲 GPU 顶点/索引环形缓冲（2 × 6 MB，每帧按 fence 同步切换，零停顿） */
#define XENOS_SCRATCH_HALF (6u << 20)
static volatile uint32_t *scratch_mem[2];
static uint32_t scratch_addr[2];
static uint32_t scratch_pos = 0;
static uint32_t cur_bank = 0;
static uint32_t bank_fence[2];

/* 静态 GPU 顶点/索引缓冲池（24 MB，切场景满时等待 GPU 空闲并整体回收） */
#define XENOS_STATIC_POOL_SIZE (24u << 20)
static volatile uint32_t *static_pool_mem = NULL;
static uint32_t static_pool_addr = 0;
static uint32_t static_pool_cap = 0;
static uint32_t static_pool_pos = 0;
static uint32_t frame_gpu_rigid_draws = 0, frame_gpu_rigid_verts = 0;

static uint16_t gamma_ramp[3][256];
static float gamma_boost = 0.0f;

/* 状态缓存：避免每帧数百次 draw 中重复下发相同的 PM4 状态包 */
typedef struct {
    uint8_t shaders_bound;
    uint8_t vp_valid, depth_valid, blend_valid, raster_valid, mvp_valid, ps_params_valid, tex_valid;
    float vpx, vpy, vpw, vph, zmin, zmax;
    XsdkDepthStencilState depth;
    XsdkBlendState blend;
    XsdkRasterState raster;
    float mvp[16];
    float ps_params[4];
    uint32_t tex_addr;
    uint32_t tex_fetch0, tex_fetch3, tex_fetch4;
    uint32_t samp_u, samp_v, samp_filter;
} XenosCache;
static XenosCache xcache;
static inline void xcache_invalidate(void) { memset(&xcache, 0, sizeof xcache); }

/* 延迟释放 GPU 纹理队列：等该帧 bank_fence 完成后再释放显存 */
#define TEX_FREE_CAP 256
static XsdkTexture pending_tex_free[2][TEX_FREE_CAP];
static int pending_tex_free_n[2];

static int frame_draws;
static uint32_t frame_vs_verts, frame_vs_fast_verts, frame_tex_uploads, frame_scratch_wraps;
static uint64_t frame_vs_insts;

/* 索引绘制顶点压缩表 */
static uint16_t vtx_gen[65536];
static uint16_t vtx_remap[65536];
static uint16_t vtx_src_list[65536];
static uint16_t remap_ib16[65536];
static uint16_t cur_vtx_gen;

static void drain_tex_free_bank(uint32_t bank) {
    bank &= 1u;
    int n = pending_tex_free_n[bank];
    for (int i = 0; i < n; i++) {
        xsdk_texture_free(&pending_tex_free[bank][i]);
    }
    pending_tex_free_n[bank] = 0;
}

static void defer_tex_free(const XsdkTexture *tex) {
    if (!tex || !tex->texels) return;
    uint32_t bank = cur_bank & 1u;
    if (pending_tex_free_n[bank] >= TEX_FREE_CAP) {
        if (xenos_ready) xsdk_gpu_wait(xsdk_gpu_fence(), 2000);
        drain_tex_free_bank(0);
        drain_tex_free_bank(1);
    }
    pending_tex_free[bank][pending_tex_free_n[bank]++] = *tex;
}

/* 使用 volatile 32-bit 存储写入写合并 GPU 内存并失效 GPU 缓存 */
static void write_gpu_words(volatile uint32_t *dst, const void *src, uint32_t size_bytes) {
    const uint8_t *s = (const uint8_t *)src;
    uint32_t words = (size_bytes + 3u) >> 2;
    uint32_t full = size_bytes >> 2;
    for (uint32_t i = 0; i < full; i++) {
        uint32_t w;
        memcpy(&w, s + i * 4u, 4);
        dst[i] = w;
    }
    if (size_bytes & 3u) {
        uint32_t tail = 0;
        memcpy(&tail, s + full * 4u, size_bytes & 3u);
        dst[full] = tail;
    }
    xsdk_gpu_invalidate(xsdk_gpu_address(dst), words * 4u);
}

static volatile uint32_t *xenos_scratch_alloc(uint32_t bytes, uint32_t *out_addr) {
    bytes = (bytes + 15u) & ~15u;
    if (!bytes) bytes = 16u;
    if (scratch_pos + bytes > XENOS_SCRATCH_HALF) {
        xsdk_gpu_wait(xsdk_gpu_fence(), 2000);
        scratch_pos = 0;
        frame_scratch_wraps++;
    }
    uint32_t bank = cur_bank & 1u;
    volatile uint32_t *p = scratch_mem[bank] + (scratch_pos >> 2);
    *out_addr = scratch_addr[bank] + scratch_pos;
    scratch_pos += bytes;
    return p;
}

static volatile uint32_t *static_pool_alloc(uint32_t bytes, uint32_t *out_off) {
    bytes = (bytes + 15u) & ~15u;
    if (!bytes) bytes = 16u;
    if (!static_pool_mem || bytes > static_pool_cap) return NULL;
    if (static_pool_pos + bytes > static_pool_cap) {
        xsdk_gpu_wait(xsdk_gpu_fence(), 2000);
        for (uint32_t i = 0; i < MAX_RES; i++) {
            if (res_table[i]) res_table[i]->gpu_buf_valid = 0;
        }
        static_pool_pos = 0;
    }
    uint32_t off = static_pool_pos;
    static_pool_pos += bytes;
    *out_off = off;
    return static_pool_mem + (off >> 2);
}

static void xenos_init_once(void) {
    if (xenos_ready || xenos_headless) return;
    NTSTATUS st = xsdk_gpu_open();
    if (!NT_SUCCESS(st)) {
        rt_log("x360 xenos: xsdk_gpu_open failed 0x%08X -> falling back to headless", (unsigned)st);
        xenos_headless = 1;
        return;
    }
    st = xsdk_shader_load(&sh_vs, sh4_x360_vert.container, sh4_x360_vert.container_bytes);
    if (NT_SUCCESS(st))
        st = xsdk_shader_load(&sh_ps, sh4_x360_frag.container, sh4_x360_frag.container_bytes);
    if (NT_SUCCESS(st))
        st = xsdk_shader_set_vertex_layout(
            &sh_vs, x360_vtx_layout,
            (uint32_t)(sizeof x360_vtx_layout / sizeof x360_vtx_layout[0]),
            (const uint32_t[]){ (uint32_t)sizeof(X360Vtx) });
    if (!NT_SUCCESS(st)) {
        rt_log("x360 xenos: shader load/layout failed 0x%08X -> headless", (unsigned)st);
        xsdk_gpu_close();
        xenos_headless = 1;
        return;
    }
    if (NT_SUCCESS(xsdk_shader_load(&sh_vs_rigid, sh4_x360_rigid_vert.container, sh4_x360_rigid_vert.container_bytes)) &&
        NT_SUCCESS(xsdk_shader_set_vertex_layout(
            &sh_vs_rigid, x360_rigid_layout,
            (uint32_t)(sizeof x360_rigid_layout / sizeof x360_rigid_layout[0]),
            (const uint32_t[]){ (uint32_t)sizeof(X360RigidVtx) }))) {
        sh_vs_rigid_ready = 1;
    } else {
        rt_log("x360 xenos: rigid shader init failed -> CPU fallback");
    }
    static_pool_mem = xsdk_gpu_alloc(XENOS_STATIC_POOL_SIZE);
    if (static_pool_mem) {
        static_pool_addr = xsdk_gpu_address(static_pool_mem);
        static_pool_cap = XENOS_STATIC_POOL_SIZE;
    } else {
        static_pool_mem = xsdk_gpu_alloc(12u << 20);
        if (static_pool_mem) {
            static_pool_addr = xsdk_gpu_address(static_pool_mem);
            static_pool_cap = 12u << 20;
        }
    }

    st = xsdk_texture_create(&white_tex, XSDK_FORMAT_A8R8G8B8, 1, 1, 1, false);
    if (NT_SUCCESS(st)) {
        uint32_t white_px = 0xFFFFFFFFu;
        xsdk_texture_upload(&white_tex, 0, &white_px, 4);
        xsdk_gpu_invalidate(white_tex.address, white_tex.size_bytes);
    }
    const XsdkSampler psamp = {
        .mag_filter = XSDK_FILTER_POINT,
        .min_filter = XSDK_FILTER_POINT,
        .mip_filter = XSDK_FILTER_POINT,
        .address_u = XSDK_ADDRESS_CLAMP,
        .address_v = XSDK_ADDRESS_CLAMP,
    };
    xsdk_texture_sampler_state(&point_clamp_sampler, &psamp);

    for (int i = 0; i < 2; i++) {
        scratch_mem[i] = xsdk_gpu_alloc(XENOS_SCRATCH_HALF);
        if (!scratch_mem[i]) {
            rt_log("x360 xenos: scratch alloc failed -> headless");
            xsdk_gpu_close();
            xenos_headless = 1;
            return;
        }
        scratch_addr[i] = xsdk_gpu_address(scratch_mem[i]);
        bank_fence[i] = 0;
    }

    uint32_t pw = 0, ph = 0;
    st = xsdk_present_open(XSDK_DISPLAY_720P, 3, 1, &pw, &ph);
    if (!NT_SUCCESS(st)) {
        /* Xenia / macXenos 无硬件显示控制器，xsdk_display_open 会超时或返回不支持；回退到直接 VdSwap 呈递 */
        uint32_t fb_bytes = xsdk_gpu_resolve_bytes(1280, 720);
        emu_fb[0] = xsdk_gpu_alloc(fb_bytes);
        emu_fb[1] = xsdk_gpu_alloc(fb_bytes);
        if (emu_fb[0] && emu_fb[1]) {
            emu_fb_addr[0] = xsdk_gpu_address(emu_fb[0]);
            emu_fb_addr[1] = xsdk_gpu_address(emu_fb[1]);
            emu_present = 1;
            pw = 1280;
            ph = 720;
            rt_log("x360 xenos: xsdk_present_open=0x%08X -> fallback VdSwap 1280x720", (unsigned)st);
        } else {
            if (emu_fb[0]) xsdk_gpu_free(emu_fb[0]);
            if (emu_fb[1]) xsdk_gpu_free(emu_fb[1]);
            emu_fb[0] = emu_fb[1] = NULL;
            rt_log("x360 xenos: xsdk_present_open failed 0x%08X -> headless", (unsigned)st);
            xsdk_gpu_close();
            xenos_headless = 1;
            return;
        }
    }
    disp_w = pw ? pw : 1280;
    disp_h = ph ? ph : 720;
    cur_rt_w = log_rt_w = disp_w;
    cur_rt_h = log_rt_h = disp_h;
    bb_backup_ready = NT_SUCCESS(xsdk_texture_create(&bb_backup_tex, XSDK_FORMAT_A8R8G8B8, disp_w, disp_h, 1, true)) ? 1 : 0;

    for (int i = 0; i < 256; i++) {
        uint16_t v = (uint16_t)(i * 257);
        gamma_ramp[0][i] = gamma_ramp[1][i] = gamma_ramp[2][i] = v;
    }

    xenos_ready = 1;
    target_bound = 0;
    rt_dirty = 0;
    bb_dirty_in_edram = 0;
    bb_saved = 0;
    xcache_invalidate();
    rt_log("x360 xenos: initialized %ux%u scratch0=%08X scratch1=%08X bb_bak=%d",
           disp_w, disp_h, scratch_addr[0], scratch_addr[1], bb_backup_ready);
}

static XRes *res_of(uint32_t obj);
static void xenos_blit_tex(const XsdkTexture *tex, uint32_t x, uint32_t y, uint32_t w, uint32_t h);

static int xenos_rt_clobbers_bb(const XRes *rtp) {
    if (!rtp) return 0;
    uint32_t w = rtp->gpu_tex.pitch ? rtp->gpu_tex.pitch : rtp->w;
    uint32_t h = rtp->gpu_tex.height ? rtp->gpu_tex.height : rtp->h;
    if (!w) w = disp_w;
    if (!h) h = disp_h;
    uint32_t rt_tiles = xsdk_gpu_target_tiles(w, h);
    while (h > 32u && rt_tiles > XSDK_EDRAM_TILES) {
        h = (h > disp_h) ? disp_h : (h >> 1);
        rt_tiles = xsdk_gpu_target_tiles(w, h);
    }
    uint32_t bb_tiles = xsdk_gpu_target_tiles(disp_w, disp_h);
    return (bb_tiles * 2u + rt_tiles > XSDK_EDRAM_TILES) ? 1 : 0;
}

static void xenos_restore_bb_if_saved(void) {
    if (!bb_saved || !bb_backup_ready || !xenos_ready) return;
    bb_saved = 0;
    xenos_blit_tex(&bb_backup_tex, 0, 0, disp_w, disp_h);
    bb_dirty_in_edram = 1;
    static int dbg_bbr = 0;
    if (dbg_bbr < 10) {
        dbg_bbr++;
        rt_log("DBG BB_RESTORE#%d f=%d", dbg_bbr, rt_frame);
    }
}

static void xenos_ensure_target(void) {
    if (!xenos_ready || target_bound) return;
    XRes *rt = xdev ? res_of(xdev->rt) : NULL;
    XRes *rtp = (rt && rt->parent && rt->parent->gpu_ready) ? rt->parent : NULL;
    cur_rt_no_depth = 0;
    if (rtp) {
        uint32_t w = rtp->gpu_tex.pitch ? rtp->gpu_tex.pitch : rtp->w;
        uint32_t h = rtp->gpu_tex.height ? rtp->gpu_tex.height : rtp->h;
        if (!w) w = disp_w;
        if (!h) h = disp_h;
        uint32_t rt_tiles = xsdk_gpu_target_tiles(w, h);
        while (h > 32u && rt_tiles > XSDK_EDRAM_TILES) {
            h = (h > disp_h) ? disp_h : (h >> 1);
            rt_tiles = xsdk_gpu_target_tiles(w, h);
        }
        uint32_t gw = rtp->gpu_tex.width ? rtp->gpu_tex.width : w;
        cur_rt_w = (gw <= w) ? gw : w;
        cur_rt_h = h;
        log_rt_w = rtp->w ? rtp->w : cur_rt_w;
        log_rt_h = rtp->h ? rtp->h : cur_rt_h;
        uint32_t bb_tiles = xsdk_gpu_target_tiles(disp_w, disp_h);
        int mode = 0;
        if (bb_tiles * 2u + rt_tiles * 2u <= XSDK_EDRAM_TILES) {
            xsdk_gpu_set_target_at(w, h, bb_tiles * 2u, bb_tiles * 2u + rt_tiles);
            mode = 1;
        } else if (bb_tiles * 2u + rt_tiles <= XSDK_EDRAM_TILES) {
            xsdk_gpu_set_target_at(w, h, bb_tiles * 2u, 0);
            mode = 2;
        } else if (rt_tiles * 2u <= XSDK_EDRAM_TILES) {
            xsdk_gpu_set_target(w, h);
            mode = 3;
        } else {
            xsdk_gpu_set_target_at(w, h, 0, 0);
            cur_rt_no_depth = 1;
            mode = 4;
        }
        static int dbg_lrt = 0;
        if (rt_tiles > 304u && dbg_lrt < 12) {
            dbg_lrt++;
            rt_log("DBG LARGE_RT#%d f=%d tex=%08X orig=%ux%u surf=%ux%u tiles=%u mode=%d",
                   dbg_lrt, rt_frame, rtp->gpu_tex.address, rtp->w, rtp->h, w, h, rt_tiles, mode);
        }
    } else {
        cur_rt_w = log_rt_w = disp_w;
        cur_rt_h = log_rt_h = disp_h;
        xsdk_gpu_set_target(disp_w, disp_h);
    }
    target_bound = 1;
    xcache_invalidate();
    if (!rtp && bb_saved) xenos_restore_bb_if_saved();
}

static void xenos_ensure_shaders(void) {
    if (xcache.shaders_bound == 1) return;
    xsdk_gpu_set_shaders(&sh_vs, &sh_ps);
    xsdk_built_shader_set_literals(&sh4_x360_vert);
    xsdk_built_shader_set_literals(&sh4_x360_frag);
    xcache.shaders_bound = 1;
    xcache.mvp_valid = 0;
}

static void xenos_ensure_rigid_shaders(void) {
    if (xcache.shaders_bound == 2) return;
    xsdk_gpu_set_shaders(&sh_vs_rigid, &sh_ps);
    xsdk_built_shader_set_literals(&sh4_x360_rigid_vert);
    xsdk_built_shader_set_literals(&sh4_x360_frag);
    xcache.shaders_bound = 2;
    xcache.mvp_valid = 0;
}

static void xenos_flush_offscreen_rt(void) {
    if (!xenos_ready || !target_bound || !rt_dirty || !xdev) return;
    XRes *rt = res_of(xdev->rt);
    XRes *rtp = (rt && rt->parent && (rt->parent->usage & 1) && rt->parent->gpu_ready) ? rt->parent : NULL;
    if (rtp) {
        static int dbg_fl = 0;
        if (dbg_fl < 10) {
            dbg_fl++;
            rt_log("DBG FLUSH_RT#%d f=%d tex=%08X %ux%u (surf_h=%u)",
                   dbg_fl, rt_frame, rtp->gpu_tex.address, rtp->w, rtp->h, cur_rt_h);
        }
        if (cur_rt_h < rtp->gpu_tex.height) {
            static const float zero_rgba[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            xsdk_gpu_resolve_band(0, &rtp->gpu_tex, zero_rgba, 0, cur_rt_h, false, false);
        } else {
            xsdk_gpu_set_resolve_clears(false, false);
            xsdk_gpu_resolve_texture(&rtp->gpu_tex, 0);
            xsdk_gpu_set_resolve_clears(true, true);
        }
        target_bound = 0;
        xcache_invalidate();
    }
    rt_dirty = 0;
}

/* ---- 格式与资源辅助 ---- */
static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float clamp01(float x) { return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x); }

static inline uint16_t rd_u16le(const uint8_t *p) {
    uint16_t v; memcpy(&v, p, 2);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    v = __builtin_bswap16(v);
#endif
    return v;
}
static inline uint32_t rd_u32le(const uint8_t *p) {
    uint32_t v; memcpy(&v, p, 4);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    v = __builtin_bswap32(v);
#endif
    return v;
}
static inline float rd_f32le(const uint8_t *p) {
    uint32_t u = rd_u32le(p);
    float f; memcpy(&f, &u, 4);
    return f;
}

static void fmt_metrics(uint32_t fmt, int *bpp, int *block) {
    *bpp = 4; *block = 0;
    switch (fmt) {
    case FMT_A8R8G8B8: case FMT_X8R8G8B8: case FMT_D24S8: case FMT_D24X8: case FMT_D24X4S4: case FMT_D32:
        *bpp = 4; break;
    case FMT_R5G6B5: case FMT_X1R5G5B5: case FMT_A1R5G5B5: case FMT_A4R4G4B4: case FMT_X4R4G4B4:
    case FMT_A8L8: case FMT_V8U8: case FMT_D16: case FMT_D16_LOCKABLE: case FMT_D15S1:
        *bpp = 2; break;
    case FMT_A8: case FMT_L8: case FMT_P8:
        *bpp = 1; break;
    case FMT_DXT1:
        *bpp = 0; *block = 8; break;
    case FMT_DXT2: case FMT_DXT3: case FMT_DXT4: case FMT_DXT5:
        *bpp = 0; *block = 16; break;
    default:
        *bpp = 4; break;
    }
}

static int is_depth_fmt(uint32_t f) { return f >= FMT_D16_LOCKABLE && f <= FMT_D16; }

static void level_size(uint32_t fmt, uint32_t w, uint32_t h, uint32_t *pitch, uint32_t *size) {
    int bpp, block;
    fmt_metrics(fmt, &bpp, &block);
    if (block) {
        *pitch = ((w + 3) / 4) * (uint32_t)block;
        *size = *pitch * ((h + 3) / 4);
    } else {
        *pitch = w * (uint32_t)bpp;
        *size = *pitch * h;
    }
    if (*size == 0) *size = 16;
}

static uint32_t xsdk_fmt_for_d3d(uint32_t fmt) {
    switch (fmt) {
    case FMT_A8R8G8B8: case FMT_X8R8G8B8: return XSDK_FORMAT_B8G8R8A8;
    case FMT_P8:                          return XSDK_FORMAT_A8R8G8B8;
    case FMT_R5G6B5:                      return XSDK_FORMAT_R5G6B5;
    case FMT_A1R5G5B5: case FMT_X1R5G5B5: return XSDK_FORMAT_A1R5G5B5;
    case FMT_A4R4G4B4: case FMT_X4R4G4B4: return XSDK_FORMAT_A4R4G4B4;
    case FMT_L8: case FMT_A8:             return XSDK_FORMAT_R8;
    case FMT_A8L8:                        return XSDK_FORMAT_R8G8;
    case FMT_DXT1:                        return XSDK_FORMAT_DXT1;
    case FMT_DXT2: case FMT_DXT3:         return XSDK_FORMAT_DXT3;
    case FMT_DXT4: case FMT_DXT5:         return XSDK_FORMAT_DXT5;
    default:                              return XSDK_FORMAT_B8G8R8A8;
    }
}

static void apply_base_swizzle(XsdkTexture *tex, uint32_t fmt) {
    switch (fmt) {
    case FMT_X8R8G8B8: case FMT_X1R5G5B5: case FMT_X4R4G4B4: {
        const uint32_t sw[4] = {XSDK_CHANNEL_RED, XSDK_CHANNEL_GREEN, XSDK_CHANNEL_BLUE, XSDK_CHANNEL_ONE};
        xsdk_texture_swizzle(tex, sw);
        break;
    }
    case FMT_L8: {
        const uint32_t sw[4] = {XSDK_CHANNEL_RED, XSDK_CHANNEL_RED, XSDK_CHANNEL_RED, XSDK_CHANNEL_ONE};
        xsdk_texture_swizzle(tex, sw);
        break;
    }
    case FMT_A8: {
        const uint32_t sw[4] = {XSDK_CHANNEL_ZERO, XSDK_CHANNEL_ZERO, XSDK_CHANNEL_ZERO, XSDK_CHANNEL_RED};
        xsdk_texture_swizzle(tex, sw);
        break;
    }
    case FMT_A8L8: {
        const uint32_t sw[4] = {XSDK_CHANNEL_RED, XSDK_CHANNEL_RED, XSDK_CHANNEL_RED, XSDK_CHANNEL_GREEN};
        xsdk_texture_swizzle(tex, sw);
        break;
    }
    default:
        break;
    }
}

static XRes *res_of(uint32_t obj) {
    if (!obj) return NULL;
    uint32_t slot = MEM32(obj + 4);
    XRes *r = slot < MAX_RES ? res_table[slot] : NULL;
    return (r && r->obj == obj) ? r : NULL;
}

static XRes *new_res(int kind, uint32_t vtable) {
    uint32_t slot = 0;
    for (uint32_t i = 0; i < MAX_RES && !slot; i++) {
        uint32_t s = (next_res_slot + i) & 0xFFFFu;
        if (s && !res_table[s]) slot = s;
    }
    if (!slot) rt_fatal("x360 d3d8: too many resources");
    next_res_slot = slot + 1;
    XRes *r = calloc(1, sizeof *r);
    r->kind = kind;
    r->refs = 1;
    r->obj = com_new(vtable, 16);
    MEM32_W(r->obj + 4, slot);
    res_table[slot] = r;
    return r;
}

static void free_res(XRes *r) {
    if (!r) return;
    for (int f = 0; f < 6; f++)
        for (int l = 0; l < 14; l++)
            if (r->surf[f][l]) {
                XRes *s = res_of(r->surf[f][l]);
                r->surf[f][l] = 0;
                if (s) free_res(s);
            }
    if (r->mem && !r->mem_shared) gfree(r->mem);
    if (r->gpu_ready && !r->parent) {
        defer_tex_free(&r->gpu_tex);
        r->gpu_ready = 0;
    }
    for (int i = 0; i < 8; i++)
        if (video_texs[i] == r) video_texs[i] = NULL;
    uint32_t slot = MEM32(r->obj + 4);
    if (slot < MAX_RES && res_table[slot] == r) res_table[slot] = NULL;
    gfree(r->obj);
    free(r);
}

static void res_addref(uint32_t obj) {
    XRes *r = res_of(obj);
    if (!r) return;
    if (r->parent) r = r->parent;
    r->refs++;
}

static void res_release(uint32_t obj) {
    XRes *r = res_of(obj);
    if (!r) return;
    if (r->parent) r = r->parent;
    if (--r->refs <= 0) free_res(r);
}

static uint32_t res_surface(uint32_t w, uint32_t h, uint32_t fmt, int is_rt, int is_depth) {
    XRes *r = new_res(RES_SURFACE, vt_surf);
    r->fmt = fmt;
    r->w = w ? w : 1;
    r->h = h ? h : 1;
    r->is_rt = is_rt;
    r->is_depth = is_depth || is_depth_fmt(fmt);
    level_size(fmt, r->w, r->h, &r->pitch, &r->size);
    /* >= 4 MB 的大 ImageSurface (如 4096x4096 = 64 MB) 延迟到 LockRect/CPU CopyRects 时再分配，避免空占并碎片化 256 MB 访客堆 */
    if (!r->is_rt && !r->is_depth && r->size < (4u << 20)) r->mem = galloc(r->size);
    return r->obj;
}

static uint32_t res_texture(uint32_t w, uint32_t h, uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool, int cube) {
    if (!w) w = 1;
    if (!h) h = 1;
    uint32_t max = 1;
    while ((w >> max) || (h >> max)) max++;
    if (!levels || levels > max) levels = max;
    if (levels > 14) levels = 14;
    XRes *t = new_res(cube ? RES_CUBE : RES_TEXTURE, cube ? vt_cube : vt_tex);
    t->fmt = fmt;
    t->usage = usage;
    t->pool = pool;
    t->w = w;
    t->h = h;
    t->levels = levels;
    t->is_rt = (usage & 1) != 0;
    t->is_depth = ((usage & 2) != 0) || is_depth_fmt(fmt);
    level_size(fmt, w, h, &t->pitch, &t->size);
    if (!t->is_rt && !t->is_depth) {
        t->mem = galloc(t->size);
        t->dirty = 1;
        if (w == 640 && h == 480 && (fmt == FMT_X8R8G8B8 || fmt == FMT_A8R8G8B8)) {
            for (int i = 0; i < 8; i++) {
                if (!video_texs[i]) { video_texs[i] = t; break; }
            }
        }
    } else if (t->is_rt && xenos_ready) {
        /* 超出 10MB EDRAM 的离屏 RT（如 SH4 的 4096x4096 抓屏纹理）等比缩放到屏幕分辨率，避免半截黑屏/杂色条纹 */
        uint32_t gw = w, gh = h;
        if (xsdk_gpu_target_tiles(gw, gh) > XSDK_EDRAM_TILES) {
            if (gw > disp_w) gw = disp_w;
            if (gh > disp_h) gh = disp_h;
            while (gh > 32u && xsdk_gpu_target_tiles(gw, gh) > XSDK_EDRAM_TILES) gh >>= 1;
        }
        if (NT_SUCCESS(xsdk_texture_create(&t->gpu_tex, XSDK_FORMAT_A8R8G8B8, gw, gh, 1, true))) {
            xsdk_texture_base_at_corner(&t->gpu_tex);
            t->gpu_ready = 1;
        }
    }
    return t->obj;
}

static uint32_t res_buffer(int kind, uint32_t size, uint32_t usage, uint32_t fmt_or_fvf, uint32_t pool) {
    XRes *b = new_res(kind, kind == RES_VB ? vt_vb : vt_ib);
    b->size = size ? size : 16;
    b->usage = usage;
    b->fmt = fmt_or_fvf;
    b->pool = pool;
    b->mem = galloc(b->size);
    return b->obj;
}

static XRes *tex_level_surf(XRes *t, uint32_t face, uint32_t l) {
    if (!t || face >= 6 || l >= 14) return NULL;
    if (!t->surf[face][l]) {
        uint32_t lw = t->w >> l; if (!lw) lw = 1;
        uint32_t lh = t->h >> l; if (!lh) lh = 1;
        XRes *sr;
        if (face == 0 && l == 0 && !t->is_rt && !t->is_depth) {
            sr = new_res(RES_SURFACE, vt_surf);
            sr->w = t->w; sr->h = t->h; sr->fmt = t->fmt;
            sr->pitch = t->pitch; sr->size = t->size; sr->mem = t->mem;
            sr->mem_shared = 1;
        } else {
            uint32_t s = res_surface(lw, lh, t->fmt, t->is_rt, t->is_depth);
            sr = res_of(s);
        }
        sr->parent = t; sr->face = (int)face; sr->level = (int)l;
        t->surf[face][l] = sr->obj;
    }
    return res_of(t->surf[face][l]);
}

static uint8_t *tex_stage_buf = NULL;
static uint32_t tex_stage_cap = 0;

static uint8_t *ensure_stage_buf(uint32_t bytes) {
    if (bytes <= tex_stage_cap && tex_stage_buf) return tex_stage_buf;
    uint8_t *nb = (uint8_t *)realloc(tex_stage_buf, bytes);
    if (!nb) return NULL;
    tex_stage_buf = nb;
    tex_stage_cap = bytes;
    return tex_stage_buf;
}

static int tex_upload_if_dirty(XRes *t) {
    if (!xenos_ready || !t || !t->mem) return 0;
    if (t->gpu_ready && !t->dirty && !(t->fmt == FMT_P8 && t->pal_gen != xdev->pal_gen)) return 0;

    uint32_t xfmt = xsdk_fmt_for_d3d(t->fmt);
    if (!t->gpu_ready) {
        NTSTATUS st = xsdk_texture_create(&t->gpu_tex, xfmt, t->w, t->h, 1, true);
        if (!NT_SUCCESS(st)) return 0;
        apply_base_swizzle(&t->gpu_tex, t->fmt);
        t->gpu_ready = 1;
    } else if (t->last_used_frame + 1u >= (uint32_t)rt_frame) {
        /* 防止 GPU 仍在采样该纹理时原地覆盖 */
        xsdk_gpu_wait(xsdk_gpu_fence(), 2000);
    }

    const uint8_t *src = (const uint8_t *)GPTR(t->mem);
    int bpp, block;
    fmt_metrics(t->fmt, &bpp, &block);

    if (t->fmt == FMT_A8R8G8B8 || t->fmt == FMT_X8R8G8B8 || t->fmt == FMT_L8 || t->fmt == FMT_A8 || t->fmt == FMT_A8L8) {
        /* 字节级格式（含 B8G8R8A8）与访客小端字节排布完全一致，零拷贝直传 */
        xsdk_texture_upload(&t->gpu_tex, 0, src, t->pitch);
    } else if (t->fmt == FMT_P8) {
        uint32_t row_bytes = t->w * 4u;
        uint32_t total = row_bytes * t->h;
        uint32_t *dst = (uint32_t *)ensure_stage_buf(total);
        if (!dst) return 0;
        const uint32_t *pal = xdev->palette[xdev->cur_palette & 0xFFu];
        for (uint32_t y = 0; y < t->h; y++) {
            const uint8_t *srow = src + y * t->pitch;
            uint32_t *drow = dst + y * t->w;
            for (uint32_t x = 0; x < t->w; x++) {
                uint32_t c = pal[srow[x]]; /* 访客 PALETTEENTRY (R,G,B,A 小端 u32) -> 0xAARRGGBB */
                drow[x] = 0xFF000000u | ((c & 0xFFu) << 16) | (c & 0xFF00u) | ((c >> 16) & 0xFFu);
            }
        }
        xsdk_texture_upload(&t->gpu_tex, 0, dst, row_bytes);
    } else if (block || bpp == 2) {
        /* 16-bit 像素与 DXT 16-bit word：访客为小端，需按 16-bit 翻转到 PPC 大端后再上传 */
        uint16_t *dst = (uint16_t *)ensure_stage_buf(t->size);
        if (!dst) return 0;
        const uint16_t *s16 = (const uint16_t *)src;
        uint32_t cnt = t->size >> 1;
        for (uint32_t i = 0; i < cnt; i++) dst[i] = __builtin_bswap16(s16[i]);
        xsdk_texture_upload(&t->gpu_tex, 0, dst, t->pitch);
    } else {
        xsdk_texture_upload(&t->gpu_tex, 0, src, t->pitch);
    }

    xsdk_gpu_invalidate(t->gpu_tex.address, t->gpu_tex.size_bytes);
    t->dirty = 0;
    t->pal_gen = xdev->pal_gen;
    frame_tex_uploads++;
    {
        static int dbg_tex_n = 0;
        if (dbg_tex_n < 15) {
            dbg_tex_n++;
            rt_log("DBG TEX#%d f=%d %ux%u d3dfmt=%u xfmt=%u addr=%08X f0=%08X f1=%08X f3=%08X src0=%08X",
                   dbg_tex_n, rt_frame, t->w, t->h, t->fmt, xfmt, t->gpu_tex.address,
                   t->gpu_tex.fetch[0], t->gpu_tex.fetch[1], t->gpu_tex.fetch[3], rd_u32le(src));
        }
    }
    return 1;
}

/* ---- Resource COM methods ---- */
#define XRES (res_of(THIS))

METHOD(r_QueryInterface, 3) { MEM32_W(ARG(2), THIS); return 0; }
METHOD(r_AddRef, 1) {
    XRes *r = XRES;
    if (!r) return 1;
    res_addref(THIS);
    return (uint32_t)(r->parent ? r->parent->refs : r->refs);
}
METHOD(r_Release, 1) {
    XRes *r = XRES;
    if (!r) return 0;
    XRes *top = r->parent ? r->parent : r;
    uint32_t left = top->refs > 0 ? (uint32_t)(top->refs - 1) : 0;
    res_release(THIS);
    return left;
}
METHOD(r_GetDevice, 2) { if (ARG(1)) MEM32_W(ARG(1), xdev ? xdev->obj : 0); return 0; }
METHOD(r_SetPrivateData, 5) { return 0; }
METHOD(r_GetPrivateData, 4) { return D3DERR_NOTAVAILABLE; }
METHOD(r_FreePrivateData, 2) { return 0; }
METHOD(r_SetPriority, 2) { return 0; }
METHOD(r_GetPriority, 1) { return 0; }
METHOD(r_PreLoad, 1) { return 0; }
METHOD(r_GetType, 1) {
    static const uint32_t type[] = {0, 3, 5, 1, 6, 7};
    XRes *r = XRES;
    return (r && r->kind >= 0 && r->kind < 6) ? type[r->kind] : 0;
}
METHOD(t_SetLOD, 2) { return 0; }
METHOD(t_GetLOD, 1) { return 0; }
METHOD(t_GetLevelCount, 1) { XRes *r = XRES; return r ? r->levels : 1; }

static void write_surface_desc(XRes *s, uint32_t d) {
    if (!s || !d) return;
    uint32_t usage = s->is_rt ? 1 : (s->is_depth ? 2 : 0);
    MEM32_W(d + 0, s->fmt);
    MEM32_W(d + 4, 1);  /* D3DRTYPE_SURFACE */
    MEM32_W(d + 8, usage);
    MEM32_W(d + 12, s->parent ? s->parent->pool : 0);
    MEM32_W(d + 16, s->size);
    MEM32_W(d + 20, 0);
    MEM32_W(d + 24, s->w);
    MEM32_W(d + 28, s->h);
}

static uint32_t rect_mem_off(const XRes *r, uint32_t rect_va) {
    if (!rect_va) return 0;
    int32_t rx = (int32_t)MEM32(rect_va + 0);
    int32_t ry = (int32_t)MEM32(rect_va + 4);
    if (rx < 0) rx = 0;
    if (ry < 0) ry = 0;
    int bpp, block;
    fmt_metrics(r->fmt, &bpp, &block);
    return block ? ((uint32_t)(ry / 4) * r->pitch + (uint32_t)(rx / 4) * (uint32_t)block)
                 : ((uint32_t)ry * r->pitch + (uint32_t)rx * (uint32_t)bpp);
}

static uint32_t lock_surface(XRes *s, uint32_t locked, uint32_t rect) {
    if (!s || !locked) return D3DERR_INVALIDCALL;
    if (!s->mem) {
        s->mem = galloc_try(s->size);
        if (!s->mem) {
            rt_log("x360 lock_surface: OOM %ux%u (%u bytes)", s->w, s->h, s->size);
            return 0x8876017Cu; /* D3DERR_OUTOFVIDEOMEMORY */
        }
        if (s->size >= (4u << 20)) {
            static int dbg_ll = 0;
            if (dbg_ll < 5) {
                dbg_ll++;
                rt_log("DBG LARGE_LOCK#%d f=%d %ux%u size=%u mem=%08X", dbg_ll, rt_frame, s->w, s->h, s->size, s->mem);
            }
        }
    }
    MEM32_W(locked + 0, s->pitch);
    MEM32_W(locked + 4, s->mem + rect_mem_off(s, rect));
    s->dirty = 1;
    if (s->parent && s->face == 0 && s->level == 0) s->parent->dirty = 1;
    return 0;
}

METHOD(t_GetLevelDesc, 3) {
    XRes *t = XRES;
    if (!t || !ARG(2)) return D3DERR_INVALIDCALL;
    uint32_t l = ARG(1), w = t->w >> l, h = t->h >> l;
    if (!w) w = 1; if (!h) h = 1;
    uint32_t p = 0, sz = 0;
    level_size(t->fmt, w, h, &p, &sz);
    uint32_t d[8] = {t->fmt, 1, t->usage, t->pool, sz, 0, w, h};
    for (int i = 0; i < 8; i++) MEM32_W(ARG(2) + (uint32_t)(4 * i), d[i]);
    return 0;
}
METHOD(t_GetSurfaceLevel, 3) {
    XRes *s = tex_level_surf(XRES, 0, ARG(1));
    if (!s) return D3DERR_INVALIDCALL;
    res_addref(s->obj);
    MEM32_W(ARG(2), s->obj);
    return 0;
}
METHOD(t_LockRect, 5) {
    XRes *t = XRES;
    uint32_t l = ARG(1);
    uint32_t rc = lock_surface(tex_level_surf(t, 0, l), ARG(2), ARG(3));
    if (rc == 0 && t && l == 0) t->dirty = 1;
    return rc;
}
METHOD(t_UnlockRect, 2) { XRes *t = XRES; if (t && ARG(1) == 0) t->dirty = 1; return 0; }
METHOD(t_AddDirtyRect, 2) { if (XRES) XRES->dirty = 1; return 0; }

METHOD(c_GetCubeMapSurface, 4) {
    XRes *s = tex_level_surf(XRES, ARG(1) % 6, ARG(2));
    if (!s) return D3DERR_INVALIDCALL;
    res_addref(s->obj);
    MEM32_W(ARG(3), s->obj);
    return 0;
}
METHOD(c_LockRect, 6) {
    XRes *t = XRES;
    uint32_t f = ARG(1) % 6, l = ARG(2);
    uint32_t rc = lock_surface(tex_level_surf(t, f, l), ARG(3), ARG(4));
    if (rc == 0 && t && f == 0 && l == 0) t->dirty = 1;
    return rc;
}
METHOD(c_UnlockRect, 3) { XRes *t = XRES; if (t && ARG(1) == 0 && ARG(2) == 0) t->dirty = 1; return 0; }
METHOD(c_AddDirtyRect, 3) { if (XRES) XRES->dirty = 1; return 0; }

METHOD(s_GetContainer, 3) {
    XRes *r = XRES;
    if (!r || !r->parent) return E_NOINTERFACE;
    res_addref(r->parent->obj);
    MEM32_W(ARG(2), r->parent->obj);
    return 0;
}
METHOD(s_GetDesc, 2) { write_surface_desc(XRES, ARG(1)); return 0; }
METHOD(s_LockRect, 4) { return lock_surface(XRES, ARG(1), ARG(2)); }
METHOD(s_UnlockRect, 1) {
    XRes *s = XRES;
    if (s) { s->dirty = 1; if (s->parent && s->face == 0 && s->level == 0) s->parent->dirty = 1; }
    return 0;
}

METHOD(b_Lock, 5) {
    XRes *b = XRES;
    if (!b || !ARG(3)) return D3DERR_INVALIDCALL;
    if (!(ARG(4) & 0x10u)) { /* 非 D3DLOCK_READONLY 时失效 GPU 静态缓冲缓存 */
        b->gpu_buf_valid = 0;
        if (b->lock_count < 0xFFFFu) b->lock_count++;
        if (b->lock_count > 3u) b->gpu_buf_dynamic = 1;
    }
    uint32_t off = ARG(1) < b->size ? ARG(1) : 0;
    MEM32_W(ARG(3), b->mem + off);
    return 0;
}
METHOD(b_Unlock, 1) { return 0; }
METHOD(vb_GetDesc, 2) {
    XRes *b = XRES;
    uint32_t d = ARG(1);
    if (!b || !d) return D3DERR_INVALIDCALL;
    MEM32_W(d + 0, FMT_VERTEXDATA);
    MEM32_W(d + 4, 6);
    MEM32_W(d + 8, b->usage);
    MEM32_W(d + 12, b->pool);
    MEM32_W(d + 16, b->size);
    MEM32_W(d + 20, b->fmt);
    return 0;
}
METHOD(ib_GetDesc, 2) {
    XRes *b = XRES;
    uint32_t d = ARG(1);
    if (!b || !d) return D3DERR_INVALIDCALL;
    MEM32_W(d + 0, b->fmt);
    MEM32_W(d + 4, 7);
    MEM32_W(d + 8, b->usage);
    MEM32_W(d + 12, b->pool);
    MEM32_W(d + 16, b->size);
    return 0;
}

#define RESOURCE_VT(i) \
    {i "::QueryInterface", r_QueryInterface}, {i "::AddRef", r_AddRef}, {i "::Release", r_Release}, \
    {i "::GetDevice", r_GetDevice}, {i "::SetPrivateData", r_SetPrivateData}, {i "::GetPrivateData", r_GetPrivateData}, \
    {i "::FreePrivateData", r_FreePrivateData}, {i "::SetPriority", r_SetPriority}, {i "::GetPriority", r_GetPriority}, \
    {i "::PreLoad", r_PreLoad}, {i "::GetType", r_GetType}

static const ComEntry tex_vt[] = {
    RESOURCE_VT("IDirect3DTexture8"),
    {"IDirect3DTexture8::SetLOD", t_SetLOD}, {"IDirect3DTexture8::GetLOD", t_GetLOD},
    {"IDirect3DTexture8::GetLevelCount", t_GetLevelCount}, {"IDirect3DTexture8::GetLevelDesc", t_GetLevelDesc},
    {"IDirect3DTexture8::GetSurfaceLevel", t_GetSurfaceLevel}, {"IDirect3DTexture8::LockRect", t_LockRect},
    {"IDirect3DTexture8::UnlockRect", t_UnlockRect}, {"IDirect3DTexture8::AddDirtyRect", t_AddDirtyRect},
};
static const ComEntry cube_vt[] = {
    RESOURCE_VT("IDirect3DCubeTexture8"),
    {"IDirect3DCubeTexture8::SetLOD", t_SetLOD}, {"IDirect3DCubeTexture8::GetLOD", t_GetLOD},
    {"IDirect3DCubeTexture8::GetLevelCount", t_GetLevelCount}, {"IDirect3DCubeTexture8::GetLevelDesc", t_GetLevelDesc},
    {"IDirect3DCubeTexture8::GetCubeMapSurface", c_GetCubeMapSurface}, {"IDirect3DCubeTexture8::LockRect", c_LockRect},
    {"IDirect3DCubeTexture8::UnlockRect", c_UnlockRect}, {"IDirect3DCubeTexture8::AddDirtyRect", c_AddDirtyRect},
};
static const ComEntry surf_vt[] = {
    {"IDirect3DSurface8::QueryInterface", r_QueryInterface}, {"IDirect3DSurface8::AddRef", r_AddRef},
    {"IDirect3DSurface8::Release", r_Release}, {"IDirect3DSurface8::GetDevice", r_GetDevice},
    {"IDirect3DSurface8::SetPrivateData", r_SetPrivateData}, {"IDirect3DSurface8::GetPrivateData", r_GetPrivateData},
    {"IDirect3DSurface8::FreePrivateData", r_FreePrivateData}, {"IDirect3DSurface8::GetContainer", s_GetContainer},
    {"IDirect3DSurface8::GetDesc", s_GetDesc}, {"IDirect3DSurface8::LockRect", s_LockRect},
    {"IDirect3DSurface8::UnlockRect", s_UnlockRect},
};
static const ComEntry vb_vt[] = {
    RESOURCE_VT("IDirect3DVertexBuffer8"),
    {"IDirect3DVertexBuffer8::Lock", b_Lock}, {"IDirect3DVertexBuffer8::Unlock", b_Unlock},
    {"IDirect3DVertexBuffer8::GetDesc", vb_GetDesc},
};
static const ComEntry ib_vt[] = {
    RESOURCE_VT("IDirect3DIndexBuffer8"),
    {"IDirect3DIndexBuffer8::Lock", b_Lock}, {"IDirect3DIndexBuffer8::Unlock", b_Unlock},
    {"IDirect3DIndexBuffer8::GetDesc", ib_GetDesc},
};

static void res_init_vtables(void) {
    vt_tex = com_vtable(tex_vt, (int)(sizeof tex_vt / sizeof *tex_vt));
    vt_cube = com_vtable(cube_vt, (int)(sizeof cube_vt / sizeof *cube_vt));
    vt_surf = com_vtable(surf_vt, (int)(sizeof surf_vt / sizeof *surf_vt));
    vt_vb = com_vtable(vb_vt, (int)(sizeof vb_vt / sizeof *vb_vt));
    vt_ib = com_vtable(ib_vt, (int)(sizeof ib_vt / sizeof *ib_vt));
}

/* ---- 矩阵、枚举映射与 CPU vs_1_1 求值器 ---- */
static const float identity16[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};

static void mat_mul(float *out, const float *a, const float *b) {
    float r[16];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            r[i * 4 + j] = a[i * 4 + 0] * b[0 * 4 + j] + a[i * 4 + 1] * b[1 * 4 + j] +
                           a[i * 4 + 2] * b[2 * 4 + j] + a[i * 4 + 3] * b[3 * 4 + j];
    memcpy(out, r, 64);
}

static uint32_t xsdk_blend_factor(uint32_t b) {
    switch (b) {
    case 1: return XSDK_BLEND_ZERO;
    case 2: return XSDK_BLEND_ONE;
    case 3: return XSDK_BLEND_SRC_COLOR;
    case 4: return XSDK_BLEND_ONE_MINUS_SRC_COLOR;
    case 5: return XSDK_BLEND_SRC_ALPHA;
    case 6: return XSDK_BLEND_ONE_MINUS_SRC_ALPHA;
    case 7: return XSDK_BLEND_DST_ALPHA;
    case 8: return XSDK_BLEND_ONE_MINUS_DST_ALPHA;
    case 9: return XSDK_BLEND_DST_COLOR;
    case 10: return XSDK_BLEND_ONE_MINUS_DST_COLOR;
    case 11: return XSDK_BLEND_SRC_ALPHA_SATURATE;
    case 12: return XSDK_BLEND_SRC_ALPHA;
    case 13: return XSDK_BLEND_ONE_MINUS_SRC_ALPHA;
    default: return XSDK_BLEND_ONE;
    }
}

static uint32_t xsdk_blend_op(uint32_t op) {
    switch (op) {
    case 2: return XSDK_BLEND_OP_SUBTRACT;
    case 3: return XSDK_BLEND_OP_REVERSE_SUBTRACT;
    case 4: return XSDK_BLEND_OP_MIN;
    case 5: return XSDK_BLEND_OP_MAX;
    default: return XSDK_BLEND_OP_ADD;
    }
}

/* 注意：Xenos 与 D3D8 的 TRIANGLE_STRIP(5->6) / TRIANGLE_FAN(6->5) 编号互换 */
static uint32_t xsdk_prim_type(uint32_t pt) {
    switch (pt) {
    case 1: return XSDK_PRIMITIVE_POINT_LIST;
    case 2: return XSDK_PRIMITIVE_LINE_LIST;
    case 3: return XSDK_PRIMITIVE_LINE_STRIP;
    case 4: return XSDK_PRIMITIVE_TRIANGLE_LIST;
    case 5: return XSDK_PRIMITIVE_TRIANGLE_STRIP;
    case 6: return XSDK_PRIMITIVE_TRIANGLE_FAN;
    default: return XSDK_PRIMITIVE_TRIANGLE_LIST;
    }
}

static uint32_t prim_verts(uint32_t pt, uint32_t count) {
    switch (pt) {
    case 1: return count;
    case 2: return count * 2;
    case 3: return count + 1;
    case 4: return count * 3;
    case 5: case 6: return count + 2;
    default: return count * 3;
    }
}

static inline void read_vs_attr_ptr(const uint8_t *p, int type, float out[4]) {
    switch (type & 7) {
    case 0:
        out[0] = rd_f32le(p); out[1] = 0.0f; out[2] = 0.0f; out[3] = 1.0f;
        break;
    case 1:
        out[0] = rd_f32le(p); out[1] = rd_f32le(p + 4); out[2] = 0.0f; out[3] = 1.0f;
        break;
    case 2:
        out[0] = rd_f32le(p); out[1] = rd_f32le(p + 4); out[2] = rd_f32le(p + 8); out[3] = 1.0f;
        break;
    case 3:
        out[0] = rd_f32le(p); out[1] = rd_f32le(p + 4); out[2] = rd_f32le(p + 8); out[3] = rd_f32le(p + 12);
        break;
    case 4: {
        uint32_t c = rd_u32le(p);
        out[0] = ((c >> 16) & 0xFF) * (1.0f / 255.0f);
        out[1] = ((c >> 8) & 0xFF) * (1.0f / 255.0f);
        out[2] = (c & 0xFF) * (1.0f / 255.0f);
        out[3] = ((c >> 24) & 0xFF) * (1.0f / 255.0f);
        break;
    }
    case 5: {
        uint32_t c = rd_u32le(p);
        out[0] = (float)(c & 0xFF);
        out[1] = (float)((c >> 8) & 0xFF);
        out[2] = (float)((c >> 16) & 0xFF);
        out[3] = (float)((c >> 24) & 0xFF);
        break;
    }
    case 6:
        out[0] = (float)(int16_t)rd_u16le(p);
        out[1] = (float)(int16_t)rd_u16le(p + 2);
        out[2] = 0.0f; out[3] = 1.0f;
        break;
    case 7:
        out[0] = (float)(int16_t)rd_u16le(p);
        out[1] = (float)(int16_t)rd_u16le(p + 2);
        out[2] = (float)(int16_t)rd_u16le(p + 4);
        out[3] = (float)(int16_t)rd_u16le(p + 6);
        break;
    }
}

static inline float fast_rsq(float x) {
    if (x <= 0.0f) return 3.0e38f;
    float xhalf = 0.5f * x;
    float y;
#if defined(__powerpc__) || defined(__PPC__)
    __asm__("frsqrte %0, %1" : "=f"(y) : "f"(x));
    y = y * (1.5f - xhalf * y * y);
    y = y * (1.5f - xhalf * y * y);
#else
    uint32_t i;
    memcpy(&i, &x, 4);
    i = 0x5f3759dfu - (i >> 1);
    memcpy(&y, &i, 4);
    y = y * (1.5f - xhalf * y * y);
    y = y * (1.5f - xhalf * y * y);
#endif
    return y;
}

static inline int fast_round_a0(float x) {
    return (x >= 0.0f) ? (int)(x + 0.5f) : (int)(x - 0.5f);
}

static inline const float *vs_src_ptr(uint8_t type, uint16_t n, uint8_t sw, uint8_t mode, uint8_t rel,
                                      const Vec4 regs[15], const Vec4 vin[16],
                                      const Vec4 c[96], int a0, float tmp[4]) {
    static const float zero4[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    const float *b = zero4;
    if (type == 0) b = regs[n].f;
    else if (type == 1) b = vin[n].f;
    else if (type == 2) {
        int idx = rel ? (a0 + (int)n) : (int)n;
        if ((unsigned)idx < 96u) b = c[idx].f;
    }
    if (mode == 0) return b;
    if (mode == 2) {
        float x = b[sw & 3];
        tmp[0] = x; tmp[1] = x; tmp[2] = x; tmp[3] = x;
        return tmp;
    }
    if (mode == 1) {
        tmp[0] = -b[0]; tmp[1] = -b[1]; tmp[2] = -b[2]; tmp[3] = -b[3];
        return tmp;
    }
    if (mode == 3) {
        float x = -b[sw & 3];
        tmp[0] = x; tmp[1] = x; tmp[2] = x; tmp[3] = x;
        return tmp;
    }
    if (mode == 4) {
        tmp[0] = b[sw & 3]; tmp[1] = b[(sw >> 2) & 3];
        tmp[2] = b[(sw >> 4) & 3]; tmp[3] = b[(sw >> 6) & 3];
        return tmp;
    }
    tmp[0] = -b[sw & 3]; tmp[1] = -b[(sw >> 2) & 3];
    tmp[2] = -b[(sw >> 4) & 3]; tmp[3] = -b[(sw >> 6) & 3];
    return tmp;
}

static void eval_vs_1_1(const XVS *vs, const Vec4 vin[16], const Vec4 c[96], int skip_opos_idx,
                        Vec4 *oPos_out, Vec4 *oD0_out, Vec4 *oT0_out) {
    Vec4 regs[15];
    int max_r = vs->max_r;
    for (int k = 0; k <= max_r; k++) {
        regs[k].f[0] = 0.0f; regs[k].f[1] = 0.0f; regs[k].f[2] = 0.0f; regs[k].f[3] = 0.0f;
    }
    regs[12].f[0] = 0.0f; regs[12].f[1] = 0.0f; regs[12].f[2] = 0.0f; regs[12].f[3] = 1.0f;
    regs[13].f[0] = 1.0f; regs[13].f[1] = 1.0f; regs[13].f[2] = 1.0f; regs[13].f[3] = 1.0f;
    regs[14].f[0] = 0.0f; regs[14].f[1] = 0.0f; regs[14].f[2] = 0.0f; regs[14].f[3] = 1.0f;
    int a0 = 0;

    const XVsInst *insts = vs->insts;
    int n_insts = vs->n_insts;
    for (int i = 0; i < n_insts; i++) {
        if (i == skip_opos_idx) continue;
        const XVsInst *ins = &insts[i];
        float t0[4], t1[4], t2[4];
        const float *p0 = NULL, *p1 = NULL, *p2 = NULL;
        if (ins->n_src >= 1)
            p0 = vs_src_ptr(ins->src_type[0], ins->src_idx[0], ins->src_swz[0], ins->src_mode[0], ins->src_rel[0], regs, vin, c, a0, t0);
        if (ins->n_src >= 2 && (ins->op < 20 || ins->op > 24))
            p1 = vs_src_ptr(ins->src_type[1], ins->src_idx[1], ins->src_swz[1], ins->src_mode[1], ins->src_rel[1], regs, vin, c, a0, t1);
        if (ins->n_src >= 3)
            p2 = vs_src_ptr(ins->src_type[2], ins->src_idx[2], ins->src_swz[2], ins->src_mode[2], ins->src_rel[2], regs, vin, c, a0, t2);

        uint8_t dslot = ins->dst_slot;
        uint8_t mask = ins->dst_mask;
        float r0, r1, r2, r3;

        switch (ins->op) {
        case 1:
            if (dslot == 15) { a0 = fast_round_a0(p0[0]); continue; }
            r0 = p0[0]; r1 = p0[1]; r2 = p0[2]; r3 = p0[3];
            break;
        case 2:
            r0 = p0[0] + p1[0]; r1 = p0[1] + p1[1];
            r2 = p0[2] + p1[2]; r3 = p0[3] + p1[3];
            break;
        case 3:
            r0 = p0[0] - p1[0]; r1 = p0[1] - p1[1];
            r2 = p0[2] - p1[2]; r3 = p0[3] - p1[3];
            break;
        case 4:
            r0 = p0[0] * p1[0] + p2[0]; r1 = p0[1] * p1[1] + p2[1];
            r2 = p0[2] * p1[2] + p2[2]; r3 = p0[3] * p1[3] + p2[3];
            break;
        case 5:
            r0 = p0[0] * p1[0]; r1 = p0[1] * p1[1];
            r2 = p0[2] * p1[2]; r3 = p0[3] * p1[3];
            break;
        case 6: {
            float v = (p0[3] == 0.0f) ? 3.0e38f : (1.0f / p0[3]);
            r0 = v; r1 = v; r2 = v; r3 = v;
            break;
        }
        case 7: {
            float v = fast_rsq(fabsf(p0[3]));
            r0 = v; r1 = v; r2 = v; r3 = v;
            break;
        }
        case 8: {
            float d = p0[0] * p1[0] + p0[1] * p1[1] + p0[2] * p1[2];
            if (dslot < 15) {
                float *df = regs[dslot].f;
                if (mask == 1) df[0] = d;
                else if (mask == 2) df[1] = d;
                else if (mask == 4) df[2] = d;
                else if (mask == 8) df[3] = d;
                else if (mask == 0xFu) { df[0] = d; df[1] = d; df[2] = d; df[3] = d; }
                else {
                    if (mask & 1) df[0] = d;
                    if (mask & 2) df[1] = d;
                    if (mask & 4) df[2] = d;
                    if (mask & 8) df[3] = d;
                }
            } else {
                a0 = fast_round_a0(d);
            }
            continue;
        }
        case 9: {
            float d = p0[0] * p1[0] + p0[1] * p1[1] + p0[2] * p1[2] + p0[3] * p1[3];
            if (dslot < 15) {
                float *df = regs[dslot].f;
                if (mask == 1) df[0] = d;
                else if (mask == 2) df[1] = d;
                else if (mask == 4) df[2] = d;
                else if (mask == 8) df[3] = d;
                else if (mask == 0xFu) { df[0] = d; df[1] = d; df[2] = d; df[3] = d; }
                else {
                    if (mask & 1) df[0] = d;
                    if (mask & 2) df[1] = d;
                    if (mask & 4) df[2] = d;
                    if (mask & 8) df[3] = d;
                }
            } else {
                a0 = fast_round_a0(d);
            }
            continue;
        }
        case 10:
            r0 = p0[0] < p1[0] ? p0[0] : p1[0];
            r1 = p0[1] < p1[1] ? p0[1] : p1[1];
            r2 = p0[2] < p1[2] ? p0[2] : p1[2];
            r3 = p0[3] < p1[3] ? p0[3] : p1[3];
            break;
        case 11:
            r0 = p0[0] > p1[0] ? p0[0] : p1[0];
            r1 = p0[1] > p1[1] ? p0[1] : p1[1];
            r2 = p0[2] > p1[2] ? p0[2] : p1[2];
            r3 = p0[3] > p1[3] ? p0[3] : p1[3];
            break;
        case 12:
            r0 = p0[0] < p1[0] ? 1.0f : 0.0f;
            r1 = p0[1] < p1[1] ? 1.0f : 0.0f;
            r2 = p0[2] < p1[2] ? 1.0f : 0.0f;
            r3 = p0[3] < p1[3] ? 1.0f : 0.0f;
            break;
        case 13:
            r0 = p0[0] >= p1[0] ? 1.0f : 0.0f;
            r1 = p0[1] >= p1[1] ? 1.0f : 0.0f;
            r2 = p0[2] >= p1[2] ? 1.0f : 0.0f;
            r3 = p0[3] >= p1[3] ? 1.0f : 0.0f;
            break;
        case 14: {
            float v = exp2f(p0[3]);
            r0 = v; r1 = v; r2 = v; r3 = v;
            break;
        }
        case 15: case 79: {
            float a = fabsf(p0[3]);
            float v = (a == 0.0f) ? -3.0e38f : log2f(a);
            r0 = v; r1 = v; r2 = v; r3 = v;
            break;
        }
        case 16: {
            float d = p0[0] > 0.0f ? p0[0] : 0.0f;
            float p = p0[3] < -127.9961f ? -127.9961f : (p0[3] > 127.9961f ? 127.9961f : p0[3]);
            r0 = 1.0f; r1 = d;
            r2 = (p0[0] > 0.0f && p0[1] > 0.0f) ? powf(p0[1], p) : 0.0f;
            r3 = 1.0f;
            break;
        }
        case 17:
            r0 = 1.0f; r1 = p0[1] * p1[1]; r2 = p0[2]; r3 = p1[3];
            break;
        case 19:
            r0 = p0[0] - floorf(p0[0]);
            r1 = p0[1] - floorf(p0[1]);
            r2 = p0[2] - floorf(p0[2]);
            r3 = p0[3] - floorf(p0[3]);
            break;
        case 78: {
            float f = floorf(p0[3]);
            r0 = exp2f(f); r1 = p0[3] - f; r2 = exp2f(p0[3]); r3 = 1.0f;
            break;
        }
        case 20: case 21: case 22: case 23: case 24: {
            uint8_t mtype = ins->src_type[1];
            int base_idx = (int)ins->src_idx[1] + (ins->src_rel[1] ? a0 : 0);
            const Vec4 *mb = NULL;
            int limit = 0;
            if (mtype == 2) { mb = c; limit = 96; }
            else if (mtype == 0) { mb = regs; limit = 12; }
            r0 = r1 = r2 = r3 = 0.0f;
            if (mb && (unsigned)base_idx < (unsigned)limit) {
                float x = p0[0], y = p0[1], z = p0[2], w = p0[3];
                if (ins->op == 20 && base_idx + 3 < limit) {
                    const float *m0 = mb[base_idx + 0].f, *m1 = mb[base_idx + 1].f;
                    const float *m2 = mb[base_idx + 2].f, *m3 = mb[base_idx + 3].f;
                    r0 = x * m0[0] + y * m0[1] + z * m0[2] + w * m0[3];
                    r1 = x * m1[0] + y * m1[1] + z * m1[2] + w * m1[3];
                    r2 = x * m2[0] + y * m2[1] + z * m2[2] + w * m2[3];
                    r3 = x * m3[0] + y * m3[1] + z * m3[2] + w * m3[3];
                } else if (ins->op == 21 && base_idx + 2 < limit) {
                    const float *m0 = mb[base_idx + 0].f, *m1 = mb[base_idx + 1].f, *m2 = mb[base_idx + 2].f;
                    r0 = x * m0[0] + y * m0[1] + z * m0[2] + w * m0[3];
                    r1 = x * m1[0] + y * m1[1] + z * m1[2] + w * m1[3];
                    r2 = x * m2[0] + y * m2[1] + z * m2[2] + w * m2[3];
                } else if (ins->op == 23 && base_idx + 2 < limit) {
                    const float *m0 = mb[base_idx + 0].f, *m1 = mb[base_idx + 1].f, *m2 = mb[base_idx + 2].f;
                    r0 = x * m0[0] + y * m0[1] + z * m0[2];
                    r1 = x * m1[0] + y * m1[1] + z * m1[2];
                    r2 = x * m2[0] + y * m2[1] + z * m2[2];
                } else {
                    static const int rows[5] = {4, 3, 4, 3, 2};
                    static const int dims[5] = {4, 4, 3, 3, 3};
                    int nr = rows[ins->op - 20], dim = dims[ins->op - 20];
                    float out4[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                    for (int row = 0; row < nr && base_idx + row < limit; row++) {
                        const float *mv = mb[base_idx + row].f;
                        float d = x * mv[0] + y * mv[1] + z * mv[2];
                        if (dim == 4) d += w * mv[3];
                        out4[row] = d;
                    }
                    r0 = out4[0]; r1 = out4[1]; r2 = out4[2]; r3 = out4[3];
                }
            }
            break;
        }
        default:
            continue;
        }

        if (dslot == 15) {
            a0 = fast_round_a0(r0);
        } else {
            float *dst = regs[dslot].f;
            if (mask == 0xFu) {
                dst[0] = r0; dst[1] = r1; dst[2] = r2; dst[3] = r3;
            } else {
                if (mask & 1) dst[0] = r0;
                if (mask & 2) dst[1] = r1;
                if (mask & 4) dst[2] = r2;
                if (mask & 8) dst[3] = r3;
            }
        }
    }
    *oPos_out = regs[12];
    *oD0_out = regs[13];
    *oT0_out = regs[14];
}

/* ---- 通用清屏 / 提亮四边形 ---- */
static void xenos_draw_clear_quad(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                  uint32_t flags, uint32_t argb, float z) {
    if (!xenos_ready || !w || !h) return;
    xenos_ensure_target();
    xenos_ensure_shaders();

    float r = ((argb >> 16) & 0xFF) * (1.0f / 255.0f);
    float g = ((argb >> 8) & 0xFF) * (1.0f / 255.0f);
    float b = (argb & 0xFF) * (1.0f / 255.0f);
    float a = ((argb >> 24) & 0xFF) * (1.0f / 255.0f);

    X360Vtx quad[4] = {
        { -1.0f,  1.0f, z, 1.0f, r, g, b, a, 0.0f, 0.0f },
        {  1.0f,  1.0f, z, 1.0f, r, g, b, a, 1.0f, 0.0f },
        { -1.0f, -1.0f, z, 1.0f, r, g, b, a, 0.0f, 1.0f },
        {  1.0f, -1.0f, z, 1.0f, r, g, b, a, 1.0f, 1.0f },
    };
    uint32_t qaddr = 0;
    volatile uint32_t *qmem = xenos_scratch_alloc((uint32_t)sizeof quad, &qaddr);
    write_gpu_words(qmem, quad, (uint32_t)sizeof quad);

    xsdk_gpu_set_viewport(0.0f, 0.0f, (float)cur_rt_w, (float)cur_rt_h, 0.0f, 1.0f);
    xsdk_gpu_set_scissor(x, y, w, h);

    XsdkDepthStencil ds = {
        .depth_test = (flags & 2) != 0,
        .depth_write = (flags & 2) != 0,
        .depth_compare = XSDK_COMPARE_ALWAYS,
    };
    XsdkDepthStencilState dss;
    xsdk_gpu_depth_stencil_state(&dss, &ds);
    xsdk_gpu_set_depth_stencil(&dss);

    XsdkBlend bl = {
        .color_source = XSDK_BLEND_ONE,
        .color_dest = XSDK_BLEND_ZERO,
        .color_op = XSDK_BLEND_OP_ADD,
        .alpha_source = XSDK_BLEND_ONE,
        .alpha_dest = XSDK_BLEND_ZERO,
        .alpha_op = XSDK_BLEND_OP_ADD,
        .write_mask = (flags & 1) ? XSDK_WRITE_ALL : 0,
    };
    XsdkBlendState bls;
    xsdk_gpu_blend_state(&bls, &bl);
    xsdk_gpu_set_blend(&bls);

    XsdkRaster rs = {
        .cull = XSDK_CULL_NONE,
        .front_clockwise = true,
        .fill = XSDK_FILL_SOLID,
    };
    XsdkRasterState rss;
    xsdk_gpu_raster_state(&rss, &rs);
    xsdk_gpu_set_raster(&rss);

    const float pparams[4] = { 1.0f, 0.0f, 0.0f, -1.0f };
    xsdk_gpu_set_vertex_constants(SH4_X360_VERT_PUSH, identity16, SH4_X360_VERT_PUSH_REGISTERS);
    xsdk_gpu_set_pixel_constants(SH4_X360_FRAG_PUSH, pparams, SH4_X360_FRAG_PUSH_REGISTERS);
    xsdk_gpu_set_texture(SH4_X360_FRAG_SAMPLER_0_0, &white_tex, &point_clamp_sampler);
    xsdk_gpu_set_vertices(0, qaddr, (uint32_t)sizeof quad);
    xsdk_gpu_draw(XSDK_PRIMITIVE_TRIANGLE_STRIP, 4);

    rt_dirty = 1;
    if (xdev && xdev->rt == xdev->backbuffer) bb_dirty_in_edram = 1;
    xcache.vp_valid = xcache.depth_valid = xcache.blend_valid = xcache.raster_valid = 0;
    xcache.mvp_valid = xcache.ps_params_valid = xcache.tex_valid = 0;
}

/* ---- GPU 静态缓冲池上传与刚体光照常量填充 ---- */
static int ensure_gpu_ib(XRes *ib, int idx32) {
    if (!ib || ib->gpu_buf_dynamic || !static_pool_mem || !ib->size) return 0;
    if (ib->gpu_buf_valid) return 1;
    uint32_t off = 0;
    volatile uint32_t *dst = static_pool_alloc(ib->size, &off);
    if (!dst) return 0;
    const uint8_t *src = (const uint8_t *)GPTR(ib->mem);
    if (idx32) {
        uint32_t nw = ib->size >> 2;
        for (uint32_t i = 0; i < nw; i++) dst[i] = rd_u32le(src + i * 4u);
    } else {
        uint32_t pairs = ib->size >> 2;
        for (uint32_t p = 0; p < pairs; p++) {
            uint32_t i0 = rd_u16le(src + p * 4u);
            uint32_t i1 = rd_u16le(src + p * 4u + 2u);
            dst[p] = (i0 << 16) | i1;
        }
        if (ib->size & 2u) {
            dst[pairs] = ((uint32_t)rd_u16le(src + pairs * 4u)) << 16;
        }
    }
    xsdk_gpu_invalidate(static_pool_addr + off, (ib->size + 15u) & ~15u);
    ib->gpu_buf_off = off;
    ib->gpu_buf_size = ib->size;
    ib->gpu_buf_valid = 1;
    return 1;
}

static int ensure_gpu_rigid_vb(XRes *vb, uint32_t stride, const XVS *vs) {
    if (!vb || vb->gpu_buf_dynamic || !static_pool_mem || !stride || vb->size < stride) return 0;
    int pr = (vs->fast_kind == 4) ? 0 : (int)vs->pos_reg;
    if (pr < 0 || pr >= 16 || vs->in[pr].stream != 0) return 0;
    int cr = (vs->fast_kind == 4) ? 1 : ((vs->col_kind == 1) ? (int)vs->col_reg : -1);
    int tr = (vs->fast_kind == 4) ? 2 : ((vs->tex_kind == 1) ? (int)vs->tex_reg : -1);
    int nr = (vs->fast_kind == 4) ? 3 : -1;
    if (cr >= 0 && vs->in[cr].stream > 0) return 0;
    if (tr >= 0 && vs->in[tr].stream > 0) return 0;
    if (nr >= 0 && vs->in[nr].stream > 0) return 0;

    int has_c = (cr >= 0 && vs->in[cr].stream == 0);
    int has_t = (tr >= 0 && vs->in[tr].stream == 0);
    int has_n = (nr >= 0 && vs->in[nr].stream == 0);
    uint32_t poff = (uint32_t)vs->in[pr].off, ptype = (uint32_t)(vs->in[pr].type & 7);
    uint32_t coff = has_c ? (uint32_t)vs->in[cr].off : 0xFFu, ctype = has_c ? (uint32_t)(vs->in[cr].type & 7) : 7u;
    uint32_t toff = has_t ? (uint32_t)vs->in[tr].off : 0xFFu, ttype = has_t ? (uint32_t)(vs->in[tr].type & 7) : 7u;
    uint32_t noff = has_n ? (uint32_t)vs->in[nr].off : 0xFFu, ntype = has_n ? (uint32_t)(vs->in[nr].type & 7) : 7u;
    uint32_t sig = ((poff & 0x3Fu) << 0) | ((ptype & 7u) << 6) |
                   ((coff & 0x3Fu) << 9) | ((ctype & 7u) << 15) |
                   ((toff & 0x3Fu) << 18) | ((ttype & 7u) << 24) |
                   ((noff & 0x1Fu) << 27) ^ (ntype << 29) ^ ((uint32_t)(vs->fast_kind == 4) << 31);
    if (vb->gpu_buf_valid && vb->gpu_buf_stride == stride && vb->gpu_buf_sig == sig) return 1;

    uint32_t nv = vb->size / stride;
    if (!nv) return 0;
    uint32_t out_bytes = nv * (uint32_t)sizeof(X360RigidVtx);
    uint32_t off = 0;
    volatile uint32_t *dst = static_pool_alloc(out_bytes, &off);
    if (!dst) return 0;

    const uint8_t *base = (const uint8_t *)GPTR(vb->mem);
    uint32_t def_c[4];
    float def_cf[4] = { vs->fast_kind == 4 ? 0.0f : 1.0f, vs->fast_kind == 4 ? 0.0f : 1.0f, vs->fast_kind == 4 ? 0.0f : 1.0f, 1.0f };
    memcpy(def_c, def_cf, 16);
    static const float inv255 = 1.0f / 255.0f;

    for (uint32_t i = 0; i < nv; i++) {
        const uint8_t *s = base + i * stride;
        volatile uint32_t *o = dst + i * 12u;
        /* pos (3 floats) - 整数直接字节序拷贝，避免 PPC LHS 停顿 */
        if (ptype == 2) {
            o[0] = rd_u32le(s + poff);
            o[1] = rd_u32le(s + poff + 4);
            o[2] = rd_u32le(s + poff + 8);
        } else {
            float tmp[4]; uint32_t w[3];
            read_vs_attr_ptr(s + poff, (int)ptype, tmp);
            memcpy(w, tmp, 12);
            o[0] = w[0]; o[1] = w[1]; o[2] = w[2];
        }
        /* color (4 floats) */
        if (has_c) {
            float cf[4]; uint32_t cw[4];
            if (ctype == 4) {
                uint32_t c = rd_u32le(s + coff);
                cf[0] = ((c >> 16) & 0xFFu) * inv255;
                cf[1] = ((c >> 8) & 0xFFu) * inv255;
                cf[2] = (c & 0xFFu) * inv255;
                cf[3] = ((c >> 24) & 0xFFu) * inv255;
            } else {
                read_vs_attr_ptr(s + coff, (int)ctype, cf);
            }
            memcpy(cw, cf, 16);
            o[3] = cw[0]; o[4] = cw[1]; o[5] = cw[2]; o[6] = cw[3];
        } else {
            o[3] = def_c[0]; o[4] = def_c[1]; o[5] = def_c[2]; o[6] = def_c[3];
        }
        /* uv (2 floats) */
        if (has_t) {
            if (ttype == 1) {
                o[7] = rd_u32le(s + toff);
                o[8] = rd_u32le(s + toff + 4);
            } else {
                float tf2[4]; uint32_t tw[2];
                read_vs_attr_ptr(s + toff, (int)ttype, tf2);
                memcpy(tw, tf2, 8);
                o[7] = tw[0]; o[8] = tw[1];
            }
        } else {
            o[7] = 0; o[8] = 0;
        }
        /* normal (3 floats) */
        if (has_n) {
            if (ntype == 2) {
                o[9]  = rd_u32le(s + noff);
                o[10] = rd_u32le(s + noff + 4);
                o[11] = rd_u32le(s + noff + 8);
            } else {
                float nf[4]; uint32_t nw[3];
                read_vs_attr_ptr(s + noff, (int)ntype, nf);
                memcpy(nw, nf, 12);
                o[9] = nw[0]; o[10] = nw[1]; o[11] = nw[2];
            }
        } else {
            o[9] = 0; o[10] = 0; o[11] = 0;
        }
    }
    xsdk_gpu_invalidate(static_pool_addr + off, (out_bytes + 15u) & ~15u);
    vb->gpu_buf_off = off;
    vb->gpu_buf_size = out_bytes;
    vb->gpu_buf_stride = stride;
    vb->gpu_buf_sig = sig;
    vb->gpu_buf_nverts = nv;
    vb->gpu_buf_valid = 1;
    return 1;
}

static void fill_rigid_pc(X360RigidPC *pc, const XVS *vs, int col_mode, int alp_mode,
                          int col_comp, int alp_comp, float tf_r, float tf_g, float tf_b, float tf_a, float ps_a) {
    memset(pc, 0, sizeof *pc);
    const float (*cc)[4] = xdev->vsc;
    const float *m0 = cc[vs->mvp_base + 0], *m1 = cc[vs->mvp_base + 1];
    const float *m2 = cc[vs->mvp_base + 2], *m3 = cc[vs->mvp_base + 3];
    pc->mvp[0]  = m0[0]; pc->mvp[1]  = m1[0]; pc->mvp[2]  = m2[0]; pc->mvp[3]  = m3[0];
    pc->mvp[4]  = m0[1]; pc->mvp[5]  = m1[1]; pc->mvp[6]  = m2[1]; pc->mvp[7]  = m3[1];
    pc->mvp[8]  = m0[2]; pc->mvp[9]  = m1[2]; pc->mvp[10] = m2[2]; pc->mvp[11] = m3[2];
    pc->mvp[12] = m0[3]; pc->mvp[13] = m1[3]; pc->mvp[14] = m2[3]; pc->mvp[15] = m3[3];

    if (vs->fast_kind == 4) {
        int nd = vs->rigid_dirs, np = vs->rigid_pts, tm = vs->rigid_tail;
        pc->amb[0] = cc[18][0]; pc->amb[1] = cc[18][1]; pc->amb[2] = cc[18][2]; pc->amb[3] = cc[18][3];
        for (int i = 0; i < nd && i < 3; i++) {
            pc->ddir[i][0] = cc[11 + i][0]; pc->ddir[i][1] = cc[11 + i][1];
            pc->ddir[i][2] = cc[11 + i][2]; pc->ddir[i][3] = cc[0][i];
            pc->dcol[i][0] = cc[15 + i][0]; pc->dcol[i][1] = cc[15 + i][1];
            pc->dcol[i][2] = cc[15 + i][2]; pc->dcol[i][3] = cc[15 + i][3];
        }
        for (int kp = 0; kp < np && kp < 4; kp++) {
            int pb = 19 + 3 * kp;
            pc->ppos[kp][0] = cc[pb][0]; pc->ppos[kp][1] = cc[pb][1]; pc->ppos[kp][2] = cc[pb][2];
            pc->pcol[kp][0] = cc[pb + 1][0]; pc->pcol[kp][1] = cc[pb + 1][1];
            pc->pcol[kp][2] = cc[pb + 1][2]; pc->pcol[kp][3] = cc[pb + 1][3];
            pc->patt[kp][0] = cc[pb + 2][0]; pc->patt[kp][1] = cc[pb + 2][1];
            pc->patt[kp][2] = cc[0][3];      pc->patt[kp][3] = cc[1][3];
        }
        if (tm == 1 || tm == 3) { pc->lw_ctrl[0] = 0.0f; pc->lw_ctrl[1] = cc[1][0]; }
        else if (tm == 5)       { pc->lw_ctrl[0] = 0.0f; pc->lw_ctrl[1] = cc[0][0]; }
        else                    { pc->lw_ctrl[0] = 1.0f; pc->lw_ctrl[1] = 0.0f; }

        if (tm <= 1) {
            pc->lw_ctrl[2] = 1.0f; pc->lw_ctrl[3] = 0.0f;
        } else if (tm <= 3) {
            pc->lw_ctrl[2] = 1.0f; pc->lw_ctrl[3] = 0.0f;
            pc->tail_mul[0] = cc[5][0]; pc->tail_mul[1] = cc[5][1];
            pc->tail_mul[2] = cc[5][2]; pc->tail_mul[3] = cc[5][3];
        } else {
            pc->lw_ctrl[2] = 0.0f; pc->lw_ctrl[3] = 1.0f;
            pc->tail_mul[0] = cc[6][0]; pc->tail_mul[1] = cc[6][1];
            pc->tail_mul[2] = cc[6][2]; pc->tail_mul[3] = cc[6][3];
        }
        float cr_fix = (col_mode == 1) ? 1.0f : tf_r;
        float cg_fix = (col_mode == 1) ? 1.0f : tf_g;
        float cb_fix = (col_mode == 1) ? 1.0f : tf_b;
        if (col_comp && col_mode != 0) { cr_fix = 1.0f - cr_fix; cg_fix = 1.0f - cg_fix; cb_fix = 1.0f - cb_fix; }
        float ca_fix = (alp_mode == 3) ? ps_a : (alp_mode == 1 ? 1.0f : tf_a);
        if (alp_comp && alp_mode != 0) ca_fix = 1.0f - ca_fix;
        pc->col_fix[0] = cr_fix; pc->col_fix[1] = cg_fix; pc->col_fix[2] = cb_fix; pc->col_fix[3] = ca_fix;
        pc->col_mask[0] = (col_mode == 0) ? 1.0f : 0.0f;
        pc->col_mask[1] = (alp_mode == 0) ? 1.0f : 0.0f;
        pc->col_mask[2] = (col_comp && col_mode == 0) ? 1.0f : 0.0f;
        pc->col_mask[3] = (alp_comp && alp_mode == 0) ? 1.0f : 0.0f;
    } else {
        /* VS_FAST_MVP */
        pc->amb[0] = 1.0f; pc->amb[1] = 1.0f; pc->amb[2] = 1.0f; pc->amb[3] = 1.0f;
        pc->lw_ctrl[0] = 1.0f; pc->lw_ctrl[1] = 0.0f; pc->lw_ctrl[2] = 1.0f; pc->lw_ctrl[3] = 0.0f;
        float cr_c = 1.0f, cg_c = 1.0f, cb_c = 1.0f, ca_c = 1.0f;
        if (vs->col_kind == 2) {
            const float *cv = cc[vs->col_reg];
            cr_c = cv[0]; cg_c = cv[1]; cb_c = cv[2]; ca_c = cv[3];
        }
        int has_vcol = (vs->col_kind == 1 && vs->in[vs->col_reg].stream == 0);
        float cr_fix = (col_mode == 1) ? 1.0f : (col_mode == 2 ? tf_r : clamp01(cr_c));
        float cg_fix = (col_mode == 1) ? 1.0f : (col_mode == 2 ? tf_g : clamp01(cg_c));
        float cb_fix = (col_mode == 1) ? 1.0f : (col_mode == 2 ? tf_b : clamp01(cb_c));
        if (col_comp && (col_mode != 0 || !has_vcol)) { cr_fix = 1.0f - cr_fix; cg_fix = 1.0f - cg_fix; cb_fix = 1.0f - cb_fix; }
        float ca_fix = (alp_mode == 3) ? ps_a : (alp_mode == 1 ? 1.0f : (alp_mode == 2 ? tf_a : clamp01(ca_c)));
        if (alp_comp && (alp_mode != 0 || !has_vcol)) ca_fix = 1.0f - ca_fix;
        pc->col_fix[0] = cr_fix; pc->col_fix[1] = cg_fix; pc->col_fix[2] = cb_fix; pc->col_fix[3] = ca_fix;
        pc->col_mask[0] = (has_vcol && col_mode == 0) ? 1.0f : 0.0f;
        pc->col_mask[1] = (has_vcol && alp_mode == 0) ? 1.0f : 0.0f;
        pc->col_mask[2] = (has_vcol && col_comp && col_mode == 0) ? 1.0f : 0.0f;
        pc->col_mask[3] = (has_vcol && alp_comp && alp_mode == 0) ? 1.0f : 0.0f;
    }
}

/* ---- Xenos 核心绘制函数 ---- */
static void xenos_draw_common(uint32_t pt, uint32_t n_verts, uint32_t stream_va, uint32_t stride,
                              uint32_t idx_va, int idx_32, uint32_t n_prims, uint32_t base_vtx, uint32_t min_vtx) {
    if (!xenos_ready || !n_verts || !n_prims || !stream_va) return;
    frame_draws++;
    xenos_ensure_target();

    XVS *vs = vs_of(xdev->vs);
    uint32_t fvf = xdev->vs < 0xF0000000u ? xdev->vs : 0;
    int rhw = fvf ? ((fvf & 0x0E) == 0x04) : (vs && !vs->has_func && vs->pos_type == 3);
    uint8_t psk = (xdev->ps && xdev->ps < 256) ? ps_kind[xdev->ps] : PS_DEFAULT;
    float ps_a = clamp01(xdev->psc[0][3]);

    uint32_t cop = xdev->tss[0][1];
    uint32_t carg1_raw = xdev->tss[0][2], carg1 = carg1_raw & 0xFu;
    uint32_t carg2_raw = xdev->tss[0][3], carg2 = carg2_raw & 0xFu;
    uint32_t aop = xdev->tss[0][4];
    uint32_t aarg1_raw = xdev->tss[0][5], aarg1 = aarg1_raw & 0xFu;
    uint32_t aarg2_raw = xdev->tss[0][6], aarg2 = aarg2_raw & 0xFu;
    uint32_t tf = xdev->rs[60];
    float tf_r = ((tf >> 16) & 0xFF) * (1.0f / 255.0f);
    float tf_g = ((tf >> 8) & 0xFF) * (1.0f / 255.0f);
    float tf_b = (tf & 0xFF) * (1.0f / 255.0f);
    float tf_a = ((tf >> 24) & 0xFF) * (1.0f / 255.0f);

    int stg0_on = (cop != 1);
    int col_uses_tex = stg0_on && ((cop == 2) ? (carg1 == 2) : (cop == 3) ? (carg2 == 2) : (carg1 == 2 || carg2 == 2));
    int alp_uses_tex = stg0_on && (aop != 1) && ((aop == 2) ? (aarg1 == 2) : (aop == 3) ? (aarg2 == 2) : (aarg1 == 2 || aarg2 == 2));
    int use_tex = (xdev->ps != 0) || col_uses_tex || alp_uses_tex;
    int col_tex_only = (!xdev->ps) && stg0_on && ((cop == 2 && carg1 == 2) || (cop == 3 && carg2 == 2));
    int col_tfactor = (!xdev->ps) && stg0_on && (((cop == 2) && carg1 == 3) || ((cop == 3) && carg2 == 3) ||
                                                 ((cop >= 4 && cop <= 6) && (carg1 == 3 || carg2 == 3)));
    int alp_tex_only = (!xdev->ps) && stg0_on && ((aop == 2 && aarg1 == 2) || (aop == 3 && aarg2 == 2));
    int alp_tfactor = (!xdev->ps) && stg0_on && (((aop == 2) && aarg1 == 3) || ((aop == 3) && aarg2 == 3) ||
                                                 ((aop >= 4 && aop <= 6) && (aarg1 == 3 || aarg2 == 3)));
    int col_comp = (!xdev->ps && stg0_on && !col_tex_only) && (
        (cop == 2 && (carg1_raw & 0x10u)) ||
        (cop == 3 && (carg2_raw & 0x10u)) ||
        (cop >= 4 && cop <= 6 && ((carg1 != 2 && (carg1_raw & 0x10u)) || (carg2 != 2 && (carg2_raw & 0x10u)))));
    int alp_comp = (!xdev->ps && stg0_on && !alp_tex_only) && (
        (aop == 2 && (aarg1_raw & 0x10u)) ||
        (aop == 3 && (aarg2_raw & 0x10u)) ||
        (aop >= 4 && aop <= 6 && ((aarg1 != 2 && (aarg1_raw & 0x10u)) || (aarg2 != 2 && (aarg2_raw & 0x10u)))));

    uint32_t n_idx = idx_va ? prim_verts(pt, n_prims) : 0;
    const uint8_t *ib_ptr = idx_va ? (const uint8_t *)GPTR(idx_va) : NULL;

    /* Xenos GPU 硬件刚体快速路径（常驻静态 VB/IB + sh4_x360_rigid.vert，零逐帧 CPU 顶点拷贝/光照/重映射） */
    int use_gpu_rigid = 0;
    uint32_t gpu_rigid_vb_addr = 0, gpu_rigid_vb_bytes = 0, gpu_rigid_ib_addr = 0;
    X360RigidPC rigid_pc;
    if (sh_vs_rigid_ready && vs && vs->has_func &&
        (vs->fast_kind == 4 || (vs->fast_kind == 1 && vs->tex_kind != 2))) {
        XRes *vb_res = res_of(xdev->stream[0]);
        if (vb_res && stream_va >= vb_res->mem && stream_va < vb_res->mem + vb_res->size &&
            ensure_gpu_rigid_vb(vb_res, stride, vs) && base_vtx < vb_res->gpu_buf_nverts) {
            int ib_ok = 1;
            if (idx_va) {
                XRes *ib_res = res_of(xdev->ib);
                uint32_t esz = idx_32 ? 4u : 2u;
                if (ib_res && idx_va >= ib_res->mem && idx_va < ib_res->mem + ib_res->size &&
                    ((idx_va - ib_res->mem) & 3u) == 0u &&
                    (idx_va - ib_res->mem) + n_idx * esz <= ib_res->size &&
                    ensure_gpu_ib(ib_res, idx_32)) {
                    gpu_rigid_ib_addr = static_pool_addr + ib_res->gpu_buf_off + (idx_va - ib_res->mem);
                } else {
                    ib_ok = 0;
                }
            }
            if (ib_ok) {
                if (vs->has_consts) {
                    for (int k = 0; k < 96; k++)
                        if (vs->const_set[k]) memcpy(xdev->vsc[k], vs->consts[k], 16);
                }
                int col_mode = col_tex_only ? 1 : (col_tfactor ? 2 : 0);
                int alp_mode = (psk == PS_CONST_ALPHA || psk == PS_MUL_CONST_ALPHA) ? 3 :
                               (alp_tex_only ? 1 : (alp_tfactor ? 2 : 0));
                fill_rigid_pc(&rigid_pc, vs, col_mode, alp_mode, col_comp, alp_comp,
                              tf_r, tf_g, tf_b, tf_a, ps_a);
                gpu_rigid_vb_addr = static_pool_addr + vb_res->gpu_buf_off + base_vtx * (uint32_t)sizeof(X360RigidVtx);
                gpu_rigid_vb_bytes = (vb_res->gpu_buf_nverts - base_vtx) * (uint32_t)sizeof(X360RigidVtx);
                use_gpu_rigid = 1;
                vs->prof_verts += n_verts;
                vs->prof_draws++;
                frame_gpu_rigid_draws++;
                frame_gpu_rigid_verts += n_verts;
            }
        }
    }

    uint32_t vtx_lo = 0, shade_verts = n_verts;
    int use_remap = 0;
    int have_ib16_cache = 0;
    uint32_t vbytes = 0, vbuf_addr = 0;
    volatile uint32_t *vbuf_mem = NULL;
    int vs_gpu_mvp = 0;
    float vs_mvp[16];
    if (!use_gpu_rigid) {
    if (idx_va && n_idx > 0) {
        if (n_verts > 32 && n_verts <= 65536 && n_idx <= 65536) {
            if (++cur_vtx_gen == 0) {
                memset(vtx_gen, 0, sizeof vtx_gen);
                cur_vtx_gen = 1;
            }
            uint32_t nu = 0;
            if (idx_32) {
                for (uint32_t k = 0; k < n_idx; k++) {
                    uint32_t idx = rd_u32le(ib_ptr + k * 4);
                    idx = (idx >= min_vtx) ? (idx - min_vtx) : 0;
                    if (idx >= n_verts) idx = n_verts - 1;
                    if (vtx_gen[idx] != cur_vtx_gen) {
                        vtx_gen[idx] = cur_vtx_gen;
                        vtx_remap[idx] = (uint16_t)nu;
                        vtx_src_list[nu++] = (uint16_t)idx;
                    }
                }
            } else {
                for (uint32_t k = 0; k < n_idx; k++) {
                    uint32_t idx = rd_u16le(ib_ptr + k * 2);
                    idx = (idx >= min_vtx) ? (idx - min_vtx) : 0;
                    if (idx >= n_verts) idx = n_verts - 1;
                    if (vtx_gen[idx] != cur_vtx_gen) {
                        vtx_gen[idx] = cur_vtx_gen;
                        vtx_remap[idx] = (uint16_t)nu;
                        vtx_src_list[nu++] = (uint16_t)idx;
                    }
                    remap_ib16[k] = vtx_remap[idx];
                }
                have_ib16_cache = 1;
            }
            use_remap = 1;
            shade_verts = nu;
        } else {
            uint32_t lo = n_verts - 1, hi = 0;
            if (idx_32) {
                for (uint32_t k = 0; k < n_idx; k++) {
                    uint32_t idx = rd_u32le(ib_ptr + k * 4);
                    idx = (idx >= min_vtx) ? (idx - min_vtx) : 0;
                    if (idx >= n_verts) idx = n_verts - 1;
                    if (idx < lo) lo = idx;
                    if (idx > hi) hi = idx;
                }
            } else {
                for (uint32_t k = 0; k < n_idx; k++) {
                    uint32_t idx = rd_u16le(ib_ptr + k * 2);
                    idx = (idx >= min_vtx) ? (idx - min_vtx) : 0;
                    if (idx >= n_verts) idx = n_verts - 1;
                    if (idx < lo) lo = idx;
                    if (idx > hi) hi = idx;
                }
            }
            vtx_lo = lo;
            shade_verts = hi - lo + 1;
        }
    }
    if (!shade_verts) return;

    vbytes = shade_verts * (uint32_t)sizeof(X360Vtx);
    uint32_t ibytes = idx_va ? ((n_idx * (idx_32 ? 4u : 2u) + 15u) & ~15u) : 0;
    if (scratch_pos + ((vbytes + 15u) & ~15u) + ibytes > XENOS_SCRATCH_HALF) {
        xsdk_gpu_wait(xsdk_gpu_fence(), 2000);
        scratch_pos = 0;
        frame_scratch_wraps++;
    }

    vbuf_mem = xenos_scratch_alloc(vbytes, &vbuf_addr);

    X360Vtx vbatch[32];
    if (vs && vs->has_func) {
        if (vs->has_consts) {
            for (int k = 0; k < 96; k++)
                if (vs->const_set[k]) memcpy(xdev->vsc[k], vs->consts[k], 16);
        }
        const uint8_t *st_ptr[16];
        uint32_t st_stride[16];
        st_ptr[0] = (const uint8_t *)GPTR(stream_va);
        st_stride[0] = stride;
        for (int s = 1; s < 16; s++) {
            XRes *vb = res_of(xdev->stream[s]);
            st_ptr[s] = vb ? (const uint8_t *)GPTR(vb->mem + (base_vtx + min_vtx) * xdev->stride[s]) : NULL;
            st_stride[s] = xdev->stride[s];
        }
        int col_mode = col_tex_only ? 1 : (col_tfactor ? 2 : 0);
        int alp_mode = (psk == PS_CONST_ALPHA || psk == PS_MUL_CONST_ALPHA) ? 3 :
                       (alp_tex_only ? 1 : (alp_tfactor ? 2 : 0));

        vs->prof_verts += shade_verts;
        vs->prof_draws++;
        frame_vs_verts += shade_verts;

        if (vs->fast_kind >= 1 && vs->fast_kind <= 5) {
            const float *m0 = xdev->vsc[vs->mvp_base + 0];
            const float *m1 = xdev->vsc[vs->mvp_base + 1];
            const float *m2 = xdev->vsc[vs->mvp_base + 2];
            const float *m3 = xdev->vsc[vs->mvp_base + 3];
            vs_mvp[0]  = m0[0]; vs_mvp[1]  = m1[0]; vs_mvp[2]  = m2[0]; vs_mvp[3]  = m3[0];
            vs_mvp[4]  = m0[1]; vs_mvp[5]  = m1[1]; vs_mvp[6]  = m2[1]; vs_mvp[7]  = m3[1];
            vs_mvp[8]  = m0[2]; vs_mvp[9]  = m1[2]; vs_mvp[10] = m2[2]; vs_mvp[11] = m3[2];
            vs_mvp[12] = m0[3]; vs_mvp[13] = m1[3]; vs_mvp[14] = m2[3]; vs_mvp[15] = m3[3];
            vs_gpu_mvp = 1;
        }

        if (vs->fast_kind == 1) {
            /* VS_FAST_MVP: 刚体变换完全交给 Xenos GPU 顶点着色器 */
            frame_vs_fast_verts += shade_verts;
            int pr = vs->pos_reg;
            int ps_st = vs->in[pr].stream;
            const uint8_t *pptr = (ps_st >= 0 && ps_st < 16 && st_ptr[ps_st]) ? (st_ptr[ps_st] + (uint32_t)vs->in[pr].off) : NULL;
            uint32_t pstr = (ps_st >= 0 && ps_st < 16) ? st_stride[ps_st] : 0;
            int ptype = vs->in[pr].type & 7;

            const uint8_t *cptr = NULL;
            uint32_t cstr = 0;
            int ctype = 0;
            float cr_c = 1.0f, cg_c = 1.0f, cb_c = 1.0f, ca_c = 1.0f;
            if (vs->col_kind == 1) {
                int cr = vs->col_reg;
                int cs_st = vs->in[cr].stream;
                if (cs_st >= 0 && cs_st < 16 && st_ptr[cs_st]) {
                    cptr = st_ptr[cs_st] + (uint32_t)vs->in[cr].off;
                    cstr = st_stride[cs_st];
                    ctype = vs->in[cr].type & 7;
                }
            } else if (vs->col_kind == 2) {
                const float *cv = xdev->vsc[vs->col_reg];
                cr_c = cv[0]; cg_c = cv[1]; cb_c = cv[2]; ca_c = cv[3];
            }

            const uint8_t *tptr = NULL;
            uint32_t tstr = 0;
            int ttype = 0;
            float tu_c = 0.0f, tv_c = 0.0f;
            if (vs->tex_kind == 1) {
                int tr = vs->tex_reg;
                int ts_st = vs->in[tr].stream;
                if (ts_st >= 0 && ts_st < 16 && st_ptr[ts_st]) {
                    tptr = st_ptr[ts_st] + (uint32_t)vs->in[tr].off;
                    tstr = st_stride[ts_st];
                    ttype = vs->in[tr].type & 7;
                }
            } else if (vs->tex_kind == 2) {
                const float *tv = xdev->vsc[vs->tex_reg];
                tu_c = tv[0]; tv_c = tv[1];
            }

            float cr_fix = (col_mode == 1) ? 1.0f : (col_mode == 2 ? tf_r : clamp01(cr_c));
            float cg_fix = (col_mode == 1) ? 1.0f : (col_mode == 2 ? tf_g : clamp01(cg_c));
            float cb_fix = (col_mode == 1) ? 1.0f : (col_mode == 2 ? tf_b : clamp01(cb_c));
            if (col_comp && (col_mode != 0 || !cptr)) { cr_fix = 1.0f - cr_fix; cg_fix = 1.0f - cg_fix; cb_fix = 1.0f - cb_fix; }
            float ca_fix = (alp_mode == 3) ? ps_a : (alp_mode == 1 ? 1.0f : (alp_mode == 2 ? tf_a : clamp01(ca_c)));
            if (alp_comp && (alp_mode != 0 || !cptr)) ca_fix = 1.0f - ca_fix;

            int need_col_v = (cptr != NULL) && (col_mode == 0 || alp_mode == 0);
            for (uint32_t base = 0; base < shade_verts; base += 32) {
                uint32_t cnt = shade_verts - base;
                if (cnt > 32) cnt = 32;
                for (uint32_t b = 0; b < cnt; b++) {
                    uint32_t src_i = use_remap ? (uint32_t)vtx_src_list[base + b] : (vtx_lo + base + b);
                    X360Vtx *vo = &vbatch[b];
                    if (pptr) {
                        const uint8_t *pp = pptr + src_i * pstr;
                        if (ptype == 2) {
                            vo->x = rd_f32le(pp);
                            vo->y = rd_f32le(pp + 4);
                            vo->z = rd_f32le(pp + 8);
                            vo->w = 1.0f;
                        } else {
                            float tmp[4];
                            read_vs_attr_ptr(pp, ptype, tmp);
                            vo->x = tmp[0]; vo->y = tmp[1]; vo->z = tmp[2]; vo->w = tmp[3];
                        }
                    } else {
                        vo->x = 0.0f; vo->y = 0.0f; vo->z = 0.0f; vo->w = 1.0f;
                    }
                    if (need_col_v) {
                        float tmp[4];
                        const uint8_t *cp = cptr + src_i * cstr;
                        if (ctype == 4) {
                            uint32_t cc = rd_u32le(cp);
                            tmp[0] = ((cc >> 16) & 0xFF) * (1.0f / 255.0f);
                            tmp[1] = ((cc >> 8) & 0xFF) * (1.0f / 255.0f);
                            tmp[2] = (cc & 0xFF) * (1.0f / 255.0f);
                            tmp[3] = ((cc >> 24) & 0xFF) * (1.0f / 255.0f);
                        } else {
                            read_vs_attr_ptr(cp, ctype, tmp);
                        }
                        if (col_mode == 0) {
                            float r = clamp01(tmp[0]), g = clamp01(tmp[1]), bl = clamp01(tmp[2]);
                            if (col_comp) { r = 1.0f - r; g = 1.0f - g; bl = 1.0f - bl; }
                            vo->r = r; vo->g = g; vo->b = bl;
                        } else {
                            vo->r = cr_fix; vo->g = cg_fix; vo->b = cb_fix;
                        }
                        if (alp_mode == 0) {
                            float a = clamp01(tmp[3]);
                            if (alp_comp) a = 1.0f - a;
                            vo->a = a;
                        } else {
                            vo->a = ca_fix;
                        }
                    } else {
                        vo->r = cr_fix; vo->g = cg_fix; vo->b = cb_fix; vo->a = ca_fix;
                    }
                    if (tptr) {
                        const uint8_t *tp = tptr + src_i * tstr;
                        if (ttype == 1) {
                            vo->u = rd_f32le(tp);
                            vo->v = rd_f32le(tp + 4);
                        } else {
                            float tmp[4];
                            read_vs_attr_ptr(tp, ttype, tmp);
                            vo->u = tmp[0]; vo->v = tmp[1];
                        }
                    } else {
                        vo->u = tu_c; vo->v = tv_c;
                    }
                }
                volatile uint32_t *dst = vbuf_mem + (base * (uint32_t)sizeof(X360Vtx)) / 4u;
                const uint32_t *src32 = (const uint32_t *)vbatch;
                uint32_t nwords = (cnt * (uint32_t)sizeof(X360Vtx)) / 4u;
                for (uint32_t w = 0; w < nwords; w++) dst[w] = src32[w];
            }
        } else if (vs->fast_kind == 3) {
            /* VS_FAST_SKIN_LIT: 原生 C 展开角色骨骼蒙皮 + 点光/方向光 + GPU 硬件 MVP(c10..c13) */
            frame_vs_fast_verts += shade_verts;
            int nb = vs->skin_bones, np = vs->skin_pts, hrim = vs->skin_rim;
            const uint8_t *pptr = (vs->in[0].stream >= 0 && vs->in[0].stream < 16 && st_ptr[vs->in[0].stream]) ? (st_ptr[vs->in[0].stream] + (uint32_t)vs->in[0].off) : NULL;
            uint32_t pstr = (vs->in[0].stream >= 0 && vs->in[0].stream < 16) ? st_stride[vs->in[0].stream] : 0;
            int ptype = vs->in[0].type & 7;

            const uint8_t *nptr = (vs->in[1].stream >= 0 && vs->in[1].stream < 16 && st_ptr[vs->in[1].stream]) ? (st_ptr[vs->in[1].stream] + (uint32_t)vs->in[1].off) : NULL;
            uint32_t nstr = (vs->in[1].stream >= 0 && vs->in[1].stream < 16) ? st_stride[vs->in[1].stream] : 0;
            int ntype = vs->in[1].type & 7;

            const uint8_t *tptr = (vs->in[2].stream >= 0 && vs->in[2].stream < 16 && st_ptr[vs->in[2].stream]) ? (st_ptr[vs->in[2].stream] + (uint32_t)vs->in[2].off) : NULL;
            uint32_t tstr = (vs->in[2].stream >= 0 && vs->in[2].stream < 16) ? st_stride[vs->in[2].stream] : 0;
            int ttype = vs->in[2].type & 7;

            const uint8_t *iptr = (vs->in[3].stream >= 0 && vs->in[3].stream < 16 && st_ptr[vs->in[3].stream]) ? (st_ptr[vs->in[3].stream] + (uint32_t)vs->in[3].off) : NULL;
            uint32_t istr = (vs->in[3].stream >= 0 && vs->in[3].stream < 16) ? st_stride[vs->in[3].stream] : 0;
            int itype = vs->in[3].type & 7;

            const uint8_t *wptr = (nb > 1 && vs->in[4].stream >= 0 && vs->in[4].stream < 16 && st_ptr[vs->in[4].stream]) ? (st_ptr[vs->in[4].stream] + (uint32_t)vs->in[4].off) : NULL;
            uint32_t wstr = (nb > 1 && vs->in[4].stream >= 0 && vs->in[4].stream < 16) ? st_stride[vs->in[4].stream] : 0;
            int wtype = (nb > 1) ? (vs->in[4].type & 7) : 0;

            const float (*cc)[4] = xdev->vsc;
            const float c0x = cc[0][0], c0y = cc[0][1], c0z = cc[0][2];
            const float c1x = cc[1][0], c1y = cc[1][1], c1w = cc[1][3];
            const float c5x = cc[5][0], c5y = cc[5][1], c5z = cc[5][2], c5w = cc[5][3];
            const float c8x = cc[8][0], c8y = cc[8][1], c8z = cc[8][2], c8w = cc[8][3];
            const float c9x = cc[9][0], c9y = cc[9][1], c9z = cc[9][2], c9w = cc[9][3];
            const float d0x = cc[14][0], d0y = cc[14][1], d0z = cc[14][2];
            const float d1x = cc[15][0], d1y = cc[15][1], d1z = cc[15][2];
            const float d2x = cc[16][0], d2y = cc[16][1], d2z = cc[16][2];
            const float dc0x = cc[18][0], dc0y = cc[18][1], dc0z = cc[18][2];
            const float dc1x = cc[19][0], dc1y = cc[19][1], dc1z = cc[19][2];
            const float dc2x = cc[20][0], dc2y = cc[20][1], dc2z = cc[20][2];
            const float base_a = c1w * c8w + c9w;
            int need_lit = (col_mode == 0) || (alp_mode == 0 && hrim);

            for (uint32_t base = 0; base < shade_verts; base += 32) {
                uint32_t cnt = shade_verts - base;
                if (cnt > 32) cnt = 32;
                for (uint32_t b = 0; b < cnt; b++) {
                    uint32_t src_i = use_remap ? (uint32_t)vtx_src_list[base + b] : (vtx_lo + base + b);
                    float v0x = 0.0f, v0y = 0.0f, v0z = 0.0f, v0w = 1.0f;
                    if (pptr) {
                        const uint8_t *pp = pptr + src_i * pstr;
                        if (ptype == 2) {
                            v0x = rd_f32le(pp); v0y = rd_f32le(pp + 4); v0z = rd_f32le(pp + 8);
                        } else {
                            float tmp[4]; read_vs_attr_ptr(pp, ptype, tmp);
                            v0x = tmp[0]; v0y = tmp[1]; v0z = tmp[2]; v0w = tmp[3];
                        }
                    }
                    float v1x = 0.0f, v1y = 0.0f, v1z = 0.0f;
                    if (need_lit && nptr) {
                        const uint8_t *np_p = nptr + src_i * nstr;
                        if (ntype == 2) {
                            v1x = rd_f32le(np_p); v1y = rd_f32le(np_p + 4); v1z = rd_f32le(np_p + 8);
                        } else {
                            float tmp[4]; read_vs_attr_ptr(np_p, ntype, tmp);
                            v1x = tmp[0]; v1y = tmp[1]; v1z = tmp[2];
                        }
                    }
                    int bi[4] = {0, 0, 0, 0};
                    if (iptr) {
                        const uint8_t *ip = iptr + src_i * istr;
                        if (itype == 5) {
                            uint32_t raw = rd_u32le(ip);
                            bi[0] = (int)(raw & 0xFFu);
                            bi[1] = (int)((raw >> 8) & 0xFFu);
                            bi[2] = (int)((raw >> 16) & 0xFFu);
                            bi[3] = (int)((raw >> 24) & 0xFFu);
                        } else {
                            float tmp[4]; read_vs_attr_ptr(ip, itype, tmp);
                            bi[0] = fast_round_a0(tmp[0]); bi[1] = fast_round_a0(tmp[1]);
                            bi[2] = fast_round_a0(tmp[2]); bi[3] = fast_round_a0(tmp[3]);
                        }
                    }
                    float bw[4] = {1.0f, 0.0f, 0.0f, 0.0f};
                    if (nb > 1 && wptr) {
                        const uint8_t *wp = wptr + src_i * wstr;
                        if (wtype == 3) {
                            bw[0] = rd_f32le(wp); bw[1] = rd_f32le(wp + 4);
                            bw[2] = rd_f32le(wp + 8); bw[3] = rd_f32le(wp + 12);
                        } else if (wtype == 2) {
                            bw[0] = rd_f32le(wp); bw[1] = rd_f32le(wp + 4); bw[2] = rd_f32le(wp + 8); bw[3] = 1.0f;
                        } else if (wtype == 1) {
                            bw[0] = rd_f32le(wp); bw[1] = rd_f32le(wp + 4); bw[2] = 0.0f; bw[3] = 1.0f;
                        } else {
                            read_vs_attr_ptr(wp, wtype, bw);
                        }
                    }

                    float r0x = 0.0f, r0y = 0.0f, r0z = 0.0f;
                    float r1x = 0.0f, r1y = 0.0f, r1z = 0.0f;
                    int b0 = bi[0];
                    if ((unsigned)b0 <= 93u) {
                        const float *m0 = cc[b0], *m1 = cc[b0 + 1], *m2 = cc[b0 + 2];
                        r0x = v0x * m0[0] + v0y * m0[1] + v0z * m0[2] + v0w * m0[3];
                        r0y = v0x * m1[0] + v0y * m1[1] + v0z * m1[2] + v0w * m1[3];
                        r0z = v0x * m2[0] + v0y * m2[1] + v0z * m2[2] + v0w * m2[3];
                        if (need_lit) {
                            r1x = v1x * m0[0] + v1y * m0[1] + v1z * m0[2];
                            r1y = v1x * m1[0] + v1y * m1[1] + v1z * m1[2];
                            r1z = v1x * m2[0] + v1y * m2[1] + v1z * m2[2];
                        }
                    }
                    if (nb > 1) {
                        float w0 = bw[0];
                        r0x *= w0; r0y *= w0; r0z *= w0;
                        if (need_lit) { r1x *= w0; r1y *= w0; r1z *= w0; }
                        for (int kb = 1; kb < nb; kb++) {
                            int bk = bi[kb];
                            float wk = bw[kb];
                            if ((unsigned)bk <= 93u) {
                                const float *m0 = cc[bk], *m1 = cc[bk + 1], *m2 = cc[bk + 2];
                                r0x += (v0x * m0[0] + v0y * m0[1] + v0z * m0[2] + v0w * m0[3]) * wk;
                                r0y += (v0x * m1[0] + v0y * m1[1] + v0z * m1[2] + v0w * m1[3]) * wk;
                                r0z += (v0x * m2[0] + v0y * m2[1] + v0z * m2[2] + v0w * m2[3]) * wk;
                                if (need_lit) {
                                    r1x += (v1x * m0[0] + v1y * m0[1] + v1z * m0[2]) * wk;
                                    r1y += (v1x * m1[0] + v1y * m1[1] + v1z * m1[2]) * wk;
                                    r1z += (v1x * m2[0] + v1y * m2[1] + v1z * m2[2]) * wk;
                                }
                            }
                        }
                    }

                    X360Vtx *vo = &vbatch[b];
                    vo->x = r0x; vo->y = r0y; vo->z = r0z; vo->w = c1w;

                    float od0r = 1.0f, od0g = 1.0f, od0b = 1.0f, od0a = base_a;
                    if (need_lit) {
                        float invn = fast_rsq(r1x * r1x + r1y * r1y + r1z * r1z);
                        r1x *= invn; r1y *= invn; r1z *= invn;
                        if (col_mode == 0) {
                            float lr = c0x, lg = c0y, lb = c0z;
                            for (int kp = 0; kp < np; kp++) {
                                int pb = 22 + 3 * kp;
                                float dx = r0x - cc[pb][0], dy = r0y - cc[pb][1], dz = r0z - cc[pb][2];
                                float invd = fast_rsq(dx * dx + dy * dy + dz * dz);
                                float nd = (dx * r1x + dy * r1y + dz * r1z) * invd;
                                float at = invd * cc[pb + 2][0] + cc[pb + 2][1];
                                if (nd < c0x) nd = c0x;
                                if (nd > c1x) nd = c1x;
                                if (at < c0y) at = c0y;
                                if (at > c1y) at = c1y;
                                float pw = nd * at;
                                lr += pw * cc[pb + 1][0];
                                lg += pw * cc[pb + 1][1];
                                lb += pw * cc[pb + 1][2];
                            }
                            float dd0 = r1x * d0x + r1y * d0y + r1z * d0z;
                            float dd1 = r1x * d1x + r1y * d1y + r1z * d1z;
                            float dd2 = r1x * d2x + r1y * d2y + r1z * d2z;
                            if (dd0 < c0x) dd0 = c0x;
                            if (dd1 < c0y) dd1 = c0y;
                            if (dd2 < c0z) dd2 = c0z;
                            lr += dd0 * dc0x + dd1 * dc1x + dd2 * dc2x;
                            lg += dd0 * dc0y + dd1 * dc1y + dd2 * dc2y;
                            lb += dd0 * dc0z + dd1 * dc1z + dd2 * dc2z;
                            od0r = lr * c8x + c9x;
                            od0g = lg * c8y + c9y;
                            od0b = lb * c8z + c9z;
                        }
                        if (hrim) od0a = (r1x * c5x + r1y * c5y + r1z * c5z) + c5w;
                    }

                    if (col_mode == 0) {
                        vo->r = clamp01(od0r); vo->g = clamp01(od0g); vo->b = clamp01(od0b);
                    } else if (col_mode == 1) {
                        vo->r = 1.0f; vo->g = 1.0f; vo->b = 1.0f;
                    } else {
                        vo->r = tf_r; vo->g = tf_g; vo->b = tf_b;
                    }
                    if (col_comp) { vo->r = 1.0f - vo->r; vo->g = 1.0f - vo->g; vo->b = 1.0f - vo->b; }
                    vo->a = (alp_mode == 3) ? ps_a : ((alp_mode == 0) ? clamp01(od0a) : (alp_mode == 1 ? 1.0f : tf_a));
                    if (alp_comp) vo->a = 1.0f - vo->a;

                    if (tptr) {
                        const uint8_t *tp = tptr + src_i * tstr;
                        if (ttype == 1) {
                            vo->u = rd_f32le(tp); vo->v = rd_f32le(tp + 4);
                        } else {
                            float tmp[4]; read_vs_attr_ptr(tp, ttype, tmp);
                            vo->u = tmp[0]; vo->v = tmp[1];
                        }
                    } else {
                        vo->u = 0.0f; vo->v = 0.0f;
                    }
                }
                volatile uint32_t *dst = vbuf_mem + (base * (uint32_t)sizeof(X360Vtx)) / 4u;
                const uint32_t *src32 = (const uint32_t *)vbatch;
                uint32_t nwords = (cnt * (uint32_t)sizeof(X360Vtx)) / 4u;
                for (uint32_t w = 0; w < nwords; w++) dst[w] = src32[w];
            }
        } else if (vs->fast_kind == 4) {
            /* VS_FAST_RIGID_LIT: 原生 C 展开 120 个刚体场景/户外光照着色器 + GPU 硬件 MVP(c7..c10) */
            frame_vs_fast_verts += shade_verts;
            int nd = vs->rigid_dirs, np = vs->rigid_pts, tm = vs->rigid_tail;
            const uint8_t *pptr = (vs->in[0].stream >= 0 && vs->in[0].stream < 16 && st_ptr[vs->in[0].stream]) ? (st_ptr[vs->in[0].stream] + (uint32_t)vs->in[0].off) : NULL;
            uint32_t pstr = (vs->in[0].stream >= 0 && vs->in[0].stream < 16) ? st_stride[vs->in[0].stream] : 0;
            int ptype = vs->in[0].type & 7;

            const uint8_t *cptr = (vs->in[1].stream >= 0 && vs->in[1].stream < 16 && st_ptr[vs->in[1].stream]) ? (st_ptr[vs->in[1].stream] + (uint32_t)vs->in[1].off) : NULL;
            uint32_t cstr = (vs->in[1].stream >= 0 && vs->in[1].stream < 16) ? st_stride[vs->in[1].stream] : 0;
            int ctype = vs->in[1].type & 7;

            const uint8_t *tptr = (vs->in[2].stream >= 0 && vs->in[2].stream < 16 && st_ptr[vs->in[2].stream]) ? (st_ptr[vs->in[2].stream] + (uint32_t)vs->in[2].off) : NULL;
            uint32_t tstr = (vs->in[2].stream >= 0 && vs->in[2].stream < 16) ? st_stride[vs->in[2].stream] : 0;
            int ttype = vs->in[2].type & 7;

            const uint8_t *nptr = ((nd > 0 || np > 0) && vs->in[3].stream >= 0 && vs->in[3].stream < 16 && st_ptr[vs->in[3].stream]) ? (st_ptr[vs->in[3].stream] + (uint32_t)vs->in[3].off) : NULL;
            uint32_t nstr = (vs->in[3].stream >= 0 && vs->in[3].stream < 16) ? st_stride[vs->in[3].stream] : 0;
            int ntype = vs->in[3].type & 7;

            const float (*cc)[4] = xdev->vsc;
            float c0x = cc[0][0], c0y = cc[0][1], c0z = cc[0][2], c0w = cc[0][3];
            float c1x = cc[1][0], c1w = cc[1][3];
            float c5x = cc[5][0], c5y = cc[5][1], c5z = cc[5][2], c5w = cc[5][3];
            float c6x = cc[6][0], c6y = cc[6][1], c6z = cc[6][2], c6w = cc[6][3];
            float amb_r = cc[18][0], amb_g = cc[18][1], amb_b = cc[18][2], amb_a = cc[18][3];
            float d0x = cc[11][0], d0y = cc[11][1], d0z = cc[11][2];
            float d1x = cc[12][0], d1y = cc[12][1], d1z = cc[12][2];
            float d2x = cc[13][0], d2y = cc[13][1], d2z = cc[13][2];
            float dc0r = cc[15][0], dc0g = cc[15][1], dc0b = cc[15][2], dc0a = cc[15][3];
            float dc1r = cc[16][0], dc1g = cc[16][1], dc1b = cc[16][2], dc1a = cc[16][3];
            float dc2r = cc[17][0], dc2g = cc[17][1], dc2b = cc[17][2], dc2a = cc[17][3];

            int need_col = (col_mode == 0 || alp_mode == 0);
            int need_lit = need_col && (nd > 0 || np > 0);
            int need_lw = (alp_mode == 0) && (tm == 0 || tm == 2 || tm == 4);
            float cr_fix = (col_mode == 1) ? 1.0f : tf_r;
            float cg_fix = (col_mode == 1) ? 1.0f : tf_g;
            float cb_fix = (col_mode == 1) ? 1.0f : tf_b;
            if (col_comp && col_mode != 0) { cr_fix = 1.0f - cr_fix; cg_fix = 1.0f - cg_fix; cb_fix = 1.0f - cb_fix; }
            float ca_fix = (alp_mode == 3) ? ps_a : (alp_mode == 1 ? 1.0f : tf_a);
            if (alp_comp && alp_mode != 0) ca_fix = 1.0f - ca_fix;

            for (uint32_t base = 0; base < shade_verts; base += 32) {
                uint32_t cnt = shade_verts - base;
                if (cnt > 32) cnt = 32;
                for (uint32_t b = 0; b < cnt; b++) {
                    uint32_t src_i = use_remap ? (uint32_t)vtx_src_list[base + b] : (vtx_lo + base + b);
                    X360Vtx *vo = &vbatch[b];
                    float vx = 0.0f, vy = 0.0f, vz = 0.0f, vw = 1.0f;
                    if (pptr) {
                        const uint8_t *pp = pptr + src_i * pstr;
                        if (ptype == 2) {
                            vx = rd_f32le(pp); vy = rd_f32le(pp + 4); vz = rd_f32le(pp + 8);
                        } else {
                            float tmp[4]; read_vs_attr_ptr(pp, ptype, tmp);
                            vx = tmp[0]; vy = tmp[1]; vz = tmp[2]; vw = tmp[3];
                        }
                    }
                    vo->x = vx; vo->y = vy; vo->z = vz; vo->w = vw;

                    if (need_col) {
                        float lr = amb_r, lg = amb_g, lb = amb_b, lw = amb_a;
                        if (need_lit) {
                            float nx = 0.0f, ny = 0.0f, nz = 0.0f;
                            if (nptr) {
                                const uint8_t *np_p = nptr + src_i * nstr;
                                if (ntype == 2) {
                                    nx = rd_f32le(np_p); ny = rd_f32le(np_p + 4); nz = rd_f32le(np_p + 8);
                                } else {
                                    float tmp[4]; read_vs_attr_ptr(np_p, ntype, tmp);
                                    nx = tmp[0]; ny = tmp[1]; nz = tmp[2];
                                }
                            }
                            if (nd >= 1) {
                                float dd0 = nx * d0x + ny * d0y + nz * d0z;
                                if (dd0 < c0x) dd0 = c0x;
                                lr += dd0 * dc0r; lg += dd0 * dc0g; lb += dd0 * dc0b;
                                if (need_lw) lw += dd0 * dc0a;
                                if (nd >= 2) {
                                    float dd1 = nx * d1x + ny * d1y + nz * d1z;
                                    if (dd1 < c0y) dd1 = c0y;
                                    lr += dd1 * dc1r; lg += dd1 * dc1g; lb += dd1 * dc1b;
                                    if (need_lw) lw += dd1 * dc1a;
                                    if (nd >= 3) {
                                        float dd2 = nx * d2x + ny * d2y + nz * d2z;
                                        if (dd2 < c0z) dd2 = c0z;
                                        lr += dd2 * dc2r; lg += dd2 * dc2g; lb += dd2 * dc2b;
                                        if (need_lw) lw += dd2 * dc2a;
                                    }
                                }
                            }
                            for (int kp = 0; kp < np; kp++) {
                                int pb = 19 + 3 * kp;
                                float dx = cc[pb][0] - vx, dy = cc[pb][1] - vy, dz = cc[pb][2] - vz;
                                float invd = fast_rsq(dx * dx + dy * dy + dz * dz);
                                float ndotl = (dx * nx + dy * ny + dz * nz) * invd;
                                if (ndotl < c0w) ndotl = c0w;
                                float att = invd * cc[pb + 2][0] + cc[pb + 2][1];
                                if (att < c0w) att = c0w;
                                if (att > c1w) att = c1w;
                                float pw = ndotl * att;
                                lr += pw * cc[pb + 1][0];
                                lg += pw * cc[pb + 1][1];
                                lb += pw * cc[pb + 1][2];
                                if (need_lw) lw += pw * cc[pb + 1][3];
                            }
                        }
                        if (tm == 1 || tm == 3) lw = c1x;
                        else if (tm == 5) lw = c0x;

                        float v1r = 0.0f, v1g = 0.0f, v1b = 0.0f, v1a = 1.0f;
                        if (cptr) {
                            const uint8_t *cp = cptr + src_i * cstr;
                            if (ctype == 4) {
                                uint32_t cv = rd_u32le(cp);
                                v1r = ((cv >> 16) & 0xFF) * (1.0f / 255.0f);
                                v1g = ((cv >> 8) & 0xFF) * (1.0f / 255.0f);
                                v1b = (cv & 0xFF) * (1.0f / 255.0f);
                                v1a = ((cv >> 24) & 0xFF) * (1.0f / 255.0f);
                            } else {
                                float tmp[4]; read_vs_attr_ptr(cp, ctype, tmp);
                                v1r = tmp[0]; v1g = tmp[1]; v1b = tmp[2]; v1a = tmp[3];
                            }
                        }
                        float od0r, od0g, od0b, od0a;
                        if (tm <= 1) {
                            od0r = lr * v1r; od0g = lg * v1g; od0b = lb * v1b; od0a = lw * v1a;
                        } else if (tm <= 3) {
                            od0r = lr * (v1r + c5x); od0g = lg * (v1g + c5y); od0b = lb * (v1b + c5z); od0a = lw * (v1a + c5w);
                        } else {
                            od0r = lr * c6x + v1r; od0g = lg * c6y + v1g; od0b = lb * c6z + v1b; od0a = lw * c6w + v1a;
                        }
                        if (col_mode == 0) {
                            float r = clamp01(od0r), g = clamp01(od0g), bl = clamp01(od0b);
                            if (col_comp) { r = 1.0f - r; g = 1.0f - g; bl = 1.0f - bl; }
                            vo->r = r; vo->g = g; vo->b = bl;
                        } else {
                            vo->r = cr_fix; vo->g = cg_fix; vo->b = cb_fix;
                        }
                        if (alp_mode == 0) {
                            float a = clamp01(od0a);
                            if (alp_comp) a = 1.0f - a;
                            vo->a = a;
                        } else {
                            vo->a = ca_fix;
                        }
                    } else {
                        vo->r = cr_fix; vo->g = cg_fix; vo->b = cb_fix; vo->a = ca_fix;
                    }

                    if (tptr) {
                        const uint8_t *tp = tptr + src_i * tstr;
                        if (ttype == 1) {
                            vo->u = rd_f32le(tp); vo->v = rd_f32le(tp + 4);
                        } else {
                            float tmp[4]; read_vs_attr_ptr(tp, ttype, tmp);
                            vo->u = tmp[0]; vo->v = tmp[1];
                        }
                    } else {
                        vo->u = 0.0f; vo->v = 0.0f;
                    }
                }
                volatile uint32_t *dst = vbuf_mem + (base * (uint32_t)sizeof(X360Vtx)) / 4u;
                const uint32_t *src32 = (const uint32_t *)vbatch;
                uint32_t nwords = (cnt * (uint32_t)sizeof(X360Vtx)) / 4u;
                for (uint32_t w = 0; w < nwords; w++) dst[w] = src32[w];
            }
        } else if (vs->fast_kind == 5) {
            /* VS_FAST_SKIN_UNLIT: 原生 C 展开 1..4 骨骼未光照蒙皮着色器 + GPU 硬件 MVP(c10..c13) */
            frame_vs_fast_verts += shade_verts;
            int nb = vs->skin_bones;
            const uint8_t *pptr = (vs->in[0].stream >= 0 && vs->in[0].stream < 16 && st_ptr[vs->in[0].stream]) ? (st_ptr[vs->in[0].stream] + (uint32_t)vs->in[0].off) : NULL;
            uint32_t pstr = (vs->in[0].stream >= 0 && vs->in[0].stream < 16) ? st_stride[vs->in[0].stream] : 0;
            int ptype = vs->in[0].type & 7;

            const uint8_t *tptr = (vs->in[2].stream >= 0 && vs->in[2].stream < 16 && st_ptr[vs->in[2].stream]) ? (st_ptr[vs->in[2].stream] + (uint32_t)vs->in[2].off) : NULL;
            uint32_t tstr = (vs->in[2].stream >= 0 && vs->in[2].stream < 16) ? st_stride[vs->in[2].stream] : 0;
            int ttype = vs->in[2].type & 7;

            const uint8_t *iptr = (vs->in[3].stream >= 0 && vs->in[3].stream < 16 && st_ptr[vs->in[3].stream]) ? (st_ptr[vs->in[3].stream] + (uint32_t)vs->in[3].off) : NULL;
            uint32_t istr = (vs->in[3].stream >= 0 && vs->in[3].stream < 16) ? st_stride[vs->in[3].stream] : 0;
            int itype = vs->in[3].type & 7;

            const uint8_t *wptr = (nb > 1 && vs->in[4].stream >= 0 && vs->in[4].stream < 16 && st_ptr[vs->in[4].stream]) ? (st_ptr[vs->in[4].stream] + (uint32_t)vs->in[4].off) : NULL;
            uint32_t wstr = (vs->in[4].stream >= 0 && vs->in[4].stream < 16) ? st_stride[vs->in[4].stream] : 0;
            int wtype = vs->in[4].type & 7;

            const float (*cc)[4] = xdev->vsc;
            float c1w = cc[1][3];
            float cr_fix = (col_mode == 0) ? clamp01(cc[1][0]) : ((col_mode == 1) ? 1.0f : tf_r);
            float cg_fix = (col_mode == 0) ? clamp01(cc[1][1]) : ((col_mode == 1) ? 1.0f : tf_g);
            float cb_fix = (col_mode == 0) ? clamp01(cc[1][2]) : ((col_mode == 1) ? 1.0f : tf_b);
            if (col_comp) { cr_fix = 1.0f - cr_fix; cg_fix = 1.0f - cg_fix; cb_fix = 1.0f - cb_fix; }
            float ca_fix = (alp_mode == 3) ? ps_a : ((alp_mode == 0) ? clamp01(cc[1][3]) : (alp_mode == 1 ? 1.0f : tf_a));
            if (alp_comp) ca_fix = 1.0f - ca_fix;

            for (uint32_t base = 0; base < shade_verts; base += 32) {
                uint32_t cnt = shade_verts - base;
                if (cnt > 32) cnt = 32;
                for (uint32_t b = 0; b < cnt; b++) {
                    uint32_t src_i = use_remap ? (uint32_t)vtx_src_list[base + b] : (vtx_lo + base + b);
                    float v0x = 0.0f, v0y = 0.0f, v0z = 0.0f, v0w = 1.0f;
                    if (pptr) {
                        const uint8_t *pp = pptr + src_i * pstr;
                        if (ptype == 2) {
                            v0x = rd_f32le(pp); v0y = rd_f32le(pp + 4); v0z = rd_f32le(pp + 8);
                        } else {
                            float tmp[4]; read_vs_attr_ptr(pp, ptype, tmp);
                            v0x = tmp[0]; v0y = tmp[1]; v0z = tmp[2]; v0w = tmp[3];
                        }
                    }
                    int bi[4] = {0, 0, 0, 0};
                    if (iptr) {
                        const uint8_t *ip = iptr + src_i * istr;
                        if (itype == 5) {
                            bi[0] = ip[0]; bi[1] = ip[1]; bi[2] = ip[2]; bi[3] = ip[3];
                        } else {
                            float tmp[4]; read_vs_attr_ptr(ip, itype, tmp);
                            bi[0] = (int)tmp[0]; bi[1] = (int)tmp[1]; bi[2] = (int)tmp[2]; bi[3] = (int)tmp[3];
                        }
                    }
                    float bw[4] = {1.0f, 0.0f, 0.0f, 0.0f};
                    if (wptr) {
                        const uint8_t *wp = wptr + src_i * wstr;
                        if (wtype == 3) {
                            bw[0] = rd_f32le(wp); bw[1] = rd_f32le(wp + 4); bw[2] = rd_f32le(wp + 8); bw[3] = rd_f32le(wp + 12);
                        } else {
                            read_vs_attr_ptr(wp, wtype, bw);
                        }
                    }
                    float r0x = 0.0f, r0y = 0.0f, r0z = 0.0f;
                    int b0 = bi[0];
                    if ((unsigned)b0 <= 93u) {
                        const float *m0 = cc[b0], *m1 = cc[b0 + 1], *m2 = cc[b0 + 2];
                        r0x = v0x * m0[0] + v0y * m0[1] + v0z * m0[2] + v0w * m0[3];
                        r0y = v0x * m1[0] + v0y * m1[1] + v0z * m1[2] + v0w * m1[3];
                        r0z = v0x * m2[0] + v0y * m2[1] + v0z * m2[2] + v0w * m2[3];
                    }
                    if (nb > 1) {
                        float w0 = bw[0];
                        r0x *= w0; r0y *= w0; r0z *= w0;
                        for (int kb = 1; kb < nb; kb++) {
                            int bk = bi[kb];
                            float wk = bw[kb];
                            if ((unsigned)bk <= 93u) {
                                const float *m0 = cc[bk], *m1 = cc[bk + 1], *m2 = cc[bk + 2];
                                r0x += (v0x * m0[0] + v0y * m0[1] + v0z * m0[2] + v0w * m0[3]) * wk;
                                r0y += (v0x * m1[0] + v0y * m1[1] + v0z * m1[2] + v0w * m1[3]) * wk;
                                r0z += (v0x * m2[0] + v0y * m2[1] + v0z * m2[2] + v0w * m2[3]) * wk;
                            }
                        }
                    }
                    X360Vtx *vo = &vbatch[b];
                    vo->x = r0x; vo->y = r0y; vo->z = r0z; vo->w = c1w;
                    vo->r = cr_fix; vo->g = cg_fix; vo->b = cb_fix; vo->a = ca_fix;
                    if (tptr) {
                        const uint8_t *tp = tptr + src_i * tstr;
                        if (ttype == 1) {
                            vo->u = rd_f32le(tp); vo->v = rd_f32le(tp + 4);
                        } else {
                            float tmp[4]; read_vs_attr_ptr(tp, ttype, tmp);
                            vo->u = tmp[0]; vo->v = tmp[1];
                        }
                    } else {
                        vo->u = 0.0f; vo->v = 0.0f;
                    }
                }
                volatile uint32_t *dst = vbuf_mem + (base * (uint32_t)sizeof(X360Vtx)) / 4u;
                const uint32_t *src32 = (const uint32_t *)vbatch;
                uint32_t nwords = (cnt * (uint32_t)sizeof(X360Vtx)) / 4u;
                for (uint32_t w = 0; w < nwords; w++) dst[w] = src32[w];
            }
        } else if (vs->fast_kind == 6) {
            /* Shader #2 (0x10000002): 3D 透视公告板/烛火粒子着色器；抵消 V_MENU_SCALE 在 c2.x/c3.x 上重复施加的 hud_scale */
            frame_vs_fast_verts += shade_verts;
            const uint8_t *pptr = (vs->in[0].stream >= 0 && vs->in[0].stream < 16 && st_ptr[vs->in[0].stream]) ? (st_ptr[vs->in[0].stream] + (uint32_t)vs->in[0].off) : NULL;
            uint32_t pstr = (vs->in[0].stream >= 0 && vs->in[0].stream < 16) ? st_stride[vs->in[0].stream] : 0;
            int ptype = vs->in[0].type & 7;
            const uint8_t *cptr = (vs->in[1].stream >= 0 && vs->in[1].stream < 16 && st_ptr[vs->in[1].stream]) ? (st_ptr[vs->in[1].stream] + (uint32_t)vs->in[1].off) : NULL;
            uint32_t cstr = (vs->in[1].stream >= 0 && vs->in[1].stream < 16) ? st_stride[vs->in[1].stream] : 0;
            int ctype = vs->in[1].type & 7;
            const uint8_t *tptr = (vs->in[2].stream >= 0 && vs->in[2].stream < 16 && st_ptr[vs->in[2].stream]) ? (st_ptr[vs->in[2].stream] + (uint32_t)vs->in[2].off) : NULL;
            uint32_t tstr = (vs->in[2].stream >= 0 && vs->in[2].stream < 16) ? st_stride[vs->in[2].stream] : 0;
            int ttype = vs->in[2].type & 7;

            float rcp_c1w = (xdev->vsc[1][3] == 0.0f) ? 3.0e38f : (1.0f / xdev->vsc[1][3]);
            float c2x = xdev->vsc[2][0] * rcp_c1w;
            float c2y = xdev->vsc[2][1] * rcp_c1w;
            float c2z = xdev->vsc[2][2] * rcp_c1w;
            float c3x = xdev->vsc[3][0];
            float c3y = xdev->vsc[3][1];
            float c3z = xdev->vsc[3][2];
            float cr_fix = (col_mode == 1) ? 1.0f : tf_r;
            float cg_fix = (col_mode == 1) ? 1.0f : tf_g;
            float cb_fix = (col_mode == 1) ? 1.0f : tf_b;
            if (col_comp && col_mode != 0) { cr_fix = 1.0f - cr_fix; cg_fix = 1.0f - cg_fix; cb_fix = 1.0f - cb_fix; }
            float ca_fix = (alp_mode == 3) ? ps_a : (alp_mode == 1 ? 1.0f : tf_a);
            if (alp_comp && alp_mode != 0) ca_fix = 1.0f - ca_fix;

            for (uint32_t base = 0; base < shade_verts; base += 32) {
                uint32_t cnt = shade_verts - base;
                if (cnt > 32) cnt = 32;
                for (uint32_t b = 0; b < cnt; b++) {
                    uint32_t src_i = use_remap ? (uint32_t)vtx_src_list[base + b] : (vtx_lo + base + b);
                    X360Vtx *vo = &vbatch[b];
                    float vx = 0.0f, vy = 0.0f, vz = 0.0f, vw = 1.0f;
                    if (pptr) {
                        float tmp[4]; read_vs_attr_ptr(pptr + src_i * pstr, ptype, tmp);
                        vx = tmp[0]; vy = tmp[1]; vz = tmp[2]; vw = tmp[3];
                    }
                    vo->x = (vx * c2x + c3x) * vw;
                    vo->y = (vy * c2y + c3y) * vw;
                    vo->z = (vz * c2z + c3z) * vw;
                    vo->w = vw;
                    if (cptr && (col_mode == 0 || alp_mode == 0)) {
                        float tmp[4];
                        const uint8_t *cp = cptr + src_i * cstr;
                        if (ctype == 4) {
                            uint32_t cc = rd_u32le(cp);
                            tmp[0] = ((cc >> 16) & 0xFF) * (1.0f / 255.0f);
                            tmp[1] = ((cc >> 8) & 0xFF) * (1.0f / 255.0f);
                            tmp[2] = (cc & 0xFF) * (1.0f / 255.0f);
                            tmp[3] = ((cc >> 24) & 0xFF) * (1.0f / 255.0f);
                        } else {
                            read_vs_attr_ptr(cp, ctype, tmp);
                        }
                        if (col_mode == 0) {
                            float r = clamp01(tmp[0]), g = clamp01(tmp[1]), bl = clamp01(tmp[2]);
                            if (col_comp) { r = 1.0f - r; g = 1.0f - g; bl = 1.0f - bl; }
                            vo->r = r; vo->g = g; vo->b = bl;
                        } else { vo->r = cr_fix; vo->g = cg_fix; vo->b = cb_fix; }
                        if (alp_mode == 0) {
                            float a = clamp01(tmp[3]);
                            if (alp_comp) a = 1.0f - a;
                            vo->a = a;
                        } else { vo->a = ca_fix; }
                    } else {
                        vo->r = cr_fix; vo->g = cg_fix; vo->b = cb_fix; vo->a = ca_fix;
                    }
                    if (tptr) {
                        float tmp[4]; read_vs_attr_ptr(tptr + src_i * tstr, ttype, tmp);
                        vo->u = tmp[0]; vo->v = tmp[1];
                    } else { vo->u = 0.0f; vo->v = 0.0f; }
                }
                volatile uint32_t *dst = vbuf_mem + (base * (uint32_t)sizeof(X360Vtx)) / 4u;
                const uint32_t *src32 = (const uint32_t *)vbatch;
                uint32_t nwords = (cnt * (uint32_t)sizeof(X360Vtx)) / 4u;
                for (uint32_t w = 0; w < nwords; w++) dst[w] = src32[w];
            }
        } else {
            int n_act = vs->n_active_in;
            uint8_t act_reg[16];
            const uint8_t *act_ptr[16];
            uint32_t act_stride[16];
            int act_type[16];
            for (int a = 0; a < n_act; a++) {
                uint8_t reg = vs->active_regs[a];
                int st = vs->in[reg].stream;
                act_reg[a] = reg;
                act_type[a] = vs->in[reg].type;
                if (st >= 0 && st < 16 && st_ptr[st]) {
                    act_ptr[a] = st_ptr[st] + (uint32_t)vs->in[reg].off;
                    act_stride[a] = st_stride[st];
                } else {
                    act_ptr[a] = NULL;
                    act_stride[a] = 0;
                }
            }
            int skip_opos = (vs->fast_kind == 2) ? (int)vs->opos_inst : -1;
            int eff_insts = vs->n_insts - (skip_opos >= 0 ? 1 : 0);
            frame_vs_insts += (uint64_t)shade_verts * (uint64_t)(eff_insts > 0 ? eff_insts : 0);
            const Vec4 *vsc_vec = (const Vec4 *)xdev->vsc;
            for (uint32_t base = 0; base < shade_verts; base += 32) {
                uint32_t cnt = shade_verts - base;
                if (cnt > 32) cnt = 32;
                for (uint32_t b = 0; b < cnt; b++) {
                    uint32_t src_i = use_remap ? (uint32_t)vtx_src_list[base + b] : (vtx_lo + base + b);
                    Vec4 vin[16];
                    for (int a = 0; a < n_act; a++) {
                        uint8_t reg = act_reg[a];
                        if (act_ptr[a]) {
                            read_vs_attr_ptr(act_ptr[a] + src_i * act_stride[a], act_type[a], vin[reg].f);
                        } else {
                            vin[reg].f[0] = 0.0f; vin[reg].f[1] = 0.0f; vin[reg].f[2] = 0.0f; vin[reg].f[3] = 1.0f;
                        }
                    }
                    Vec4 oPos, oD0, oT0;
                    eval_vs_1_1(vs, vin, vsc_vec, skip_opos, &oPos, &oD0, &oT0);
                    X360Vtx *vo = &vbatch[b];
                    if (skip_opos >= 0) {
                        const float *pf = vin[vs->pos_reg].f;
                        vo->x = pf[0]; vo->y = pf[1]; vo->z = pf[2]; vo->w = pf[3];
                    } else {
                        vo->x = oPos.f[0]; vo->y = oPos.f[1]; vo->z = oPos.f[2]; vo->w = oPos.f[3];
                    }
                    if (col_mode == 0) {
                        vo->r = clamp01(oD0.f[0]); vo->g = clamp01(oD0.f[1]); vo->b = clamp01(oD0.f[2]);
                    } else if (col_mode == 1) {
                        vo->r = 1.0f; vo->g = 1.0f; vo->b = 1.0f;
                    } else {
                        vo->r = tf_r; vo->g = tf_g; vo->b = tf_b;
                    }
                    if (col_comp) { vo->r = 1.0f - vo->r; vo->g = 1.0f - vo->g; vo->b = 1.0f - vo->b; }
                    vo->a = (alp_mode == 3) ? ps_a : ((alp_mode == 0) ? clamp01(oD0.f[3]) : (alp_mode == 1 ? 1.0f : tf_a));
                    if (alp_comp) vo->a = 1.0f - vo->a;
                    vo->u = oT0.f[0];
                    vo->v = oT0.f[1];
                }
                volatile uint32_t *dst = vbuf_mem + (base * (uint32_t)sizeof(X360Vtx)) / 4u;
                const uint32_t *src32 = (const uint32_t *)vbatch;
                uint32_t nwords = (cnt * (uint32_t)sizeof(X360Vtx)) / 4u;
                for (uint32_t w = 0; w < nwords; w++) dst[w] = src32[w];
            }
        }
    } else {
        int has_normal = (fvf & 0x10) != 0;
        int has_diffuse = fvf ? ((fvf & 0x40) != 0) : (vs && vs->diff_off >= 0);
        int has_spec = (fvf & 0x80) != 0;
        int n_tex = fvf ? ((fvf >> 8) & 0xF) : (vs && vs->tex_off >= 0 ? 1 : 0);

        uint32_t pos_off = vs ? (uint32_t)vs->pos_off : 0;
        uint32_t pos_sz = rhw ? 16 : 12;
        uint32_t diff_off = vs ? (uint32_t)(vs->diff_off >= 0 ? vs->diff_off : 0) : (pos_sz + (has_normal ? 12 : 0));
        uint32_t tex_off = vs ? (uint32_t)(vs->tex_off >= 0 ? vs->tex_off : 0) : (diff_off + (has_diffuse ? 4 : 0) + (has_spec ? 4 : 0));
        const uint8_t *vb_ptr = (const uint8_t *)GPTR(stream_va);
        int read_diff = has_diffuse && diff_off + 4 <= stride;
        int read_tex = (n_tex > 0 || !fvf) && tex_off + 8 <= stride;

        for (uint32_t base = 0; base < shade_verts; base += 32) {
            uint32_t cnt = shade_verts - base;
            if (cnt > 32) cnt = 32;
            for (uint32_t b = 0; b < cnt; b++) {
                uint32_t src_i = use_remap ? (uint32_t)vtx_src_list[base + b] : (vtx_lo + base + b);
                const uint8_t *s = vb_ptr + src_i * stride;
                X360Vtx *vo = &vbatch[b];
                vo->x = rd_f32le(s + pos_off);
                vo->y = rd_f32le(s + pos_off + 4);
                vo->z = rd_f32le(s + pos_off + 8);
                vo->w = 1.0f;
                float r = 1.0f, g = 1.0f, bl = 1.0f, a = 1.0f;
                if (read_diff) {
                    uint32_t c = rd_u32le(s + diff_off);
                    a = ((c >> 24) & 0xFF) * (1.0f / 255.0f);
                    r = ((c >> 16) & 0xFF) * (1.0f / 255.0f);
                    g = ((c >> 8) & 0xFF) * (1.0f / 255.0f);
                    bl = (c & 0xFF) * (1.0f / 255.0f);
                }
                vo->r = col_tex_only ? 1.0f : (col_tfactor ? tf_r : r);
                vo->g = col_tex_only ? 1.0f : (col_tfactor ? tf_g : g);
                vo->b = col_tex_only ? 1.0f : (col_tfactor ? tf_b : bl);
                if (col_comp) { vo->r = 1.0f - vo->r; vo->g = 1.0f - vo->g; vo->b = 1.0f - vo->b; }
                vo->a = (psk == PS_CONST_ALPHA || psk == PS_MUL_CONST_ALPHA) ? ps_a :
                        (alp_tex_only ? 1.0f : (alp_tfactor ? tf_a : a));
                if (alp_comp) vo->a = 1.0f - vo->a;
                if (read_tex) {
                    vo->u = rd_f32le(s + tex_off);
                    vo->v = rd_f32le(s + tex_off + 4);
                } else {
                    vo->u = 0.0f;
                    vo->v = 0.0f;
                }
            }
            volatile uint32_t *dst = vbuf_mem + (base * (uint32_t)sizeof(X360Vtx)) / 4u;
            const uint32_t *src32 = (const uint32_t *)vbatch;
            uint32_t nwords = (cnt * (uint32_t)sizeof(X360Vtx)) / 4u;
            for (uint32_t w = 0; w < nwords; w++) dst[w] = src32[w];
        }
    }
    xsdk_gpu_invalidate(vbuf_addr, vbytes);
    } /* end if (!use_gpu_rigid) */

    /* Viewport & Scissor（支持逻辑 RT 与物理 EDRAM RT 比例映射） */
    float lvpx = xdev->vp_x >= 0.0f ? xdev->vp_x : 0.0f;
    float lvpy = xdev->vp_y >= 0.0f ? xdev->vp_y : 0.0f;
    float lvpw = xdev->vp_w > 0.0f ? xdev->vp_w : (float)log_rt_w;
    float lvph = xdev->vp_h > 0.0f ? xdev->vp_h : (float)log_rt_h;
    if (lvpx + lvpw > (float)log_rt_w) lvpw = (float)log_rt_w - lvpx;
    if (lvpy + lvph > (float)log_rt_h) lvph = (float)log_rt_h - lvpy;
    if (lvpw < 1.0f) { lvpx = 0.0f; lvpw = (float)log_rt_w; }
    if (lvph < 1.0f) { lvpy = 0.0f; lvph = (float)log_rt_h; }
    float sx = (log_rt_w != cur_rt_w && log_rt_w > 0) ? ((float)cur_rt_w / (float)log_rt_w) : 1.0f;
    float sy = (log_rt_h != cur_rt_h && log_rt_h > 0) ? ((float)cur_rt_h / (float)log_rt_h) : 1.0f;
    float vpx = lvpx * sx, vpy = lvpy * sy;
    float vpw = lvpw * sx, vph = lvph * sy;
    if (vpw < 1.0f) { vpx = 0.0f; vpw = (float)cur_rt_w; }
    if (vph < 1.0f) { vpy = 0.0f; vph = (float)cur_rt_h; }
    float zmin = xdev->vp_minz, zmax = xdev->vp_maxz;
    if (zmax <= zmin) { zmin = 0.0f; zmax = 1.0f; }

    if (!xcache.vp_valid || xcache.vpx != vpx || xcache.vpy != vpy ||
        xcache.vpw != vpw || xcache.vph != vph ||
        xcache.zmin != zmin || xcache.zmax != zmax) {
        xsdk_gpu_set_viewport(vpx, vpy, vpw, vph, zmin, zmax);
        xsdk_gpu_set_scissor((uint32_t)vpx, (uint32_t)vpy, (uint32_t)vpw, (uint32_t)vph);
        xcache.vpx = vpx; xcache.vpy = vpy; xcache.vpw = vpw; xcache.vph = vph;
        xcache.zmin = zmin; xcache.zmax = zmax;
        xcache.vp_valid = 1;
    }

    /* MVP 矩阵（列主序传给 GLSL pc.mvp * a_pos） */
    float mvp[16];
    if (vs && vs->has_func) {
        memcpy(mvp, vs_gpu_mvp ? vs_mvp : identity16, 64);
    } else if (rhw) {
        memset(mvp, 0, sizeof mvp);
        mvp[0]  = 2.0f / lvpw;
        mvp[5]  = -2.0f / lvph;
        mvp[10] = 1.0f;
        mvp[12] = -1.0f - 2.0f * lvpx / lvpw;
        mvp[13] =  1.0f + 2.0f * lvpy / lvph;
        mvp[15] = 1.0f;
    } else {
        float mv[16];
        mat_mul(mv, xdev->world[0], xdev->view);
        mat_mul(mvp, mv, xdev->proj);
    }

    /* Depth / Stencil */
    XsdkDepthStencil ds_cfg;
    memset(&ds_cfg, 0, sizeof ds_cfg);
    ds_cfg.depth_test = (!cur_rt_no_depth && xdev->rs[7] && xdev->ds) != 0;
    ds_cfg.depth_write = (!cur_rt_no_depth && xdev->rs[14] && xdev->ds) != 0;
    ds_cfg.depth_compare = (xdev->rs[23] >= 1 && xdev->rs[23] <= 8) ? (xdev->rs[23] - 1u) : XSDK_COMPARE_LESS_EQUAL;
    XsdkDepthStencilState ds_st;
    xsdk_gpu_depth_stencil_state(&ds_st, &ds_cfg);
    if (!xcache.depth_valid || memcmp(&xcache.depth, &ds_st, sizeof ds_st) != 0) {
        xsdk_gpu_set_depth_stencil(&ds_st);
        xcache.depth = ds_st;
        xcache.depth_valid = 1;
    }

    /* Blend + Color Write Mask */
    uint32_t cwe = xdev->rs[168];
    uint32_t wmask = ((cwe & 1) ? XSDK_WRITE_RED : 0) | ((cwe & 2) ? XSDK_WRITE_GREEN : 0) |
                     ((cwe & 4) ? XSDK_WRITE_BLUE : 0) | ((cwe & 8) ? XSDK_WRITE_ALPHA : 0);
    XsdkBlend bl_cfg;
    memset(&bl_cfg, 0, sizeof bl_cfg);
    bl_cfg.write_mask = wmask;
    if (xdev->rs[27]) {
        uint32_t sb, db;
        if (xdev->rs[19] == 12) { sb = XSDK_BLEND_SRC_ALPHA; db = XSDK_BLEND_ONE_MINUS_SRC_ALPHA; }
        else if (xdev->rs[19] == 13) { sb = XSDK_BLEND_ONE_MINUS_SRC_ALPHA; db = XSDK_BLEND_SRC_ALPHA; }
        else { sb = xsdk_blend_factor(xdev->rs[19]); db = xsdk_blend_factor(xdev->rs[20]); }
        uint32_t bop = xsdk_blend_op(xdev->rs[171]);
        bl_cfg.color_source = bl_cfg.alpha_source = sb;
        bl_cfg.color_dest   = bl_cfg.alpha_dest   = db;
        bl_cfg.color_op     = bl_cfg.alpha_op     = bop;
    } else {
        bl_cfg.color_source = bl_cfg.alpha_source = XSDK_BLEND_ONE;
        bl_cfg.color_dest   = bl_cfg.alpha_dest   = XSDK_BLEND_ZERO;
        bl_cfg.color_op     = bl_cfg.alpha_op     = XSDK_BLEND_OP_ADD;
    }
    XsdkBlendState bl_st;
    xsdk_gpu_blend_state(&bl_st, &bl_cfg);
    if (!xcache.blend_valid || memcmp(&xcache.blend, &bl_st, sizeof bl_st) != 0) {
        xsdk_gpu_set_blend(&bl_st);
        xcache.blend = bl_st;
        xcache.blend_valid = 1;
    }

    /* Raster / Cull (D3D8: 1=NONE, 2=CW=FRONT, 3=CCW=BACK) */
    XsdkRaster rs_cfg;
    memset(&rs_cfg, 0, sizeof rs_cfg);
    rs_cfg.cull = (xdev->rs[22] == 1) ? XSDK_CULL_NONE : (xdev->rs[22] == 2 ? XSDK_CULL_FRONT : XSDK_CULL_BACK);
    rs_cfg.front_clockwise = true;
    rs_cfg.fill = XSDK_FILL_SOLID;
    XsdkRasterState rs_st;
    xsdk_gpu_raster_state(&rs_st, &rs_cfg);
    if (!xcache.raster_valid || memcmp(&xcache.raster, &rs_st, sizeof rs_st) != 0) {
        xsdk_gpu_set_raster(&rs_st);
        xcache.raster = rs_st;
        xcache.raster_valid = 1;
    }

    /* Shaders & Constants */
    if (use_gpu_rigid) {
        xenos_ensure_rigid_shaders();
        xsdk_gpu_set_vertex_constants(SH4_X360_RIGID_VERT_PUSH, (const float *)&rigid_pc, SH4_X360_RIGID_VERT_PUSH_REGISTERS);
    } else {
        xenos_ensure_shaders();
        if (!xcache.mvp_valid || memcmp(xcache.mvp, mvp, 64) != 0) {
            xsdk_gpu_set_vertex_constants(SH4_X360_VERT_PUSH, mvp, SH4_X360_VERT_PUSH_REGISTERS);
            memcpy(xcache.mvp, mvp, 64);
            xcache.mvp_valid = 1;
        }
    }

    /* Pixel Shader params: color scale (1x/2x/4x) + alpha test */
    float ps_params[4];
    ps_params[0] = (!xdev->ps && cop == 5) ? 2.0f : ((!xdev->ps && cop == 6) ? 4.0f : 1.0f);
    if (xdev->rs[15]) {
        uint32_t afn = xdev->rs[25];
        float aref = (float)(xdev->rs[24] & 0xFFu) * (1.0f / 255.0f);
        ps_params[1] = aref;
        switch (afn) {
        case 1: /* NEVER */        ps_params[2] =  0.0f; ps_params[3] =  1.0f; break;
        case 2: /* LESS */         ps_params[2] = -1.0f; ps_params[3] =  1.0f / 510.0f; break;
        case 4: /* LESSEQUAL */    ps_params[2] = -1.0f; ps_params[3] = -0.001f; break;
        case 5: /* GREATER */      ps_params[2] =  1.0f; ps_params[3] =  1.0f / 510.0f; break;
        case 6: /* NOTEQUAL */     ps_params[2] =  1.0f; ps_params[3] =  1.0f / 510.0f; break;
        case 7: /* GREATEREQUAL */ ps_params[2] =  1.0f; ps_params[3] = -0.001f; break;
        default: /* ALWAYS */      ps_params[2] =  0.0f; ps_params[3] = -1.0f; break;
        }
    } else {
        ps_params[1] = 0.0f;
        ps_params[2] = 0.0f;
        ps_params[3] = -1.0f;
    }
    if (!xcache.ps_params_valid || memcmp(xcache.ps_params, ps_params, 16) != 0) {
        xsdk_gpu_set_pixel_constants(SH4_X360_FRAG_PUSH, ps_params, SH4_X360_FRAG_PUSH_REGISTERS);
        memcpy(xcache.ps_params, ps_params, 16);
        xcache.ps_params_valid = 1;
    }

    /* Texture & Sampler */
    XRes *tex = use_tex ? res_of(xdev->tex[0]) : NULL;
    if (tex) tex->last_used_frame = (uint32_t)rt_frame;
    if (tex && (tex->kind == RES_TEXTURE || tex->kind == RES_CUBE) && tex_upload_if_dirty(tex)) {
        xcache.tex_valid = 0;
    }
    XsdkTexture bind_tex = (tex && tex->gpu_ready) ? tex->gpu_tex : white_tex;
    int force_alpha_one = (psk == PS_CONST_ALPHA || (!xdev->ps && !alp_uses_tex));
    int force_rgb_one   = (!xdev->ps && !col_uses_tex);
    if (force_alpha_one || force_rgb_one) {
        uint32_t sw[4] = {
            force_rgb_one ? XSDK_CHANNEL_ONE : XSDK_CHANNEL_RED,
            force_rgb_one ? XSDK_CHANNEL_ONE : XSDK_CHANNEL_GREEN,
            force_rgb_one ? XSDK_CHANNEL_ONE : XSDK_CHANNEL_BLUE,
            force_alpha_one ? XSDK_CHANNEL_ONE : XSDK_CHANNEL_ALPHA,
        };
        if (tex && tex->gpu_ready && !force_rgb_one) {
            if (tex->fmt == FMT_L8 || tex->fmt == FMT_A8L8) {
                sw[0] = sw[1] = sw[2] = XSDK_CHANNEL_RED;
                if (!force_alpha_one) sw[3] = (tex->fmt == FMT_A8L8) ? XSDK_CHANNEL_GREEN : XSDK_CHANNEL_ONE;
            } else if (tex->fmt == FMT_A8) {
                sw[0] = sw[1] = sw[2] = XSDK_CHANNEL_ZERO;
                if (!force_alpha_one) sw[3] = XSDK_CHANNEL_RED;
            } else if (tex->fmt == FMT_X8R8G8B8 || tex->fmt == FMT_X1R5G5B5 || tex->fmt == FMT_X4R4G4B4) {
                sw[3] = XSDK_CHANNEL_ONE;
            }
        }
        xsdk_texture_swizzle(&bind_tex, sw);
    }

    uint32_t addr_u = (xdev->tss[0][13] == 3) ? XSDK_ADDRESS_CLAMP :
                      (xdev->tss[0][13] == 2) ? XSDK_ADDRESS_MIRROR : XSDK_ADDRESS_WRAP;
    uint32_t addr_v = (xdev->tss[0][14] == 3) ? XSDK_ADDRESS_CLAMP :
                      (xdev->tss[0][14] == 2) ? XSDK_ADDRESS_MIRROR : XSDK_ADDRESS_WRAP;
    uint32_t flt = (xdev->tss[0][16] == 1 && xdev->tss[0][17] == 1) ? XSDK_FILTER_POINT : XSDK_FILTER_LINEAR;
    if (!xcache.tex_valid || xcache.tex_addr != bind_tex.address ||
        xcache.tex_fetch0 != bind_tex.fetch[0] || xcache.tex_fetch3 != bind_tex.fetch[3] ||
        xcache.tex_fetch4 != bind_tex.fetch[4] ||
        xcache.samp_u != addr_u || xcache.samp_v != addr_v || xcache.samp_filter != flt) {
        const XsdkSampler sp = {
            .mag_filter = flt,
            .min_filter = flt,
            .mip_filter = XSDK_FILTER_POINT,
            .address_u = addr_u,
            .address_v = addr_v,
        };
        XsdkSamplerState sst;
        xsdk_texture_sampler_state(&sst, &sp);
        xsdk_gpu_set_texture(SH4_X360_FRAG_SAMPLER_0_0, &bind_tex, &sst);
        xcache.tex_addr = bind_tex.address;
        xcache.tex_fetch0 = bind_tex.fetch[0];
        xcache.tex_fetch3 = bind_tex.fetch[3];
        xcache.tex_fetch4 = bind_tex.fetch[4];
        xcache.samp_u = addr_u;
        xcache.samp_v = addr_v;
        xcache.samp_filter = flt;
        xcache.tex_valid = 1;
    }

    if (!use_gpu_rigid && vbuf_mem && (rt_frame == 60 || rt_frame == 240 || rt_frame == 480 || rt_frame == dbg_draw_extra_frame) && frame_draws <= 10) {
        uint32_t w0 = vbuf_mem[0], w1 = vbuf_mem[1], w2 = vbuf_mem[2], w3 = vbuf_mem[3];
        uint32_t w4 = vbuf_mem[4], w5 = vbuf_mem[5], w6 = vbuf_mem[6], w7 = vbuf_mem[7];
        uint32_t w8 = vbuf_mem[8], w9 = vbuf_mem[9];
        float fx, fy, fz, fw, fr, fg, fb, fa, fu, fv;
        memcpy(&fx, &w0, 4); memcpy(&fy, &w1, 4); memcpy(&fz, &w2, 4); memcpy(&fw, &w3, 4);
        memcpy(&fr, &w4, 4); memcpy(&fg, &w5, 4); memcpy(&fb, &w6, 4); memcpy(&fa, &w7, 4);
        memcpy(&fu, &w8, 4); memcpy(&fv, &w9, 4);
        float lx = fx, ly = fy, lu = fu, lv = fv;
        if (shade_verts >= 4) {
            uint32_t base = (shade_verts - 1u) * 10u;
            uint32_t lw0 = vbuf_mem[base + 0], lw1 = vbuf_mem[base + 1], lw8 = vbuf_mem[base + 8], lw9 = vbuf_mem[base + 9];
            memcpy(&lx, &lw0, 4); memcpy(&ly, &lw1, 4); memcpy(&lu, &lw8, 4); memcpy(&lv, &lw9, 4);
        }
        rt_log("DBG DRAW f=%d #%d pt=%u nv=%u np=%u idx=%d rhw=%d vsf=%d ps=%u(k=%u,a=%.2f) tss=%u/%u tf=%08X useT=%d tex=%08X(%ux%u) cull=%u z=%u/%u/%u bl=%u(%u,%u,%u) cwe=%X vp=%.0f,%.0f,%.0f,%.0f v0=(%.2f,%.2f,%.2f,%.2f rgba=%.2f,%.2f,%.2f,%.2f uv=%.2f,%.2f) vL=(%.2f,%.2f uv=%.2f,%.2f)",
               rt_frame, frame_draws, pt, shade_verts, n_prims, idx_va != 0, rhw, (vs && vs->has_func) ? 1 : 0,
               xdev->ps, psk, ps_a, cop, aop, tf, use_tex, bind_tex.address, tex ? tex->w : 1, tex ? tex->h : 1,
               xdev->rs[22], xdev->rs[7], xdev->rs[14], xdev->rs[23], xdev->rs[27], xdev->rs[19], xdev->rs[20], xdev->rs[171],
               cwe, vpx, vpy, vpw, vph, fx, fy, fz, fw, fr, fg, fb, fa, fu, fv, lx, ly, lu, lv);
    }
    uint32_t xpt = xsdk_prim_type(pt);
    if (use_gpu_rigid) {
        xsdk_gpu_set_vertices(0, gpu_rigid_vb_addr, gpu_rigid_vb_bytes);
        if (idx_va) {
            uint32_t esz = idx_32 ? 4u : 2u;
            uint32_t max_chunk = (xpt == XSDK_PRIMITIVE_TRIANGLE_LIST) ? 65532u : 65535u;
            for (uint32_t off = 0; off < n_idx; ) {
                uint32_t chunk = n_idx - off;
                if (chunk > max_chunk) chunk = max_chunk;
                xsdk_gpu_draw_indexed(xpt, gpu_rigid_ib_addr + off * esz, chunk, idx_32 != 0);
                off += chunk;
                if (xpt != XSDK_PRIMITIVE_TRIANGLE_LIST) break;
            }
        } else {
            xsdk_gpu_draw(xpt, prim_verts(pt, n_prims));
        }
        rt_dirty = 1;
        if (xdev && xdev->rt == xdev->backbuffer) bb_dirty_in_edram = 1;
        return;
    }
    xsdk_gpu_set_vertices(0, vbuf_addr, vbytes);

    if (idx_va) {
        uint32_t ib_addr = 0;
        if (idx_32) {
            volatile uint32_t *io = xenos_scratch_alloc(n_idx * 4u, &ib_addr);
            for (uint32_t k = 0; k < n_idx; k++) {
                uint32_t idx = rd_u32le(ib_ptr + k * 4u);
                idx = (idx >= min_vtx) ? (idx - min_vtx) : 0;
                if (idx >= n_verts) idx = n_verts - 1;
                io[k] = use_remap ? (uint32_t)vtx_remap[idx] : (idx - vtx_lo);
            }
            xsdk_gpu_invalidate(ib_addr, n_idx * 4u);
        } else {
            volatile uint32_t *io = xenos_scratch_alloc(n_idx * 2u, &ib_addr);
            if (have_ib16_cache) {
                write_gpu_words(io, remap_ib16, n_idx * 2u);
            } else {
                uint32_t pairs = n_idx >> 1;
                for (uint32_t p = 0; p < pairs; p++) {
                    uint32_t i0 = rd_u16le(ib_ptr + p * 4u);
                    uint32_t i1 = rd_u16le(ib_ptr + p * 4u + 2u);
                    i0 = (i0 >= min_vtx) ? (i0 - min_vtx) : 0; if (i0 >= n_verts) i0 = n_verts - 1;
                    i1 = (i1 >= min_vtx) ? (i1 - min_vtx) : 0; if (i1 >= n_verts) i1 = n_verts - 1;
                    uint16_t a0 = use_remap ? vtx_remap[i0] : (uint16_t)(i0 - vtx_lo);
                    uint16_t a1 = use_remap ? vtx_remap[i1] : (uint16_t)(i1 - vtx_lo);
                    io[p] = ((uint32_t)a0 << 16) | (uint32_t)a1;
                }
                if (n_idx & 1u) {
                    uint32_t i0 = rd_u16le(ib_ptr + (n_idx - 1u) * 2u);
                    i0 = (i0 >= min_vtx) ? (i0 - min_vtx) : 0; if (i0 >= n_verts) i0 = n_verts - 1;
                    uint16_t a0 = use_remap ? vtx_remap[i0] : (uint16_t)(i0 - vtx_lo);
                    io[pairs] = ((uint32_t)a0 << 16);
                }
                xsdk_gpu_invalidate(ib_addr, ((n_idx * 2u) + 3u) & ~3u);
            }
        }
        /* Xenos 单次 draw_indexed 最多 65535 个索引 */
        uint32_t esz = idx_32 ? 4u : 2u;
        uint32_t max_chunk = (xpt == XSDK_PRIMITIVE_TRIANGLE_LIST) ? 65532u : 65535u;
        for (uint32_t off = 0; off < n_idx; ) {
            uint32_t chunk = n_idx - off;
            if (chunk > max_chunk) chunk = max_chunk;
            xsdk_gpu_draw_indexed(xpt, ib_addr + off * esz, chunk, idx_32 != 0);
            off += chunk;
            if (xpt != XSDK_PRIMITIVE_TRIANGLE_LIST) break;
        }
    } else {
        xsdk_gpu_draw(xpt, prim_verts(pt, n_prims));
    }
    rt_dirty = 1;
    if (xdev && xdev->rt == xdev->backbuffer) bb_dirty_in_edram = 1;
}

/* ---- D3DCAPS8 (big-endian safe) ---- */
static void fill_caps(uint32_t c) {
    if (!c) return;
    memset(GPTR(c), 0, 296);
    uint32_t v[53] = {0};
    v[0] = 1;                     /* D3DDEVTYPE_HAL */
    v[2] = 0x20000;               /* Caps */
    v[3] = 0x20000000 | 0x40000000;
    v[5] = 0x80000000u | 1 | 2;
    v[7] = 0x10 | 0x40 | 0x80 | 0x200 | 0x400 | 0x2000 | 0x4000 | 0x10000 | 0x80000 | 0x100000;
    v[8] = 0x2 | 0x4 | 0x8 | 0x10 | 0x20 | 0x40 | 0x80 | 0x100 | 0x400 | 0x800;
    v[9] = 0x1 | 0x10 | 0x80 | 0x100 | 0x2000 | 0x4000 | 0x8000 | 0x10000 | 0x20000 | 0x100000 | 0x200000;
    v[10] = v[13] = 0xFF;
    v[11] = v[12] = 0x1FFF;
    v[14] = 0x8 | 0x200 | 0x4000 | 0x80000;
    v[15] = 0x1 | 0x4 | 0x8 | 0x40 | 0x400 | 0x800 | 0x4000 | 0x8000 | 0x10000;
    v[16] = v[17] = v[18] = 0x0100 | 0x0200 | 0x0400 | 0x010000 | 0x020000 | 0x01000000 | 0x02000000;
    v[19] = v[20] = v[21] = 0x1F;
    v[22] = v[23] = 2048;
    v[24] = 512;
    v[25] = 8192;
    v[26] = 2048;
    v[27] = 8;
    v[28] = f2u(1e10f);
    v[29] = f2u(-1e8f); v[30] = f2u(-1e8f); v[31] = f2u(1e8f); v[32] = f2u(1e8f);
    v[34] = 0xFF;
    v[35] = 8 | 0x80000;
    v[36] = 0x3FFFFFF;
    v[37] = 8;
    v[38] = 4;
    v[39] = 0x1 | 0x2 | 0x8 | 0x10 | 0x20 | 0x40;
    v[40] = 8;
    v[41] = 6;
    v[42] = 4;
    v[43] = 0;
    v[44] = f2u(64.0f);
    v[45] = 65535;
    v[46] = 65535;
    v[47] = 16;
    v[48] = 256;
    v[49] = 0xFFFE0101u;          /* vs_1_1 */
    v[50] = 96;
    v[51] = 0xFFFF0101u;          /* ps_1_1 */
    v[52] = f2u(8.0f);
    for (int i = 0; i < 53; i++) MEM32_W(c + (uint32_t)(i * 4), v[i]);
}

/* ---- device defaults & reset ---- */
static void set_defaults(int autodepth) {
    memset(xdev->rs, 0, sizeof xdev->rs);
    uint32_t *rs = xdev->rs;
    rs[7] = (uint32_t)autodepth;
    rs[8] = 3; rs[9] = 2; rs[14] = 1; rs[16] = 1;
    rs[19] = 2; rs[20] = 1; rs[22] = 3; rs[23] = 4; rs[25] = 8;
    rs[37] = f2u(1.0f); rs[38] = f2u(1.0f);
    rs[53] = rs[54] = rs[55] = 1; rs[56] = 8;
    rs[58] = rs[59] = rs[60] = 0xFFFFFFFFu;
    rs[136] = rs[137] = rs[141] = rs[142] = rs[145] = 1;
    rs[146] = 2;
    rs[154] = rs[158] = f2u(1.0f);
    rs[162] = 0xFFFFFFFFu;
    rs[166] = f2u(64.0f);
    rs[168] = 0xF;
    rs[171] = 1;
    for (int s = 0; s < MAX_STAGES; s++) {
        uint32_t *t = xdev->tss[s];
        memset(t, 0, TSS_COUNT * 4);
        t[1] = s ? 1 : 4;
        t[2] = 2; t[3] = 1;
        t[4] = s ? 1 : 2;
        t[5] = 2; t[6] = 1;
        t[11] = (uint32_t)s;
        t[13] = t[14] = t[25] = 1;
        t[16] = t[17] = 1;
        t[21] = 1;
        t[26] = t[27] = t[28] = 1;
        memcpy(xdev->texm[s], identity16, 64);
    }
    for (int i = 0; i < 4; i++) memcpy(xdev->world[i], identity16, 64);
    memcpy(xdev->view, identity16, 64);
    memcpy(xdev->proj, identity16, 64);
    memset(xdev->material, 0, sizeof xdev->material);
    memset(xdev->light_on, 0, sizeof xdev->light_on);
    memset(xdev->tex, 0, sizeof xdev->tex);
    memset(xdev->stream, 0, sizeof xdev->stream);
    xdev->ib = xdev->vs = xdev->ps = 0;
}

static void device_reset(uint32_t pp) {
    uint32_t w = pp ? MEM32(pp) : 0;
    uint32_t h = pp ? MEM32(pp + 4) : 0;
    if (!w || !h) { w = rt_res_w ? rt_res_w : disp_w; h = rt_res_h ? rt_res_h : disp_h; }
    xdev->bb_w = w;
    xdev->bb_h = h;
    if (xdev->rt) { res_release(xdev->rt); xdev->rt = 0; }
    if (xdev->ds) { res_release(xdev->ds); xdev->ds = 0; }
    if (xdev->backbuffer) res_release(xdev->backbuffer);
    if (xdev->autodepth) res_release(xdev->autodepth);
    xdev->backbuffer = res_surface(w, h, FMT_A8R8G8B8, 1, 0);
    xdev->autodepth = (!pp || MEM32(pp + 32)) ? res_surface(w, h, (pp && MEM32(pp + 36)) ? MEM32(pp + 36) : FMT_D24S8, 0, 1) : 0;
    xdev->rt = xdev->backbuffer;
    res_addref(xdev->rt);
    xdev->ds = xdev->autodepth;
    if (xdev->ds) res_addref(xdev->ds);
    set_defaults(xdev->autodepth != 0);
    xdev->vp_x = 0.0f; xdev->vp_y = 0.0f;
    xdev->vp_w = (float)w; xdev->vp_h = (float)h;
    xdev->vp_minz = 0.0f; xdev->vp_maxz = 1.0f;
    target_bound = 0;
    rt_dirty = 0;
    bb_dirty_in_edram = 0;
    bb_saved = 0;
    xcache_invalidate();
}

/* ---- StateBlock 状态块录制与回放 ---- */
typedef struct {
    uint8_t rs[RS_COUNT];
    uint8_t tss[MAX_STAGES][TSS_COUNT];
    uint8_t tex[MAX_STAGES];
    uint8_t vs, ps;
} SbMask;

typedef struct {
    SbMask mask;
    uint8_t rs_list[RS_COUNT];
    uint16_t n_rs;
    uint8_t tss_s[MAX_STAGES * TSS_COUNT];
    uint8_t tss_i[MAX_STAGES * TSS_COUNT];
    uint16_t n_tss;
    uint8_t tex_list[MAX_STAGES];
    uint8_t n_tex;
    uint32_t rs[RS_COUNT];
    uint32_t tss[MAX_STAGES][TSS_COUNT];
    uint32_t tex[MAX_STAGES];
    uint32_t vs, ps;
} XStateBlock;

static XStateBlock *sb_blocks[512];
static XDev sb_scratch, *sb_real;
static SbMask sb_rec_mask;
static int sb_recording;
#define SB_MARK(field) do { if (sb_recording) sb_rec_mask.field = 1; } while (0)

static void sb_xfer(XStateBlock *b, int apply) {
    if (apply) {
        for (uint16_t k = 0; k < b->n_rs; k++) {
            uint8_t idx = b->rs_list[k];
            xdev->rs[idx] = b->rs[idx];
        }
        for (uint16_t k = 0; k < b->n_tss; k++) {
            uint8_t s = b->tss_s[k], idx = b->tss_i[k];
            xdev->tss[s][idx] = b->tss[s][idx];
        }
        for (uint8_t k = 0; k < b->n_tex; k++) {
            uint8_t s = b->tex_list[k];
            uint32_t nt = (b->tex[s] && res_of(b->tex[s])) ? b->tex[s] : 0;
            if (nt) res_addref(nt);
            res_release(xdev->tex[s]);
            xdev->tex[s] = nt;
        }
        if (b->mask.vs) xdev->vs = b->vs;
        if (b->mask.ps) xdev->ps = b->ps;
    } else {
        for (uint16_t k = 0; k < b->n_rs; k++) {
            uint8_t idx = b->rs_list[k];
            b->rs[idx] = xdev->rs[idx];
        }
        for (uint16_t k = 0; k < b->n_tss; k++) {
            uint8_t s = b->tss_s[k], idx = b->tss_i[k];
            b->tss[s][idx] = xdev->tss[s][idx];
        }
        for (uint8_t k = 0; k < b->n_tex; k++) {
            uint8_t s = b->tex_list[k];
            b->tex[s] = xdev->tex[s];
        }
        if (b->mask.vs) b->vs = xdev->vs;
        if (b->mask.ps) b->ps = xdev->ps;
    }
}

static uint32_t sb_new(const SbMask *m) {
    for (uint32_t i = 1; i < 512; i++) {
        if (!sb_blocks[i]) {
            XStateBlock *b = calloc(1, sizeof *b);
            if (!b) return 0;
            if (m) b->mask = *m;
            else memset(&b->mask, 1, sizeof b->mask);
            for (int r = 0; r < RS_COUNT; r++)
                if (b->mask.rs[r]) b->rs_list[b->n_rs++] = (uint8_t)r;
            for (int s = 0; s < MAX_STAGES; s++) {
                for (int t = 0; t < TSS_COUNT; t++)
                    if (b->mask.tss[s][t]) { b->tss_s[b->n_tss] = (uint8_t)s; b->tss_i[b->n_tss++] = (uint8_t)t; }
                if (b->mask.tex[s]) b->tex_list[b->n_tex++] = (uint8_t)s;
            }
            sb_xfer(b, 0);
            sb_blocks[i] = b;
            return i;
        }
    }
    return 0;
}

/* ---- IDirect3DDevice8 ---- */
METHOD(dev_QueryInterface, 3) { MEM32_W(ARG(2), THIS); return 0; }
METHOD(dev_AddRef, 1) { return 1; }
METHOD(dev_Release, 1) { return 0; }
METHOD(dev_TestCooperativeLevel, 1) { return 0; }
METHOD(dev_GetAvailableTextureMem, 1) { return 200u << 20; }
METHOD(dev_ResourceManagerDiscardBytes, 2) { return 0; }
METHOD(dev_GetDirect3D, 2) { MEM32_W(ARG(1), d3d_obj); return 0; }
METHOD(dev_GetDeviceCaps, 2) { fill_caps(ARG(1)); return 0; }
METHOD(dev_GetDisplayMode, 2) {
    uint32_t m = ARG(1);
    MEM32_W(m + 0, xdev->bb_w);
    MEM32_W(m + 4, xdev->bb_h);
    MEM32_W(m + 8, 60);
    MEM32_W(m + 12, FMT_X8R8G8B8);
    return 0;
}
METHOD(dev_GetCreationParameters, 2) {
    uint32_t p = ARG(1);
    MEM32_W(p + 0, 0);
    MEM32_W(p + 4, 1);
    MEM32_W(p + 8, 0x00010001u);
    MEM32_W(p + 12, 0x40);
    return 0;
}
METHOD(dev_SetCursorProperties, 4) { return 0; }
METHOD(dev_SetCursorPosition, 4) { return 0; }
METHOD(dev_ShowCursor, 2) { return 0; }
METHOD(dev_Reset, 2) { device_reset(ARG(1)); return 0; }

/* ---- 游戏内作弊菜单 Xenos GPU 2D 覆盖层（零外部资源依赖，实机与 macXenos 通用） ---- */
static XsdkTexture cheat_font_tex;
static int cheat_font_ready = 0;

/* 8x8 ASCII 位图字库（ASCII 32..95，共 64 个字形，bit0 在左） */
static const uint8_t cheat_font_8x8[64][8] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /* 32 space */
    {0x18,0x3C,0x3C,0x18,0x18,0x00,0x18,0x00}, /* 33 ! */
    {0x36,0x36,0x24,0x00,0x00,0x00,0x00,0x00}, /* 34 dquote */
    {0x36,0x36,0x7F,0x36,0x7F,0x36,0x36,0x00}, /* 35 # */
    {0x0C,0x3E,0x03,0x1E,0x30,0x1F,0x0C,0x00}, /* 36 $ */
    {0x00,0x63,0x33,0x18,0x0C,0x66,0x63,0x00}, /* 37 % */
    {0x1C,0x36,0x1C,0x6E,0x3B,0x33,0x6E,0x00}, /* 38 & */
    {0x18,0x18,0x0C,0x00,0x00,0x00,0x00,0x00}, /* 39 squote */
    {0x18,0x0C,0x06,0x06,0x06,0x0C,0x18,0x00}, /* 40 ( */
    {0x06,0x0C,0x18,0x18,0x18,0x0C,0x06,0x00}, /* 41 ) */
    {0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00}, /* 42 * */
    {0x00,0x18,0x18,0x7E,0x18,0x18,0x00,0x00}, /* 43 + */
    {0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x0C}, /* 44 , */
    {0x00,0x00,0x00,0x7E,0x00,0x00,0x00,0x00}, /* 45 - */
    {0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x00}, /* 46 . */
    {0x60,0x30,0x18,0x0C,0x06,0x03,0x01,0x00}, /* 47 / */
    {0x3E,0x63,0x73,0x7B,0x6F,0x67,0x3E,0x00}, /* 48 0 */
    {0x0C,0x0E,0x0C,0x0C,0x0C,0x0C,0x3F,0x00}, /* 49 1 */
    {0x1E,0x33,0x30,0x1C,0x06,0x33,0x3F,0x00}, /* 50 2 */
    {0x1E,0x33,0x30,0x1C,0x30,0x33,0x1E,0x00}, /* 51 3 */
    {0x38,0x3C,0x36,0x33,0x7F,0x30,0x78,0x00}, /* 52 4 */
    {0x3F,0x03,0x1F,0x30,0x30,0x33,0x1E,0x00}, /* 53 5 */
    {0x1C,0x06,0x03,0x1F,0x33,0x33,0x1E,0x00}, /* 54 6 */
    {0x3F,0x33,0x30,0x18,0x0C,0x0C,0x0C,0x00}, /* 55 7 */
    {0x1E,0x33,0x33,0x1E,0x33,0x33,0x1E,0x00}, /* 56 8 */
    {0x1E,0x33,0x33,0x3E,0x30,0x18,0x0E,0x00}, /* 57 9 */
    {0x00,0x18,0x18,0x00,0x00,0x18,0x18,0x00}, /* 58 : */
    {0x00,0x18,0x18,0x00,0x00,0x18,0x18,0x0C}, /* 59 ; */
    {0x18,0x0C,0x06,0x03,0x06,0x0C,0x18,0x00}, /* 60 < */
    {0x00,0x00,0x7E,0x00,0x00,0x7E,0x00,0x00}, /* 61 = */
    {0x06,0x0C,0x18,0x30,0x18,0x0C,0x06,0x00}, /* 62 > */
    {0x1E,0x33,0x30,0x18,0x0C,0x00,0x0C,0x00}, /* 63 ? */
    {0x3E,0x63,0x7B,0x7B,0x7B,0x03,0x1E,0x00}, /* 64 @ */
    {0x0C,0x1E,0x33,0x33,0x3F,0x33,0x33,0x00}, /* 65 A */
    {0x3F,0x66,0x66,0x3E,0x66,0x66,0x3F,0x00}, /* 66 B */
    {0x3C,0x66,0x03,0x03,0x03,0x66,0x3C,0x00}, /* 67 C */
    {0x1F,0x36,0x66,0x66,0x66,0x36,0x1F,0x00}, /* 68 D */
    {0x7F,0x46,0x16,0x1E,0x16,0x46,0x7F,0x00}, /* 69 E */
    {0x7F,0x46,0x16,0x1E,0x16,0x06,0x0F,0x00}, /* 70 F */
    {0x3C,0x66,0x03,0x03,0x73,0x66,0x7C,0x00}, /* 71 G */
    {0x33,0x33,0x33,0x3F,0x33,0x33,0x33,0x00}, /* 72 H */
    {0x1E,0x0C,0x0C,0x0C,0x0C,0x0C,0x1E,0x00}, /* 73 I */
    {0x78,0x30,0x30,0x30,0x33,0x33,0x1E,0x00}, /* 74 J */
    {0x67,0x66,0x36,0x1E,0x36,0x66,0x67,0x00}, /* 75 K */
    {0x0F,0x06,0x06,0x06,0x46,0x66,0x7F,0x00}, /* 76 L */
    {0x63,0x77,0x7F,0x7F,0x6B,0x63,0x63,0x00}, /* 77 M */
    {0x63,0x67,0x6F,0x7B,0x73,0x63,0x63,0x00}, /* 78 N */
    {0x1C,0x36,0x63,0x63,0x63,0x36,0x1C,0x00}, /* 79 O */
    {0x3F,0x66,0x66,0x3E,0x06,0x06,0x0F,0x00}, /* 80 P */
    {0x1E,0x33,0x33,0x33,0x3B,0x1E,0x38,0x00}, /* 81 Q */
    {0x3F,0x66,0x66,0x3E,0x36,0x66,0x67,0x00}, /* 82 R */
    {0x1E,0x33,0x07,0x0E,0x38,0x33,0x1E,0x00}, /* 83 S */
    {0x3F,0x2D,0x0C,0x0C,0x0C,0x0C,0x1E,0x00}, /* 84 T */
    {0x33,0x33,0x33,0x33,0x33,0x33,0x3F,0x00}, /* 85 U */
    {0x33,0x33,0x33,0x33,0x33,0x1E,0x0C,0x00}, /* 86 V */
    {0x63,0x63,0x63,0x6B,0x7F,0x77,0x63,0x00}, /* 87 W */
    {0x63,0x63,0x36,0x1C,0x1C,0x36,0x63,0x00}, /* 88 X */
    {0x33,0x33,0x33,0x1E,0x0C,0x0C,0x1E,0x00}, /* 89 Y */
    {0x7F,0x63,0x31,0x18,0x4C,0x66,0x7F,0x00}, /* 90 Z */
    {0x1E,0x06,0x06,0x06,0x06,0x06,0x1E,0x00}, /* 91 [ */
    {0x03,0x06,0x0C,0x18,0x30,0x60,0x40,0x00}, /* 92 backslash */
    {0x1E,0x18,0x18,0x18,0x18,0x18,0x1E,0x00}, /* 93 ] */
    {0x08,0x1C,0x36,0x63,0x00,0x00,0x00,0x00}, /* 94 ^ */
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFF}, /* 95 _ */
};

static void cheat_font_ensure(void) {
    if (cheat_font_ready || !xenos_ready) return;
    if (!NT_SUCCESS(xsdk_texture_create(&cheat_font_tex, XSDK_FORMAT_A8R8G8B8, 128, 32, 1, false))) return;
    static uint32_t atlas[128 * 32];
    memset(atlas, 0, sizeof atlas);
    for (int g = 0; g < 64; g++) {
        int gx = (g & 15) * 8;
        int gy = (g >> 4) * 8;
        for (int row = 0; row < 8; row++) {
            uint8_t bits = cheat_font_8x8[g][row];
            for (int col = 0; col < 8; col++) {
                if (bits & (1u << col))
                    atlas[(gy + row) * 128 + (gx + col)] = 0xFFFFFFFFu;
            }
        }
    }
    xsdk_texture_upload(&cheat_font_tex, 0, atlas, 128 * 4);
    xsdk_gpu_invalidate(cheat_font_tex.address, cheat_font_tex.size_bytes);
    cheat_font_ready = 1;
}

typedef struct {
    X360Vtx *v;
    uint32_t n;
    uint32_t cap;
} CheatUiBatch;

static void cui_push_quad(CheatUiBatch *b, float x, float y, float w, float h,
                          float u0, float v0, float u1, float v1,
                          float r, float g, float bl, float a) {
    if (b->n + 6u > b->cap) return;
    float x0 = (x / (float)disp_w) * 2.0f - 1.0f;
    float x1 = ((x + w) / (float)disp_w) * 2.0f - 1.0f;
    float y0 = 1.0f - (y / (float)disp_h) * 2.0f;
    float y1 = 1.0f - ((y + h) / (float)disp_h) * 2.0f;
    X360Vtx tl = { x0, y0, 0.0f, 1.0f, r, g, bl, a, u0, v0 };
    X360Vtx tr = { x1, y0, 0.0f, 1.0f, r, g, bl, a, u1, v0 };
    X360Vtx blv = { x0, y1, 0.0f, 1.0f, r, g, bl, a, u0, v1 };
    X360Vtx br = { x1, y1, 0.0f, 1.0f, r, g, bl, a, u1, v1 };
    b->v[b->n++] = tl; b->v[b->n++] = tr; b->v[b->n++] = blv;
    b->v[b->n++] = tr; b->v[b->n++] = br; b->v[b->n++] = blv;
}

static void cui_push_text(CheatUiBatch *b, float x, float y, float scale, const char *s,
                          float r, float g, float bl, float a) {
    float adv = 8.0f * scale;
    for (; *s; s++, x += adv) {
        int ch = (unsigned char)*s;
        if (ch >= 'a' && ch <= 'z') ch -= 32;
        if (ch < 32 || ch > 95) ch = '?';
        int idx = ch - 32;
        if (idx == 0) continue;
        float u0 = (float)(idx & 15) * (1.0f / 16.0f);
        float v0 = (float)(idx >> 4) * (1.0f / 4.0f);
        float u1 = u0 + (1.0f / 16.0f);
        float v1 = v0 + (1.0f / 4.0f);
        cui_push_quad(b, x, y, 8.0f * scale, 8.0f * scale, u0, v0, u1, v1, r, g, bl, a);
    }
}

static void cui_flush(const CheatUiBatch *b, const XsdkTexture *tex) {
    if (!b->n) return;
    uint32_t bytes = b->n * (uint32_t)sizeof(X360Vtx);
    uint32_t addr = 0;
    volatile uint32_t *mem = xenos_scratch_alloc(bytes, &addr);
    write_gpu_words(mem, b->v, bytes);
    xsdk_gpu_set_texture(SH4_X360_FRAG_SAMPLER_0_0, tex, &point_clamp_sampler);
    xsdk_gpu_set_vertices(0, addr, bytes);
    xsdk_gpu_draw(XSDK_PRIMITIVE_TRIANGLE_LIST, b->n);
}

static void xenos_draw_cheat_overlay(void) {
    cheat_tick_memory();
    int open = cheat_is_open();
    int in_menu = cheat_is_in_game_menu();
    if (!open && !in_menu) return;
    cheat_font_ensure();
    if (!cheat_font_ready) return;

    static X360Vtx rect_buf[128 * 6];
    static X360Vtx text_buf[512 * 6];
    CheatUiBatch rb = { rect_buf, 0, 128 * 6 };
    CheatUiBatch tb = { text_buf, 0, 512 * 6 };

    int hp_on = cheat_get_inf_health();
    int am_on = cheat_get_max_ammo();

    if (open) {
        /* 半透明全屏暗幕 + 寂静岭4暗红边框面板 */
        cui_push_quad(&rb, 0.0f, 0.0f, (float)disp_w, (float)disp_h, 0, 0, 1, 1, 0.0f, 0.0f, 0.0f, 0.55f);
        float pw = 620.0f, ph = 330.0f;
        float px = ((float)disp_w - pw) * 0.5f;
        float py = ((float)disp_h - ph) * 0.5f;
        cui_push_quad(&rb, px - 2.0f, py - 2.0f, pw + 4.0f, ph + 4.0f, 0, 0, 1, 1, 0.62f, 0.14f, 0.14f, 0.92f);
        cui_push_quad(&rb, px, py, pw, ph, 0, 0, 1, 1, 0.05f, 0.05f, 0.06f, 0.93f);
        cui_push_quad(&rb, px, py + 52.0f, pw, 2.0f, 0, 0, 1, 1, 0.55f, 0.13f, 0.13f, 0.85f);

        cui_push_text(&tb, px + 28.0f, py + 18.0f, 2.5f, "SILENT HILL 4  -  CHEATS", 0.94f, 0.88f, 0.84f, 1.0f);

        int cur = cheat_get_cursor();
        const char *labels[3] = {
            "INFINITE HEALTH",
            "MAX WEAPON AMMO",
            "CLOSE MENU"
        };
        for (int i = 0; i < 3; i++) {
            float ry = py + 76.0f + (float)i * 54.0f;
            int sel = (cur == i);
            if (sel) {
                cui_push_quad(&rb, px + 18.0f, ry - 8.0f, pw - 36.0f, 42.0f, 0, 0, 1, 1, 0.45f, 0.10f, 0.10f, 0.80f);
                cui_push_quad(&rb, px + 18.0f, ry - 8.0f, 4.0f, 42.0f, 0, 0, 1, 1, 0.95f, 0.25f, 0.25f, 1.0f);
            }
            float tr = sel ? 1.0f : 0.74f;
            float tg = sel ? 0.96f : 0.72f;
            float tb_c = sel ? 0.92f : 0.70f;
            if (sel) cui_push_text(&tb, px + 30.0f, ry + 5.0f, 2.0f, ">", 1.0f, 0.35f, 0.35f, 1.0f);
            cui_push_text(&tb, px + 54.0f, ry + 5.0f, 2.0f, labels[i], tr, tg, tb_c, 1.0f);

            if (i < 2) {
                int on = (i == 0) ? hp_on : am_on;
                cui_push_quad(&rb, px + pw - 146.0f, ry - 1.0f, 112.0f, 28.0f, 0, 0, 1, 1,
                              on ? 0.12f : 0.14f, on ? 0.42f : 0.14f, on ? 0.20f : 0.16f, 0.92f);
                cui_push_text(&tb, px + pw - 134.0f, ry + 5.0f, 2.0f,
                              on ? "[ ON  ]" : "[ OFF ]",
                              on ? 0.45f : 0.62f, on ? 1.0f : 0.62f, on ? 0.55f : 0.65f, 1.0f);
            }
        }

        /* 实时状态栏 + 按键提示 */
        cui_push_quad(&rb, px + 18.0f, py + ph - 82.0f, pw - 36.0f, 1.0f, 0, 0, 1, 1, 0.35f, 0.15f, 0.15f, 0.80f);
        float hp_cur = 0.0f, hp_max = 0.0f;
        int pa = -1, ra = -1;
        cheat_get_live_stats(&hp_cur, &hp_max, &pa, &ra);
        char stat_line[96];
        if (hp_max > 0.0f) {
            if (pa >= 0 && ra >= 0)
                snprintf(stat_line, sizeof stat_line, "HP: %d/%d   PISTOL: %d   REVOLVER: %d", (int)(hp_cur + 0.5f), (int)(hp_max + 0.5f), pa, ra);
            else if (pa >= 0)
                snprintf(stat_line, sizeof stat_line, "HP: %d/%d   PISTOL AMMO: %d", (int)(hp_cur + 0.5f), (int)(hp_max + 0.5f), pa);
            else if (ra >= 0)
                snprintf(stat_line, sizeof stat_line, "HP: %d/%d   REVOLVER AMMO: %d", (int)(hp_cur + 0.5f), (int)(hp_max + 0.5f), ra);
            else
                snprintf(stat_line, sizeof stat_line, "HP: %d/%d   (NO GUN IN BAG)", (int)(hp_cur + 0.5f), (int)(hp_max + 0.5f));
        } else {
            snprintf(stat_line, sizeof stat_line, "STATUS: ENTER GAME TO APPLY CHEATS");
        }
        cui_push_text(&tb, px + 28.0f, py + ph - 68.0f, 1.75f, stat_line, 0.78f, 0.78f, 0.72f, 1.0f);
        cui_push_text(&tb, px + 28.0f, py + ph - 34.0f, 1.75f, "UP/DOWN: SELECT   A: TOGGLE   B: CLOSE", 0.58f, 0.56f, 0.55f, 1.0f);
    } else {
        /* 处于游戏原暂停/选项菜单时，在底部显示醒目的作弊入口提示条 */
        float bw = 540.0f, bh = 38.0f;
        float bx = ((float)disp_w - bw) * 0.5f;
        float by = (float)disp_h - 62.0f;
        cui_push_quad(&rb, bx - 1.0f, by - 1.0f, bw + 2.0f, bh + 2.0f, 0, 0, 1, 1, 0.62f, 0.16f, 0.16f, 0.85f);
        cui_push_quad(&rb, bx, by, bw, bh, 0, 0, 1, 1, 0.05f, 0.05f, 0.06f, 0.86f);
        char bar[80];
        snprintf(bar, sizeof bar, "[Y] CHEATS   HP:%s  AMMO:%s", hp_on ? "ON " : "OFF", am_on ? "ON " : "OFF");
        cui_push_text(&tb, bx + 28.0f, by + 11.0f, 2.0f, bar, 0.94f, 0.88f, 0.84f, 1.0f);
    }

    xenos_ensure_shaders();
    xsdk_gpu_set_viewport(0.0f, 0.0f, (float)disp_w, (float)disp_h, 0.0f, 1.0f);
    xsdk_gpu_set_scissor(0, 0, disp_w, disp_h);
    XsdkDepthStencil ds = { .depth_test = false, .depth_write = false, .depth_compare = XSDK_COMPARE_ALWAYS };
    XsdkDepthStencilState dss;
    xsdk_gpu_depth_stencil_state(&dss, &ds);
    xsdk_gpu_set_depth_stencil(&dss);
    XsdkBlend bl = {
        .color_source = XSDK_BLEND_SRC_ALPHA, .color_dest = XSDK_BLEND_ONE_MINUS_SRC_ALPHA, .color_op = XSDK_BLEND_OP_ADD,
        .alpha_source = XSDK_BLEND_ONE, .alpha_dest = XSDK_BLEND_ZERO, .alpha_op = XSDK_BLEND_OP_ADD,
        .write_mask = XSDK_WRITE_ALL,
    };
    XsdkBlendState bls;
    xsdk_gpu_blend_state(&bls, &bl);
    xsdk_gpu_set_blend(&bls);
    XsdkRaster rs = { .cull = XSDK_CULL_NONE, .front_clockwise = true, .fill = XSDK_FILL_SOLID };
    XsdkRasterState rss;
    xsdk_gpu_raster_state(&rss, &rs);
    xsdk_gpu_set_raster(&rss);
    const float pparams[4] = { 1.0f, 0.0f, 0.0f, -1.0f };
    xsdk_gpu_set_vertex_constants(SH4_X360_VERT_PUSH, identity16, SH4_X360_VERT_PUSH_REGISTERS);
    xsdk_gpu_set_pixel_constants(SH4_X360_FRAG_PUSH, pparams, SH4_X360_FRAG_PUSH_REGISTERS);
    cui_flush(&rb, &white_tex);
    cui_flush(&tb, &cheat_font_tex);
}

METHOD(dev_Present, 5) {
    rt_frame++;
    rt_pump_events();

    {
        static struct timeval perf_t0;
        static int perf_f0;
        static uint32_t int_draws, int_vs_verts, int_vs_fast_verts, int_tex_up, int_swraps;
        static uint64_t int_vs_insts;
        int_draws += (uint32_t)frame_draws;
        int_vs_verts += frame_vs_verts;
        int_vs_fast_verts += frame_vs_fast_verts;
        int_vs_insts += frame_vs_insts;
        int_tex_up += frame_tex_uploads;
        int_swraps += frame_scratch_wraps;
        if (rt_frame <= 3) {
            rt_log("x360 Present f=%d xenos=%d draws=%d vs_vtx=%u tex_up=%u heap=%uMB",
                   rt_frame, xenos_ready, frame_draws, frame_vs_verts, frame_tex_uploads, rt_heap_used() >> 20);
            if (rt_frame == 1) { gettimeofday(&perf_t0, NULL); perf_f0 = rt_frame; }
        } else if ((rt_frame - perf_f0) >= 120) {
            struct timeval now;
            gettimeofday(&now, NULL);
            double dt = (double)(now.tv_sec - perf_t0.tv_sec) + (double)(now.tv_usec - perf_t0.tv_usec) * 1e-6;
            int df = rt_frame - perf_f0;
            double fps = dt > 0.001 ? ((double)df / dt) : 0.0;
            uint32_t cpu_vtx = int_vs_verts > int_vs_fast_verts ? (int_vs_verts - int_vs_fast_verts) : 0;
            uint32_t avg_inst = cpu_vtx ? (uint32_t)(int_vs_insts / cpu_vtx) : 0;
            rt_log("X360 PERF f=%d fps=%.1f draws/f=%u vs_vtx/f=%u fast_vtx/f=%u inst/v=%u tex_up=%u swraps=%u",
                   rt_frame, fps, int_draws / (uint32_t)df, int_vs_verts / (uint32_t)df,
                   int_vs_fast_verts / (uint32_t)df, avg_inst, int_tex_up, int_swraps);
            int top_idx[3] = {-1, -1, -1};
            for (int k = 0; k < 1024; k++) {
                if (!vs_table[k].used || !vs_table[k].prof_verts) continue;
                uint32_t pv = vs_table[k].prof_verts;
                if (top_idx[0] < 0 || pv > vs_table[top_idx[0]].prof_verts) {
                    top_idx[2] = top_idx[1]; top_idx[1] = top_idx[0]; top_idx[0] = k;
                } else if (top_idx[1] < 0 || pv > vs_table[top_idx[1]].prof_verts) {
                    top_idx[2] = top_idx[1]; top_idx[1] = k;
                } else if (top_idx[2] < 0 || pv > vs_table[top_idx[2]].prof_verts) {
                    top_idx[2] = k;
                }
            }
            if (top_idx[0] >= 0) {
                rt_log("VS_PROFILE #0 s=%d k=%u inst=%d v/f=%u d/f=%u | #1 s=%d k=%u inst=%d v/f=%u d/f=%u | #2 s=%d k=%u inst=%d v/f=%u d/f=%u",
                       top_idx[0], vs_table[top_idx[0]].fast_kind, vs_table[top_idx[0]].n_insts, vs_table[top_idx[0]].prof_verts / (uint32_t)df, vs_table[top_idx[0]].prof_draws / (uint32_t)df,
                       top_idx[1], top_idx[1] >= 0 ? vs_table[top_idx[1]].fast_kind : 0, top_idx[1] >= 0 ? vs_table[top_idx[1]].n_insts : 0, top_idx[1] >= 0 ? vs_table[top_idx[1]].prof_verts / (uint32_t)df : 0, top_idx[1] >= 0 ? vs_table[top_idx[1]].prof_draws / (uint32_t)df : 0,
                       top_idx[2], top_idx[2] >= 0 ? vs_table[top_idx[2]].fast_kind : 0, top_idx[2] >= 0 ? vs_table[top_idx[2]].n_insts : 0, top_idx[2] >= 0 ? vs_table[top_idx[2]].prof_verts / (uint32_t)df : 0, top_idx[2] >= 0 ? vs_table[top_idx[2]].prof_draws / (uint32_t)df : 0);
            }
            for (int k = 0; k < 1024; k++) { vs_table[k].prof_verts = 0; vs_table[k].prof_draws = 0; }
            perf_t0 = now;
            perf_f0 = rt_frame;
            int_draws = int_vs_verts = int_vs_fast_verts = int_tex_up = int_swraps = 0;
            int_vs_insts = 0;
        }
        static int prev_frame_draws = 0, dbg_low_cnt = 0;
        if (rt_frame > 1000 && prev_frame_draws >= 15 && frame_draws > 0 && frame_draws <= 6 && dbg_low_cnt < 3) {
            dbg_low_cnt++;
            dbg_draw_extra_frame = rt_frame + 2;
        }
        prev_frame_draws = frame_draws;
        frame_draws = 0;
        frame_vs_verts = frame_vs_fast_verts = frame_tex_uploads = frame_scratch_wraps = 0;
        frame_vs_insts = 0;
    }

    if (!xenos_ready) {
        usleep(16000);
        return 0;
    }

    /* 若当前还挂在离屏 RT，先 Resolve 回纹理再切回主帧缓冲 */
    if (xdev->rt != xdev->backbuffer) {
        xenos_flush_offscreen_rt();
        target_bound = 0;
    }

    uint32_t fb_addr = 0;
    if (emu_present) {
        fb_addr = emu_fb_addr[emu_fb_idx];
    } else {
        NTSTATUS st = xsdk_present_begin(&fb_addr, 5000);
        if (!NT_SUCCESS(st)) {
            rt_log("x360 Present: xsdk_present_begin failed 0x%08X", (unsigned)st);
            return 0;
        }
    }

    if (!target_bound) {
        cur_rt_w = log_rt_w = disp_w;
        cur_rt_h = log_rt_h = disp_h;
        xsdk_gpu_set_target(disp_w, disp_h);
        target_bound = 1;
        xcache_invalidate();
    }
    if (bb_saved) xenos_restore_bb_if_saved();

    if (gamma_boost > 0.01f) {
        float b = gamma_boost > 1.0f ? 1.0f : gamma_boost;
        xenos_ensure_shaders();
        X360Vtx quad[4] = {
            { -1.0f,  1.0f, 0.0f, 1.0f, b, b, b, 1.0f, 0.0f, 0.0f },
            {  1.0f,  1.0f, 0.0f, 1.0f, b, b, b, 1.0f, 1.0f, 0.0f },
            { -1.0f, -1.0f, 0.0f, 1.0f, b, b, b, 1.0f, 0.0f, 1.0f },
            {  1.0f, -1.0f, 0.0f, 1.0f, b, b, b, 1.0f, 1.0f, 1.0f },
        };
        uint32_t qaddr = 0;
        volatile uint32_t *qmem = xenos_scratch_alloc((uint32_t)sizeof quad, &qaddr);
        write_gpu_words(qmem, quad, (uint32_t)sizeof quad);

        xsdk_gpu_set_viewport(0.0f, 0.0f, (float)disp_w, (float)disp_h, 0.0f, 1.0f);
        xsdk_gpu_set_scissor(0, 0, disp_w, disp_h);
        XsdkDepthStencil ds = { .depth_test = false, .depth_write = false, .depth_compare = XSDK_COMPARE_ALWAYS };
        XsdkDepthStencilState dss;
        xsdk_gpu_depth_stencil_state(&dss, &ds);
        xsdk_gpu_set_depth_stencil(&dss);
        XsdkBlend bl = {
            .color_source = XSDK_BLEND_DST_COLOR, .color_dest = XSDK_BLEND_ONE, .color_op = XSDK_BLEND_OP_ADD,
            .alpha_source = XSDK_BLEND_ZERO, .alpha_dest = XSDK_BLEND_ONE, .alpha_op = XSDK_BLEND_OP_ADD,
            .write_mask = XSDK_WRITE_RED | XSDK_WRITE_GREEN | XSDK_WRITE_BLUE,
        };
        XsdkBlendState bls;
        xsdk_gpu_blend_state(&bls, &bl);
        xsdk_gpu_set_blend(&bls);
        XsdkRaster rs = { .cull = XSDK_CULL_NONE, .front_clockwise = true, .fill = XSDK_FILL_SOLID };
        XsdkRasterState rss;
        xsdk_gpu_raster_state(&rss, &rs);
        xsdk_gpu_set_raster(&rss);
        const float pparams[4] = { 1.0f, 0.0f, 0.0f, -1.0f };
        xsdk_gpu_set_vertex_constants(SH4_X360_VERT_PUSH, identity16, SH4_X360_VERT_PUSH_REGISTERS);
        xsdk_gpu_set_pixel_constants(SH4_X360_FRAG_PUSH, pparams, SH4_X360_FRAG_PUSH_REGISTERS);
        xsdk_gpu_set_texture(SH4_X360_FRAG_SAMPLER_0_0, &white_tex, &point_clamp_sampler);
        xsdk_gpu_set_vertices(0, qaddr, (uint32_t)sizeof quad);
        xsdk_gpu_draw(XSDK_PRIMITIVE_TRIANGLE_STRIP, 4);
    }

    xenos_draw_cheat_overlay();

    xsdk_gpu_set_resolve_clears(true, true);
    xsdk_gpu_set_depth_clear(1.0f, 0);
    xsdk_gpu_resolve(fb_addr, disp_w, disp_h, last_clear_argb);
    if (emu_present) {
        static int dbg_late_fb = 0;
        int force_fb = (rt_frame == 60 || rt_frame == 240 || rt_frame == 480 || rt_frame == 1800);
        int sample_late = (rt_frame > 900 && (rt_frame % 300 == 0) && dbg_late_fb < 3);
        if (force_fb || sample_late) {
            xsdk_gpu_wait(xsdk_gpu_fence(), 2000);
            volatile const uint32_t *p = emu_fb[emu_fb_idx];
            uint32_t total = disp_w * disp_h;
            uint32_t nonblack = 0, first_nb = 0, p0 = p[0];
            for (uint32_t i = 0; i < total; i += 7) {
                uint32_t v = p[i];
                if ((v & 0xFFFFFF00u) != 0 && (v & 0x00FFFFFFu) != 0) {
                    nonblack++;
                    if (!first_nb) first_nb = v;
                }
            }
            if (force_fb || nonblack == 0) {
                rt_log("DBG FB f=%d addr=%08X p0=%08X nonblack=%u first_nb=%08X clear=%08X",
                       rt_frame, fb_addr, p0, nonblack, first_nb, last_clear_argb);
            }
            if (rt_frame > 900 && nonblack == 0 && dbg_late_fb < 3) {
                dbg_late_fb++;
                dbg_draw_extra_frame = rt_frame + 1;
            }
        }
        uint32_t dummy[16] = {0};
        (void)xsdk_gpu_swap(emu_fb[emu_fb_idx], disp_w, disp_h, dummy);
        bank_fence[cur_bank] = xsdk_gpu_fence();
        emu_fb_idx ^= 1u;
    } else {
        bank_fence[cur_bank] = xsdk_gpu_fence();
        xsdk_present_end();
    }

    /* 切换至下一块双缓冲 scratch，并等待上一次使用该缓冲的 GPU fence 完成 */
    cur_bank ^= 1u;
    if (bank_fence[cur_bank]) {
        xsdk_gpu_wait(bank_fence[cur_bank], 2000);
        bank_fence[cur_bank] = 0;
    }
    drain_tex_free_bank(cur_bank);
    scratch_pos = 0;
    target_bound = 0;
    rt_dirty = 0;
    bb_dirty_in_edram = 0;
    bb_saved = 0;
    xcache_invalidate();
    return 0;
}

METHOD(dev_GetBackBuffer, 4) {
    res_addref(xdev->backbuffer);
    MEM32_W(ARG(3), xdev->backbuffer);
    return 0;
}
METHOD(dev_GetRasterStatus, 2) {
    MEM32_W(ARG(1) + 0, 1);
    MEM32_W(ARG(1) + 4, 0);
    return 0;
}
METHOD(dev_SetGammaRamp, 3) {
    uint32_t p = ARG(2);
    if (!p) return 0;
    for (int i = 0; i < 256; i++) {
        gamma_ramp[0][i] = MEM16(p + 0    + (uint32_t)(i * 2));
        gamma_ramp[1][i] = MEM16(p + 512  + (uint32_t)(i * 2));
        gamma_ramp[2][i] = MEM16(p + 1024 + (uint32_t)(i * 2));
    }
    int mid = (int)(gamma_ramp[0][128] >> 8);
    float boost = (mid - 128) / 64.0f;
    if (boost < 0.0f) boost = 0.0f;
    if (boost > 1.0f) boost = 1.0f;
    gamma_boost = boost;
    return 0;
}
METHOD(dev_GetGammaRamp, 2) {
    uint32_t p = ARG(1);
    if (!p) return 0;
    for (int c = 0; c < 3; c++)
        for (int i = 0; i < 256; i++)
            MEM16_W(p + (uint32_t)(c * 512 + i * 2), gamma_ramp[c][i]);
    return 0;
}
METHOD(dev_CreateTexture, 8) {
    uint32_t o = res_texture(ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), ARG(6), 0);
    MEM32_W(ARG(7), o);
    return o ? 0 : D3DERR_INVALIDCALL;
}
METHOD(dev_CreateCubeTexture, 7) {
    uint32_t o = res_texture(ARG(1), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), 1);
    MEM32_W(ARG(6), o);
    return o ? 0 : D3DERR_INVALIDCALL;
}
METHOD(dev_CreateVertexBuffer, 6) {
    MEM32_W(ARG(5), res_buffer(RES_VB, ARG(1), ARG(2), ARG(3), ARG(4)));
    return 0;
}
METHOD(dev_CreateIndexBuffer, 6) {
    MEM32_W(ARG(5), res_buffer(RES_IB, ARG(1), ARG(2), ARG(3), ARG(4)));
    return 0;
}
METHOD(dev_CreateRenderTarget, 7) {
    MEM32_W(ARG(6), res_surface(ARG(1), ARG(2), ARG(3), 1, 0));
    return 0;
}
METHOD(dev_CreateDepthStencilSurface, 6) {
    MEM32_W(ARG(5), res_surface(ARG(1), ARG(2), ARG(3), 0, 1));
    return 0;
}
METHOD(dev_CreateImageSurface, 5) {
    MEM32_W(ARG(4), res_surface(ARG(1), ARG(2), ARG(3), 0, 0));
    return 0;
}
static void xenos_blit_tex(const XsdkTexture *tex, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!xenos_ready || !tex || !w || !h) return;
    xenos_ensure_target();
    xenos_ensure_shaders();
    X360Vtx quad[4] = {
        { -1.0f,  1.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f },
        {  1.0f,  1.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f },
        { -1.0f, -1.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f, 1.0f },
        {  1.0f, -1.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f },
    };
    uint32_t qaddr = 0;
    volatile uint32_t *qmem = xenos_scratch_alloc((uint32_t)sizeof quad, &qaddr);
    write_gpu_words(qmem, quad, (uint32_t)sizeof quad);

    xsdk_gpu_set_viewport((float)x, (float)y, (float)w, (float)h, 0.0f, 1.0f);
    xsdk_gpu_set_scissor(x, y, w, h);
    XsdkDepthStencil ds = { .depth_test = false, .depth_write = false, .depth_compare = XSDK_COMPARE_ALWAYS };
    XsdkDepthStencilState dss;
    xsdk_gpu_depth_stencil_state(&dss, &ds);
    xsdk_gpu_set_depth_stencil(&dss);
    XsdkBlend bl = {
        .color_source = XSDK_BLEND_ONE, .color_dest = XSDK_BLEND_ZERO, .color_op = XSDK_BLEND_OP_ADD,
        .alpha_source = XSDK_BLEND_ONE, .alpha_dest = XSDK_BLEND_ZERO, .alpha_op = XSDK_BLEND_OP_ADD,
        .write_mask = XSDK_WRITE_ALL,
    };
    XsdkBlendState bls;
    xsdk_gpu_blend_state(&bls, &bl);
    xsdk_gpu_set_blend(&bls);
    XsdkRaster rs = { .cull = XSDK_CULL_NONE, .front_clockwise = true, .fill = XSDK_FILL_SOLID };
    XsdkRasterState rss;
    xsdk_gpu_raster_state(&rss, &rs);
    xsdk_gpu_set_raster(&rss);
    const float pparams[4] = { 1.0f, 0.0f, 0.0f, -1.0f };
    xsdk_gpu_set_vertex_constants(SH4_X360_VERT_PUSH, identity16, SH4_X360_VERT_PUSH_REGISTERS);
    xsdk_gpu_set_pixel_constants(SH4_X360_FRAG_PUSH, pparams, SH4_X360_FRAG_PUSH_REGISTERS);
    xsdk_gpu_set_texture(SH4_X360_FRAG_SAMPLER_0_0, tex, &point_clamp_sampler);
    xsdk_gpu_set_vertices(0, qaddr, (uint32_t)sizeof quad);
    xsdk_gpu_draw(XSDK_PRIMITIVE_TRIANGLE_STRIP, 4);
    rt_dirty = 1;
    if (xdev && xdev->rt == xdev->backbuffer) bb_dirty_in_edram = 1;
    xcache.vp_valid = xcache.depth_valid = xcache.blend_valid = xcache.raster_valid = 0;
    xcache.mvp_valid = xcache.ps_params_valid = xcache.tex_valid = 0;
}

METHOD(dev_CopyRects, 6) {
    XRes *src = res_of(ARG(1)), *dst = res_of(ARG(4));
    uint32_t prects = ARG(2), crects = ARG(3), ppts = ARG(5);
    if (!src || !dst) return 0;
    if (xenos_ready && (src->is_rt || dst->is_rt)) {
        XRes *sp = (src->parent && (src->parent->usage & 1) && src->parent->gpu_ready) ? src->parent : NULL;
        XRes *dp = (dst->parent && (dst->parent->usage & 1) && dst->parent->gpu_ready) ? dst->parent : NULL;
        int path = 0;
        if (src->obj == xdev->rt && dp) {
            /* 从当前 eDRAM RT (如 backbuffer) 直接 Resolve 到目标 RT 纹理 */
            xenos_ensure_target();
            uint32_t cur_pitch = (cur_rt_w + 31u) & ~31u;
            if (dp->gpu_tex.pitch == cur_pitch && dp->gpu_tex.height <= cur_rt_h) {
                xsdk_gpu_set_resolve_clears(false, false);
                xsdk_gpu_resolve_texture(&dp->gpu_tex, 0);
                xsdk_gpu_set_resolve_clears(true, true);
                target_bound = 0;
                xcache_invalidate();
                path = 1;
            } else {
                path = -1;
            }
        } else if (sp && dst->obj == xdev->rt) {
            /* 从 RT 纹理 Blit 回当前 eDRAM RT */
            if (dst->obj == xdev->backbuffer) bb_saved = 0;
            xenos_blit_tex(&sp->gpu_tex, 0, 0, cur_rt_w, cur_rt_h);
            path = 2;
        } else if (src->mem && dp && src->w == dst->w && src->h == dst->h &&
                   (src->fmt == FMT_A8R8G8B8 || src->fmt == FMT_X8R8G8B8)) {
            /* 从 CPU 表面上传到 GPU RT 纹理（小端 BGRA -> 大端 ARGB） */
            uint32_t total = src->w * src->h * 4u;
            uint32_t *tmp = (uint32_t *)ensure_stage_buf(total);
            if (tmp) {
                const uint8_t *sb = (const uint8_t *)GPTR(src->mem);
                for (uint32_t y = 0; y < src->h; y++) {
                    const uint8_t *sr = sb + y * src->pitch;
                    uint32_t *dr = tmp + y * src->w;
                    for (uint32_t x = 0; x < src->w; x++) dr[x] = rd_u32le(sr + x * 4u);
                }
                xsdk_texture_upload(&dp->gpu_tex, 0, tmp, src->w * 4u);
                xsdk_gpu_invalidate(dp->gpu_tex.address, dp->gpu_tex.size_bytes);
                xcache.tex_valid = 0;
                path = 3;
            }
        }
        static int dbg_cr = 0, dbg_cr_fail = 0;
        if (dbg_cr < 15 || (path <= 0 && dbg_cr_fail < 5)) {
            if (dbg_cr < 15) dbg_cr++;
            if (path <= 0) dbg_cr_fail++;
            rt_log("DBG COPYRECTS#%d f=%d path=%d src=%08X(%ux%u rt=%d p=%d) dst=%08X(%ux%u rt=%d p=%d tex=%08X) nr=%u",
                   dbg_cr, rt_frame, path, src->obj, src->w, src->h, src->is_rt, sp != NULL,
                   dst->obj, dst->w, dst->h, dst->is_rt, dp != NULL, dp ? dp->gpu_tex.address : 0u, crects);
        }
        if (path > 0) return 0;
    }
    if (src->mem && !dst->mem && !dst->is_rt && !dst->is_depth)
        dst->mem = galloc_try(dst->size);
    if (src->mem && dst->mem) {
        int bpp, block;
        fmt_metrics(src->fmt, &bpp, &block);
        uint32_t n = (prects && crects) ? crects : 1;
        for (uint32_t i = 0; i < n; i++) {
            int32_t sx0 = prects ? (int32_t)MEM32(prects + i * 16 + 0) : 0;
            int32_t sy0 = prects ? (int32_t)MEM32(prects + i * 16 + 4) : 0;
            int32_t sx1 = prects ? (int32_t)MEM32(prects + i * 16 + 8) : (int32_t)src->w;
            int32_t sy1 = prects ? (int32_t)MEM32(prects + i * 16 + 12) : (int32_t)src->h;
            int32_t dx0 = ppts ? (int32_t)MEM32(ppts + i * 8 + 0) : sx0;
            int32_t dy0 = ppts ? (int32_t)MEM32(ppts + i * 8 + 4) : sy0;
            if (sx0 < 0) { dx0 -= sx0; sx0 = 0; }
            if (sy0 < 0) { dy0 -= sy0; sy0 = 0; }
            if (dx0 < 0) { sx0 -= dx0; dx0 = 0; }
            if (dy0 < 0) { sy0 -= dy0; dy0 = 0; }
            int32_t rw = sx1 - sx0, rh = sy1 - sy0;
            if (sx0 + rw > (int32_t)src->w) rw = (int32_t)src->w - sx0;
            if (sy0 + rh > (int32_t)src->h) rh = (int32_t)src->h - sy0;
            if (dx0 + rw > (int32_t)dst->w) rw = (int32_t)dst->w - dx0;
            if (dy0 + rh > (int32_t)dst->h) rh = (int32_t)dst->h - dy0;
            if (rw <= 0 || rh <= 0) continue;
            const uint8_t *sp = (const uint8_t *)GPTR(src->mem);
            uint8_t *dp = (uint8_t *)GPTR(dst->mem);
            if (block) {
                int32_t bx0 = sx0 / 4, by0 = sy0 / 4, dbx0 = dx0 / 4, dby0 = dy0 / 4;
                int32_t bw = (rw + 3) / 4, bh = (rh + 3) / 4;
                uint32_t bsz = (uint32_t)block;
                for (int32_t y = 0; y < bh; y++)
                    memcpy(dp + (uint32_t)(dby0 + y) * dst->pitch + (uint32_t)dbx0 * bsz,
                           sp + (uint32_t)(by0 + y) * src->pitch + (uint32_t)bx0 * bsz, (size_t)bw * bsz);
            } else {
                uint32_t ubpp = (uint32_t)bpp;
                for (int32_t y = 0; y < rh; y++)
                    memcpy(dp + (uint32_t)(dy0 + y) * dst->pitch + (uint32_t)dx0 * ubpp,
                           sp + (uint32_t)(sy0 + y) * src->pitch + (uint32_t)sx0 * ubpp, (size_t)rw * ubpp);
            }
        }
        dst->dirty = 1;
        if (dst->parent && dst->face == 0 && dst->level == 0) dst->parent->dirty = 1;
    }
    return 0;
}
METHOD(dev_UpdateTexture, 3) {
    XRes *src = res_of(ARG(1)), *dst = res_of(ARG(2));
    if (src && dst && src->mem && dst->mem && src->size == dst->size) {
        memcpy(GPTR(dst->mem), GPTR(src->mem), dst->size);
        dst->dirty = 1;
    }
    return 0;
}
METHOD(dev_GetFrontBuffer, 2) {
    XRes *dst = res_of(ARG(1));
    if (dst && dst->mem) {
        memset(GPTR(dst->mem), 0, dst->size);
        dst->dirty = 1;
        if (dst->parent && dst->face == 0 && dst->level == 0) dst->parent->dirty = 1;
    }
    return 0;
}
METHOD(dev_SetRenderTarget, 3) {
    if (ARG(1) && ARG(1) != xdev->rt) {
        XRes *nr = res_of(ARG(1));
        XRes *nrp = (nr && nr->parent && nr->parent->gpu_ready) ? nr->parent : NULL;
        static int dbg_srt = 0;
        if (dbg_srt < 15) {
            dbg_srt++;
            rt_log("DBG SET_RT#%d f=%d old=%08X new=%08X(%ux%u bb=%d tex=%08X)",
                   dbg_srt, rt_frame, xdev->rt, ARG(1), nr ? nr->w : 0, nr ? nr->h : 0,
                   ARG(1) == xdev->backbuffer,
                   nrp ? nrp->gpu_tex.address : 0u);
        }
        if (xenos_ready && xdev->rt == xdev->backbuffer && bb_dirty_in_edram && !bb_saved &&
            bb_backup_ready && xenos_rt_clobbers_bb(nrp)) {
            if (!target_bound) {
                cur_rt_w = disp_w;
                cur_rt_h = disp_h;
                xsdk_gpu_set_target(disp_w, disp_h);
            }
            xsdk_gpu_set_resolve_clears(false, false);
            xsdk_gpu_resolve_texture(&bb_backup_tex, 0);
            xsdk_gpu_set_resolve_clears(true, true);
            bb_saved = 1;
            bb_dirty_in_edram = 0;
            target_bound = 0;
            xcache_invalidate();
            static int dbg_bbs = 0;
            if (dbg_bbs < 10) {
                dbg_bbs++;
                rt_log("DBG BB_SAVE#%d f=%d -> tex=%08X", dbg_bbs, rt_frame, nrp->gpu_tex.address);
            }
        }
        xenos_flush_offscreen_rt();
        res_addref(ARG(1));
        if (xdev->rt) res_release(xdev->rt);
        xdev->rt = ARG(1);
        target_bound = 0;
        xcache_invalidate();
    }
    if (ARG(2)) res_addref(ARG(2));
    if (xdev->ds) res_release(xdev->ds);
    xdev->ds = ARG(2);
    XRes *r = res_of(xdev->rt);
    if (r) { xdev->vp_x = 0.0f; xdev->vp_y = 0.0f; xdev->vp_w = (float)r->w; xdev->vp_h = (float)r->h; }
    return 0;
}
METHOD(dev_GetRenderTarget, 2) { res_addref(xdev->rt); MEM32_W(ARG(1), xdev->rt); return 0; }
METHOD(dev_GetDepthStencilSurface, 2) {
    if (xdev->ds) res_addref(xdev->ds);
    MEM32_W(ARG(1), xdev->ds);
    return xdev->ds ? 0 : D3DERR_NOTFOUND;
}
METHOD(dev_BeginScene, 1) { return 0; }
METHOD(dev_EndScene, 1) { return 0; }

METHOD(dev_Clear, 7) {
    uint32_t count = ARG(1), prects = ARG(2), flags = ARG(3), color = ARG(4);
    float z = ARGF(5);
    if (rt_frame == dbg_draw_extra_frame) {
        int32_t r0 = (count && prects) ? (int32_t)MEM32(prects + 0) : 0;
        int32_t r1 = (count && prects) ? (int32_t)MEM32(prects + 4) : 0;
        int32_t r2 = (count && prects) ? (int32_t)MEM32(prects + 8) : (int32_t)cur_rt_w;
        int32_t r3 = (count && prects) ? (int32_t)MEM32(prects + 12) : (int32_t)cur_rt_h;
        rt_log("DBG CLEAR f=%d rt_bb=%d flags=%X color=%08X z=%.3f cnt=%u r0=(%d,%d,%d,%d)",
               rt_frame, xdev->rt == xdev->backbuffer, flags, color, z, count, r0, r1, r2, r3);
    }
    if ((flags & 1) && xdev->rt == xdev->backbuffer) last_clear_argb = color;
    if (!xenos_ready) return 0;
    if (!xdev->ds) flags &= ~6u;
    if (!(flags & 3u)) return 0;
    if ((flags & 1u) && !(count && prects) && xdev->rt == xdev->backbuffer)
        bb_saved = 0;
    xenos_ensure_target();
    if (cur_rt_no_depth) flags &= ~6u;
    if (!(flags & 3u)) return 0;
    if (count && prects) {
        for (uint32_t i = 0; i < count; i++) {
            int32_t x1 = (int32_t)MEM32(prects + 16 * i + 0);
            int32_t y1 = (int32_t)MEM32(prects + 16 * i + 4);
            int32_t x2 = (int32_t)MEM32(prects + 16 * i + 8);
            int32_t y2 = (int32_t)MEM32(prects + 16 * i + 12);
            if (log_rt_w != cur_rt_w && log_rt_w > 0) {
                x1 = (int32_t)((int64_t)x1 * cur_rt_w / log_rt_w);
                x2 = (int32_t)((int64_t)x2 * cur_rt_w / log_rt_w);
            }
            if (log_rt_h != cur_rt_h && log_rt_h > 0) {
                y1 = (int32_t)((int64_t)y1 * cur_rt_h / log_rt_h);
                y2 = (int32_t)((int64_t)y2 * cur_rt_h / log_rt_h);
            }
            if (x1 < 0) x1 = 0;
            if (y1 < 0) y1 = 0;
            if (x2 > (int32_t)cur_rt_w) x2 = (int32_t)cur_rt_w;
            if (y2 > (int32_t)cur_rt_h) y2 = (int32_t)cur_rt_h;
            if (x2 > x1 && y2 > y1)
                xenos_draw_clear_quad((uint32_t)x1, (uint32_t)y1, (uint32_t)(x2 - x1), (uint32_t)(y2 - y1), flags, color, z);
        }
    } else {
        xenos_draw_clear_quad(0, 0, cur_rt_w, cur_rt_h, flags, color, z);
    }
    return 0;
}

static float *transform_slot(uint32_t t) {
    if (t == 2) return xdev->view;
    if (t == 3) return xdev->proj;
    if (t >= 16 && t < 24) return xdev->texm[t - 16];
    if (t >= 256 && t < 260) return xdev->world[t - 256];
    return NULL;
}
static void read_guest_floats(float *dst, uint32_t va, int n) {
    const uint8_t *src = (const uint8_t *)GPTR(va);
    for (int i = 0; i < n; i++) dst[i] = rd_f32le(src + i * 4);
}
static void write_guest_floats(uint32_t va, const float *src, int n) {
    for (int i = 0; i < n; i++) MEMF_W(va + (uint32_t)(i * 4), src[i]);
}

METHOD(dev_SetTransform, 3) {
    float *m = transform_slot(ARG(1));
    if (m && ARG(2)) read_guest_floats(m, ARG(2), 16);
    return 0;
}
METHOD(dev_GetTransform, 3) {
    float *m = transform_slot(ARG(1));
    if (ARG(2)) write_guest_floats(ARG(2), m ? m : identity16, 16);
    return 0;
}
METHOD(dev_MultiplyTransform, 3) {
    float *m = transform_slot(ARG(1));
    if (!m || !ARG(2)) return 0;
    float b[16], r[16];
    read_guest_floats(b, ARG(2), 16);
    mat_mul(r, b, m);
    memcpy(m, r, 64);
    return 0;
}
METHOD(dev_SetViewport, 2) {
    uint32_t v = ARG(1);
    xdev->vp_x = (float)MEM32(v + 0); xdev->vp_y = (float)MEM32(v + 4);
    xdev->vp_w = (float)MEM32(v + 8); xdev->vp_h = (float)MEM32(v + 12);
    xdev->vp_minz = MEMF(v + 16); xdev->vp_maxz = MEMF(v + 20);
    return 0;
}
METHOD(dev_GetViewport, 2) {
    uint32_t v = ARG(1);
    MEM32_W(v + 0, (uint32_t)xdev->vp_x); MEM32_W(v + 4, (uint32_t)xdev->vp_y);
    MEM32_W(v + 8, (uint32_t)xdev->vp_w); MEM32_W(v + 12, (uint32_t)xdev->vp_h);
    MEMF_W(v + 16, xdev->vp_minz); MEMF_W(v + 20, xdev->vp_maxz);
    return 0;
}
METHOD(dev_SetMaterial, 2) { if (ARG(1)) read_guest_floats(xdev->material, ARG(1), 17); return 0; }
METHOD(dev_GetMaterial, 2) { if (ARG(1)) write_guest_floats(ARG(1), xdev->material, 17); return 0; }
METHOD(dev_SetLight, 3) {
    if (ARG(1) < 8 && ARG(2)) {
        for (int i = 0; i < 26; i++) xdev->light_raw[ARG(1)][i] = MEM32(ARG(2) + (uint32_t)(i * 4));
    }
    return 0;
}
METHOD(dev_LightEnable, 3) { if (ARG(1) < 8) xdev->light_on[ARG(1)] = ARG(2) != 0; return 0; }
METHOD(dev_GetLightEnable, 3) { MEM32_W(ARG(2), (ARG(1) < 8 && xdev->light_on[ARG(1)]) ? 1 : 0); return 0; }
METHOD(dev_SetClipPlane, 3) { return 0; }

METHOD(dev_SetRenderState, 3) {
    if (ARG(1) < RS_COUNT) { xdev->rs[ARG(1)] = ARG(2); SB_MARK(rs[ARG(1)]); }
    return 0;
}
METHOD(dev_GetRenderState, 3) {
    MEM32_W(ARG(2), ARG(1) < RS_COUNT ? xdev->rs[ARG(1)] : 0);
    return 0;
}
METHOD(dev_BeginStateBlock, 1) {
    if (sb_recording) return D3DERR_INVALIDCALL;
    sb_scratch = *xdev;
    sb_real = xdev;
    xdev = &sb_scratch;
    memset(&sb_rec_mask, 0, sizeof sb_rec_mask);
    sb_recording = 1;
    return 0;
}
METHOD(dev_EndStateBlock, 2) {
    if (!sb_recording) return D3DERR_INVALIDCALL;
    sb_recording = 0;
    uint32_t id = sb_new(&sb_rec_mask);
    xdev = sb_real;
    MEM32_W(ARG(1), id);
    return 0;
}
METHOD(dev_CreateStateBlock, 3) { MEM32_W(ARG(2), sb_new(NULL)); return 0; }
METHOD(dev_ApplyStateBlock, 2) {
    uint32_t id = ARG(1);
    if (id < 512 && sb_blocks[id]) sb_xfer(sb_blocks[id], 1);
    return 0;
}
METHOD(dev_CaptureStateBlock, 2) {
    uint32_t id = ARG(1);
    if (id < 512 && sb_blocks[id]) sb_xfer(sb_blocks[id], 0);
    return 0;
}
METHOD(dev_DeleteStateBlock, 2) {
    uint32_t id = ARG(1);
    if (id < 512 && sb_blocks[id]) { free(sb_blocks[id]); sb_blocks[id] = NULL; }
    return 0;
}
METHOD(dev_SetClipStatus, 2) { return 0; }
METHOD(dev_GetClipStatus, 2) { if (ARG(1)) memset(GPTR(ARG(1)), 0, 8); return 0; }
METHOD(dev_GetTexture, 3) {
    uint32_t t = ARG(1) < MAX_STAGES ? xdev->tex[ARG(1)] : 0;
    if (t) res_addref(t);
    MEM32_W(ARG(2), t);
    return 0;
}
METHOD(dev_SetTexture, 3) {
    if (ARG(1) < MAX_STAGES) {
        SB_MARK(tex[ARG(1)]);
        if (!sb_recording) {
            if (ARG(2)) res_addref(ARG(2));
            res_release(xdev->tex[ARG(1)]);
        }
        xdev->tex[ARG(1)] = ARG(2);
    }
    return 0;
}
METHOD(dev_GetTextureStageState, 4) {
    MEM32_W(ARG(3), (ARG(1) < MAX_STAGES && ARG(2) < TSS_COUNT) ? xdev->tss[ARG(1)][ARG(2)] : 0);
    return 0;
}
METHOD(dev_SetTextureStageState, 4) {
    if (ARG(1) < MAX_STAGES && ARG(2) < TSS_COUNT) {
        xdev->tss[ARG(1)][ARG(2)] = ARG(3);
        SB_MARK(tss[ARG(1)][ARG(2)]);
    }
    return 0;
}
METHOD(dev_ValidateDevice, 2) { MEM32_W(ARG(1), 1); return 0; }
METHOD(dev_SetPaletteEntries, 3) {
    uint32_t p = ARG(1) & 0xFFu;
    if (ARG(2)) {
        for (int i = 0; i < 256; i++) xdev->palette[p][i] = MEM32(ARG(2) + (uint32_t)(4 * i));
        xdev->pal_gen++;
    }
    return 0;
}
METHOD(dev_GetPaletteEntries, 3) {
    uint32_t p = ARG(1) & 0xFFu;
    if (ARG(2)) {
        for (int i = 0; i < 256; i++) MEM32_W(ARG(2) + (uint32_t)(4 * i), xdev->palette[p][i]);
    }
    return 0;
}
METHOD(dev_SetCurrentTexturePalette, 2) { xdev->cur_palette = ARG(1) & 255u; xdev->pal_gen++; return 0; }
METHOD(dev_GetCurrentTexturePalette, 2) { MEM32_W(ARG(1), xdev->cur_palette); return 0; }

METHOD(dev_DrawPrimitive, 4) {
    XRes *vb = res_of(xdev->stream[0]);
    if (!vb || !xdev->stride[0]) return 0;
    xenos_draw_common(ARG(1), prim_verts(ARG(1), ARG(3)), vb->mem + ARG(2) * xdev->stride[0],
                      xdev->stride[0], 0, 0, ARG(3), ARG(2), 0);
    return 0;
}
METHOD(dev_DrawIndexedPrimitive, 6) {
    XRes *vb = res_of(xdev->stream[0]), *ib = res_of(xdev->ib);
    if (!vb || !ib || !xdev->stride[0]) return 0;
    int idx32 = (ib->fmt == FMT_INDEX32);
    uint32_t min_v = ARG(2), num_v = ARG(3);
    uint32_t max_v = vb->size / xdev->stride[0];
    uint32_t start_v = xdev->base_vertex + min_v;
    if (start_v >= max_v) return 0;
    if (num_v > max_v - start_v) num_v = max_v - start_v;
    xenos_draw_common(ARG(1), num_v, vb->mem + start_v * xdev->stride[0], xdev->stride[0],
                      ib->mem + ARG(4) * (idx32 ? 4u : 2u), idx32, ARG(5), xdev->base_vertex, min_v);
    return 0;
}
METHOD(dev_DrawPrimitiveUP, 5) {
    xenos_draw_common(ARG(1), prim_verts(ARG(1), ARG(2)), ARG(3), ARG(4), 0, 0, ARG(2), 0, 0);
    if (xdev->stream[0]) { res_release(xdev->stream[0]); xdev->stream[0] = 0; xdev->stride[0] = 0; }
    return 0;
}
METHOD(dev_DrawIndexedPrimitiveUP, 9) {
    int idx32 = (ARG(6) == FMT_INDEX32);
    uint32_t min_v = ARG(2), num_v = ARG(3);
    xenos_draw_common(ARG(1), num_v, ARG(7) + min_v * ARG(8), ARG(8), ARG(5), idx32, ARG(4), 0, min_v);
    if (xdev->stream[0]) { res_release(xdev->stream[0]); xdev->stream[0] = 0; xdev->stride[0] = 0; }
    if (xdev->ib) { res_release(xdev->ib); xdev->ib = 0; }
    return 0;
}

METHOD(dev_CreateVertexShader, 5) {
    uint32_t decl = ARG(1), func = ARG(2);
    static const int8_t n_params[90] = {
        [0] = 0, [1] = 2, [2] = 3, [3] = 3, [4] = 4, [5] = 3, [6] = 2, [7] = 2, [8] = 3, [9] = 3, [10] = 3, [11] = 3,
        [12] = 3, [13] = 3, [14] = 2, [15] = 2, [16] = 2, [17] = 3, [18] = 4, [19] = 2, [20] = 3, [21] = 3, [22] = 3,
        [23] = 3, [24] = 3, [64] = 1, [65] = 1, [66] = 1, [67] = 2, [68] = 2, [69] = 2, [70] = 2, [71] = 2, [72] = 2,
        [73] = 2, [74] = 2, [75] = 2, [76] = 3, [77] = 2, [78] = 2, [79] = 2, [80] = 4, [81] = 5, [82] = 2, [83] = 2,
        [84] = 2, [85] = 2, [86] = 2, [87] = 1, [88] = 4, [89] = 3,
    };
    for (int i = 0; i < 1024; i++) {
        if (!vs_table[i].used) {
            XVS *v = &vs_table[i];
            memset(v, 0, sizeof *v);
            v->used = 1;
            v->has_func = (func != 0);
            v->max_r = -1;
            v->max_c = -1;
            v->diff_off = -1;
            v->tex_off = -1;
            for (int r = 0; r < 16; r++) v->in[r].stream = -1;
            static const int tsize[8] = {4, 8, 12, 16, 4, 4, 4, 8};
            int stream = 0, off = 0;
            for (uint32_t p = decl; p; p += 4) {
                uint32_t t = MEM32(p), kind = t >> 29;
                if (t == 0xFFFFFFFFu) break;
                if (kind == 1) { stream = (int)(t & 0xFu); off = 0; }
                else if (kind == 2) {
                    if (t & (1u << 28)) off += 4 * (int)((t >> 16) & 0xF);
                    else {
                        uint32_t type = (t >> 16) & 0xF, reg = t & 0x1F;
                        if (reg < 16) v->in[reg] = (XVsIn){stream, off, (int)type};
                        if (reg == 0) { v->pos_off = off; v->pos_type = (int)type; }
                        else if (reg == 5 || (type == 4 && v->diff_off < 0)) { v->diff_off = off; }
                        else if ((reg == 7 || type == 1) && v->tex_off < 0) { v->tex_off = off; }
                        off += tsize[type & 7];
                    }
                } else if (kind == 4) {
                    uint32_t n = (t >> 25) & 0xF, addr = t & 0x7Fu;
                    for (uint32_t j = 0; j < n * 4 && addr + j / 4 < 96; j++) {
                        int ci = (int)(addr + j / 4);
                        v->consts[ci][j % 4] = MEMF(p + 4 + 4 * j);
                        v->const_set[ci] = 1;
                        if (ci > v->max_c) v->max_c = ci;
                    }
                    v->has_consts = 1;
                    p += 16 * n;
                }
            }
            if (func) {
                uint8_t used_in[16] = {0};
                int cap = 0;
                for (uint32_t p = func + 4; ; ) {
                    uint32_t t = MEM32(p), op = t & 0xFFFFu;
                    if (t == 0x0000FFFFu) break;
                    if (op == 0xFFFEu) { p += 4 + 4 * ((t >> 16) & 0x7FFFu); continue; }
                    if (op >= 90 || (op && !n_params[op])) break;
                    int np = n_params[op];
                    if (op && np >= 1 && np <= 4) {
                        uint32_t dtok = MEM32(p + 4);
                        uint8_t dtype = (uint8_t)((dtok >> 28) & 7);
                        uint16_t didx = (uint16_t)(dtok & 0x7FFu);
                        int dslot = -1;
                        if (dtype == 0 && didx < 12) dslot = (int)didx;
                        else if (dtype == 4 && didx == 0) dslot = 12;
                        else if (dtype == 5 && didx == 0) dslot = 13;
                        else if (dtype == 6 && didx == 0) dslot = 14;
                        else if (dtype == 3) dslot = 15;
                        if (dslot >= 0) {
                            if (v->n_insts == cap) {
                                cap = cap ? cap * 2 : 32;
                                v->insts = realloc(v->insts, (size_t)cap * sizeof *v->insts);
                            }
                            XVsInst ins;
                            memset(&ins, 0, sizeof ins);
                            ins.op = (uint8_t)op;
                            ins.n_src = (uint8_t)(np - 1);
                            ins.dst_slot = (uint8_t)dslot;
                            ins.dst_mask = (uint8_t)((dtok >> 16) & 0xFu);
                            if (!ins.dst_mask) ins.dst_mask = 0xFu;
                            if (dslot < 12 && dslot > v->max_r) v->max_r = dslot;
                            for (int k = 0; k < ins.n_src; k++) {
                                uint32_t stok = MEM32(p + 8 + 4 * (uint32_t)k);
                                uint8_t stype = (uint8_t)((stok >> 28) & 7);
                                uint16_t sidx = (uint16_t)(stok & 0x7FFu);
                                uint8_t sswz = (uint8_t)((stok >> 16) & 0xFFu);
                                uint8_t sneg = (((stok >> 24) & 0xFu) == 1u) ? 1 : 0;
                                uint8_t srel = ((stok >> 13) & 1u) ? 1 : 0;
                                if (stype == 0 && sidx >= 12) sidx = 0;
                                if (stype == 1 && sidx >= 16) sidx = 0;
                                ins.src_type[k] = stype;
                                ins.src_idx[k] = sidx;
                                ins.src_swz[k] = sswz;
                                ins.src_rel[k] = srel;
                                if (sswz == 0xE4u) ins.src_mode[k] = sneg ? 1 : 0;
                                else if (sswz == 0x00u || sswz == 0x55u || sswz == 0xAAu || sswz == 0xFFu) ins.src_mode[k] = sneg ? 3 : 2;
                                else ins.src_mode[k] = sneg ? 5 : 4;
                                if (stype == 1 && sidx < 16) used_in[sidx] = 1;
                                if (stype == 0 && sidx < 12) {
                                    int hi = (int)sidx + ((op >= 20 && op <= 24 && k == 1) ? 3 : 0);
                                    if (hi > 11) hi = 11;
                                    if (hi > v->max_r) v->max_r = hi;
                                }
                                if (srel) v->has_rel = 1;
                                if (stype == 2) {
                                    if (srel) v->max_c = 95;
                                    else {
                                        int hi = (int)sidx + ((op >= 20 && op <= 24 && k == 1) ? 3 : 0);
                                        if (hi > 95) hi = 95;
                                        if (hi > v->max_c) v->max_c = hi;
                                    }
                                }
                            }
                            v->insts[v->n_insts++] = ins;
                        }
                    }
                    p += 4 + 4 * (uint32_t)np;
                }
                /* 反向死代码消除（清除被丢弃的 oFog / oD1 / oT0.zw 等无用临时计算） */
                if (v->n_insts > 0) {
                    uint32_t live = 0;
                    uint8_t *keep = (uint8_t *)calloc((size_t)v->n_insts, 1);
                    if (keep) {
                        for (int ii = v->n_insts - 1; ii >= 0; ii--) {
                            const XVsInst *ins = &v->insts[ii];
                            uint8_t ds = ins->dst_slot;
                            int is_out = (ds == 12 || ds == 13 || (ds == 14 && (ins->dst_mask & 3u) != 0));
                            if (is_out || (live & (1u << ds))) {
                                keep[ii] = 1;
                                if (!is_out && ins->dst_mask == 0xFu) live &= ~(1u << ds);
                                for (int k = 0; k < ins->n_src; k++) {
                                    if (ins->src_rel[k]) live |= (1u << 15);
                                    if (ins->src_type[k] == 0 && ins->src_idx[k] < 12) {
                                        int cnt = (ins->op >= 20 && ins->op <= 24 && k == 1) ? 4 : 1;
                                        for (int r = 0; r < cnt && ins->src_idx[k] + r < 12; r++)
                                            live |= (1u << (ins->src_idx[k] + r));
                                    }
                                }
                            }
                        }
                        int nw = 0;
                        memset(used_in, 0, sizeof used_in);
                        v->max_r = -1;
                        v->has_rel = 0;
                        for (int ii = 0; ii < v->n_insts; ii++) {
                            if (!keep[ii]) continue;
                            XVsInst ins = v->insts[ii];
                            v->insts[nw++] = ins;
                            if (ins.dst_slot < 12 && (int)ins.dst_slot > v->max_r) v->max_r = (int)ins.dst_slot;
                            for (int k = 0; k < ins.n_src; k++) {
                                if (ins.src_rel[k]) v->has_rel = 1;
                                if (ins.src_type[k] == 1 && ins.src_idx[k] < 16) used_in[ins.src_idx[k]] = 1;
                                if (ins.src_type[k] == 0 && ins.src_idx[k] < 12) {
                                    int hi = (int)ins.src_idx[k] + ((ins.op >= 20 && ins.op <= 24 && k == 1) ? 3 : 0);
                                    if (hi > 11) hi = 11;
                                    if (hi > v->max_r) v->max_r = hi;
                                }
                            }
                        }
                        v->n_insts = nw;
                        free(keep);
                    }
                }
                for (int r = 0; r < 16; r++)
                    if (used_in[r]) v->active_regs[v->n_active_in++] = (uint8_t)r;

                /* 分类 VS_FAST_MVP (全 GPU，支持直接写 oPos 或先写 rT 再 mov oPos, rT) 与 VS_FAST_OPOS */
                v->opos_inst = -1;
                if (!v->has_rel && v->n_insts > 0) {
                    int opos_slot = 12;
                    int opos_mov_idx = -1;
                    int opos_writes = 0;
                    for (int ii = 0; ii < v->n_insts; ii++) {
                        if (v->insts[ii].dst_slot == 12) {
                            opos_writes++;
                            if (v->insts[ii].op == 1 && v->insts[ii].dst_mask == 0xFu &&
                                v->insts[ii].src_type[0] == 0 && v->insts[ii].src_mode[0] == 0 &&
                                v->insts[ii].src_idx[0] < 12) {
                                opos_mov_idx = ii;
                            }
                        }
                    }
                    if (opos_writes == 1 && opos_mov_idx >= 0) {
                        int cand = (int)v->insts[opos_mov_idx].src_idx[0];
                        int used_elsewhere = 0;
                        for (int ii = 0; ii < v->n_insts; ii++) {
                            if (ii == opos_mov_idx) continue;
                            const XVsInst *ins = &v->insts[ii];
                            for (int k = 0; k < ins->n_src; k++) {
                                if (ins->src_type[k] == 0) {
                                    int lo = (int)ins->src_idx[k];
                                    int hi = lo + ((ins->op >= 20 && ins->op <= 24 && k == 1) ? 3 : 0);
                                    if (cand >= lo && cand <= hi) used_elsewhere = 1;
                                }
                            }
                        }
                        if (!used_elsewhere) opos_slot = cand;
                        else opos_mov_idx = -1;
                    } else {
                        opos_mov_idx = -1;
                    }

                    int opos_m4x4_cnt = 0, opos_m4x4_idx = -1, opos_other_cnt = 0;
                    int dp4_mask = 0, dp4_pos_reg = -1, dp4_base = -1, dp4_ok = 1;
                    int m4x4_pos_reg = -1, m4x4_base = -1;
                    int col_cnt = 0, col_kind = 0, col_reg = 0, col_ok = 1;
                    int tex_cnt = 0, tex_kind = 0, tex_reg = 0, tex_ok = 1;
                    int other_inst = 0;
                    for (int ii = 0; ii < v->n_insts; ii++) {
                        if (ii == opos_mov_idx) continue;
                        const XVsInst *ins = &v->insts[ii];
                        if ((int)ins->dst_slot == opos_slot) {
                            if (ins->op == 20 && ins->dst_mask == 0xFu &&
                                ins->src_type[0] == 1 && ins->src_mode[0] == 0 &&
                                ins->src_type[1] == 2 && !ins->src_rel[1] && ins->src_idx[1] <= 92) {
                                opos_m4x4_cnt++;
                                opos_m4x4_idx = ii;
                                m4x4_pos_reg = (int)ins->src_idx[0];
                                m4x4_base = (int)ins->src_idx[1];
                            } else if (ins->op == 9 && (ins->dst_mask == 1 || ins->dst_mask == 2 || ins->dst_mask == 4 || ins->dst_mask == 8)) {
                                int comp = (ins->dst_mask == 1) ? 0 : (ins->dst_mask == 2 ? 1 : (ins->dst_mask == 4 ? 2 : 3));
                                int pr = -1, cr = -1;
                                if (ins->src_type[0] == 1 && ins->src_mode[0] == 0 && ins->src_type[1] == 2 && !ins->src_rel[1] && ins->src_mode[1] == 0) {
                                    pr = (int)ins->src_idx[0]; cr = (int)ins->src_idx[1];
                                } else if (ins->src_type[1] == 1 && ins->src_mode[1] == 0 && ins->src_type[0] == 2 && !ins->src_rel[0] && ins->src_mode[0] == 0) {
                                    pr = (int)ins->src_idx[1]; cr = (int)ins->src_idx[0];
                                }
                                if (pr >= 0 && cr >= comp && (cr - comp) <= 92 && !(dp4_mask & ins->dst_mask)) {
                                    if (dp4_pos_reg < 0) { dp4_pos_reg = pr; dp4_base = cr - comp; }
                                    if (dp4_pos_reg == pr && dp4_base == cr - comp) dp4_mask |= ins->dst_mask;
                                    else dp4_ok = 0;
                                } else dp4_ok = 0;
                                opos_other_cnt++;
                            } else {
                                opos_other_cnt++;
                                dp4_ok = 0;
                            }
                        } else if (ins->dst_slot == 13) {
                            if (ins->op == 1 && ins->dst_mask == 0xFu && ins->src_mode[0] == 0 && !ins->src_rel[0] &&
                                (ins->src_type[0] == 1 || ins->src_type[0] == 2)) {
                                col_cnt++;
                                col_kind = (int)ins->src_type[0];
                                col_reg = (int)ins->src_idx[0];
                            } else col_ok = 0;
                        } else if (ins->dst_slot == 14) {
                            if (ins->op == 1 && (ins->dst_mask == 0xFu || (ins->dst_mask & 3u) == 3u) && ins->src_mode[0] == 0 && !ins->src_rel[0] &&
                                (ins->src_type[0] == 1 || ins->src_type[0] == 2)) {
                                tex_cnt++;
                                tex_kind = (int)ins->src_type[0];
                                tex_reg = (int)ins->src_idx[0];
                            } else tex_ok = 0;
                        } else {
                            other_inst++;
                        }
                    }
                    if (!other_inst && col_ok && col_cnt <= 1 && tex_ok && tex_cnt <= 1) {
                        if (opos_m4x4_cnt == 1 && opos_other_cnt == 0) {
                            v->fast_kind = 1;
                            v->pos_reg = (int8_t)m4x4_pos_reg;
                            v->mvp_base = (int8_t)m4x4_base;
                            v->col_kind = (int8_t)col_kind; v->col_reg = (int8_t)col_reg;
                            v->tex_kind = (int8_t)tex_kind; v->tex_reg = (int8_t)tex_reg;
                        } else if (opos_m4x4_cnt == 0 && dp4_ok && dp4_mask == 0xF && opos_other_cnt == 4) {
                            v->fast_kind = 1;
                            v->pos_reg = (int8_t)dp4_pos_reg;
                            v->mvp_base = (int8_t)dp4_base;
                            v->col_kind = (int8_t)col_kind; v->col_reg = (int8_t)col_reg;
                            v->tex_kind = (int8_t)tex_kind; v->tex_reg = (int8_t)tex_reg;
                        }
                    } else if (opos_slot == 12 && opos_m4x4_cnt == 1 && opos_other_cnt == 0) {
                        v->fast_kind = 2;
                        v->opos_inst = (int16_t)opos_m4x4_idx;
                        v->pos_reg = (int8_t)m4x4_pos_reg;
                        v->mvp_base = (int8_t)m4x4_base;
                    }
                    if (v->fast_kind == 0 && v->n_insts >= 10) {
                        /* 精确匹配 SH4 120 个刚体场景/户外光照着色器族（0..3 方向光, 0..4 点光, 6 种颜色混合尾） */
                        const XVsInst *in = v->insts;
                        int nn = v->n_insts, ii = 0, ok = 1;
                        int nd = 0, np = 0, tm = -1;
                        if (!(in[ii].op == 1 && in[ii].dst_slot == 0 && in[ii].src_type[0] == 1 && in[ii].src_idx[0] == 0 && in[ii].src_mode[0] == 0)) {
                            ok = 0;
                        } else {
                            ii++;
                            if (ii < nn && in[ii].op == 1 && in[ii].dst_slot == 1 && in[ii].src_type[0] == 1 && in[ii].src_idx[0] == 3 && in[ii].src_mode[0] == 0)
                                ii++;
                            if (ii + 4 > nn) ok = 0;
                            else {
                                for (int k = 0; k < 4; k++) {
                                    if (!(in[ii+k].op == 9 && in[ii+k].dst_slot == 4 && in[ii+k].dst_mask == (uint8_t)(1u << k) &&
                                          in[ii+k].src_type[0] == 0 && in[ii+k].src_idx[0] == 0 &&
                                          in[ii+k].src_type[1] == 2 && in[ii+k].src_idx[1] == (uint16_t)(7 + k) && !in[ii+k].src_rel[1])) {
                                        ok = 0; break;
                                    }
                                }
                                ii += 4;
                            }
                        }
                        if (ok) {
                            if (ii < nn && in[ii].op == 1 && in[ii].dst_slot == 2 && in[ii].src_type[0] == 2 && in[ii].src_idx[0] == 18) {
                                ii++;
                            } else if (ii < nn && in[ii].op == 1 && in[ii].dst_slot == 11 && in[ii].src_type[0] == 2 && in[ii].src_idx[0] == 18) {
                                ii++;
                                while (ii < nn && nd < 3 && in[ii].op == 8 && in[ii].dst_slot == 10 &&
                                       in[ii].src_type[0] == 0 && in[ii].src_idx[0] == 1 &&
                                       in[ii].src_type[1] == 2 && in[ii].src_idx[1] == (uint16_t)(11 + nd)) {
                                    nd++; ii++;
                                }
                                if (nd == 0 || ii >= nn || in[ii].op != 11 || in[ii].dst_slot != 10) {
                                    ok = 0;
                                } else {
                                    ii++;
                                    for (int k = 0; ok && k < nd; k++) {
                                        if (ii >= nn || in[ii].op != 4 || in[ii].dst_slot != 2 ||
                                            in[ii].src_type[1] != 2 || in[ii].src_idx[1] != (uint16_t)(15 + k)) {
                                            ok = 0; break;
                                        }
                                        ii++;
                                    }
                                }
                            } else {
                                ok = 0;
                            }
                        }
                        for (int kp = 0; ok && kp < 4; kp++) {
                            int pb = 19 + 3 * kp;
                            if (ii + 12 <= nn && in[ii].op == 2 && in[ii].dst_slot == 9 &&
                                in[ii].src_type[0] == 2 && in[ii].src_idx[0] == (uint16_t)pb &&
                                in[ii].src_type[1] == 0 && in[ii].src_idx[1] == 0 && (in[ii].src_mode[1] & 1u)) {
                                if (!(in[ii+1].op == 8 && in[ii+2].op == 7 && in[ii+3].op == 5 &&
                                      in[ii+4].op == 8 && in[ii+5].op == 11 &&
                                      in[ii+6].op == 5 && in[ii+6].src_type[1] == 2 && in[ii+6].src_idx[1] == (uint16_t)(pb + 2) &&
                                      in[ii+7].op == 2 && in[ii+7].src_type[1] == 2 && in[ii+7].src_idx[1] == (uint16_t)(pb + 2) &&
                                      in[ii+8].op == 11 && in[ii+9].op == 10 && in[ii+10].op == 5 &&
                                      in[ii+11].op == 4 && in[ii+11].dst_slot == 2 && in[ii+11].src_type[1] == 2 && in[ii+11].src_idx[1] == (uint16_t)(pb + 1))) {
                                    ok = 0; break;
                                }
                                ii += 12; np++;
                            } else break;
                        }
                        if (ok && ii < nn && in[ii].op == 1 && in[ii].dst_slot == 3 && in[ii].src_type[0] == 1 && in[ii].src_idx[0] == 1) {
                            ii++;
                            int set_w = 0; /* 0=none, 1=c1.x, 2=c0.x */
                            if (ii < nn && in[ii].op == 1 && in[ii].dst_slot == 2 && in[ii].dst_mask == 8 && in[ii].src_type[0] == 2) {
                                if (in[ii].src_idx[0] == 1) { set_w = 1; ii++; }
                                else if (in[ii].src_idx[0] == 0) { set_w = 2; ii++; }
                            }
                            int add_c5 = 0;
                            if (ii < nn && in[ii].op == 2 && in[ii].dst_slot == 3 && in[ii].src_type[0] == 0 && in[ii].src_idx[0] == 3 &&
                                in[ii].src_type[1] == 2 && in[ii].src_idx[1] == 5) {
                                add_c5 = 1; ii++;
                            }
                            if (ii + 3 == nn && in[ii].dst_slot == 13 &&
                                in[ii+1].op == 1 && in[ii+1].dst_slot == 14 && in[ii+1].src_type[0] == 1 && in[ii+1].src_idx[0] == 2 &&
                                in[ii+2].op == 1 && in[ii+2].dst_slot == 12 && in[ii+2].src_type[0] == 0 && in[ii+2].src_idx[0] == 4) {
                                if (in[ii].op == 5 && in[ii].src_type[0] == 0 && in[ii].src_idx[0] == 2 && in[ii].src_type[1] == 0 && in[ii].src_idx[1] == 3) {
                                    if (!add_c5 && set_w == 0) tm = 0;
                                    else if (!add_c5 && set_w == 1) tm = 1;
                                    else if (add_c5 && set_w == 0) tm = 2;
                                    else if (add_c5 && set_w == 1) tm = 3;
                                } else if (in[ii].op == 4 && !add_c5 && in[ii].src_type[0] == 0 && in[ii].src_idx[0] == 2 &&
                                           in[ii].src_type[1] == 2 && in[ii].src_idx[1] == 6 && in[ii].src_type[2] == 0 && in[ii].src_idx[2] == 3) {
                                    if (set_w == 0) tm = 4;
                                    else if (set_w == 2) tm = 5;
                                }
                            }
                        }
                        if (ok && tm >= 0) {
                            v->fast_kind = 4;
                            v->mvp_base = 7;
                            v->rigid_dirs = (uint8_t)nd;
                            v->rigid_pts = (uint8_t)np;
                            v->rigid_tail = (uint8_t)tm;
                        }
                    }
                } else if (v->has_rel && v->n_insts >= 7) {
                    /* 精确匹配 SH4 角色蒙皮+光照着色器族（1..4 骨骼, 0..4 点光, 3 方向光, 可选轮廓 Alpha） */
                    const XVsInst *in = v->insts;
                    int nn = v->n_insts, ii = 0, ok = (nn >= 22);
                    int nb = 1, np = 0, hrim = 0;
                    if (!ok || ii + 3 > nn ||
                        !(in[ii].op == 1 && in[ii].dst_slot == 15 && in[ii].src_type[0] == 1 && in[ii].src_idx[0] == 3 && in[ii].src_swz[0] == 0x00) ||
                        !(in[ii+1].op == 21 && in[ii+1].dst_slot == 0 && in[ii+1].src_type[0] == 1 && in[ii+1].src_idx[0] == 0 && in[ii+1].src_mode[0] == 0 &&
                          in[ii+1].src_type[1] == 2 && in[ii+1].src_idx[1] == 0 && in[ii+1].src_rel[1]) ||
                        !(in[ii+2].op == 23 && in[ii+2].dst_slot == 1 && in[ii+2].src_type[0] == 1 && in[ii+2].src_idx[0] == 1 && in[ii+2].src_mode[0] == 0 &&
                          in[ii+2].src_type[1] == 2 && in[ii+2].src_idx[1] == 0 && in[ii+2].src_rel[1])) {
                        ok = 0;
                    } else {
                        ii += 3;
                        if (ii + 2 <= nn && in[ii].op == 5 && in[ii].dst_slot == 0 && in[ii].src_type[1] == 1 && in[ii].src_idx[1] == 4 && in[ii].src_swz[1] == 0x00) {
                            if (!(in[ii+1].op == 5 && in[ii+1].dst_slot == 1 && in[ii+1].src_type[1] == 1 && in[ii+1].src_idx[1] == 4 && in[ii+1].src_swz[1] == 0x00)) ok = 0;
                            ii += 2;
                            static const uint8_t bswz[3] = {0x55, 0xAA, 0xFF};
                            for (int kb = 0; ok && kb < 3; kb++) {
                                if (ii + 5 <= nn && in[ii].op == 1 && in[ii].dst_slot == 15 && in[ii].src_type[0] == 1 && in[ii].src_idx[0] == 3 && in[ii].src_swz[0] == bswz[kb]) {
                                    if (!(in[ii+1].op == 21 && in[ii+1].dst_slot == 2 && in[ii+2].op == 23 && in[ii+2].dst_slot == 3 &&
                                          in[ii+3].op == 4 && in[ii+3].dst_slot == 0 && in[ii+3].src_type[1] == 1 && in[ii+3].src_idx[1] == 4 && in[ii+3].src_swz[1] == bswz[kb] &&
                                          in[ii+4].op == 4 && in[ii+4].dst_slot == 1 && in[ii+4].src_type[1] == 1 && in[ii+4].src_idx[1] == 4 && in[ii+4].src_swz[1] == bswz[kb])) {
                                        ok = 0; break;
                                    }
                                    ii += 5; nb++;
                                } else break;
                            }
                        }
                    }
                    if (ok) {
                        if (ii + 7 > nn ||
                            !(in[ii].op == 1 && in[ii].dst_slot == 0 && in[ii].dst_mask == 8 && in[ii].src_type[0] == 2 && in[ii].src_idx[0] == 1 && in[ii].src_swz[0] == 0xFF) ||
                            !(in[ii+1].op == 1 && in[ii+1].dst_slot == 1 && in[ii+1].dst_mask == 8 && in[ii+1].src_type[0] == 2 && in[ii+1].src_idx[0] == 1 && in[ii+1].src_swz[0] == 0xFF) ||
                            !(in[ii+2].op == 8 && in[ii+2].dst_slot == 9 && in[ii+2].src_type[0] == 0 && in[ii+2].src_idx[0] == 1 && in[ii+2].src_type[1] == 0 && in[ii+2].src_idx[1] == 1) ||
                            !(in[ii+3].op == 7 && in[ii+3].dst_slot == 8 && in[ii+3].src_type[0] == 0 && in[ii+3].src_idx[0] == 9) ||
                            !(in[ii+4].op == 5 && in[ii+4].dst_slot == 1 && in[ii+4].src_type[0] == 0 && in[ii+4].src_idx[0] == 1 && in[ii+4].src_type[1] == 0 && in[ii+4].src_idx[1] == 8) ||
                            !(in[ii+5].op == 20 && in[ii+5].dst_slot == 4 && in[ii+5].src_type[0] == 0 && in[ii+5].src_idx[0] == 0 && in[ii+5].src_type[1] == 2 && in[ii+5].src_idx[1] == 10 && !in[ii+5].src_rel[1]) ||
                            !(in[ii+6].op == 1 && in[ii+6].dst_slot == 2 && in[ii+6].src_type[0] == 2 && in[ii+6].src_idx[0] == 0 && in[ii+6].src_mode[0] == 0)) {
                            ok = 0;
                        } else {
                            ii += 7;
                        }
                    }
                    for (int kp = 0; ok && kp < 4; kp++) {
                        int pb = 22 + 3 * kp;
                        if (ii + 11 <= nn && in[ii].op == 2 && in[ii].dst_slot == 9 && in[ii].src_type[0] == 0 && in[ii].src_idx[0] == 0 &&
                            in[ii].src_type[1] == 2 && in[ii].src_idx[1] == (uint16_t)pb && (in[ii].src_mode[1] & 1u)) {
                            if (!(in[ii+1].op == 8 && in[ii+2].op == 7 && in[ii+3].op == 5 && in[ii+4].op == 8 &&
                                  in[ii+5].op == 5 && in[ii+5].src_type[1] == 2 && in[ii+5].src_idx[1] == (uint16_t)(pb + 2) &&
                                  in[ii+6].op == 2 && in[ii+6].src_type[1] == 2 && in[ii+6].src_idx[1] == (uint16_t)(pb + 2) &&
                                  in[ii+7].op == 11 && in[ii+8].op == 10 && in[ii+9].op == 5 &&
                                  in[ii+10].op == 4 && in[ii+10].dst_slot == 2 && in[ii+10].src_type[1] == 2 && in[ii+10].src_idx[1] == (uint16_t)(pb + 1))) {
                                ok = 0; break;
                            }
                            ii += 11; np++;
                        } else break;
                    }
                    if (ok) {
                        if (ii + 10 > nn ||
                            !(in[ii].op == 8 && in[ii].src_type[1] == 2 && in[ii].src_idx[1] == 14 &&
                              in[ii+1].op == 8 && in[ii+1].src_type[1] == 2 && in[ii+1].src_idx[1] == 15 &&
                              in[ii+2].op == 8 && in[ii+2].src_type[1] == 2 && in[ii+2].src_idx[1] == 16 &&
                              in[ii+3].op == 11 &&
                              in[ii+4].op == 4 && in[ii+4].src_type[1] == 2 && in[ii+4].src_idx[1] == 18 &&
                              in[ii+5].op == 4 && in[ii+5].src_type[1] == 2 && in[ii+5].src_idx[1] == 19 &&
                              in[ii+6].op == 4 && in[ii+6].src_type[1] == 2 && in[ii+6].src_idx[1] == 20 &&
                              in[ii+7].op == 1 && in[ii+7].dst_slot == 11 && in[ii+7].dst_mask == 8 &&
                              in[ii+8].op == 1 && in[ii+8].dst_slot == 2 && in[ii+8].src_type[0] == 2 && in[ii+8].src_idx[0] == 8 &&
                              in[ii+9].op == 4 && in[ii+9].dst_slot == 13 && in[ii+9].src_type[2] == 2 && in[ii+9].src_idx[2] == 9)) {
                            ok = 0;
                        } else {
                            ii += 10;
                        }
                    }
                    if (ok && ii + 2 <= nn && in[ii].op == 8 && in[ii].src_type[1] == 2 && in[ii].src_idx[1] == 5 &&
                        in[ii+1].op == 2 && in[ii+1].dst_slot == 13 && in[ii+1].dst_mask == 8) {
                        hrim = 1; ii += 2;
                    }
                    if (ok && ii + 2 == nn &&
                        in[ii].op == 1 && in[ii].dst_slot == 14 && in[ii].src_type[0] == 1 && in[ii].src_idx[0] == 2 &&
                        in[ii+1].op == 1 && in[ii+1].dst_slot == 12 && in[ii+1].src_type[0] == 0 && in[ii+1].src_idx[0] == 4) {
                        v->fast_kind = 3;
                        v->mvp_base = 10;
                        v->skin_bones = (uint8_t)nb;
                        v->skin_pts = (uint8_t)np;
                        v->skin_rim = (uint8_t)hrim;
                    }
                    if (v->fast_kind == 0) {
                        /* 匹配 4 个未光照骨骼蒙皮着色器（#125..#128: 1..4 骨骼 + m4x4 c10 + oD0=c1） */
                        int uii = 0, uok = 1, unb = 1;
                        if (uii + 2 > nn ||
                            !(in[uii].op == 1 && in[uii].dst_slot == 15 && in[uii].src_type[0] == 1 && in[uii].src_idx[0] == 3 && in[uii].src_swz[0] == 0x00) ||
                            !(in[uii+1].op == 21 && in[uii+1].dst_slot == 0 && in[uii+1].src_type[0] == 1 && in[uii+1].src_idx[0] == 0 &&
                              in[uii+1].src_type[1] == 2 && in[uii+1].src_idx[1] == 0 && in[uii+1].src_rel[1])) {
                            uok = 0;
                        } else {
                            uii += 2;
                            if (uii < nn && in[uii].op == 5 && in[uii].dst_slot == 0 && in[uii].src_type[1] == 1 && in[uii].src_idx[1] == 4 && in[uii].src_swz[1] == 0x00) {
                                uii++;
                                static const uint8_t bswz[3] = {0x55, 0xAA, 0xFF};
                                for (int kb = 0; uok && kb < 3; kb++) {
                                    if (uii + 3 <= nn && in[uii].op == 1 && in[uii].dst_slot == 15 && in[uii].src_type[0] == 1 && in[uii].src_idx[0] == 3 && in[uii].src_swz[0] == bswz[kb]) {
                                        if (!(in[uii+1].op == 21 && in[uii+1].dst_slot == 2 &&
                                              in[uii+2].op == 4 && in[uii+2].dst_slot == 0 && in[uii+2].src_type[1] == 1 && in[uii+2].src_idx[1] == 4 && in[uii+2].src_swz[1] == bswz[kb])) {
                                            uok = 0; break;
                                        }
                                        uii += 3; unb++;
                                    } else break;
                                }
                            }
                        }
                        if (uok && uii + 5 == nn &&
                            in[uii].op == 1 && in[uii].dst_slot == 0 && in[uii].dst_mask == 8 && in[uii].src_type[0] == 2 && in[uii].src_idx[0] == 1 && in[uii].src_swz[0] == 0xFF &&
                            in[uii+1].op == 20 && in[uii+1].dst_slot == 4 && in[uii+1].src_type[0] == 0 && in[uii+1].src_idx[0] == 0 && in[uii+1].src_type[1] == 2 && in[uii+1].src_idx[1] == 10 && !in[uii+1].src_rel[1] &&
                            in[uii+2].op == 1 && in[uii+2].dst_slot == 13 && in[uii+2].src_type[0] == 2 && in[uii+2].src_idx[0] == 1 &&
                            in[uii+3].op == 1 && in[uii+3].dst_slot == 14 && in[uii+3].src_type[0] == 1 && in[uii+3].src_idx[0] == 2 &&
                            in[uii+4].op == 1 && in[uii+4].dst_slot == 12 && in[uii+4].src_type[0] == 0 && in[uii+4].src_idx[0] == 4) {
                            v->fast_kind = 5;
                            v->mvp_base = 10;
                            v->skin_bones = (uint8_t)unb;
                        }
                    }
                    if (v->fast_kind == 0 && v->n_insts == 10) {
                        /* 匹配 Shader #2 (0x10000002): 3D 透视公告板/烛火粒子着色器 (oFog 指令被跳过，实际 10 条) */
                        const XVsInst *in = v->insts;
                        if (in[4].op == 5 && in[4].dst_slot == 1 && in[4].src_type[1] == 2 && in[4].src_idx[1] == 2 &&
                            in[6].op == 4 && in[6].dst_slot == 3 && in[6].src_type[2] == 2 && in[6].src_idx[2] == 3 &&
                            in[7].op == 5 && in[7].dst_slot == 3 && in[7].src_type[1] == 1 && in[7].src_idx[1] == 0 &&
                            in[8].op == 1 && in[8].dst_slot == 3 && in[8].dst_mask == 8 && in[8].src_type[0] == 1 && in[8].src_idx[0] == 0 &&
                            in[9].op == 1 && in[9].dst_slot == 12 && in[9].src_type[0] == 0 && in[9].src_idx[0] == 3) {
                            v->fast_kind = 6;
                        }
                    }
                }
            }
            MEM32_W(ARG(3), VS_BASE + (uint32_t)i);
            return 0;
        }
    }
    MEM32_W(ARG(3), VS_BASE);
    return 0;
}
METHOD(dev_SetVertexShader, 2) { xdev->vs = ARG(1); SB_MARK(vs); return 0; }
METHOD(dev_GetVertexShader, 2) { MEM32_W(ARG(1), xdev->vs); return 0; }
METHOD(dev_DeleteVertexShader, 2) {
    XVS *v = vs_of(ARG(1));
    if (v) { free(v->insts); v->insts = NULL; v->n_insts = 0; v->used = 0; }
    return 0;
}
METHOD(dev_SetVertexShaderConstant, 4) {
    uint32_t r = ARG(1), n = ARG(3);
    if (r < 96 && ARG(2)) {
        uint32_t cnt = (r + n > 96) ? (96 - r) : n;
        read_guest_floats(&xdev->vsc[r][0], ARG(2), (int)(cnt * 4));
    }
    return 0;
}
METHOD(dev_GetVertexShaderConstant, 4) {
    uint32_t r = ARG(1), n = ARG(3);
    if (r < 96 && ARG(2)) {
        uint32_t cnt = (r + n > 96) ? (96 - r) : n;
        write_guest_floats(ARG(2), &xdev->vsc[r][0], (int)(cnt * 4));
    }
    return 0;
}
METHOD(dev_SetStreamSource, 4) {
    uint32_t s = ARG(1);
    if (s >= 16) return D3DERR_INVALIDCALL;
    if (!sb_recording) {
        if (ARG(2)) res_addref(ARG(2));
        if (xdev->stream[s]) res_release(xdev->stream[s]);
        xdev->stream[s] = ARG(2);
        xdev->stride[s] = ARG(3);
    }
    return 0;
}
METHOD(dev_GetStreamSource, 4) {
    uint32_t s = ARG(1) & 15;
    if (xdev->stream[s]) res_addref(xdev->stream[s]);
    MEM32_W(ARG(2), xdev->stream[s]);
    MEM32_W(ARG(3), xdev->stride[s]);
    return 0;
}
METHOD(dev_SetIndices, 3) {
    if (!sb_recording) {
        if (ARG(1)) res_addref(ARG(1));
        if (xdev->ib) res_release(xdev->ib);
        xdev->ib = ARG(1);
        xdev->base_vertex = ARG(2);
    }
    return 0;
}
METHOD(dev_GetIndices, 3) {
    if (xdev->ib) res_addref(xdev->ib);
    MEM32_W(ARG(1), xdev->ib);
    MEM32_W(ARG(2), xdev->base_vertex);
    return 0;
}
METHOD(dev_CreatePixelShader, 3) {
    static const int8_t n_params[90] = {
        [0] = 0, [1] = 2, [2] = 3, [3] = 3, [4] = 4, [5] = 3, [6] = 2, [7] = 2, [8] = 3, [9] = 3, [10] = 3, [11] = 3,
        [12] = 3, [13] = 3, [14] = 2, [15] = 2, [16] = 2, [17] = 3, [18] = 4, [19] = 2, [20] = 3, [21] = 3, [22] = 3,
        [23] = 3, [24] = 3, [64] = 1, [65] = 1, [66] = 1, [67] = 2, [68] = 2, [69] = 2, [70] = 2, [71] = 2, [72] = 2,
        [73] = 2, [74] = 2, [75] = 2, [76] = 3, [77] = 2, [78] = 2, [79] = 2, [80] = 4, [81] = 5, [82] = 2, [83] = 2,
        [84] = 2, [85] = 2, [86] = 2, [87] = 1, [88] = 4, [89] = 3,
    };
    uint32_t id = ps_seq++;
    uint8_t kind = PS_DEFAULT;
    int def_c0 = 0;
    uint32_t func = ARG(1);
    if (func) {
        for (uint32_t p = func + 4; ; ) {
            uint32_t t = MEM32(p), op = t & 0xFFFFu;
            if (t == 0x0000FFFFu) break;
            if (op == 0xFFFEu) { p += 4 + 4 * ((t >> 16) & 0x7FFFu); continue; }
            if (op == 0xFFFDu) { p += 4; continue; }
            if (op >= 90 || (op && !n_params[op])) break;
            int np = n_params[op];
            if (np >= 1) {
                uint32_t dtok = MEM32(p + 4);
                uint32_t dtype = (dtok >> 28) & 7u;
                uint32_t didx = dtok & 0x7FFu;
                uint32_t dmask = (dtok >> 16) & 0xFu;
                if (op == 81 && dtype == 2u && didx == 0u) {
                    def_c0 = 1;
                } else if (dtype == 0u && didx == 0u && (dmask & 8u)) {
                    kind = PS_DEFAULT;
                    if (!def_c0 && dmask == 8u && ((op == 1 && np == 2) || (op == 5 && np == 3))) {
                        uint32_t s0 = MEM32(p + 8);
                        uint32_t t0 = (s0 >> 28) & 7u, i0 = s0 & 0x7FFu;
                        if (op == 1 && t0 == 2u && i0 == 0u) {
                            kind = PS_CONST_ALPHA;
                        } else if (op == 5) {
                            uint32_t s1 = MEM32(p + 12);
                            uint32_t t1 = (s1 >> 28) & 7u, i1 = s1 & 0x7FFu;
                            if ((t0 == 3u && i0 == 0u && t1 == 2u && i1 == 0u) ||
                                (t0 == 2u && i0 == 0u && t1 == 3u && i1 == 0u))
                                kind = PS_MUL_CONST_ALPHA;
                        }
                    }
                }
            }
            p += 4 + 4 * (uint32_t)np;
        }
    }
    if (id < 256) ps_kind[id] = kind;
    MEM32_W(ARG(2), id);
    return 0;
}
METHOD(dev_SetPixelShader, 2) { xdev->ps = ARG(1); SB_MARK(ps); return 0; }
METHOD(dev_GetPixelShader, 2) { MEM32_W(ARG(1), xdev->ps); return 0; }
METHOD(dev_DeletePixelShader, 2) {
    uint32_t id = ARG(1);
    if (id < 256) ps_kind[id] = PS_DEFAULT;
    return 0;
}
METHOD(dev_SetPixelShaderConstant, 4) {
    uint32_t r = ARG(1), n = ARG(3);
    if (r < 8 && ARG(2)) {
        uint32_t cnt = (r + n > 8) ? (8 - r) : n;
        read_guest_floats(&xdev->psc[r][0], ARG(2), (int)(cnt * 4));
    }
    return 0;
}
METHOD(dev_GetPixelShaderConstant, 4) {
    uint32_t r = ARG(1), n = ARG(3);
    if (r < 8 && ARG(2)) {
        uint32_t cnt = (r + n > 8) ? (8 - r) : n;
        write_guest_floats(ARG(2), &xdev->psc[r][0], (int)(cnt * 4));
    }
    return 0;
}

static const ComEntry dev_vt[] = {
    {"IDirect3DDevice8::QueryInterface", dev_QueryInterface}, {"IDirect3DDevice8::AddRef", dev_AddRef},
    {"IDirect3DDevice8::Release", dev_Release}, {"IDirect3DDevice8::TestCooperativeLevel", dev_TestCooperativeLevel},
    {"IDirect3DDevice8::GetAvailableTextureMem", dev_GetAvailableTextureMem},
    {"IDirect3DDevice8::ResourceManagerDiscardBytes", dev_ResourceManagerDiscardBytes},
    {"IDirect3DDevice8::GetDirect3D", dev_GetDirect3D}, {"IDirect3DDevice8::GetDeviceCaps", dev_GetDeviceCaps},
    {"IDirect3DDevice8::GetDisplayMode", dev_GetDisplayMode},
    {"IDirect3DDevice8::GetCreationParameters", dev_GetCreationParameters},
    {"IDirect3DDevice8::SetCursorProperties", dev_SetCursorProperties},
    {"IDirect3DDevice8::SetCursorPosition", dev_SetCursorPosition}, {"IDirect3DDevice8::ShowCursor", dev_ShowCursor},
    {"IDirect3DDevice8::CreateAdditionalSwapChain", NULL}, {"IDirect3DDevice8::Reset", dev_Reset},
    {"IDirect3DDevice8::Present", dev_Present}, {"IDirect3DDevice8::GetBackBuffer", dev_GetBackBuffer},
    {"IDirect3DDevice8::GetRasterStatus", dev_GetRasterStatus}, {"IDirect3DDevice8::SetGammaRamp", dev_SetGammaRamp},
    {"IDirect3DDevice8::GetGammaRamp", dev_GetGammaRamp}, {"IDirect3DDevice8::CreateTexture", dev_CreateTexture},
    {"IDirect3DDevice8::CreateVolumeTexture", NULL}, {"IDirect3DDevice8::CreateCubeTexture", dev_CreateCubeTexture},
    {"IDirect3DDevice8::CreateVertexBuffer", dev_CreateVertexBuffer},
    {"IDirect3DDevice8::CreateIndexBuffer", dev_CreateIndexBuffer},
    {"IDirect3DDevice8::CreateRenderTarget", dev_CreateRenderTarget},
    {"IDirect3DDevice8::CreateDepthStencilSurface", dev_CreateDepthStencilSurface},
    {"IDirect3DDevice8::CreateImageSurface", dev_CreateImageSurface}, {"IDirect3DDevice8::CopyRects", dev_CopyRects},
    {"IDirect3DDevice8::UpdateTexture", dev_UpdateTexture}, {"IDirect3DDevice8::GetFrontBuffer", dev_GetFrontBuffer},
    {"IDirect3DDevice8::SetRenderTarget", dev_SetRenderTarget}, {"IDirect3DDevice8::GetRenderTarget", dev_GetRenderTarget},
    {"IDirect3DDevice8::GetDepthStencilSurface", dev_GetDepthStencilSurface},
    {"IDirect3DDevice8::BeginScene", dev_BeginScene}, {"IDirect3DDevice8::EndScene", dev_EndScene},
    {"IDirect3DDevice8::Clear", dev_Clear}, {"IDirect3DDevice8::SetTransform", dev_SetTransform},
    {"IDirect3DDevice8::GetTransform", dev_GetTransform}, {"IDirect3DDevice8::MultiplyTransform", dev_MultiplyTransform},
    {"IDirect3DDevice8::SetViewport", dev_SetViewport}, {"IDirect3DDevice8::GetViewport", dev_GetViewport},
    {"IDirect3DDevice8::SetMaterial", dev_SetMaterial}, {"IDirect3DDevice8::GetMaterial", dev_GetMaterial},
    {"IDirect3DDevice8::SetLight", dev_SetLight}, {"IDirect3DDevice8::GetLight", NULL},
    {"IDirect3DDevice8::LightEnable", dev_LightEnable}, {"IDirect3DDevice8::GetLightEnable", dev_GetLightEnable},
    {"IDirect3DDevice8::SetClipPlane", dev_SetClipPlane}, {"IDirect3DDevice8::GetClipPlane", NULL},
    {"IDirect3DDevice8::SetRenderState", dev_SetRenderState}, {"IDirect3DDevice8::GetRenderState", dev_GetRenderState},
    {"IDirect3DDevice8::BeginStateBlock", dev_BeginStateBlock}, {"IDirect3DDevice8::EndStateBlock", dev_EndStateBlock},
    {"IDirect3DDevice8::ApplyStateBlock", dev_ApplyStateBlock},
    {"IDirect3DDevice8::CaptureStateBlock", dev_CaptureStateBlock},
    {"IDirect3DDevice8::DeleteStateBlock", dev_DeleteStateBlock},
    {"IDirect3DDevice8::CreateStateBlock", dev_CreateStateBlock},
    {"IDirect3DDevice8::SetClipStatus", dev_SetClipStatus}, {"IDirect3DDevice8::GetClipStatus", dev_GetClipStatus},
    {"IDirect3DDevice8::GetTexture", dev_GetTexture}, {"IDirect3DDevice8::SetTexture", dev_SetTexture},
    {"IDirect3DDevice8::GetTextureStageState", dev_GetTextureStageState},
    {"IDirect3DDevice8::SetTextureStageState", dev_SetTextureStageState},
    {"IDirect3DDevice8::ValidateDevice", dev_ValidateDevice}, {"IDirect3DDevice8::GetInfo", NULL},
    {"IDirect3DDevice8::SetPaletteEntries", dev_SetPaletteEntries},
    {"IDirect3DDevice8::GetPaletteEntries", dev_GetPaletteEntries},
    {"IDirect3DDevice8::SetCurrentTexturePalette", dev_SetCurrentTexturePalette},
    {"IDirect3DDevice8::GetCurrentTexturePalette", dev_GetCurrentTexturePalette},
    {"IDirect3DDevice8::DrawPrimitive", dev_DrawPrimitive},
    {"IDirect3DDevice8::DrawIndexedPrimitive", dev_DrawIndexedPrimitive},
    {"IDirect3DDevice8::DrawPrimitiveUP", dev_DrawPrimitiveUP},
    {"IDirect3DDevice8::DrawIndexedPrimitiveUP", dev_DrawIndexedPrimitiveUP},
    {"IDirect3DDevice8::ProcessVertices", NULL}, {"IDirect3DDevice8::CreateVertexShader", dev_CreateVertexShader},
    {"IDirect3DDevice8::SetVertexShader", dev_SetVertexShader}, {"IDirect3DDevice8::GetVertexShader", dev_GetVertexShader},
    {"IDirect3DDevice8::DeleteVertexShader", dev_DeleteVertexShader},
    {"IDirect3DDevice8::SetVertexShaderConstant", dev_SetVertexShaderConstant},
    {"IDirect3DDevice8::GetVertexShaderConstant", dev_GetVertexShaderConstant},
    {"IDirect3DDevice8::GetVertexShaderDeclaration", NULL}, {"IDirect3DDevice8::GetVertexShaderFunction", NULL},
    {"IDirect3DDevice8::SetStreamSource", dev_SetStreamSource}, {"IDirect3DDevice8::GetStreamSource", dev_GetStreamSource},
    {"IDirect3DDevice8::SetIndices", dev_SetIndices}, {"IDirect3DDevice8::GetIndices", dev_GetIndices},
    {"IDirect3DDevice8::CreatePixelShader", dev_CreatePixelShader},
    {"IDirect3DDevice8::SetPixelShader", dev_SetPixelShader}, {"IDirect3DDevice8::GetPixelShader", dev_GetPixelShader},
    {"IDirect3DDevice8::DeletePixelShader", dev_DeletePixelShader},
    {"IDirect3DDevice8::SetPixelShaderConstant", dev_SetPixelShaderConstant},
    {"IDirect3DDevice8::GetPixelShaderConstant", dev_GetPixelShaderConstant},
    {"IDirect3DDevice8::GetPixelShaderFunction", NULL}, {"IDirect3DDevice8::DrawRectPatch", NULL},
    {"IDirect3DDevice8::DrawTriPatch", NULL}, {"IDirect3DDevice8::DeletePatch", NULL},
};

/* ---- IDirect3D8 ---- */
static uint32_t modes[][2] = {
    {640, 480}, {800, 600}, {1024, 768}, {1280, 720}, {1280, 960},
    {1280, 1024}, {1600, 900}, {1920, 1080}, {960, 720}, {1440, 1080}, {0, 0}
};
#define N_MODES (sizeof modes / sizeof *modes)

static void put_mode(uint32_t m, uint32_t i, uint32_t fmt) {
    modes[N_MODES - 1][0] = rt_res_w ? rt_res_w : disp_w;
    modes[N_MODES - 1][1] = rt_res_h ? rt_res_h : disp_h;
    if (!m) return;
    MEM32_W(m + 0, modes[i][0]);
    MEM32_W(m + 4, modes[i][1]);
    MEM32_W(m + 8, 60);
    MEM32_W(m + 12, fmt);
}

METHOD(d3d_AddRef, 1) { return 1; }
METHOD(d3d_Release, 1) { return 0; }
METHOD(d3d_GetAdapterCount, 1) { return 1; }
METHOD(d3d_GetAdapterIdentifier, 4) {
    uint32_t id = ARG(3);
    if (!id) return 0;
    memset(GPTR(id), 0, 1068);
    strcpy(GPTR(id), "sh4-x360");
    strcpy(GPTR(id + 512), "Xbox 360 Xenos (xsdk)");
    MEM32_W(id + 1024, 0x00010001u);
    MEM32_W(id + 1028, 0x0006000Eu);
    MEM32_W(id + 1032, 0x1002);
    MEM32_W(id + 1036, 0x5653);
    return 0;
}
METHOD(d3d_GetAdapterModeCount, 2) { return (uint32_t)(N_MODES * 2); }
METHOD(d3d_EnumAdapterModes, 4) {
    uint32_t i = ARG(2);
    if (i >= N_MODES * 2) return D3DERR_INVALIDCALL;
    put_mode(ARG(3), i % N_MODES, i < N_MODES ? FMT_X8R8G8B8 : FMT_R5G6B5);
    return 0;
}
METHOD(d3d_GetAdapterDisplayMode, 3) { put_mode(ARG(2), 3, FMT_X8R8G8B8); return 0; }
METHOD(d3d_CheckDeviceType, 6) { return 0; }
METHOD(d3d_CheckDeviceFormat, 7) {
    switch (ARG(6)) {
    case FMT_A8R8G8B8: case FMT_X8R8G8B8: case FMT_R5G6B5: case FMT_X1R5G5B5: case FMT_A1R5G5B5:
    case FMT_A4R4G4B4: case FMT_A8: case FMT_L8: case FMT_A8L8: case FMT_DXT1: case FMT_DXT2:
    case FMT_DXT3: case FMT_DXT4: case FMT_DXT5: case FMT_D16: case FMT_D24S8: case FMT_D24X8:
    case FMT_D32: case FMT_D16_LOCKABLE:
        return 0;
    }
    return D3DERR_NOTAVAILABLE;
}
METHOD(d3d_CheckDeviceMultiSampleType, 6) { return ARG(5) ? D3DERR_NOTAVAILABLE : 0; }
METHOD(d3d_CheckDepthStencilMatch, 6) { return 0; }
METHOD(d3d_GetDeviceCaps, 4) { fill_caps(ARG(3)); return 0; }
METHOD(d3d_GetAdapterMonitor, 2) { return 1; }

METHOD(d3d_CreateDevice, 7) {
    uint32_t pp = ARG(5);
    rt_log("x360 d3d8 CreateDevice %ux%u fmt=%u windowed=%u depth=%u/%u flags=%08X",
           pp ? MEM32(pp) : 0, pp ? MEM32(pp + 4) : 0, pp ? MEM32(pp + 8) : 0,
           pp ? MEM32(pp + 28) : 0, pp ? MEM32(pp + 32) : 0, pp ? MEM32(pp + 36) : 0, ARG(4));
    if (!xdev) {
        xenos_init_once();
        xdev = calloc(1, sizeof *xdev);
        if (!xdev) rt_fatal("x360 d3d8: OOM XDev");
        res_init_vtables();
        uint32_t dvt = com_vtable(dev_vt, (int)(sizeof dev_vt / sizeof *dev_vt));
        xdev->obj = com_new(dvt, 16);
    }
    device_reset(pp);
    if (!(ARG(4) & 2)) g_fp_control_word &= ~0x300u;
    MEM32_W(ARG(6), xdev->obj);
    rt_log("x360 d3d8 device ready: %ux%u (xenos=%d)", xdev->bb_w, xdev->bb_h, xenos_ready);
    return 0;
}

static const ComEntry d3d_vt[] = {
    {"IDirect3D8::QueryInterface", NULL}, {"IDirect3D8::AddRef", d3d_AddRef},
    {"IDirect3D8::Release", d3d_Release}, {"IDirect3D8::RegisterSoftwareDevice", NULL},
    {"IDirect3D8::GetAdapterCount", d3d_GetAdapterCount}, {"IDirect3D8::GetAdapterIdentifier", d3d_GetAdapterIdentifier},
    {"IDirect3D8::GetAdapterModeCount", d3d_GetAdapterModeCount}, {"IDirect3D8::EnumAdapterModes", d3d_EnumAdapterModes},
    {"IDirect3D8::GetAdapterDisplayMode", d3d_GetAdapterDisplayMode}, {"IDirect3D8::CheckDeviceType", d3d_CheckDeviceType},
    {"IDirect3D8::CheckDeviceFormat", d3d_CheckDeviceFormat},
    {"IDirect3D8::CheckDeviceMultiSampleType", d3d_CheckDeviceMultiSampleType},
    {"IDirect3D8::CheckDepthStencilMatch", d3d_CheckDepthStencilMatch}, {"IDirect3D8::GetDeviceCaps", d3d_GetDeviceCaps},
    {"IDirect3D8::GetAdapterMonitor", d3d_GetAdapterMonitor}, {"IDirect3D8::CreateDevice", d3d_CreateDevice},
};

WINAPI(Direct3DCreate8, "Direct3DCreate8", 1) {
    if (!d3d_obj) {
        uint32_t vt = com_vtable(d3d_vt, (int)(sizeof d3d_vt / sizeof *d3d_vt));
        d3d_obj = com_new(vt, 8);
        rt_log("x360 d3d8: Direct3DCreate8(sdk=%u) initialized", ARG(0));
    }
    return d3d_obj;
}
#endif
