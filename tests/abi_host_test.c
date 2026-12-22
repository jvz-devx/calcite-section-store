/* Standalone C mock calcite_v1 host that dlopen()s the real compiled
 * libsection_store.so plugin, binds CalciteHostV1 (PR #960 + #991 + #1226 + #1409,
 * API 1.7 / FN_COUNT=249), verifies storage_claim("section_store", 3), and exercises
 * the full wire-v1 lifecycle via `storage_current_handle` + positional I/O:
 *   Open (negotiating SectionDeltas) -> Read (Absent) -> Save -> Read (Found) ->
 *   Flush -> Presence -> Scan -> Delete -> Read (Absent) ->
 *   stale handle -> Corrupt commit.sec -> bad format -> Close -> unload.
 */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "calcite_v1.h"

#define MAX_FILES 64

typedef struct {
    char name[128];
    uint8_t* data;
    size_t len;
    int used;
} MemFile;

typedef struct {
    uint8_t* input;
    size_t input_len;
    uint8_t* output;
    size_t output_len;
    uint8_t* pending_result;
    size_t pending_result_len;
    uint64_t next_claim;
    int claim_count;
    int log_count;
    int current_handle_count;
    int file_read_count;
    int file_read_at_count;
    int file_write_at_count;
    int file_replace_count;
    int file_sync_count;
    uint64_t active_store_handle;
    int stale_current_handle;
    MemFile files[MAX_FILES];
} MockHost;

static MemFile* find_file(MockHost* m, const uint8_t* name, size_t name_len) {
    for (int i = 0; i < MAX_FILES; i++) {
        if (m->files[i].used && strlen(m->files[i].name) == name_len &&
            memcmp(m->files[i].name, name, name_len) == 0) {
            return &m->files[i];
        }
    }
    return NULL;
}

static MemFile* find_or_create_file(MockHost* m, const uint8_t* name, size_t name_len) {
    MemFile* f = find_file(m, name, name_len);
    if (f) return f;
    assert(name_len < sizeof(m->files[0].name));
    for (int i = 0; i < MAX_FILES; i++) {
        if (!m->files[i].used) {
            memset(&m->files[i], 0, sizeof(MemFile));
            memcpy(m->files[i].name, name, name_len);
            m->files[i].name[name_len] = '\0';
            m->files[i].used = 1;
            return &m->files[i];
        }
    }
    assert(0 && "MockHost file table full");
    return NULL;
}

static void free_files(MockHost* m) {
    for (int i = 0; i < MAX_FILES; i++) {
        if (m->files[i].used) {
            free(m->files[i].data);
            m->files[i].data = NULL;
            m->files[i].len = 0;
            m->files[i].used = 0;
        }
    }
}

static void set_pending(MockHost* m, const uint8_t* data, size_t len) {
    free(m->pending_result);
    m->pending_result = NULL;
    m->pending_result_len = 0;
    if (len > 0) {
        m->pending_result = (uint8_t*)malloc(len);
        assert(m->pending_result != NULL);
        memcpy(m->pending_result, data, len);
        m->pending_result_len = len;
    }
}

static int32_t mock_log(void* h, uint64_t ctx, uint32_t level, const uint8_t* ptr, size_t len) {
    (void)ctx;
    MockHost* m = (MockHost*)h;
    m->log_count++;
    fprintf(stdout, "[plugin log lvl=%u] %.*s\n", level, (int)len, (const char*)ptr);
    return CALCITE_V1_STATUS_OK;
}

static int32_t mock_config_write_default(void* h, uint64_t ctx, const uint8_t* ptr, size_t len) {
    (void)h; (void)ctx; (void)ptr; (void)len;
    return CALCITE_V1_STATUS_OK;
}

static int32_t mock_provider_claim(void* h, uint64_t ctx, uint32_t provider, const uint8_t* target, size_t len, uint32_t mode, int32_t prio, uint64_t* out) {
    (void)h; (void)ctx; (void)provider; (void)target; (void)len; (void)mode; (void)prio; (void)out;
    assert(0 && "plugin must use storage_claim instead of legacy provider_claim");
    return CALCITE_V1_STATUS_UNSUPPORTED;
}

static int32_t mock_storage_claim(void* h, uint64_t ctx, const uint8_t* target, size_t len, uint32_t format, uint64_t* out) {
    (void)ctx;
    MockHost* m = (MockHost*)h;
    assert(len == strlen("section_store:cnr") && memcmp(target, "section_store:cnr", len) == 0);
    assert(format == 3u); /* .cnr v3 format version pin */
    m->next_claim++;
    m->claim_count++;
    *out = m->next_claim;
    fprintf(stdout, "[mock host] storage_claim target='%.*s' format=%u -> handle=%llu\n",
            (int)len, (const char*)target, format, (unsigned long long)*out);
    return CALCITE_V1_STATUS_OK;
}

static int32_t mock_storage_current_handle(void* h, uint64_t ctx, uint64_t* out) {
    (void)ctx;
    MockHost* m = (MockHost*)h;
    m->current_handle_count++;
    if (m->stale_current_handle || m->active_store_handle == 0) {
        return CALCITE_V1_STATUS_STALE_HANDLE;
    }
    *out = m->active_store_handle;
    return CALCITE_V1_STATUS_OK;
}

static int32_t mock_storage_file_read(void* h, uint64_t ctx, uint64_t store, const uint8_t* name, size_t name_len, uint8_t* out, size_t cap) {
    (void)ctx;
    MockHost* m = (MockHost*)h;
    m->file_read_count++;
    if (store == 0 || store != m->active_store_handle) {
        return CALCITE_V1_STATUS_STALE_HANDLE;
    }
    MemFile* f = find_file(m, name, name_len);
    if (!f) return CALCITE_V1_STATUS_NOT_FOUND;
    if (f->len <= cap) {
        if (f->len > 0) memcpy(out, f->data, f->len);
        return (int32_t)f->len;
    }
    set_pending(m, f->data, f->len);
    return (int32_t)f->len;
}

static int32_t mock_storage_file_replace(void* h, uint64_t ctx, uint64_t store, const uint8_t* name, size_t name_len, const uint8_t* data, size_t len) {
    (void)ctx;
    MockHost* m = (MockHost*)h;
    m->file_replace_count++;
    if (store == 0 || store != m->active_store_handle) {
        return CALCITE_V1_STATUS_STALE_HANDLE;
    }
    MemFile* f = find_or_create_file(m, name, name_len);
    free(f->data);
    f->data = NULL;
    f->len = 0;
    if (len > 0) {
        f->data = (uint8_t*)malloc(len);
        assert(f->data != NULL);
        memcpy(f->data, data, len);
        f->len = len;
    }
    return CALCITE_V1_STATUS_OK;
}

static int32_t mock_storage_file_rename(void* h, uint64_t ctx, uint64_t store, const uint8_t* from, size_t from_len, const uint8_t* to, size_t to_len) {
    (void)ctx;
    MockHost* m = (MockHost*)h;
    if (store == 0 || store != m->active_store_handle) {
        return CALCITE_V1_STATUS_STALE_HANDLE;
    }
    MemFile* src = find_file(m, from, from_len);
    if (!src) return CALCITE_V1_STATUS_NOT_FOUND;
    MemFile* dst = find_file(m, to, to_len);
    if (dst && dst != src) {
        free(dst->data);
        dst->data = NULL;
        dst->len = 0;
        dst->used = 0;
    }
    assert(to_len < sizeof(src->name));
    memcpy(src->name, to, to_len);
    src->name[to_len] = '\0';
    return CALCITE_V1_STATUS_OK;
}

static int32_t mock_storage_file_remove(void* h, uint64_t ctx, uint64_t store, const uint8_t* name, size_t name_len) {
    (void)ctx;
    MockHost* m = (MockHost*)h;
    if (store == 0 || store != m->active_store_handle) {
        return CALCITE_V1_STATUS_STALE_HANDLE;
    }
    MemFile* f = find_file(m, name, name_len);
    if (!f) return CALCITE_V1_STATUS_NOT_FOUND;
    free(f->data);
    f->data = NULL;
    f->len = 0;
    f->used = 0;
    return CALCITE_V1_STATUS_OK;
}

static int32_t mock_storage_file_sync(void* h, uint64_t ctx, uint64_t store, const uint8_t* name, size_t name_len) {
    (void)ctx; (void)name; (void)name_len;
    MockHost* m = (MockHost*)h;
    m->file_sync_count++;
    if (store == 0 || store != m->active_store_handle) {
        return CALCITE_V1_STATUS_STALE_HANDLE;
    }
    return CALCITE_V1_STATUS_OK;
}

static int32_t mock_storage_file_read_at(void* h, uint64_t ctx, uint64_t store, const uint8_t* name, size_t name_len, uint64_t offset, uint32_t len, uint8_t* out, size_t cap) {
    (void)ctx;
    MockHost* m = (MockHost*)h;
    m->file_read_at_count++;
    if (store == 0 || store != m->active_store_handle) {
        return CALCITE_V1_STATUS_STALE_HANDLE;
    }
    MemFile* f = find_file(m, name, name_len);
    if (!f) return CALCITE_V1_STATUS_NOT_FOUND;
    if (offset >= f->len) return 0;
    size_t avail = f->len - (size_t)offset;
    size_t take = avail < (size_t)len ? avail : (size_t)len;
    if (take <= cap) {
        if (take > 0) memcpy(out, f->data + offset, take);
        return (int32_t)take;
    }
    set_pending(m, f->data + offset, take);
    return (int32_t)take;
}

static int32_t mock_storage_file_write_at(void* h, uint64_t ctx, uint64_t store, const uint8_t* name, size_t name_len, uint64_t offset, const uint8_t* data, size_t len) {
    (void)ctx;
    MockHost* m = (MockHost*)h;
    m->file_write_at_count++;
    if (store == 0 || store != m->active_store_handle) {
        return CALCITE_V1_STATUS_STALE_HANDLE;
    }
    MemFile* f = find_or_create_file(m, name, name_len);
    size_t end = (size_t)offset + len;
    if (end > f->len) {
        uint8_t* grown = (uint8_t*)realloc(f->data, end);
        assert(grown != NULL);
        memset(grown + f->len, 0, end - f->len);
        f->data = grown;
        f->len = end;
    }
    if (len > 0) memcpy(f->data + offset, data, len);
    return CALCITE_V1_STATUS_OK;
}

static int32_t mock_storage_file_size(void* h, uint64_t ctx, uint64_t store, const uint8_t* name, size_t name_len, uint64_t* out) {
    (void)ctx;
    MockHost* m = (MockHost*)h;
    if (store == 0 || store != m->active_store_handle) {
        return CALCITE_V1_STATUS_STALE_HANDLE;
    }
    MemFile* f = find_file(m, name, name_len);
    if (!f) return CALCITE_V1_STATUS_NOT_FOUND;
    *out = (uint64_t)f->len;
    return CALCITE_V1_STATUS_OK;
}

static int32_t mock_invocation_input(void* h, uint64_t ctx, uint8_t* out, size_t cap) {
    (void)ctx;
    MockHost* m = (MockHost*)h;
    if (m->input_len <= cap) {
        if (m->input_len > 0) memcpy(out, m->input, m->input_len);
        return (int32_t)m->input_len;
    }
    set_pending(m, m->input, m->input_len);
    return (int32_t)m->input_len;
}

static int32_t mock_take_result(void* h, uint64_t ctx, uint8_t* out, size_t cap) {
    (void)ctx;
    MockHost* m = (MockHost*)h;
    if (m->pending_result == NULL || m->pending_result_len > cap) {
        return CALCITE_V1_STATUS_BAD_ARGUMENT;
    }
    memcpy(out, m->pending_result, m->pending_result_len);
    int32_t n = (int32_t)m->pending_result_len;
    free(m->pending_result);
    m->pending_result = NULL;
    m->pending_result_len = 0;
    return n;
}

static int32_t mock_invocation_output(void* h, uint64_t ctx, const uint8_t* data, size_t len) {
    (void)ctx;
    MockHost* m = (MockHost*)h;
    free(m->output);
    m->output = NULL;
    m->output_len = 0;
    if (len > 0) {
        m->output = (uint8_t*)malloc(len);
        assert(m->output != NULL);
        memcpy(m->output, data, len);
        m->output_len = len;
    }
    return CALCITE_V1_STATUS_OK;
}

static int32_t mock_server_now_millis(void* h, uint64_t ctx, int64_t* out) {
    (void)h; (void)ctx; (void)out;
    assert(0 && "plugin must not call server_now_millis");
    return CALCITE_V1_STATUS_UNSUPPORTED;
}

static void put_u32_le(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static void put_i32_le(uint8_t* p, int32_t v) {
    put_u32_le(p, (uint32_t)v);
}

static void put_u64_le(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)((v >> (i * 8)) & 0xFF);
    }
}

static uint32_t get_u32_le(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t get_u64_le(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v |= ((uint64_t)p[i]) << (i * 8);
    }
    return v;
}

static size_t build_open_req(uint8_t* buf, const char* dim, uint32_t format, uint64_t handle) {
    size_t dlen = strlen(dim);
    put_u32_le(buf + 0, 1u); /* wire version 1 */
    put_u32_le(buf + 4, 0u); /* OP_OPEN */
    for (int i = 0; i < 16; i++) buf[8 + i] = (uint8_t)(i + 1);
    put_u32_le(buf + 24, (uint32_t)dlen);
    memcpy(buf + 28, dim, dlen);
    put_u32_le(buf + 28 + dlen, format);
    put_u64_le(buf + 32 + dlen, handle);
    return 40 + dlen;
}

static size_t build_read_req(uint8_t* buf, uint8_t kind, int32_t cx, int32_t cz) {
    put_u32_le(buf + 0, 1u);
    put_u32_le(buf + 4, 2u); /* OP_READ */
    buf[8] = kind;
    put_i32_le(buf + 9, cx);
    put_i32_le(buf + 13, cz);
    return 17;
}

static size_t build_save_req(uint8_t* buf, uint8_t kind, int32_t cx, int32_t cz,
                             const uint8_t* base_rev, const uint8_t* next_rev,
                             const uint8_t* payload, size_t payload_len) {
    put_u32_le(buf + 0, 1u);
    put_u32_le(buf + 4, 3u); /* OP_SAVE */
    buf[8] = kind;
    put_i32_le(buf + 9, cx);
    put_i32_le(buf + 13, cz);
    put_u64_le(buf + 17, 1u); /* seq */
    size_t at = 26;
    if (base_rev) {
        buf[25] = 1;
        memcpy(buf + 26, base_rev, 16);
        at = 42;
    } else {
        buf[25] = 0;
    }
    memcpy(buf + at, next_rev, 16);
    put_u32_le(buf + at + 16, (uint32_t)payload_len);
    if (payload_len > 0) memcpy(buf + at + 20, payload, payload_len);
    return at + 20 + payload_len;
}

static size_t build_delete_req(uint8_t* buf, uint8_t kind, int32_t cx, int32_t cz,
                               const uint8_t* base_rev, const uint8_t* next_rev) {
    put_u32_le(buf + 0, 1u);
    put_u32_le(buf + 4, 4u); /* OP_DELETE */
    buf[8] = kind;
    put_i32_le(buf + 9, cx);
    put_i32_le(buf + 13, cz);
    put_u64_le(buf + 17, 2u); /* seq */
    size_t at = 26;
    if (base_rev) {
        buf[25] = 1;
        memcpy(buf + 26, base_rev, 16);
        at = 42;
    } else {
        buf[25] = 0;
    }
    memcpy(buf + at, next_rev, 16);
    return at + 16;
}

static size_t build_flush_req(uint8_t* buf, uint64_t seq) {
    put_u32_le(buf + 0, 1u);
    put_u32_le(buf + 4, 5u); /* OP_FLUSH */
    put_u64_le(buf + 8, seq);
    return 16;
}

static size_t build_presence_req(uint8_t* buf, uint8_t kind, int32_t rx, int32_t rz) {
    put_u32_le(buf + 0, 1u);
    put_u32_le(buf + 4, 6u); /* OP_PRESENCE */
    buf[8] = kind;
    put_i32_le(buf + 9, rx);
    put_i32_le(buf + 13, rz);
    return 17;
}

static size_t build_scan_req(uint8_t* buf, uint8_t kind) {
    put_u32_le(buf + 0, 1u);
    put_u32_le(buf + 4, 7u); /* OP_SCAN */
    buf[8] = kind;
    return 9;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <path/to/libsection_store.so>\n", argv[0]);
        return 2;
    }
    void* lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        fprintf(stderr, "dlopen failed: %s\n", dlerror());
        return 1;
    }
    assert(dlsym(lib, "calx_plugin_info") != NULL);

    typedef void (*init_fn)(void);
    typedef void (*shutdown_fn)(void);
    typedef uint32_t (*bind_fn)(const CalciteHostV1*);
    typedef int32_t (*on_load_fn)(uint64_t);
    typedef int32_t (*on_unload_fn)(uint64_t);
    typedef int32_t (*on_call_fn)(uint64_t, uint32_t, uint64_t, uint32_t);

    init_fn p_init = (init_fn)dlsym(lib, "calx_init");
    shutdown_fn p_shutdown = (shutdown_fn)dlsym(lib, "calx_shutdown");
    bind_fn p_bind = (bind_fn)dlsym(lib, "calcite_v1_bind");
    on_load_fn p_load = (on_load_fn)dlsym(lib, "calcite_v1_on_load");
    on_unload_fn p_unload = (on_unload_fn)dlsym(lib, "calcite_v1_on_unload");
    on_call_fn p_call = (on_call_fn)dlsym(lib, "calcite_v1_on_call");
    assert(p_init && p_bind && p_load && p_unload && p_call);
    p_init();

    MockHost state;
    memset(&state, 0, sizeof(state));
    state.active_store_handle = 0xCAFEBABE12345678ULL;

    CalciteHostV1 host;
    memset(&host, 0, sizeof(host));
    host.abi_major = CALCITE_V1_ABI_MAJOR;
    host.abi_minor = CALCITE_V1_ABI_MINOR;
    host.struct_size = (uint32_t)sizeof(CalciteHostV1);
    host.fn_count = CALCITE_V1_FN_COUNT;
    host.host = &state;
    host.log = mock_log;
    host.invocation_input = mock_invocation_input;
    host.invocation_output = mock_invocation_output;
    host.take_result = mock_take_result;
    host.server_now_millis = mock_server_now_millis;
    host.config_write_default = mock_config_write_default;
    host.provider_claim = mock_provider_claim;
    host.storage_claim = mock_storage_claim;
    host.storage_file_read = mock_storage_file_read;
    host.storage_file_replace = mock_storage_file_replace;
    host.storage_file_rename = mock_storage_file_rename;
    host.storage_file_remove = mock_storage_file_remove;
    host.storage_file_sync = mock_storage_file_sync;
    host.storage_file_read_at = mock_storage_file_read_at;
    host.storage_file_write_at = mock_storage_file_write_at;
    host.storage_file_size = mock_storage_file_size;
    host.storage_current_handle = mock_storage_current_handle;

    assert(p_bind(&host) == CALCITE_V1_ABI_VERSION);
    assert(p_load(1) == CALCITE_V1_STATUS_OK);
    assert(state.claim_count == 1);
    uint64_t claim = 1;
    uint64_t ctx = 2;

    /* 1. Wire-v1 Open negotiates SectionDeltas ([0, 1, 0, 0, 0]) and probes commit.sec with zero writes and zero fsyncs. */
    uint8_t req[512];
    size_t len = build_open_req(req, "minecraft:overworld", 3u, state.active_store_handle);
    state.input = req; state.input_len = len;
    assert(p_call(ctx++, CALCITE_V1_CALL_KIND_PROVIDER, claim, (uint32_t)len) == CALCITE_V1_STATUS_OK);
    assert(state.file_write_at_count == 0);
    assert(state.file_sync_count == 0);
    assert(state.file_replace_count == 0);
    assert(state.output_len == 5 && state.output[0] == 0 && state.output[1] == 1);

    /* 2. Wire-v1 Read on empty store -> Absent ([1]), calling storage_current_handle (fn 248). */
    len = build_read_req(req, 0, 3, -2);
    state.input = req; state.input_len = len;
    assert(p_call(ctx++, CALCITE_V1_CALL_KIND_PROVIDER, claim, (uint32_t)len) == CALCITE_V1_STATUS_OK);
    assert(state.current_handle_count == 1);
    assert(state.output_len == 1 && state.output[0] == 1);

    /* 3. Wire-v1 Save chunk (3, -2) -> Accepted(rev1) using positional I/O. */
    uint8_t rev1[16];
    uint8_t rev2[16];
    for (int i = 0; i < 16; i++) { rev1[i] = (uint8_t)(0xA0 + i); rev2[i] = (uint8_t)(0xB0 + i); }
    const uint8_t payload[] = "hello-calcite-api-1.7-section-store";
    len = build_save_req(req, 0, 3, -2, NULL, rev1, payload, sizeof(payload) - 1);
    state.input = req; state.input_len = len;
    assert(p_call(ctx++, CALCITE_V1_CALL_KIND_PROVIDER, claim, (uint32_t)len) == CALCITE_V1_STATUS_OK);
    assert(state.output_len == 17 && state.output[0] == 0);
    assert(memcmp(state.output + 1, rev1, 16) == 0);
    assert(state.file_write_at_count > 0);

    /* 4. Wire-v1 Read chunk (3, -2) -> Found(rev1, payload). */
    len = build_read_req(req, 0, 3, -2);
    state.input = req; state.input_len = len;
    assert(p_call(ctx++, CALCITE_V1_CALL_KIND_PROVIDER, claim, (uint32_t)len) == CALCITE_V1_STATUS_OK);
    assert(state.output_len == 1 + 16 + 4 + (sizeof(payload) - 1));
    assert(state.output[0] == 0);
    assert(memcmp(state.output + 1, rev1, 16) == 0);
    assert(get_u32_le(state.output + 17) == sizeof(payload) - 1);
    assert(memcmp(state.output + 21, payload, sizeof(payload) - 1) == 0);

    /* 5. Wire-v1 Flush(seq=7) -> Durable(7) with strictly 1 fsync and 0 replaces during Flush. */
    int replaces_before_flush = state.file_replace_count;
    len = build_flush_req(req, 7u);
    state.input = req; state.input_len = len;
    assert(p_call(ctx++, CALCITE_V1_CALL_KIND_PROVIDER, claim, (uint32_t)len) == CALCITE_V1_STATUS_OK);
    assert(state.output_len == 9 && state.output[0] == 0);
    assert(get_u64_le(state.output + 1) == 7u);
    assert(state.file_sync_count == 1);
    assert(state.file_replace_count == replaces_before_flush);

    /* 6. Wire-v1 Presence(kind=0, rx=0, rz=-1) -> bit set for slot(3, -2) = 3 + 30*32 = 963. */
    len = build_presence_req(req, 0, 0, -1);
    state.input = req; state.input_len = len;
    assert(p_call(ctx++, CALCITE_V1_CALL_KIND_PROVIDER, claim, (uint32_t)len) == CALCITE_V1_STATUS_OK);
    assert(state.output_len == 1 + 128 && state.output[0] == 0);
    int slot = (3 & 31) + ((-2 & 31) * 32);
    uint64_t word = get_u64_le(state.output + 1 + (slot / 64) * 8);
    assert(((word >> (slot % 64)) & 1ULL) == 1ULL);

    /* 7. Wire-v1 Scan(kind=0) -> lists region (0, -1). */
    len = build_scan_req(req, 0);
    state.input = req; state.input_len = len;
    assert(p_call(ctx++, CALCITE_V1_CALL_KIND_PROVIDER, claim, (uint32_t)len) == CALCITE_V1_STATUS_OK);
    assert(state.output_len == 1 + 4 + 8 && state.output[0] == 0);
    assert(get_u32_le(state.output + 1) == 1u);
    assert((int32_t)get_u32_le(state.output + 5) == 0);
    assert((int32_t)get_u32_le(state.output + 9) == -1);

    /* 8a. Wire-v1 Delete on Chunk (kind=0) is refused per Calcite contract -> permanent Failed ([3, 1, ...]). */
    len = build_delete_req(req, 0, 3, -2, rev1, rev2);
    state.input = req; state.input_len = len;
    assert(p_call(ctx++, CALCITE_V1_CALL_KIND_PROVIDER, claim, (uint32_t)len) == CALCITE_V1_STATUS_OK);
    assert(state.output_len >= 6 && state.output[0] == 3 && state.output[1] == 1);

    /* 8b. Wire-v1 Save -> Read -> Delete -> Read (Absent) on Entities (kind=1). */
    const uint8_t ent_payload[] = "entities-record-payload";
    len = build_save_req(req, 1, 3, -2, NULL, rev1, ent_payload, sizeof(ent_payload) - 1);
    state.input = req; state.input_len = len;
    assert(p_call(ctx++, CALCITE_V1_CALL_KIND_PROVIDER, claim, (uint32_t)len) == CALCITE_V1_STATUS_OK);
    assert(state.output_len == 17 && state.output[0] == 0);
    assert(memcmp(state.output + 1, rev1, 16) == 0);

    len = build_delete_req(req, 1, 3, -2, rev1, rev2);
    state.input = req; state.input_len = len;
    assert(p_call(ctx++, CALCITE_V1_CALL_KIND_PROVIDER, claim, (uint32_t)len) == CALCITE_V1_STATUS_OK);
    assert(state.output_len == 17 && state.output[0] == 0);
    assert(memcmp(state.output + 1, rev2, 16) == 0);

    len = build_read_req(req, 1, 3, -2);
    state.input = req; state.input_len = len;
    assert(p_call(ctx++, CALCITE_V1_CALL_KIND_PROVIDER, claim, (uint32_t)len) == CALCITE_V1_STATUS_OK);
    /* Deleted record leaves a durable tombstone carrying rev2 and an empty payload. */
    assert(state.output_len == 1 + 16 + 4 && state.output[0] == 0);
    assert(memcmp(state.output + 1, rev2, 16) == 0);
    assert(get_u32_le(state.output + 17) == 0u);

    /* 9. Stale storage_current_handle -> wire-v1 permanent Failed ([3, 1, ...]), not negative ABI status. */
    state.stale_current_handle = 1;
    len = build_read_req(req, 0, 3, -2);
    state.input = req; state.input_len = len;
    assert(p_call(ctx++, CALCITE_V1_CALL_KIND_PROVIDER, claim, (uint32_t)len) == CALCITE_V1_STATUS_OK);
    assert(state.output_len >= 6 && state.output[0] == 3 && state.output[1] == 1);
    state.stale_current_handle = 0;

    /* 10. Open with corrupt commit.sec returns wire-v1 Corrupt ([2, ...]). */
    MemFile* cf = find_or_create_file(&state, (const uint8_t*)"commit.sec", 10);
    free(cf->data);
    cf->data = (uint8_t*)malloc(4);
    memcpy(cf->data, "BAD!", 4);
    cf->len = 4;
    len = build_open_req(req, "minecraft:overworld", 3u, state.active_store_handle);
    state.input = req; state.input_len = len;
    assert(p_call(ctx++, CALCITE_V1_CALL_KIND_PROVIDER, claim, (uint32_t)len) == CALCITE_V1_STATUS_OK);
    assert(state.output_len >= 5 && state.output[0] == 2);

    /* 11. Open with wrong format returns wire-v1 permanent Failed ([3, 1, ...]). */
    len = build_open_req(req, "minecraft:overworld", 99u, state.active_store_handle);
    state.input = req; state.input_len = len;
    assert(p_call(ctx++, CALCITE_V1_CALL_KIND_PROVIDER, claim, (uint32_t)len) == CALCITE_V1_STATUS_OK);
    assert(state.output_len >= 6 && state.output[0] == 3 && state.output[1] == 1);

    /* 12. Wire-v1 Close -> Ok ([0]). */
    uint8_t close_req[8];
    put_u32_le(close_req + 0, 1u);
    put_u32_le(close_req + 4, 1u);
    state.input = close_req; state.input_len = 8;
    assert(p_call(ctx++, CALCITE_V1_CALL_KIND_PROVIDER, claim, 8) == CALCITE_V1_STATUS_OK);
    assert(state.output_len == 1 && state.output[0] == 0);

    /* 13. Unload cleanly. */
    assert(p_unload(ctx++) == CALCITE_V1_STATUS_OK);
    if (p_shutdown) p_shutdown();

    free(state.output);
    free(state.pending_result);
    free_files(&state);
    dlclose(lib);
    printf("abi_host_test: OK (FN_COUNT=%u, API 1.7 storage_current_handle=%d calls, write_at=%d, read_at=%d, full wire-v1 Open/Read/Save/Flush/Presence/Scan/Delete/Close passed)\n",
           CALCITE_V1_FN_COUNT, state.current_handle_count, state.file_write_at_count, state.file_read_at_count);
    return 0;
}
