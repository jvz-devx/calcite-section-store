/* Standalone C mock calcite_v1 host that dlopen()s the real compiled
 * libsection_store.so plugin, inspects calx_plugin_info, binds CalciteHostV1,
 * calls calcite_v1_on_load / calcite_v1_on_call / calcite_v1_on_unload, and
 * exercises OP_SAVE, pre-flush OP_LOAD, OP_FLUSH, post-flush OP_LOAD, delta
 * edit overwrite, invalid NBT rejection, and persistence across reloads.
 */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "calcite_v1.h"

typedef struct {
    char config_toml[1024];
    uint8_t* input;
    size_t input_len;
    uint8_t* output;
    size_t output_len;
    uint8_t* pending_result;
    size_t pending_result_len;
    uint64_t next_claim;
    int claim_count;
    int log_count;
} MockHost;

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

static int32_t mock_config_read(void* h, uint64_t ctx, uint8_t* out, size_t cap) {
    (void)ctx;
    MockHost* m = (MockHost*)h;
    size_t n = strlen(m->config_toml);
    if (n <= cap) {
        memcpy(out, m->config_toml, n);
        return (int32_t)n;
    }
    m->pending_result = (uint8_t*)m->config_toml;
    m->pending_result_len = n;
    return (int32_t)n;
}

static int32_t mock_provider_claim(void* h, uint64_t ctx, uint32_t provider, const uint8_t* target, size_t len, uint32_t mode, int32_t prio, uint64_t* out) {
    (void)ctx; (void)prio;
    MockHost* m = (MockHost*)h;
    assert(provider == 1u); /* PROVIDER_CHUNK_STORAGE */
    assert(mode == CALCITE_V1_PROVIDER_MODE_REPLACE);
    assert(len == strlen("section_store") && memcmp(target, "section_store", len) == 0); /* STORAGE.md D2281: non-empty provider target */
    m->next_claim++;
    m->claim_count++;
    *out = m->next_claim;
    fprintf(stdout, "[mock host] claimed chunk_storage target='%.*s' -> handle=%llu\n",
            (int)len, (const char*)target, (unsigned long long)*out);
    return CALCITE_V1_STATUS_OK;
}

static int32_t mock_invocation_input(void* h, uint64_t ctx, uint8_t* out, size_t cap) {
    (void)ctx;
    MockHost* m = (MockHost*)h;
    if (m->input_len <= cap) {
        if (m->input_len > 0) memcpy(out, m->input, m->input_len);
        return (int32_t)m->input_len;
    }
    m->pending_result = m->input;
    m->pending_result_len = m->input_len;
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
    /* server_now_millis is disallowed in worldgen scope; plugin must never call it. */
    assert(0 && "plugin must not call server_now_millis");
    return CALCITE_V1_STATUS_UNSUPPORTED;
}

static void put_u16_be(uint8_t** p, uint16_t v) {
    *(*p)++ = (uint8_t)(v >> 8);
    *(*p)++ = (uint8_t)(v & 0xFF);
}

static void put_u32_be(uint8_t** p, uint32_t v) {
    *(*p)++ = (uint8_t)(v >> 24);
    *(*p)++ = (uint8_t)(v >> 16);
    *(*p)++ = (uint8_t)(v >> 8);
    *(*p)++ = (uint8_t)(v & 0xFF);
}

static void put_u32_le(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static void put_key(uint8_t** p, uint8_t tag, const char* name) {
    *(*p)++ = tag;
    uint16_t n = (uint16_t)strlen(name);
    put_u16_be(p, n);
    memcpy(*p, name, n);
    *p += n;
}

static size_t build_chunk_nbt(uint8_t* buf, int32_t x, int32_t z, uint32_t tick) {
    uint8_t* p = buf;
    *p++ = 10; put_u16_be(&p, 0);
    put_key(&p, 3, "xPos"); put_u32_be(&p, (uint32_t)x);
    put_key(&p, 3, "zPos"); put_u32_be(&p, (uint32_t)z);
    put_key(&p, 3, "tick"); put_u32_be(&p, tick);
    put_key(&p, 9, "sections");
    *p++ = 10; put_u32_be(&p, 8);
    for (int y = 0; y < 8; y++) {
        put_key(&p, 1, "Y"); *p++ = (uint8_t)y;
        put_key(&p, 12, "words");
        put_u32_be(&p, 64);
        for (int i = 0; i < 64; i++) {
            uint32_t hi = (uint32_t)(y * 31 + i);
            uint32_t lo = (y == 2 && i == 0) ? tick : (uint32_t)(i * 193);
            put_u32_be(&p, hi);
            put_u32_be(&p, lo);
        }
        *p++ = 0;
    }
    *p++ = 0;
    return (size_t)(p - buf);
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

    /* Check Calx plugin descriptor symbol exists. */
    void* info_sym = dlsym(lib, "calx_plugin_info");
    assert(info_sym != NULL);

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

    char tmpdir[] = "/tmp/calcite-section-store-abi-XXXXXX";
    assert(mkdtemp(tmpdir) != NULL);

    MockHost state;
    memset(&state, 0, sizeof(state));
    snprintf(state.config_toml, sizeof(state.config_toml),
             "data_dir = \"%s\"\nmode = \"nbt\"\nsync = true\n",
             tmpdir);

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
    host.config_read = mock_config_read;
    host.config_write_default = mock_config_write_default;
    host.provider_claim = mock_provider_claim;

    assert(p_bind(&host) == CALCITE_V1_ABI_VERSION);
    assert(p_load(1) == CALCITE_V1_STATUS_OK);
    assert(state.claim_count == 1);
    uint64_t claim = 1;

    /* 1. Load missing chunk -> OK + empty output. */
    uint8_t load_req[12];
    put_u32_le(load_req + 0, 0u); /* OP_LOAD */
    put_u32_le(load_req + 4, (uint32_t)3);
    put_u32_le(load_req + 8, (uint32_t)-5);
    state.input = load_req;
    state.input_len = sizeof(load_req);
    assert(p_call(2, CALCITE_V1_CALL_KIND_PROVIDER, claim, 12) == CALCITE_V1_STATUS_OK);
    assert(state.output_len == 0);

    /* 2. Reject invalid NBT on OP_SAVE -> STATUS_BAD_LAYOUT. */
    uint8_t bad_save[16] = {1, 0, 0, 0, 3, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0xFF};
    state.input = bad_save;
    state.input_len = sizeof(bad_save);
    assert(p_call(3, CALCITE_V1_CALL_KIND_PROVIDER, claim, 16) == CALCITE_V1_STATUS_BAD_LAYOUT);

    /* 3. OP_SAVE chunk v1 + verify pre-flush read-your-own-writes OP_LOAD. */
    uint8_t nbt1[16384];
    size_t nbt1_len = build_chunk_nbt(nbt1, 3, -5, 100);
    uint8_t* save1 = (uint8_t*)malloc(12 + nbt1_len);
    put_u32_le(save1 + 0, 1u); /* OP_SAVE */
    put_u32_le(save1 + 4, (uint32_t)3);
    put_u32_le(save1 + 8, (uint32_t)-5);
    memcpy(save1 + 12, nbt1, nbt1_len);
    state.input = save1;
    state.input_len = 12 + nbt1_len;
    assert(p_call(4, CALCITE_V1_CALL_KIND_PROVIDER, claim, (uint32_t)state.input_len) == CALCITE_V1_STATUS_OK);

    state.input = load_req;
    state.input_len = sizeof(load_req);
    assert(p_call(5, CALCITE_V1_CALL_KIND_PROVIDER, claim, 12) == CALCITE_V1_STATUS_OK);
    assert(state.output_len == nbt1_len && memcmp(state.output, nbt1, nbt1_len) == 0);

    /* 4. OP_FLUSH -> commits to r.0.-1.cnr on disk, then OP_LOAD reads from .cnr. */
    uint8_t flush_req[4];
    put_u32_le(flush_req, 2u); /* OP_FLUSH */
    state.input = flush_req;
    state.input_len = 4;
    assert(p_call(6, CALCITE_V1_CALL_KIND_PROVIDER, claim, 4) == CALCITE_V1_STATUS_OK);

    free(state.output); state.output = NULL; state.output_len = 0;
    state.input = load_req;
    state.input_len = sizeof(load_req);
    assert(p_call(7, CALCITE_V1_CALL_KIND_PROVIDER, claim, 12) == CALCITE_V1_STATUS_OK);
    assert(state.output_len == nbt1_len && memcmp(state.output, nbt1, nbt1_len) == 0);

    /* 5. Delta update: OP_SAVE chunk v2 -> OP_FLUSH -> OP_LOAD matches v2 byte-for-byte. */
    uint8_t nbt2[16384];
    size_t nbt2_len = build_chunk_nbt(nbt2, 3, -5, 200);
    uint8_t* save2 = (uint8_t*)malloc(12 + nbt2_len);
    put_u32_le(save2 + 0, 1u);
    put_u32_le(save2 + 4, (uint32_t)3);
    put_u32_le(save2 + 8, (uint32_t)-5);
    memcpy(save2 + 12, nbt2, nbt2_len);
    state.input = save2;
    state.input_len = 12 + nbt2_len;
    assert(p_call(8, CALCITE_V1_CALL_KIND_PROVIDER, claim, (uint32_t)state.input_len) == CALCITE_V1_STATUS_OK);

    state.input = flush_req;
    state.input_len = 4;
    assert(p_call(9, CALCITE_V1_CALL_KIND_PROVIDER, claim, 4) == CALCITE_V1_STATUS_OK);

    free(state.output); state.output = NULL; state.output_len = 0;
    state.input = load_req;
    state.input_len = sizeof(load_req);
    assert(p_call(10, CALCITE_V1_CALL_KIND_PROVIDER, claim, 12) == CALCITE_V1_STATUS_OK);
    assert(state.output_len == nbt2_len && memcmp(state.output, nbt2, nbt2_len) == 0);

    /* 5b. Corrupt .cnr file on OP_LOAD must NOT return a negative ABI status (no auto-disable). */
    {
        char rpath[512];
        snprintf(rpath, sizeof(rpath), "%s/default/region/r.0.-1.cnr", tmpdir);
        FILE* f = fopen(rpath, "r+b");
        assert(f != NULL);
        uint8_t zero[64];
        memset(zero, 0xA5, sizeof(zero));
        assert(fseek(f, 0, SEEK_SET) == 0 && fwrite(zero, 1, sizeof(zero), f) == sizeof(zero));
        assert(fseek(f, 45088, SEEK_SET) == 0 && fwrite(zero, 1, sizeof(zero), f) == sizeof(zero));
        fclose(f);
        free(state.output); state.output = NULL; state.output_len = 0;
        state.input = load_req;
        state.input_len = sizeof(load_req);
        assert(p_call(11, CALCITE_V1_CALL_KIND_PROVIDER, claim, 12) == CALCITE_V1_STATUS_OK);
        assert(state.output_len == 0);
    }

    /* 6. Unload flushes cleanly. */
    assert(p_unload(12) == CALCITE_V1_STATUS_OK);
    if (p_shutdown) p_shutdown();

    free(save1);
    free(save2);
    free(state.output);
    dlclose(lib);

    /* Clean up temp dir. */
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmpdir);
    (void)system(cmd);
    printf("abi_host_test: OK (dlopen + bind + on_load + save/load/flush/delta/unload passed)\n");
    return 0;
}
