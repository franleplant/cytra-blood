/* Compiled together with the C that wasm2c makes of an application (guest.c), into the library that
 * the sandbox loads. It gives that code its runtime and its imports, all of them from `host`. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "guest.h"
#include "abi.h"
static const struct cytra_host *host;

struct w2c_env { w2c_guest *guest; };
struct cytra_module_state { w2c_guest guest; struct w2c_env env; };

bool wasm_rt_is_initialized(void) { return true; }
void wasm_rt_trap(wasm_rt_trap_t why) { host->trap(why); abort(); }

void wasm_rt_allocate_memory(wasm_rt_memory_t *m, uint64_t pages, uint64_t max, bool is64) {
    if (is64 || pages > 65536) wasm_rt_trap(WASM_RT_TRAP_OOB);
    m->data = host->reserve(pages * 65536);
    m->pages = pages;
    m->max_pages = max;
    m->size = pages * 65536;
}
uint64_t wasm_rt_grow_memory(wasm_rt_memory_t *m, uint64_t more) {
    uint64_t old = m->pages;
    if (more > 65536 || old + more > m->max_pages || !host->grow(old * 65536, (old + more) * 65536)) return (uint64_t)-1;
    m->pages = old + more;
    m->size = m->pages * 65536;
    return old;
}
/* The sandbox unmaps the memory. */
void wasm_rt_free_memory(wasm_rt_memory_t *m) { (void)m; }

#define TABLE(T) \
void wasm_rt_allocate_##T##_table(wasm_rt_##T##_table_t *t, uint32_t n, uint32_t max) { \
    void *p = host->table(NULL, (uint64_t)n * sizeof *t->data); \
    if (!p) wasm_rt_trap(WASM_RT_TRAP_OOB); \
    memset(p, 0, (size_t)n * sizeof *t->data); \
    t->data = p; t->size = n; t->max_size = max; \
} \
void wasm_rt_free_##T##_table(wasm_rt_##T##_table_t *t) { free(t->data); t->data = NULL; } \
uint32_t wasm_rt_grow_##T##_table(wasm_rt_##T##_table_t *t, uint32_t more, wasm_rt_##T##_t v) { \
    uint32_t old = t->size; \
    uint64_t n = (uint64_t)old + more; \
    void *p = n > t->max_size ? NULL : host->table(t->data, n * sizeof *t->data); \
    if (!p) return (uint32_t)-1; \
    t->data = p; \
    for (uint64_t i = old; i < n; i++) t->data[i] = v; \
    t->size = (uint32_t)n; \
    return old; \
}
TABLE(funcref)
TABLE(externref)

static uint8_t *span(struct w2c_env *e, uint32_t at, uint32_t len) {
    wasm_rt_memory_t *m = w2c_guest_memory(e->guest);
    if ((uint64_t)at + len > m->size) wasm_rt_trap(WASM_RT_TRAP_OOB);
    return m->data + at;
}
u64 w2c_env_cytra_call(struct w2c_env *e, u32 code, u32 at, u32 len) { return host->call(code, span(e, at, len), len); }
void w2c_env_cytra_take(struct w2c_env *e, u32 at, u32 len) { host->take(span(e, at, len), len); }
void w2c_env_cytra_answer(struct w2c_env *e, u32 ok, u32 at, u32 len) { host->answer(ok, span(e, at, len), len); }
u64 w2c_env_cytra_now_ms(struct w2c_env *e) { (void)e; return (u64)host->now_ms(); }

__attribute__((weak)) void w2c_guest_0x5F_wasm_call_ctors(w2c_guest *);

static void bind(const struct cytra_host *h) { host = h; }
static uint64_t open_guest(void *p) {
    struct cytra_module_state *s = p;
    s->env.guest = &s->guest;
    wasm2c_guest_instantiate(&s->guest, &s->env);
    if (w2c_guest_0x5F_wasm_call_ctors) w2c_guest_0x5F_wasm_call_ctors(&s->guest);
    return w2c_guest_cytra_open(&s->guest);
}
static void event(void *p, uint64_t app, uint32_t code, uint32_t len) {
    w2c_guest_cytra_event(&((struct cytra_module_state *)p)->guest, app, code, len);
}
static void clear(void *p) { wasm2c_guest_free(&((struct cytra_module_state *)p)->guest); }

__attribute__((visibility("default")))
const struct cytra_module cytra_module = {CYTRA_ABI, sizeof(struct cytra_module_state), bind, open_guest, event, clear};
