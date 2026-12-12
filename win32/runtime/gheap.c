// The guest heap on mimalloc (third_party/mimalloc, MIT): an exclusive arena carved from the guest window, a heap per
// thread (no global lock: games allocate from many threads at once), freed memory returned to the system. Blocks are
// guest memory like any other; gmalloc/gfree/grealloc/gmsize (rt32.c) come here first and fall back to the simple
// size-class heap if the arena is full. RT_HEAP=0: the size-class heap only; RT_HEAP_MB: the arena's size
// (default 1536 MiB).
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include "rt32.h"
#include "mimalloc.h"

static int arena_state = -1;   // -1: not set up yet, 0: off (the size-class heap only), 1: the arena is in use
static mi_arena_id_t arena;
static uint32_t arena_start;   // guest addresses of the arena: [arena_start, arena_end)
static uint32_t arena_end;
static pthread_once_t arena_once = PTHREAD_ONCE_INIT;
static __thread mi_heap_t *thread_heap;
uint32_t gvm_alloc(uint32_t addr, uint32_t size, int commit, uint32_t prot);

static void arena_off(void) {
    arena_state = 0;
}

static uint32_t arena_size_mb(void) {
    const char *size_setting = getenv("RT_HEAP_MB");
    uint32_t size_mb = size_setting ? (uint32_t)atoi(size_setting) : 1536;
    if (size_mb < 64)
        size_mb = 64;
    return size_mb;
}

static void arena_init(void) {
    if (!(rt_game.features & RT_F_GUEST_MIMALLOC)) {
        arena_off();   // off: the size-class heap only (as before)
        return;
    }
    const char *heap_setting = getenv("RT_HEAP");
    if (heap_setting && *heap_setting == '0') {
        arena_off();
        rt_log("[heap] mimalloc off (RT_HEAP=0)");
        return;
    }
    uint32_t size_mb = arena_size_mb();
    size_t size = (size_t)size_mb << 20;
    size_t alignment = 32u << 20;   // mimalloc's arena blocks are 32 MiB, aligned
    uint32_t reserved = gvm_alloc(0, (uint32_t)(size + alignment), 1, 0x04);   // PAGE_READWRITE
    if (!reserved) {
        arena_off();
        rt_log("[heap] no room for a %u MiB arena: size-class heap only", size_mb);
        return;
    }
    uintptr_t reserved_host = (uintptr_t)G2H(reserved);
    uintptr_t aligned_host = (reserved_host + alignment - 1) & ~(uintptr_t)(alignment - 1);
    mi_option_set(mi_option_purge_decommits, 0);   // purge with madvise only: the window stays mapped read/write
    bool committed = true;
    bool large_pages = false;
    bool zeroed = true;
    int numa_node = -1;
    bool exclusive = true;
    if (!mi_manage_os_memory_ex((void *)aligned_host, size, committed, large_pages, zeroed, numa_node, exclusive,
                                &arena)) {
        arena_off();
        rt_log("[heap] mimalloc rejected the arena: size-class heap only");
        return;
    }
    arena_start = H2G((void *)aligned_host);
    arena_end = arena_start + (uint32_t)size;
    arena_state = 1;
    rt_log("[heap] mimalloc arena 0x%08x-0x%08x (%u MiB)", arena_start, arena_end, size_mb);
}

// mimalloc deletes a thread's heaps when the thread exits (their blocks live on)
static mi_heap_t *this_thread_heap(void) {
    if (!thread_heap)
        thread_heap = mi_heap_new_in_arena(arena);
    return thread_heap;
}

int gheap_on(void) {
    if (arena_state < 0)
        pthread_once(&arena_once, arena_init);
    return arena_state;
}

int gheap_owns(uint32_t block) {
    return arena_state > 0 && block >= arena_start && block < arena_end;
}

uint32_t gheap_malloc(uint32_t size) {
    mi_heap_t *heap = this_thread_heap();
    void *block = heap ? mi_heap_malloc(heap, size ? size : 1) : NULL;
    return block ? H2G(block) : 0;
}

void gheap_free(uint32_t block) {
    mi_free(G2H(block));
}

uint32_t gheap_size(uint32_t block) {
    return (uint32_t)mi_usable_size(G2H(block));
}

// 0: not moved into the arena (the caller copies)
uint32_t gheap_realloc(uint32_t block, uint32_t size) {
    mi_heap_t *heap = this_thread_heap();
    void *moved = heap ? mi_heap_realloc(heap, G2H(block), size ? size : 1) : NULL;
    return moved ? H2G(moved) : 0;
}
