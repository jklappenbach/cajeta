// === cajeta_xpu_registry.c — #included first by cajeta_xpu.c.

#define CAJ_REG_CHUNK 256
#define CAJ_REG_CHUNKS 4096

// A table whose entries never move once made: zeroed chunks of CAJ_REG_CHUNK entries made on first use.
struct caj_reg {
    void* chunk[CAJ_REG_CHUNKS];
    size_t elem;
};

// Entry `i` of `r`; `i` is below a count the table's owner published after making it.
static inline void* caj_reg_at(const struct caj_reg* r, int i) {
    char* c = (char*) __atomic_load_n(&r->chunk[i / CAJ_REG_CHUNK], __ATOMIC_ACQUIRE);
    return c + (size_t) (i % CAJ_REG_CHUNK) * r->elem;
}

// Entry `i` of `r`, its chunk made first; NULL when memory or the chunk table runs out. Caller holds the table's lock.
static void* caj_reg_make(struct caj_reg* r, int i) {
    if (i < 0 || i >= CAJ_REG_CHUNK * CAJ_REG_CHUNKS) return NULL;
    void** slot = &r->chunk[i / CAJ_REG_CHUNK];
    if (!*slot) {
        void* c = calloc(CAJ_REG_CHUNK, r->elem);
        if (!c) return NULL;
        __atomic_store_n(slot, c, __ATOMIC_RELEASE);
    }
    return caj_reg_at(r, i);
}
