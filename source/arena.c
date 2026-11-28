//~ Arena

// Reserves address space up front and only commits what gets used
#define ARENA_RESERVE_SIZE (32u << 20)
#define ARENA_COMMIT_SIZE  (64u << 10)
#define ARENA_ALIGN        16

typedef struct {
    u8* base;
    u64 pos;
    u64 committed;
} Arena;

static inline void* Arena_Push(Arena* arena, u64 size) {
    if (!arena->base) {
        arena->base = (u8*) VirtualAlloc(NULL, ARENA_RESERVE_SIZE, MEM_RESERVE, PAGE_NOACCESS);
        if (!arena->base) {
            return NULL;
        }
    }
    u64 start = (arena->pos + ARENA_ALIGN - 1) & ~(u64) (ARENA_ALIGN - 1);
    if (size > ARENA_RESERVE_SIZE || start > ARENA_RESERVE_SIZE - size) {
        return NULL;
    }
    u64 end = start + size;
    if (end > arena->committed) {
        u64 committed = (end + ARENA_COMMIT_SIZE - 1) & ~(u64) (ARENA_COMMIT_SIZE - 1);
        if (!VirtualAlloc(arena->base + arena->committed, committed - arena->committed, MEM_COMMIT, PAGE_READWRITE)) {
            return NULL;
        }
        arena->committed = committed;
    }
    arena->pos = end;
    return arena->base + start;
}

static inline void Arena_PopTo(Arena* arena, u64 pos) {
    arena->pos = pos;
}

static inline void Arena_Release(Arena* arena) {
    if (arena->base) {
        VirtualFree(arena->base, 0, MEM_RELEASE);
    }
    *arena = (Arena){ 0 };
}
