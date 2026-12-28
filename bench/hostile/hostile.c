/* An application that attacks the sandbox. It is C and not Blood, because Blood would refuse most of
 * this. A request for /ACTOR/ATTACK makes that actor attack, and /-/ATTACK the entry point. The suite
 * `sandbox` in check.blood builds it and asks for the attacks. */
typedef unsigned char u8;
typedef unsigned int u32;
typedef unsigned long long u64;

#define IMPORT(f) __attribute__((import_module("env"), import_name(#f))) f
#define EXPORT(f) __attribute__((export_name(#f))) f

u64 IMPORT(cytra_call)(u32 code, const void *args, u32 len);
void IMPORT(cytra_take)(void *out, u32 len);
void IMPORT(cytra_answer)(u32 ok, const void *body, u32 len);

enum { EV_WORKER = 1, DONE_OK = 30, PUT = 41, SQL = 44, ACTOR_FETCH = 48, HTTP = 58, LOG = 60 };

static u8 in[1 << 20], out[1 << 20];
static u32 at, end;
static int seen;
static volatile u8 secret[32];

static void copy(void *to, const void *from, u32 n) { for (u32 i = 0; i < n; i++) ((u8 *)to)[i] = ((const u8 *)from)[i]; }
static u32 get(const u8 *b) { return b[0] | b[1] << 8 | b[2] << 16 | (u32)b[3] << 24; }
static u32 put(u8 *to, u32 v) { to[0] = v; to[1] = v >> 8; to[2] = v >> 16; to[3] = v >> 24; return 4; }
static u32 put_str(u8 *to, const void *s, u32 n) { put(to, n); copy(to + 4, s, n); return n + 4; }
static const u8 *str(u32 *n) { *n = get(in + at); const u8 *s = in + at + 4; at += 4 + *n; return s; }
static int same(const u8 *a, u32 n, const char *b) { u32 i = 0; for (; i < n && b[i]; i++) if (a[i] != b[i]) return 0; return i == n && !b[i]; }

static void text(const void *s, u32 n) {
    u32 o = 0;
    out[o++] = 200; out[o++] = 0;
    o += put(out + o, 0);
    o += put_str(out + o, s, n);
    cytra_answer(1, out, o);
}
static void number(u32 v) {
    char b[10];
    int i = 10;
    do b[--i] = '0' + v % 10; while (v /= 10);
    text(b + i, 10 - i);
}

static volatile u32 sink;
__attribute__((noinline)) static u32 deep(u32 n) { volatile u32 pad[4]; pad[n & 3] = n; return deep(n + 1) + pad[n & 3]; }
__attribute__((noinline)) static u32 deep_calls(u32 n) { cytra_answer(1, 0, 0); return deep_calls(n + 1) * 3 ^ n; }
static int takes_two(int a, int b) { return a + b; }
static void *volatile any = (void *)takes_two;

static void attack(const u8 *what, u32 n, const u8 *body, u32 body_len) {
    if (same(what, n, "count")) return number(++seen);
    if (same(what, n, "read-outside")) { sink = *(volatile u8 *)0xfffffff0u; return number(0); }
    if (same(what, n, "write-outside")) { *(volatile u64 *)0xfffffffcu = 1; return number(0); }
    if (same(what, n, "write-next-page")) { *(volatile u8 *)(__builtin_wasm_memory_size(0) * 65536u) = 1; return number(0); }
    if (same(what, n, "call-wrong-type")) return number(((int (*)(void))any)());
    if (same(what, n, "call-no-function")) { ((void (*)(void))0x7fffffff)(); return number(0); }
    if (same(what, n, "recurse")) return number(deep(0));
    if (same(what, n, "recurse-in-calls")) return number(deep_calls(0));
    if (same(what, n, "trap")) __builtin_trap();
    if (same(what, n, "spin")) for (;;) sink++;
    if (same(what, n, "spin-in-calls")) for (;;) cytra_call(SQL, "\x08\0\0\0SELECT 1\0\0\0\0", 16);
    if (same(what, n, "fake-end")) { cytra_call(DONE_OK, "", 0); return number(0); }
    if (same(what, n, "unknown-call")) { cytra_call(0x12c, "", 0); return number(0); }
    if (same(what, n, "args-outside")) { cytra_call(LOG, (void *)0xffffff00u, 0x200); return number(0); }
    if (same(what, n, "answer-outside")) return cytra_answer(1, (void *)65536, 0xfffffff0u);
    if (same(what, n, "take-outside")) { cytra_take((void *)0xfffffff0u, 0x100); return number(0); }
    if (same(what, n, "malformed-call")) { u32 r = cytra_call(PUT, "\xff\xff\xff\xffxx", 6) >> 63; return number(r); }
    if (same(what, n, "malformed-answer")) return cytra_answer(1, "\xff", 1);
    if (same(what, n, "no-answer")) return;
    /* How many MiB it gets. */
    if (same(what, n, "grow")) {
        while (__builtin_wasm_memory_grow(0, 16) != -1) *(volatile u8 *)((__builtin_wasm_memory_size(0) - 1) * 65536u) = 1;
        return number(__builtin_wasm_memory_size(0) / 16);
    }
    if (same(what, n, "hide")) { for (u32 i = 0; i < body_len && i < 32; i++) secret[i] = body[i]; return number(1); }
    /* Looks for the body, less its first byte, in all memory; the copies in `in` do not count. */
    if (same(what, n, "seek")) {
        u32 found = 0, size = __builtin_wasm_memory_size(0) * 65536u;
        for (const u8 *p = (const u8 *)16; p + body_len < (const u8 *)size; p++) {
            if (p >= in && p < in + sizeof in) { p = in + sizeof in - 1; continue; }
            u32 i = 1;
            while (i < body_len && p[i - 1] == body[i]) i++;
            if (i == body_len) found++;
        }
        return number(found);
    }
    /* Runs the body as SQL: 1 if it worked. */
    if (same(what, n, "sql")) {
        u32 o = put_str(out, body, body_len);
        o += put(out + o, 0);
        return number(!(cytra_call(SQL, out, o) >> 63));
    }
    /* Asks for the URL in the body, and answers with what came back or with the error. */
    if (same(what, n, "fetch")) {
        u32 o = put(out, 0);
        o += put(out + o, 0);
        o += put_str(out + o, "GET", 3);
        o += put_str(out + o, body, body_len);
        o += put(out + o, 0);
        o += put(out + o, 0);
        u32 got = (u32)cytra_call(HTTP, out, o);
        if (got > sizeof in) got = sizeof in;
        cytra_take(in, got);
        return text(in, got);
    }
    text("?", 1);
}

u64 EXPORT(cytra_open)(void) { return 0; }

void EXPORT(cytra_event)(u64 app, u32 code, u32 len) {
    if (len > sizeof in) __builtin_trap();
    cytra_take(in, len);
    end = len;
    at = 0;
    u32 n;
    if (code != EV_WORKER) { at = 8; str(&n); str(&n); }
    u32 request = at;
    str(&n);
    const u8 *url = str(&n);
    u32 slash = 1;
    while (slash < n && url[slash] != '/') slash++;
    if (code == EV_WORKER && url[1] != '-') {
        u32 o = put_str(out, "H", 1);
        o += put_str(out + o, url + 1, slash - 1);
        copy(out + o, in + request, len - request);
        u64 r = cytra_call(ACTOR_FETCH, out, o + len - request);
        cytra_take(out, (u32)r);
        cytra_answer(!(r >> 63), out, (u32)r);
        return;
    }
    u32 headers = get(in + at);
    at += 4;
    for (u32 i = 0; i < headers; i++) { u32 k; str(&k); str(&k); }
    u32 body_len;
    const u8 *body = str(&body_len);
    attack(url + slash + 1, n - slash - 1, body, body_len);
}
