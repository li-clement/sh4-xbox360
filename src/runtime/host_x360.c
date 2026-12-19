/* Xbox 360 (xsdk / powerpc-xsdk-elf) 平台层实现：
 * - POSIX 线程 (pthread) 与条件变量挂起/恢复
 * - 分段 32 位访客地址空间（共享 g_ps3_seg_offset 查找表）
 * - 适配 512 MB 统一内存（img 16 MB + vars 1 MB + heap 最高 256 MB 自适应回退）
 *
 * 注：若 xsdk 目标工具链对 pthread 或 memalign 的符号有差异，可在本地对照
 * xsdk/include/xsdk/ 头文件替换线程/物理内存原语，无需改动上层游戏逻辑。 */
#ifdef __XBOX360__
#include "host.h"
#include "rt.h"
#include <pthread.h>
#include <malloc.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

struct HostThread {
    void (*fn)(void *);
    void *arg;
    pthread_t pt;
    pthread_mutex_t m;
    pthread_cond_t cv;
    int wakes;
    int stopped;
};

static __thread HostThread *self;
HostThread *host_thread_self(void) { return self; }

static void *thread_entry(void *p) {
    self = (HostThread *)p;
    self->fn(self->arg);
    return NULL;
}

void host_use_single_core(int core) {
    /* 阶段 1 暂不强制绑核；Xenon 为 3 核 6 硬件线程，后续可按需绑定。 */
    (void)core;
}

HostThread *host_thread_start(void (*fn)(void *), void *arg, size_t stack) {
    HostThread *t = calloc(1, sizeof *t);
    if (!t) rt_fatal("host_thread_start: OOM");
    t->fn = fn;
    t->arg = arg;
    pthread_mutex_init(&t->m, NULL);
    pthread_cond_init(&t->cv, NULL);

    if (stack < 65536) stack = 65536;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, stack);
    int rc = pthread_create(&t->pt, &attr, thread_entry, t);
    pthread_attr_destroy(&attr);
    if (rc != 0) rt_fatal("pthread_create failed: %d", rc);
    pthread_detach(t->pt);
    return t;
}

HostThread *host_thread_adopt(void) {
    self = calloc(1, sizeof *self);
    if (!self) rt_fatal("host_thread_adopt: OOM");
    self->pt = pthread_self();
    pthread_mutex_init(&self->m, NULL);
    pthread_cond_init(&self->cv, NULL);
    return self;
}

void host_thread_exit(void) {
    pthread_exit(NULL);
    __builtin_unreachable();
}

void host_thread_pause(HostThread *t) {
    if (!t) return;
    pthread_mutex_lock(&t->m);
    if (t->wakes) {
        t->wakes--;
    } else {
        t->stopped = 1;
        while (t->stopped) pthread_cond_wait(&t->cv, &t->m);
    }
    pthread_mutex_unlock(&t->m);
}

void host_thread_resume(HostThread *t) {
    if (!t) return;
    pthread_mutex_lock(&t->m);
    if (t->stopped) {
        t->stopped = 0;
        pthread_cond_signal(&t->cv);
    } else {
        t->wakes++;
    }
    pthread_mutex_unlock(&t->m);
}

void host_thread_signal(HostThread *t, int sig) {
    (void)t;
    (void)sig;
}

/* ---- 分段访客地址空间（每段 1 MB，共 4096 段 = 32 KB 查找表） ---- */
uintptr_t g_ps3_seg_offset[4096];
static uint8_t *img_arena, *vars_arena, *heap_arena;
static uint32_t heap_arena_mb;

#define IMG_SEG_LO   0x004u
#define IMG_SEG_HI   0x014u  /* 16 MB 镜像区（sh4.exe SizeOfImage=0x13E3000） */
#define VARS_SEG     0x0ECu  /* 1 MB 运行时变量区 */
#define HEAP_SEG_LO  0x100u
#define HEAP_SEG_MAX 0x200u  /* 最高 256 MB 访客堆区 (0x10000000..0x20000000) */
#define HEAP_SEG_MIN 0x160u  /* 最低保底 96 MB */

uint32_t g_ps3_heap_hi = HEAP_SEG_MIN << 20;
uint32_t g_ps3_heap_split = 0;

static void map_range(uint32_t seg_lo, uint32_t seg_hi, uint8_t *base) {
    for (uint32_t seg = seg_lo; seg < seg_hi; seg++) {
        uint8_t *p = base + ((seg - seg_lo) << 20);
        g_ps3_seg_offset[seg] = (uintptr_t)p - ((uintptr_t)seg << 20);
    }
}

void *host_arena_reserve(void) {
    for (uint32_t seg = 0; seg < 4096; seg++) {
        g_ps3_seg_offset[seg] = (uintptr_t)0 - ((uintptr_t)seg << 20);
    }
    img_arena  = (uint8_t *)memalign(1u << 20, (IMG_SEG_HI - IMG_SEG_LO) << 20);
    vars_arena = (uint8_t *)memalign(1u << 20, 1u << 20);
    if (img_arena)  memset(img_arena, 0, (IMG_SEG_HI - IMG_SEG_LO) << 20);
    if (vars_arena) memset(vars_arena, 0, 1u << 20);

    static const uint32_t try_mb[] = {256u, 224u, 192u, 160u, 128u, 96u};
    for (size_t i = 0; i < sizeof(try_mb) / sizeof(try_mb[0]); i++) {
        uint32_t mb = try_mb[i];
        uint8_t *p = (uint8_t *)memalign(1u << 20, mb << 20);
        if (p) {
            memset(p, 0, mb << 20);
            heap_arena = p;
            heap_arena_mb = mb;
            break;
        }
    }
    if (!img_arena || !vars_arena || !heap_arena)
        rt_fatal("out of Xbox 360 RAM allocating guest arenas (img=%p vars=%p heap=%p)",
                 (void *)img_arena, (void *)vars_arena, (void *)heap_arena);

    uint32_t seg_hi = HEAP_SEG_LO + heap_arena_mb;
    map_range(IMG_SEG_LO, IMG_SEG_HI, img_arena);
    map_range(VARS_SEG, VARS_SEG + 1, vars_arena);
    map_range(HEAP_SEG_LO, seg_hi, heap_arena);

    g_ps3_heap_hi = seg_hi << 20;
    g_ps3_heap_split = 0;
    rt_log("Xbox 360 guest heap: %u MB (%08X..%08X)", heap_arena_mb, HEAP_SEG_LO << 20, g_ps3_heap_hi);
    return NULL;
}

void host_arena_commit(uint32_t va, uint32_t len) {
    (void)va;
    (void)len;
}

uint32_t ps3_host_to_gva(const void *p) {
    uintptr_t up = (uintptr_t)p;
    if (up >= (uintptr_t)img_arena && up < (uintptr_t)img_arena + ((IMG_SEG_HI - IMG_SEG_LO) << 20))
        return (IMG_SEG_LO << 20) + (uint32_t)(up - (uintptr_t)img_arena);
    if (up >= (uintptr_t)heap_arena && up < (uintptr_t)heap_arena + (heap_arena_mb << 20))
        return (HEAP_SEG_LO << 20) + (uint32_t)(up - (uintptr_t)heap_arena);
    if (up >= (uintptr_t)vars_arena && up < (uintptr_t)vars_arena + (1u << 20))
        return (VARS_SEG << 20) + (uint32_t)(up - (uintptr_t)vars_arena);
    return 0;
}

void host_crash_handlers(void (*on_crash)(uintptr_t addr)) { (void)on_crash; }
void host_backtrace(int fd) { (void)fd; }
/* xsdk 提供 nanosleep 但未导出 usleep，在此补齐供 Win32 层复用。 */
int usleep(useconds_t usec) {
    struct timespec ts = {
        .tv_sec = (time_t)(usec / 1000000u),
        .tv_nsec = (long)((usec % 1000000u) * 1000u),
    };
    return nanosleep(&ts, NULL);
}
#endif
