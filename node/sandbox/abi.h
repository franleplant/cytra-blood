/* Between the sandbox process (runtime.c) and a translated module (glue.c). */
#define CYTRA_ABI 1

struct cytra_host {
    uint32_t abi;
    void (*trap)(int why);
    uint8_t *(*reserve)(uint64_t size);
    int (*grow)(uint64_t from, uint64_t to);
    void *(*table)(void *old, uint64_t size);
    uint64_t (*call)(uint32_t code, const uint8_t *args, uint32_t len);
    void (*take)(uint8_t *to, uint32_t len);
    void (*answer)(uint32_t ok, const uint8_t *body, uint32_t len);
    int64_t (*now_ms)(void);
};

struct cytra_module {
    uint32_t abi;
    uint64_t size;
    void (*bind)(const struct cytra_host *);
    uint64_t (*open)(void *instance);
    void (*event)(void *instance, uint64_t app, uint32_t code, uint32_t len);
    void (*clear)(void *instance);
};
