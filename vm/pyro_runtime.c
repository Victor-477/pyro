// ============================================================
//  Pyro Runtime — implementation (Phase 9.2)
//  Value model, refcount, containers, conversions, I/O and
//  NATIVE builtins. Depends on host only for fatal()/pyro_sandboxed.
//  Semantics specified in PYRO_RUNTIME.md.
// ============================================================

// Feature-test macro, before ANY header. Under -std=c11 (how the C VM test,
// the C backend and `cryoc test --backend c` compile) glibc exposes only ISO C,
// and this file uses POSIX/BSD on top of it: clock_gettime + CLOCK_REALTIME,
// usleep, popen/pclose, S_IFDIR and the socket API. The C VM failed to build on
// Linux with "'CLOCK_REALTIME' undeclared". _DEFAULT_SOURCE restores glibc's
// non-strict default; other libcs ignore it.
#if !defined(_WIN32) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE
#endif

#include "pyro_runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <ctype.h>
// strtoll/strtod report OUT OF RANGE through errno, and to_int/to_number
// below have to see it. Included here rather than relying on the one inside
// the POSIX branch of the socket section: that one is in an #else, so on
// Windows errno was not declared at all.
#include <errno.h>

// strdup is POSIX, not ISO C: strict modes (-std=c11) hide it, and it would
// then be implicitly declared as returning int — which truncates the pointer
// on 64-bit hosts. Always use our own, so the build is std-level independent.
static char* pyro_strdup(const char* s) {
    size_t n = strlen(s) + 1;
    char* p = (char*)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}
#define strdup pyro_strdup

#ifdef _WIN32
#include <windows.h>
#include <process.h>
// Under strict ISO mode (-std=c11 defines __STRICT_ANSI__) MinGW hides these
// MSVCRT extensions, so they would be implicitly declared as returning int and
// the FILE*/pid would be truncated on 64-bit. Declare them ourselves.
#ifdef __STRICT_ANSI__
FILE* _popen(const char* command, const char* mode);
int   _pclose(FILE* stream);
int   _getpid(void);
#endif
#define sleep_ms(ms) Sleep(ms)
#define getpid _getpid
#define popen _popen
#define pclose _pclose
#else
#include <unistd.h>
#define sleep_ms(ms) usleep((ms) * 1000)
#endif

// sandbox policy: defined here, linked by the host (engine).
bool pyro_sandboxed = false;

// program arguments, published by the host (VM main / AOT main) for args().
int    pyro_argc = 0;
char** pyro_argv = NULL;

Value val_int(int64_t i) {
    Value v = { .kind = VAL_INT };
    v.as.i = i;
    return v;
}

Value val_float(double f) {
    Value v = { .kind = VAL_FLOAT };
    v.as.f = f;
    return v;
}

Value val_bool(bool b) {
    Value v = { .kind = VAL_BOOL };
    v.as.b = b;
    return v;
}

Value val_null(void) {
    Value v = { .kind = VAL_NULL };
    return v;
}

RcString* new_rc_string(const char* chars, int64_t len) {
    RcString* s = malloc(sizeof(RcString) + len + 1);
    s->ref_count = 1;
    s->length = len;
    if (chars) {
        memcpy(s->chars, chars, len);
    }
    s->chars[len] = '\0';
    return s;
}

Value val_str(const char* chars, int64_t len) {
    Value v = { .kind = VAL_STR };
    v.as.str = new_rc_string(chars, len);
    return v;
}

Value val_str_rc(RcString* s) {
    Value v = { .kind = VAL_STR };
    v.as.str = s;
    if (s) s->ref_count++;
    return v;
}

Value val_array(RcArray* arr) {
    Value v = { .kind = VAL_ARRAY };
    v.as.arr = arr;
    if (arr) arr->ref_count++;
    return v;
}

// function value: `captured` is NULL for a plain function reference, or an
// array of captured values (taken over, not retained again) for a closure.
Value val_func(int32_t fnidx, RcArray* captured) {
    Value v = { .kind = VAL_FUNC };
    v.fnidx = fnidx;
    v.as.arr = captured;
    return v;
}

Value val_map(RcMap* map) {
    Value v = { .kind = VAL_MAP };
    v.as.map = map;
    if (map) map->ref_count++;
    return v;
}

// ── Memory Management Implementation ──────────────────────────
void retain_value(Value v) {
    if (v.kind == VAL_FUNC) {
        // a closure owns its captured values; a bare function value has none
        if (v.as.arr) v.as.arr->ref_count++;
        return;
    }
    if (v.kind == VAL_STR && v.as.str) {
        v.as.str->ref_count++;
    } else if (v.kind == VAL_ARRAY && v.as.arr) {
        v.as.arr->ref_count++;
    } else if (v.kind == VAL_MAP && v.as.map) {
        v.as.map->ref_count++;
    }
}

void release_value(Value v) {
    if (v.kind == VAL_FUNC) {
        // releasing a closure releases its captured values (via the array)
        if (v.as.arr) {
            v.as.arr->ref_count--;
            if (v.as.arr->ref_count <= 0) {
                for (int64_t i = 0; i < v.as.arr->length; i++) {
                    release_value(v.as.arr->data[i]);
                }
                free(v.as.arr->data);
                free(v.as.arr);
            }
        }
        return;
    }
    if (v.kind == VAL_STR && v.as.str) {
        v.as.str->ref_count--;
        if (v.as.str->ref_count <= 0) {
            free(v.as.str);
        }
    } else if (v.kind == VAL_ARRAY && v.as.arr) {
        v.as.arr->ref_count--;
        if (v.as.arr->ref_count <= 0) {
            for (int64_t i = 0; i < v.as.arr->length; i++) {
                release_value(v.as.arr->data[i]);
            }
            free(v.as.arr->data);
            free(v.as.arr);
        }
    } else if (v.kind == VAL_MAP && v.as.map) {
        v.as.map->ref_count--;
        if (v.as.map->ref_count <= 0) {
            for (int64_t i = 0; i < v.as.map->capacity; i++) {
                MapNode* curr = v.as.map->buckets[i];
                while (curr) {
                    MapNode* next = curr->next;
                    release_value(curr->key);
                    release_value(curr->val);
                    free(curr);
                    curr = next;
                }
            }
            free(v.as.map->buckets);
            free(v.as.map);
        }
    }
}

// ── Hashing Mechanism ────────────────────────────────────────
uint32_t hash_value(Value v) {
    switch (v.kind) {
        case VAL_INT: return (uint32_t)(v.as.i ^ (v.as.i >> 32));
        case VAL_FLOAT: {
            uint64_t u;
            memcpy(&u, &v.as.f, 8);
            return (uint32_t)(u ^ (u >> 32));
        }
        case VAL_BOOL: return v.as.b ? 1 : 0;
        case VAL_STR: {
            uint32_t hash = 2166136261u;
            if (v.as.str) {
                for (int64_t i = 0; i < v.as.str->length; i++) {
                    hash ^= (uint8_t)v.as.str->chars[i];
                    hash *= 16777619;
                }
            }
            return hash;
        }
        default: return 0;
    }
}

// ── Map Implementation ───────────────────────────────────────
RcMap* rc_map_new(void) {
    RcMap* m = malloc(sizeof(RcMap));
    m->ref_count = 1;
    m->size = 0;
    m->capacity = 16;
    m->buckets = calloc(m->capacity, sizeof(MapNode*));
    return m;
}

void rc_map_resize(RcMap* m) {
    int64_t old_cap = m->capacity;
    MapNode** old_buckets = m->buckets;
    m->capacity *= 2;
    m->buckets = calloc(m->capacity, sizeof(MapNode*));
    for (int64_t i = 0; i < old_cap; i++) {
        MapNode* curr = old_buckets[i];
        while (curr) {
            MapNode* next = curr->next;
            uint32_t hash = hash_value(curr->key);
            int64_t index = hash % m->capacity;
            curr->next = m->buckets[index];
            m->buckets[index] = curr;
            curr = next;
        }
    }
    free(old_buckets);
}

void rc_map_set(RcMap* m, Value key, Value val) {
    if (m->size >= m->capacity * 0.75) {
        rc_map_resize(m);
    }
    uint32_t hash = hash_value(key);
    int64_t index = hash % m->capacity;
    MapNode* curr = m->buckets[index];
    while (curr) {
        if (value_eq(curr->key, key)) {
            release_value(curr->val);
            curr->val = val;
            retain_value(val);
            return;
        }
        curr = curr->next;
    }
    MapNode* node = malloc(sizeof(MapNode));
    node->key = key;
    node->val = val;
    retain_value(key);
    retain_value(val);
    node->next = m->buckets[index];
    m->buckets[index] = node;
    m->size++;
}

Value rc_map_get(RcMap* m, Value key) {
    uint32_t hash = hash_value(key);
    int64_t index = hash % m->capacity;
    MapNode* curr = m->buckets[index];
    while (curr) {
        if (value_eq(curr->key, key)) {
            return curr->val;
        }
        curr = curr->next;
    }
    return val_null();
}

bool rc_map_has(RcMap* m, Value key) {
    uint32_t hash = hash_value(key);
    int64_t index = hash % m->capacity;
    MapNode* curr = m->buckets[index];
    while (curr) {
        if (value_eq(curr->key, key)) {
            return true;
        }
        curr = curr->next;
    }
    return false;
}

void rc_map_remove(RcMap* m, Value key) {
    uint32_t hash = hash_value(key);
    int64_t index = hash % m->capacity;
    MapNode* prev = NULL;
    MapNode* curr = m->buckets[index];
    while (curr) {
        if (value_eq(curr->key, key)) {
            if (prev) {
                prev->next = curr->next;
            } else {
                m->buckets[index] = curr->next;
            }
            release_value(curr->key);
            release_value(curr->val);
            free(curr);
            m->size--;
            return;
        }
        prev = curr;
        curr = curr->next;
    }
}

// ── Array Implementation ─────────────────────────────────────
RcArray* rc_array_new(void) {
    RcArray* a = malloc(sizeof(RcArray));
    a->ref_count = 1;
    a->length = 0;
    a->capacity = 8;
    a->data = malloc(a->capacity * sizeof(Value));
    return a;
}

void rc_array_push(RcArray* a, Value v) {
    if (a->length >= a->capacity) {
        a->capacity *= 2;
        a->data = realloc(a->data, a->capacity * sizeof(Value));
    }
    a->data[a->length++] = v;
    retain_value(v);
}

static PyroFaultHandler g_pyro_fault_handler = NULL;
static PyroRunHook g_run_hook = NULL;

void pyro_set_fault_handler(PyroFaultHandler fn) {
    g_pyro_fault_handler = fn;
}

void pyro_set_run_hook(PyroRunHook fn) {
    g_run_hook = fn;
}

void pyro_fault(const char* msg) {
    if (g_pyro_fault_handler) g_pyro_fault_handler(msg);
    fatal(msg);
}

Value rc_array_get(RcArray* a, int64_t idx) {
    if (idx < 0 || idx >= a->length) {
        char err[128];
        sprintf(err, "[Cryo Security] IndexError: index %lld out of bounds (len=%lld)", (long long)idx, (long long)a->length);
        pyro_fault(err);
        return val_null();
    }
    return a->data[idx];
}

void rc_array_set(RcArray* a, int64_t idx, Value v) {
    if (idx < 0 || idx >= a->length) {
        char err[128];
        sprintf(err, "[Cryo Security] IndexError: index %lld out of bounds", (long long)idx);
        pyro_fault(err);
        return;
    }
    release_value(a->data[idx]);
    a->data[idx] = v;
    retain_value(v);
}

// ── String Formatting and Matching ────────────────────────────
typedef struct {
    char* key_str;
    Value key;
    Value val;
} MapPair;

int compare_map_pairs(const void* a, const void* b) {
    return strcmp(((MapPair*)a)->key_str, ((MapPair*)b)->key_str);
}

char* value_to_string(Value v) {
    char buf[128];
    if (v.kind == VAL_NULL) {
        return strdup("null");
    } else if (v.kind == VAL_BOOL) {
        return strdup(v.as.b ? "true" : "false");
    } else if (v.kind == VAL_INT) {
        sprintf(buf, "%lld", (long long)v.as.i);
        return strdup(buf);
    } else if (v.kind == VAL_FLOAT) {
        if (isinf(v.as.f)) {
            return strdup(v.as.f > 0 ? "+Inf" : "-Inf");
        } else if (isnan(v.as.f)) {
            return strdup("NaN");
        }
        sprintf(buf, "%.14g", v.as.f);
        return strdup(buf);
    } else if (v.kind == VAL_STR) {
        return strdup(v.as.str ? v.as.str->chars : "");
    } else if (v.kind == VAL_FUNC) {
        sprintf(buf, "<fn#%d>", (int)v.fnidx);
        return strdup(buf);
    } else if (v.kind == VAL_ARRAY) {
        size_t capacity = 1004;
        size_t length = 1;
        char* result = malloc(capacity);
        result[0] = '[';
        result[1] = '\0';
        if (v.as.arr) {
            for (int64_t i = 0; i < v.as.arr->length; i++) {
                if (i > 0) {
                    if (length + 3 >= capacity) {
                        capacity *= 2;
                        result = realloc(result, capacity);
                    }
                    strcat(result, ", ");
                    length += 2;
                }
                char* elem_str = value_to_string(v.as.arr->data[i]);
                size_t elem_len = strlen(elem_str);
                if (length + elem_len + 2 >= capacity) {
                    capacity = (capacity + elem_len) * 2;
                    result = realloc(result, capacity);
                }
                strcat(result, elem_str);
                length += elem_len;
                free(elem_str);
            }
        }
        result[length] = ']';
        result[length+1] = '\0';
        return result;
    } else if (v.kind == VAL_MAP) {
        if (!v.as.map || v.as.map->size == 0) {
            return strdup("{}");
        }
        int64_t count = 0;
        MapPair* pairs = malloc(sizeof(MapPair) * v.as.map->size);
        for (int64_t i = 0; i < v.as.map->capacity; i++) {
            MapNode* curr = v.as.map->buckets[i];
            while (curr) {
                pairs[count].key = curr->key;
                pairs[count].val = curr->val;
                pairs[count].key_str = value_to_string(curr->key);
                count++;
                curr = curr->next;
            }
        }
        qsort(pairs, count, sizeof(MapPair), compare_map_pairs);
        
        size_t capacity = 1004;
        size_t length = 1;
        char* result = malloc(capacity);
        result[0] = '{';
        result[1] = '\0';
        for (int64_t i = 0; i < count; i++) {
            if (i > 0) {
                if (length + 3 >= capacity) {
                    capacity *= 2;
                    result = realloc(result, capacity);
                }
                strcat(result, ", ");
                length += 2;
            }
            char* val_str = value_to_string(pairs[i].val);
            size_t klen = strlen(pairs[i].key_str);
            size_t vlen = strlen(val_str);
            if (length + klen + vlen + 5 >= capacity) {
                capacity = (capacity + klen + vlen) * 2;
                result = realloc(result, capacity);
            }
            strcat(result, pairs[i].key_str);
            strcat(result, ": ");
            strcat(result, val_str);
            length += klen + 2 + vlen;
            free(val_str);
            free(pairs[i].key_str);
        }
        free(pairs);
        result[length] = '}';
        result[length+1] = '\0';
        return result;
    }
    return strdup("");
}

bool value_eq(Value a, Value b) {
    if (a.kind == VAL_NULL || b.kind == VAL_NULL) {
        return a.kind == VAL_NULL && b.kind == VAL_NULL;
    }
    if (a.kind == VAL_STR || b.kind == VAL_STR) {
        char* sa = value_to_string(a);
        char* sb = value_to_string(b);
        bool eq = (strcmp(sa, sb) == 0);
        free(sa); free(sb);
        return eq;
    }
    if (a.kind == VAL_FLOAT || b.kind == VAL_FLOAT) {
        double fa = (a.kind == VAL_FLOAT) ? a.as.f : (double)a.as.i;
        double fb = (b.kind == VAL_FLOAT) ? b.as.f : (double)b.as.i;
        return fa == fb;
    }
    if (a.kind == VAL_BOOL || b.kind == VAL_BOOL) {
        bool ba = (a.kind == VAL_BOOL) ? a.as.b : (a.kind == VAL_INT ? a.as.i != 0 : false);
        bool bb = (b.kind == VAL_BOOL) ? b.as.b : (a.kind == VAL_INT ? b.as.i != 0 : false);
        return ba == bb;
    }
    if (a.kind != b.kind) return false;
    if (a.kind == VAL_INT) return a.as.i == b.as.i;
    if (a.kind == VAL_ARRAY) return a.as.arr == b.as.arr;
    if (a.kind == VAL_MAP) return a.as.map == b.as.map;
    if (a.kind == VAL_FUNC) return a.fnidx == b.fnidx && a.as.arr == b.as.arr;
    return false;
}

bool value_truthy(Value v) {
    switch (v.kind) {
        case VAL_BOOL: return v.as.b;
        case VAL_INT: return v.as.i != 0;
        case VAL_FLOAT: return v.as.f != 0.0;
        case VAL_STR: return v.as.str && v.as.str->length > 0;
        case VAL_ARRAY: return v.as.arr && v.as.arr->length > 0;
        case VAL_MAP: return v.as.map && v.as.map->size > 0;
        case VAL_FUNC: return true;
        default: return false;
    }
}

double value_as_float(Value v) {
    if (v.kind == VAL_FLOAT) return v.as.f;
    return (double)v.as.i;
}

static inline int64_t pyro_utf8_step(const char* s, int64_t len, int64_t pos) {
    unsigned char c = (unsigned char)s[pos];
    if (c < 0x80) return 1;
    int64_t n = 1;
    if      ((c & 0xE0) == 0xC0) n = 2;
    else if ((c & 0xF0) == 0xE0) n = 3;
    else if ((c & 0xF8) == 0xF0) n = 4;
    if (pos + n > len) n = 1;
    return n;
}

static int64_t pyro_utf8_char_len(const char* s, int64_t len) {
    int64_t count = 0;
    for (int64_t i = 0; i < len; ) {
        i += pyro_utf8_step(s, len, i);
        count++;
    }
    return count;
}

static bool pyro_utf8_char_at(const char* s, int64_t len, int64_t idx, int64_t* out_pos, int64_t* out_sz) {
    if (idx < 0) return false;
    if (idx < len) {
        bool ascii = true;
        for (int64_t j = 0; j <= idx; j++) {
            if ((unsigned char)s[j] >= 0x80) { ascii = false; break; }
        }
        if (ascii) { *out_pos = idx; *out_sz = 1; return true; }
    }
    int64_t ci = 0;
    for (int64_t bp = 0; bp < len; ) {
        int64_t sz = pyro_utf8_step(s, len, bp);
        if (ci == idx) { *out_pos = bp; *out_sz = sz; return true; }
        bp += sz;
        ci++;
    }
    return false;
}

static void pyro_utf8_substr_bounds(const char* s, int64_t len, int64_t start, int64_t n, int64_t* out_bs, int64_t* out_be) {
    if (start < 0) start = 0;
    if (n == 0) { *out_bs = 0; *out_be = 0; return; }
    int64_t bs = len, be = len, ci = 0, taken = 0;
    bool started = false;
    for (int64_t bp = 0; bp < len; ) {
        if (!started && ci == start) { bs = bp; started = true; if (n < 0) { be = len; break; } }
        if (started && n > 0) {
            if (taken == n) { be = bp; break; }
            taken++;
        }
        bp += pyro_utf8_step(s, len, bp);
        ci++;
    }
    if (!started || bs >= be) { *out_bs = 0; *out_be = 0; return; }
    *out_bs = bs; *out_be = be;
}

int64_t value_length(Value v) {
    if (v.kind == VAL_STR && v.as.str) return pyro_utf8_char_len(v.as.str->chars, v.as.str->length);
    if (v.kind == VAL_ARRAY && v.as.arr) return v.as.arr->length;
    if (v.kind == VAL_MAP && v.as.map) return v.as.map->size;
    return 0;
}

Value index_get(Value cont, Value key) {
    if (cont.kind == VAL_ARRAY) {
        int64_t idx = key.as.i;
        // rc_array_get borrows; callers of index_get own (and release) the
        // result, so retain here exactly as the map branch below does.
        // Without this the element is freed while still in the array.
        Value res = rc_array_get(cont.as.arr, idx);
        retain_value(res);
        return res;
    }
    if (cont.kind == VAL_MAP) {
        Value res = rc_map_get(cont.as.map, key);
        retain_value(res);
        return res;
    }
    if (cont.kind == VAL_STR) {
        int64_t idx = key.as.i;
        int64_t bp = 0, sz = 0;
        if (!pyro_utf8_char_at(cont.as.str->chars, cont.as.str->length, idx, &bp, &sz)) {
            pyro_fault("[Cryo Security] IndexError: string index out of bounds");
            return val_null();
        }
        return val_str(cont.as.str->chars + bp, sz);
    }
    fatal("indexing a non-indexable value");
    return val_null();
}

void index_set(Value cont, Value key, Value val) {
    if (cont.kind == VAL_ARRAY) {
        int64_t idx = key.as.i;
        rc_array_set(cont.as.arr, idx, val);
        return;
    }
    if (cont.kind == VAL_MAP) {
        rc_map_set(cont.as.map, key, val);
        return;
    }
    fatal("indexed assignment on a non-indexable value");
}

// ── Bytecode Reader Helpers ──────────────────────────────────
uint16_t read_u16(const uint8_t* data, int* pos) {
    uint16_t v = (uint16_t)data[*pos] | ((uint16_t)data[*pos + 1] << 8);
    *pos += 2;
    return v;
}

int16_t read_i16(const uint8_t* data, int* pos) {
    return (int16_t)read_u16(data, pos);
}

uint32_t read_u32(const uint8_t* data, int* pos) {
    uint32_t v = (uint32_t)data[*pos] |
                 ((uint32_t)data[*pos + 1] << 8) |
                 ((uint32_t)data[*pos + 2] << 16) |
                 ((uint32_t)data[*pos + 3] << 24);
    *pos += 4;
    return v;
}

int32_t read_i32(const uint8_t* data, int* pos) {
    return (int32_t)read_u32(data, pos);
}

uint64_t read_u64(const uint8_t* data, int* pos) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v |= ((uint64_t)data[*pos + i] << (i * 8));
    }
    *pos += 8;
    return v;
}

void xor_decode(uint8_t* code, uint32_t len) {
    uint8_t k = 0x5A;
    for (uint32_t i = 0; i < len; i++) {
        uint8_t enc = code[i];
        uint8_t dec = enc ^ k;
        code[i] = dec;
        k = (k * 31 + 7 + dec) & 0xFF;
    }
}

// ── Builtin JSON and HTTP Helpers ─────────────────────────────
char* escape_json_string(const char* s) {
    size_t len = strlen(s);
    char* res = malloc(len * 2 + 3);
    size_t pos = 0;
    res[pos++] = '"';
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (c == '"') {
            res[pos++] = '\\'; res[pos++] = '"';
        } else if (c == '\\') {
            res[pos++] = '\\'; res[pos++] = '\\';
        } else if (c == '\n') {
            res[pos++] = '\\'; res[pos++] = 'n';
        } else if (c == '\r') {
            res[pos++] = '\\'; res[pos++] = 'r';
        } else if (c == '\t') {
            res[pos++] = '\\'; res[pos++] = 't';
        } else {
            res[pos++] = c;
        }
    }
    res[pos++] = '"';
    res[pos] = '\0';
    return res;
}

char* value_to_json(Value v) {
    char buf[128];
    if (v.kind == VAL_NULL) {
        return strdup("null");
    } else if (v.kind == VAL_BOOL) {
        return strdup(v.as.b ? "true" : "false");
    } else if (v.kind == VAL_INT) {
        sprintf(buf, "%lld", (long long)v.as.i);
        return strdup(buf);
    } else if (v.kind == VAL_FLOAT) {
        sprintf(buf, "%.14g", v.as.f);
        return strdup(buf);
    } else if (v.kind == VAL_STR) {
        return escape_json_string(v.as.str ? v.as.str->chars : "");
    } else if (v.kind == VAL_ARRAY) {
        size_t capacity = 1004;
        size_t length = 1;
        char* result = malloc(capacity);
        result[0] = '[';
        result[1] = '\0';
        if (v.as.arr) {
            for (int64_t i = 0; i < v.as.arr->length; i++) {
                if (i > 0) {
                    if (length + 3 >= capacity) {
                        capacity *= 2;
                        result = realloc(result, capacity);
                    }
                    strcat(result, ",");
                    length += 1;
                }
                char* elem_str = value_to_json(v.as.arr->data[i]);
                size_t elem_len = strlen(elem_str);
                if (length + elem_len + 2 >= capacity) {
                    capacity = (capacity + elem_len) * 2;
                    result = realloc(result, capacity);
                }
                strcat(result, elem_str);
                length += elem_len;
                free(elem_str);
            }
        }
        result[length] = ']';
        result[length+1] = '\0';
        return result;
    } else if (v.kind == VAL_MAP) {
        if (!v.as.map || v.as.map->size == 0) {
            return strdup("{}");
        }
        int64_t count = 0;
        MapPair* pairs = malloc(sizeof(MapPair) * v.as.map->size);
        for (int64_t i = 0; i < v.as.map->capacity; i++) {
            MapNode* curr = v.as.map->buckets[i];
            while (curr) {
                pairs[count].key = curr->key;
                pairs[count].val = curr->val;
                pairs[count].key_str = value_to_string(curr->key);
                count++;
                curr = curr->next;
            }
        }
        qsort(pairs, count, sizeof(MapPair), compare_map_pairs);
        
        size_t capacity = 1004;
        size_t length = 1;
        char* result = malloc(capacity);
        result[0] = '{';
        result[1] = '\0';
        for (int64_t i = 0; i < count; i++) {
            if (i > 0) {
                if (length + 3 >= capacity) {
                    capacity *= 2;
                    result = realloc(result, capacity);
                }
                strcat(result, ",");
                length += 1;
            }
            char* escaped_k = escape_json_string(pairs[i].key_str);
            char* val_str = value_to_json(pairs[i].val);
            size_t klen = strlen(escaped_k);
            size_t vlen = strlen(val_str);
            if (length + klen + vlen + 5 >= capacity) {
                capacity = (capacity + klen + vlen) * 2;
                result = realloc(result, capacity);
            }
            strcat(result, escaped_k);
            strcat(result, ":");
            strcat(result, val_str);
            length += klen + 1 + vlen;
            free(escaped_k);
            free(val_str);
            free(pairs[i].key_str);
        }
        free(pairs);
        result[length] = '}';
        result[length+1] = '\0';
        return result;
    }
    return strdup("null");
}

void skip_whitespace(const char** p) {
    while (**p && isspace((unsigned char)**p)) (*p)++;
}

Value parse_json_value(const char** p);

Value parse_json_string(const char** p) {
    (*p)++; // skip "
    size_t capacity = 32;
    size_t length = 0;
    char* buf = malloc(capacity);
    while (**p && **p != '"') {
        char c = **p;
        if (c == '\\') {
            (*p)++;
            char ec = **p;
            if (ec == 'n') c = '\n';
            else if (ec == 'r') c = '\r';
            else if (ec == 't') c = '\t';
            else if (ec == 'b') c = '\b';
            else if (ec == 'f') c = '\f';
            else if (ec == 'u') {
                unsigned int cp = 0; int ok = 1;
                for (int k = 1; k <= 4; k++) {
                    char hc = (*p)[k];
                    int hv = (hc >= '0' && hc <= '9') ? (hc - '0') : (hc >= 'a' && hc <= 'f') ? (hc - 'a' + 10) : (hc >= 'A' && hc <= 'F') ? (hc - 'A' + 10) : -1;
                    if (hv < 0) { ok = 0; break; }
                    cp = (cp << 4) | (unsigned int)hv;
                }
                if (ok) {
                    *p += 4;
                    if (cp >= 0xD800 && cp <= 0xDBFF && (*p)[1] == '\\' && (*p)[2] == 'u') {
                        unsigned int lo = 0; int ok2 = 1;
                        for (int k = 3; k <= 6; k++) {
                            char hc = (*p)[k];
                            int hv = (hc >= '0' && hc <= '9') ? (hc - '0') : (hc >= 'a' && hc <= 'f') ? (hc - 'a' + 10) : (hc >= 'A' && hc <= 'F') ? (hc - 'A' + 10) : -1;
                            if (hv < 0) { ok2 = 0; break; }
                            lo = (lo << 4) | (unsigned int)hv;
                        }
                        if (ok2 && lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                            *p += 6;
                        }
                    }
                    if (length + 5 >= capacity) { capacity = (capacity + 8) * 2; buf = realloc(buf, capacity); }
                    if (cp < 0x80) { buf[length++] = (char)cp; }
                    else if (cp < 0x800) { buf[length++] = (char)(0xC0 | (cp >> 6)); buf[length++] = (char)(0x80 | (cp & 0x3F)); }
                    else if (cp < 0x10000) { buf[length++] = (char)(0xE0 | (cp >> 12)); buf[length++] = (char)(0x80 | ((cp >> 6) & 0x3F)); buf[length++] = (char)(0x80 | (cp & 0x3F)); }
                    else { buf[length++] = (char)(0xF0 | (cp >> 18)); buf[length++] = (char)(0x80 | ((cp >> 12) & 0x3F)); buf[length++] = (char)(0x80 | ((cp >> 6) & 0x3F)); buf[length++] = (char)(0x80 | (cp & 0x3F)); }
                    (*p)++; continue;
                }
            }
            else if (ec == '"' || ec == '\\' || ec == '/') c = ec;
        }
        if (length + 1 >= capacity) {
            capacity *= 2;
            buf = realloc(buf, capacity);
        }
        buf[length++] = c;
        (*p)++;
    }
    if (**p == '"') (*p)++;
    buf[length] = '\0';
    Value v = val_str(buf, length);
    free(buf);
    return v;
}

Value parse_json_number(const char** p) {
    const char* start = *p;
    bool is_float = false;
    while (**p && ((**p >= '0' && **p <= '9') || **p == '-' || **p == '+' || **p == '.' || **p == 'e' || **p == 'E')) {
        if (**p == '.' || **p == 'e' || **p == 'E') is_float = true;
        (*p)++;
    }
    char* end;
    if (is_float) {
        double f = strtod(start, &end);
        return val_float(f);
    } else {
        long long i = strtoll(start, &end, 10);
        return val_int((int64_t)i);
    }
}

Value parse_json_array(const char** p) {
    (*p)++; // skip [
    RcArray* arr = rc_array_new();
    skip_whitespace(p);
    if (**p == ']') {
        (*p)++;
        return val_array(arr);
    }
    while (1) {
        Value val = parse_json_value(p);
        rc_array_push(arr, val);
        release_value(val);
        skip_whitespace(p);
        if (**p == ',') {
            (*p)++;
            skip_whitespace(p);
        } else if (**p == ']') {
            (*p)++;
            break;
        } else {
            break;
        }
    }
    return val_array(arr);
}

Value parse_json_object(const char** p) {
    (*p)++; // skip {
    RcMap* map = rc_map_new();
    skip_whitespace(p);
    if (**p == '}') {
        (*p)++;
        return val_map(map);
    }
    while (1) {
        skip_whitespace(p);
        if (**p != '"') break;
        Value key = parse_json_string(p);
        skip_whitespace(p);
        if (**p == ':') {
            (*p)++;
        }
        Value val = parse_json_value(p);
        rc_map_set(map, key, val);
        release_value(key);
        release_value(val);
        skip_whitespace(p);
        if (**p == ',') {
            (*p)++;
            skip_whitespace(p);
        } else if (**p == '}') {
            (*p)++;
            break;
        } else {
            break;
        }
    }
    return val_map(map);
}

Value parse_json_value(const char** p) {
    skip_whitespace(p);
    if (**p == '"') {
        return parse_json_string(p);
    } else if (**p == '[') {
        return parse_json_array(p);
    } else if (**p == '{') {
        return parse_json_object(p);
    } else if (strncmp(*p, "true", 4) == 0) {
        *p += 4;
        return val_bool(true);
    } else if (strncmp(*p, "false", 5) == 0) {
        *p += 5;
        return val_bool(false);
    } else if (strncmp(*p, "null", 4) == 0) {
        *p += 4;
        return val_null();
    } else {
        return parse_json_number(p);
    }
}

// ── Minimal static HTTP server (backs http_serve) ────────────
// Single-threaded HTTP/1.1, one connection at a time: enough to serve a demo
// (page + .wasm) and to keep the C VM at parity with the Go VM's http_serve.
#ifdef _WIN32
#include <winsock2.h>
typedef SOCKET pyro_sock;
typedef int pyro_socklen;
#define PYRO_BADSOCK  INVALID_SOCKET
#define pyro_closesock closesocket
#else
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
typedef int pyro_sock;
typedef socklen_t pyro_socklen;
#define PYRO_BADSOCK  (-1)
#define pyro_closesock close
#endif
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0   // Windows has no SIGPIPE; macOS uses SO_NOSIGPIPE
#endif

// ── socket I/O with deadlines (ESCOPO L-09 / L-18) ──────────
// Every HTTP socket — the server's accepted connection and the client's
// outgoing one — is non-blocking and driven through select() against an
// ABSOLUTE deadline. A per-call SO_RCVTIMEO would reset on every byte, so a
// client trickling one byte every few seconds could still hold the sequential
// server forever; a deadline bounds the whole request instead. Mirrors the
// SetDeadline calls in main.go.
//
//   PYRO_HTTP_TIMEOUT_MS         server: read a request / write a response (10000)
//   PYRO_HTTP_CLIENT_TIMEOUT_MS  http_get/http_post, whole exchange (15000)
#define PYRO_HTTP_SERVER_TIMEOUT_MS 10000
#define PYRO_HTTP_CLIENT_TIMEOUT_MS 15000
#define PYRO_HTTP_MAX_BODY (64L * 1024 * 1024)   // request bodies above this are refused

static int64_t http_env_ms(const char* name, int64_t dflt) {
    const char* s = getenv(name);
    if (!s || !*s) return dflt;
    char* end = NULL;
    long long v = strtoll(s, &end, 10);
    if (!end || *end || v <= 0) return dflt;
    return (int64_t)v;
}

// Monotonic milliseconds: deadlines must not jump with the wall clock.
static int64_t http_clock_ms(void) {
#ifdef _WIN32
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (int64_t)((c.QuadPart / f.QuadPart) * 1000 +
                     (c.QuadPart % f.QuadPart) * 1000 / f.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)ts.tv_nsec / 1000000;
#endif
}

static int http_wsa_ready(void) {
#ifdef _WIN32
    static int done = 0;
    if (!done) {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 0;
        done = 1;
    }
#endif
    return 1;
}

static void sock_set_nonblocking(pyro_sock s) {
#ifdef _WIN32
    u_long on = 1;
    ioctlsocket(s, FIONBIO, &on);
#else
    int fl = fcntl(s, F_GETFL, 0);
    if (fl >= 0) fcntl(s, F_SETFL, fl | O_NONBLOCK);
#endif
}

static int sock_would_block(void) {
#ifdef _WIN32
    int e = WSAGetLastError();
    return e == WSAEWOULDBLOCK || e == WSAEINTR;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
#endif
}

// Waits until `s` is readable (or writable) or the deadline passes.
// 1 = ready, 0 = timed out or failed. `exc` also wakes on the exception set,
// which is where Windows reports a failed non-blocking connect().
static int sock_wait(pyro_sock s, int for_write, int exc, int64_t deadline) {
    for (;;) {
        int64_t left = deadline - http_clock_ms();
        if (left <= 0) return 0;
        fd_set rs, ws, es;
        FD_ZERO(&rs); FD_ZERO(&ws); FD_ZERO(&es);
        FD_SET(s, for_write ? &ws : &rs);
        if (exc) FD_SET(s, &es);
        struct timeval tv;
        tv.tv_sec  = (long)(left / 1000);
        tv.tv_usec = (long)((left % 1000) * 1000);
        int r = select((int)s + 1, for_write ? NULL : &rs, for_write ? &ws : NULL,
                       exc ? &es : NULL, &tv);
        if (r > 0) return 1;
        if (r == 0) return 0;
#ifndef _WIN32
        if (errno == EINTR) continue;
#endif
        return 0;
    }
}

// recv against a deadline: >0 bytes read, 0 orderly close, -1 error/timeout.
static int sock_recv(pyro_sock s, char* buf, int n, int64_t deadline) {
    for (;;) {
        int got = (int)recv(s, buf, n, 0);
        if (got >= 0) return got;
        if (!sock_would_block() || !sock_wait(s, 0, 0, deadline)) return -1;
    }
}

// send all of buf against a deadline. 1 = everything sent.
static int sock_send_all(pyro_sock s, const char* buf, size_t n, int64_t deadline) {
    while (n > 0) {
        int chunk = n > (1u << 30) ? (1 << 30) : (int)n;
        int put = (int)send(s, buf, chunk, MSG_NOSIGNAL);
        if (put > 0) { buf += put; n -= (size_t)put; continue; }
        if (put < 0 && sock_would_block() && sock_wait(s, 1, 0, deadline)) continue;
        return 0;
    }
    return 1;
}

// ── HTTP client (backs http_get / http_post) ────────────────
// Replaces the old `curl` + popen client, which built a shell command with
// sprintf into a 1–2 KB buffer (overflow on a long URL), interpolated the URL
// into that command line (injection), spilled the POST body to a file in the
// current directory, sent it with -d (which strips newlines) and had no
// timeout. http:// is now spoken natively over a socket; https:// still goes
// through curl, but as an argv vector with no shell, the body on stdin
// (--data-binary @-) and -m bounding it. No TLS stack ships with the runtime,
// and curl.exe is part of Windows 10 1803+.
//
// Contract, identical to the Go VM: the response body whatever the status,
// "" on any failure (bad URL, refused, timeout, malformed response). POST
// sends Content-Type: application/json. Up to 10 redirects are followed;
// 301/302/303 turn a POST into a GET, 307/308 resend it.
typedef struct { char* p; size_t n, cap; } HBuf;

static int hbuf_add(HBuf* b, const char* s, size_t n) {
    if (b->n + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 1024;
        while (b->n + n + 1 > cap) cap *= 2;
        char* g = (char*)realloc(b->p, cap);
        if (!g) return 0;
        b->p = g; b->cap = cap;
    }
    if (n) memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = '\0';
    return 1;
}
static int hbuf_str(HBuf* b, const char* s) { return hbuf_add(b, s, strlen(s)); }

static int http_prefix_ci(const char* s, const char* prefix) {
    for (; *prefix; s++, prefix++)
        if (tolower((unsigned char)*s) != *prefix) return 0;
    return 1;
}

typedef struct { int https; char host[256]; int port; char* target; } HUrl;

// Splits an absolute http(s) URL. Refuses control characters (as Go's
// url.Parse does), userinfo and IPv6 literals; percent-encodes the bytes that
// cannot appear raw in a request line. Returns 0 on a URL it will not send.
static int http_parse_url(const char* url, HUrl* u) {
    memset(u, 0, sizeof(*u));
    for (const unsigned char* c = (const unsigned char*)url; *c; c++)
        if (*c < 0x20 || *c == 0x7f) return 0;
    const char* p;
    if (http_prefix_ci(url, "http://"))       { p = url + 7; u->port = 80; }
    else if (http_prefix_ci(url, "https://")) { p = url + 8; u->port = 443; u->https = 1; }
    else return 0;
    size_t alen = strcspn(p, "/?#");
    const char* colon = (const char*)memchr(p, ':', alen);
    size_t hlen = colon ? (size_t)(colon - p) : alen;
    if (hlen == 0 || hlen >= sizeof(u->host)) return 0;
    for (size_t i = 0; i < hlen; i++) {
        char ch = p[i];
        if (!isalnum((unsigned char)ch) && ch != '.' && ch != '-' && ch != '_') return 0;
    }
    memcpy(u->host, p, hlen);
    u->host[hlen] = '\0';
    if (colon) {
        const char* d = colon + 1;
        long port = 0;
        if (d == p + alen) return 0;
        for (; d < p + alen; d++) {
            if (!isdigit((unsigned char)*d)) return 0;
            port = port * 10 + (*d - '0');
            if (port > 65535) return 0;
        }
        if (port == 0) return 0;
        u->port = (int)port;
    }
    const char* rest = p + alen;
    size_t rlen = strcspn(rest, "#");                // the fragment is never sent
    HBuf t = {0};
    if (rlen == 0 || rest[0] == '?') hbuf_add(&t, "/", 1);
    for (size_t i = 0; i < rlen; i++) {
        unsigned char ch = (unsigned char)rest[i];
        if (ch == ' ' || ch == '"' || ch == '<' || ch == '>' || ch >= 0x80) {
            char esc[4];
            snprintf(esc, sizeof(esc), "%%%02X", ch);
            hbuf_add(&t, esc, 3);
        } else {
            hbuf_add(&t, (const char*)&ch, 1);
        }
    }
    if (!t.p) return 0;
    u->target = t.p;
    return 1;
}

static pyro_sock http_dial(const char* host, int port, int64_t deadline) {
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    unsigned long ip = inet_addr(host);
    if (ip == INADDR_NONE) {
        if (strcmp(host, "localhost") == 0) {
            ip = htonl(INADDR_LOOPBACK);
        } else {
            // Name lookup itself is not bounded by the deadline (gethostbyname
            // has no timeout); plugins are addressed by IP or localhost.
            struct hostent* he = gethostbyname(host);
            if (!he || he->h_addrtype != AF_INET || !he->h_addr_list[0]) return PYRO_BADSOCK;
            memcpy(&ip, he->h_addr_list[0], 4);
        }
    }
    addr.sin_addr.s_addr = (unsigned int)ip;
    pyro_sock s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == PYRO_BADSOCK) return PYRO_BADSOCK;
    sock_set_nonblocking(s);
    if (connect(s, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
#ifdef _WIN32
        int pending = WSAGetLastError() == WSAEWOULDBLOCK;
#else
        int pending = errno == EINPROGRESS || errno == EINTR;
#endif
        int err = 0;
        pyro_socklen elen = sizeof(err);
        if (!pending || !sock_wait(s, 1, 1, deadline) ||
            getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&err, &elen) != 0 || err != 0) {
            pyro_closesock(s);
            return PYRO_BADSOCK;
        }
    }
    return s;
}

static const char* http_find_crlf(const char* p, const char* end) {
    for (; p + 1 < end; p++)
        if (p[0] == '\r' && p[1] == '\n') return p;
    return NULL;
}

// Decodes a chunked body. 1 = complete, 0 = needs more bytes, -1 = malformed.
static int http_dechunk(const char* p, size_t n, HBuf* out) {
    const char* end = p + n;
    const char* c = p;
    out->n = 0;
    if (out->p) out->p[0] = '\0';
    for (;;) {
        const char* eol = http_find_crlf(c, end);
        if (!eol) return 0;
        size_t sz = 0;
        int digits = 0;
        for (const char* d = c; d < eol && isxdigit((unsigned char)*d); d++, digits++) {
            if (sz > ((size_t)-1 >> 5)) return -1;      // would overflow size_t
            sz = sz * 16 + (size_t)(isdigit((unsigned char)*d) ? *d - '0'
                                    : tolower((unsigned char)*d) - 'a' + 10);
        }
        if (!digits) return -1;
        c = eol + 2;
        if (sz == 0) {                                // trailers, then a blank line
            for (;;) {
                const char* t = http_find_crlf(c, end);
                if (!t) return 0;
                if (t == c) return 1;
                c = t + 2;
            }
        }
        if ((size_t)(end - c) < sz + 2) return 0;
        if (!hbuf_add(out, c, sz)) return -1;
        c += sz;
        if (c[0] != '\r' || c[1] != '\n') return -1;
        c += 2;
    }
}

// One request/response exchange over a fresh connection. Returns 1 with
// *status, the decoded body and (for a redirect) a malloc'd *location; 0 on
// any failure, timeout included.
static int http_exchange(const HUrl* u, const char* method, const char* body, size_t blen,
                         int64_t deadline, int* status, HBuf* out, char** location) {
    *location = NULL;
    pyro_sock s = http_dial(u->host, u->port, deadline);
    if (s == PYRO_BADSOCK) return 0;

    HBuf req = {0};
    char line[384];
    hbuf_str(&req, method); hbuf_add(&req, " ", 1);
    hbuf_str(&req, u->target);
    if (u->port == 80) snprintf(line, sizeof(line), " HTTP/1.1\r\nHost: %s\r\n", u->host);
    else snprintf(line, sizeof(line), " HTTP/1.1\r\nHost: %s:%d\r\n", u->host, u->port);
    hbuf_str(&req, line);
    hbuf_str(&req, "User-Agent: pyro-runtime\r\nConnection: close\r\n");
    if (body) {
        snprintf(line, sizeof(line),
                 "Content-Type: application/json\r\nContent-Length: %lu\r\n", (unsigned long)blen);
        hbuf_str(&req, line);
    }
    hbuf_add(&req, "\r\n", 2);
    int ok = req.p && sock_send_all(s, req.p, req.n, deadline) &&
             (!body || sock_send_all(s, body, blen, deadline));
    free(req.p);
    if (!ok) { pyro_closesock(s); return 0; }

    HBuf resp = {0};
    size_t hdr_end = 0;
    long long clen = -1;
    int chunked = 0, no_body = 0, done = 0, eof = 0;
    char chunk[16384];
    while (!done) {
        int got = sock_recv(s, chunk, (int)sizeof(chunk), deadline);
        if (got < 0) break;
        if (got == 0) eof = 1;
        else if (!hbuf_add(&resp, chunk, (size_t)got)) break;

        while (!hdr_end && resp.p) {
            const char* he = strstr(resp.p, "\r\n\r\n");
            if (!he) break;
            size_t hend = (size_t)(he - resp.p) + 4;
            int st = 0;
            if (strncmp(resp.p, "HTTP/", 5) != 0) { eof = 1; got = -1; break; }
            const char* sp = strchr(resp.p, ' ');
            if (sp && sp < he) st = atoi(sp + 1);
            if (st < 100 || st > 999) { eof = 1; got = -1; break; }
            if (st >= 100 && st < 200) {             // interim response: drop it
                memmove(resp.p, resp.p + hend, resp.n - hend + 1);
                resp.n -= hend;
                continue;
            }
            *status = st;
            hdr_end = hend;
            no_body = (st == 204 || st == 304);
            for (const char* h = strstr(resp.p, "\r\n") + 2; h < he; ) {
                const char* eol = strstr(h, "\r\n");
                const char* colon = (const char*)memchr(h, ':', (size_t)(eol - h));
                if (colon) {
                    const char* v = colon + 1;
                    while (*v == ' ' || *v == '\t') v++;
                    size_t nlen = (size_t)(colon - h), vlen = (size_t)(eol - v);
                    if (nlen == 14 && http_prefix_ci(h, "content-length"))
                        clen = strtoll(v, NULL, 10);
                    else if (nlen == 17 && http_prefix_ci(h, "transfer-encoding")) {
                        for (size_t i = 0; i + 7 <= vlen; i++)
                            if (http_prefix_ci(v + i, "chunked")) chunked = 1;
                    } else if (nlen == 8 && http_prefix_ci(h, "location")) {
                        free(*location);
                        *location = (char*)malloc(vlen + 1);
                        if (*location) { memcpy(*location, v, vlen); (*location)[vlen] = '\0'; }
                    }
                }
                h = eol + 2;
            }
        }
        if (got < 0) break;
        if (resp.n > ((size_t)1 << 20) && !hdr_end) break;   // 1 MB of headers: give up
        if (hdr_end) {
            const char* b = resp.p + hdr_end;
            size_t have = resp.n - hdr_end;
            if (no_body) {
                done = 1;
            } else if (chunked) {
                // Re-decoding on every read would be quadratic: only try once
                // the terminating chunk can be there, or the peer has closed.
                if (eof || (have >= 5 && memcmp(b + have - 5, "0\r\n\r\n", 5) == 0)) {
                    int r = http_dechunk(b, have, out);
                    if (r == 1) done = 1;
                    else if (r < 0 || eof) break;
                }
            } else if (clen >= 0) {
                if ((long long)have >= clen) { hbuf_add(out, b, (size_t)clen); done = 1; }
                else if (eof) break;
            } else if (eof) {
                hbuf_add(out, b, have);
                done = 1;
            }
        }
        if (eof && !done) break;
    }
    pyro_closesock(s);
    free(resp.p);
    if (!done) { free(*location); *location = NULL; return 0; }
    if (!out->p) hbuf_add(out, "", 0);
    return out->p != NULL;
}

// Resolves a Location header against the URL it came from. Caller frees.
static char* http_resolve_location(const HUrl* u, const char* loc) {
    HBuf r = {0};
    if (http_prefix_ci(loc, "http://") || http_prefix_ci(loc, "https://")) {
        hbuf_str(&r, loc);
        return r.p;
    }
    hbuf_str(&r, u->https ? "https:" : "http:");
    if (loc[0] == '/' && loc[1] == '/') { hbuf_str(&r, loc); return r.p; }
    char hp[300];
    if (u->port == (u->https ? 443 : 80)) snprintf(hp, sizeof(hp), "//%s", u->host);
    else snprintf(hp, sizeof(hp), "//%s:%d", u->host, u->port);
    hbuf_str(&r, hp);
    if (loc[0] == '/') { hbuf_str(&r, loc); return r.p; }
    size_t dir = strcspn(u->target, "?");             // relative: the target's directory
    while (dir > 0 && u->target[dir - 1] != '/') dir--;
    hbuf_add(&r, u->target, dir);
    hbuf_str(&r, loc);
    return r.p;
}

#ifdef _WIN32
// Quotes one argument the way the MSVCRT argv parser reads it back. No shell
// is involved (CreateProcess, not cmd.exe), so this is the only escaping.
static void win_quote_arg(HBuf* cmd, const char* a) {
    size_t bs = 0;
    hbuf_add(cmd, " \"", 2);
    for (const char* c = a; ; c++) {
        if (*c == '\\') { bs++; continue; }
        if (*c == '"' || *c == '\0') {
            for (size_t k = 0; k < bs * 2; k++) hbuf_add(cmd, "\\", 1);
            bs = 0;
            if (!*c) break;
            hbuf_add(cmd, "\\\"", 2);
            continue;
        }
        for (size_t k = 0; k < bs; k++) hbuf_add(cmd, "\\", 1);
        bs = 0;
        hbuf_add(cmd, c, 1);
    }
    hbuf_add(cmd, "\"", 1);
}
#endif

// https:// through curl: argv only, body on stdin, bounded by -m.
static char* http_via_curl(const char* url, const char* body, size_t blen, int64_t deadline) {
    int64_t left = deadline - http_clock_ms();
    if (left <= 0) return NULL;
    char secs[32];
    snprintf(secs, sizeof(secs), "%ld", (long)((left + 999) / 1000));
    const char* argv[20];
    int ac = 0;
    argv[ac++] = "curl"; argv[ac++] = "-s"; argv[ac++] = "-L";
    argv[ac++] = "--max-redirs"; argv[ac++] = "10";
    argv[ac++] = "--proto"; argv[ac++] = "=http,https";
    argv[ac++] = "--proto-redir"; argv[ac++] = "=http,https";
    argv[ac++] = "-m"; argv[ac++] = secs;
    if (body) {
        argv[ac++] = "-H"; argv[ac++] = "Content-Type: application/json";
        argv[ac++] = "--data-binary"; argv[ac++] = "@-";
    }
    argv[ac++] = "--url"; argv[ac++] = url;
    argv[ac] = NULL;

    HBuf out = {0};
    int ok = 0;
#ifdef _WIN32
    HBuf cmd = {0};
    hbuf_str(&cmd, "curl.exe");
    for (int i = 1; i < ac; i++) win_quote_arg(&cmd, argv[i]);
    // Prefer the curl.exe Windows ships, so one dropped in the current
    // directory is never picked up first.
    char app[MAX_PATH + 16];
    UINT sl = GetSystemDirectoryA(app, MAX_PATH);
    const char* appname = NULL;
    if (sl > 0 && sl < MAX_PATH) {
        strcat(app, "\\curl.exe");
        if (GetFileAttributesA(app) != INVALID_FILE_ATTRIBUTES) appname = app;
    }
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE in_r = NULL, in_w = NULL, out_r = NULL, out_w = NULL;
    HANDLE nul = CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    if (cmd.p && CreatePipe(&in_r, &in_w, &sa, 0) && CreatePipe(&out_r, &out_w, &sa, 0)) {
        SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
        STARTUPINFOA si;
        PROCESS_INFORMATION pi;
        memset(&si, 0, sizeof(si));
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = in_r; si.hStdOutput = out_w;
        si.hStdError = nul != INVALID_HANDLE_VALUE ? nul : out_w;
        BOOL started = CreateProcessA(appname, cmd.p, NULL, NULL, TRUE, CREATE_NO_WINDOW,
                                      NULL, NULL, &si, &pi);
        CloseHandle(in_r); in_r = NULL;
        CloseHandle(out_w); out_w = NULL;
        if (started) {
            const char* bp = body;
            size_t rem = body ? blen : 0;
            while (rem > 0) {
                DWORD put = 0, want = rem > 65536 ? 65536 : (DWORD)rem;
                if (!WriteFile(in_w, bp, want, &put, NULL) || put == 0) break;
                bp += put; rem -= put;
            }
            CloseHandle(in_w); in_w = NULL;
            char buf[16384];
            DWORD got = 0;
            while (ReadFile(out_r, buf, sizeof(buf), &got, NULL) && got > 0)
                hbuf_add(&out, buf, got);
            DWORD code = 1;
            if (WaitForSingleObject(pi.hProcess, 5000) != WAIT_OBJECT_0)
                TerminateProcess(pi.hProcess, 1);
            else
                GetExitCodeProcess(pi.hProcess, &code);
            ok = (code == 0);
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
        }
    }
    if (in_r) CloseHandle(in_r);
    if (in_w) CloseHandle(in_w);
    if (out_r) CloseHandle(out_r);
    if (out_w) CloseHandle(out_w);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    free(cmd.p);
#else
    int inp[2], outp[2];
    if (pipe(inp) == 0) {
        if (pipe(outp) == 0) {
            pid_t pid = fork();
            if (pid == 0) {
                dup2(inp[0], 0);
                dup2(outp[1], 1);
                int dn = open("/dev/null", O_WRONLY);
                if (dn >= 0) dup2(dn, 2);
                close(inp[0]); close(inp[1]); close(outp[0]); close(outp[1]);
                execvp("curl", (char* const*)argv);
                _exit(127);
            }
            close(inp[0]); close(outp[1]);
            if (pid > 0) {
                void (*old)(int) = signal(SIGPIPE, SIG_IGN);
                const char* bp = body;
                size_t rem = body ? blen : 0;
                while (rem > 0) {
                    ssize_t put = write(inp[1], bp, rem);
                    if (put <= 0) break;
                    bp += put; rem -= (size_t)put;
                }
                close(inp[1]);
                signal(SIGPIPE, old);
                char buf[16384];
                ssize_t got;
                while ((got = read(outp[0], buf, sizeof(buf))) > 0)
                    hbuf_add(&out, buf, (size_t)got);
                int st = 0;
                ok = waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0;
            } else {
                close(inp[1]);
            }
            close(outp[0]);
        } else {
            close(inp[0]); close(inp[1]);
        }
    }
#endif
    if (!ok) { free(out.p); return NULL; }
    if (!out.p) hbuf_add(&out, "", 0);
    return out.p;
}

// GET (body == NULL) or POST. Always returns a malloc'd string; "" on failure.
static char* http_client_request(const char* url0, const char* body, size_t blen) {
    int64_t deadline = http_clock_ms() +
        http_env_ms("PYRO_HTTP_CLIENT_TIMEOUT_MS", PYRO_HTTP_CLIENT_TIMEOUT_MS);
    char* url = strdup(url0);
    const char* method = body ? "POST" : "GET";
    char* result = NULL;
    for (int hop = 0; url && hop <= 10 && http_wsa_ready(); hop++) {
        HUrl u;
        if (!http_parse_url(url, &u)) break;
        if (u.https) {                                // curl follows its own redirects
            result = http_via_curl(url, body, blen, deadline);
            free(u.target);
            break;
        }
        int status = 0;
        HBuf out = {0};
        char* loc = NULL;
        if (!http_exchange(&u, method, body, blen, deadline, &status, &out, &loc)) {
            free(u.target);
            break;
        }
        int redirect = loc && (status == 301 || status == 302 || status == 303 ||
                               status == 307 || status == 308);
        if (!redirect) { free(loc); free(u.target); result = out.p; break; }
        free(out.p);
        char* next = (hop < 10) ? http_resolve_location(&u, loc) : NULL;
        free(loc); free(u.target); free(url);
        url = next;
        if (status != 307 && status != 308) { method = "GET"; body = NULL; blen = 0; }
    }
    free(url);
    return result ? result : strdup("");
}

static const char* mime_for(const char* path) {
    const char* dot = strrchr(path, '.');
    if (!dot) return "application/octet-stream";
    if (!strcmp(dot, ".wasm")) return "application/wasm";
    if (!strcmp(dot, ".html") || !strcmp(dot, ".htm")) return "text/html; charset=utf-8";
    if (!strcmp(dot, ".js"))   return "application/javascript";
    if (!strcmp(dot, ".css"))  return "text/css";
    if (!strcmp(dot, ".json")) return "application/json";
    if (!strcmp(dot, ".svg"))  return "image/svg+xml";
    if (!strcmp(dot, ".png"))  return "image/png";
    if (!strcmp(dot, ".txt"))  return "text/plain; charset=utf-8";
    return "application/octet-stream";
}

// Reject anything that could escape the served root: absolute paths, drive
// letters, backslashes and any ".." segment (mirrors Go's http.Dir guard).
static bool path_is_safe(const char* p) {
    if (strchr(p, '\\') || strchr(p, ':')) return false;
    for (const char* s = p; *s; s++) {
        if (s[0] == '.' && s[1] == '.') return false;
    }
    return true;
}

static void http_send(pyro_sock c, int status, const char* reason,
                      const char* ctype, const char* body, long blen) {
    int64_t deadline = http_clock_ms() +
        http_env_ms("PYRO_HTTP_TIMEOUT_MS", PYRO_HTTP_SERVER_TIMEOUT_MS);
    char head[512];
    int n = snprintf(head, sizeof(head),
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %ld\r\n"
                     "Connection: close\r\n\r\n", status, reason, ctype, blen);
    if (sock_send_all(c, head, (size_t)n, deadline) && body && blen > 0)
        sock_send_all(c, body, (size_t)blen, deadline);
}

// ── capability policy (roadmap 11.11) ──────────────────────
//
//   (nothing set)   everything allowed
//   PYRO_SANDBOX=1  everything gated is refused
//   PYRO_POLICY=... deny by default, grant exactly what is listed
//
// Clauses: fs.read= fs.write= net= exec= env=  (comma-separated, * = all)
// Mirrors capPolicy in main.go, message text included.
#include <stddef.h>   // offsetof, for the policy gates
typedef struct { char** items; int n; } CapList;

// getcwd lives in <direct.h> on Windows and <unistd.h> elsewhere; wrapping it
// keeps the platform test in one place.
#ifdef _WIN32
#include <direct.h>
static bool pyro_getcwd(char* buf, size_t n) { return _getcwd(buf, (int)n) != NULL; }
#else
#include <unistd.h>
static bool pyro_getcwd(char* buf, size_t n) { return getcwd(buf, n) != NULL; }
#endif

// Two sets can be in force: what the OPERATOR set (PYRO_POLICY) and what the
// ARTIFACT declared (11.12). A capability must be allowed by both — an
// operator may narrow what a program asked for, never widen it.
typedef struct {
    bool    active;
    CapList fsread, fswrite, net, exec, env;
} CapPolicy;

static CapPolicy g_env_policy;        // PYRO_POLICY
static CapPolicy g_artifact_policy;   // embedded in the .pyro

#define g_policy_active (g_env_policy.active || g_artifact_policy.active)

static void cap_add(CapList* l, const char* item) {
    char** grown = (char**)realloc(l->items, (size_t)(l->n + 1) * sizeof(char*));
    if (!grown) return;
    l->items = grown;
    l->items[l->n++] = pyro_strdup(item);
}

static char* cap_trim(char* s) {
    while (*s == ' ' || *s == '\t') s++;
    char* e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t')) *--e = '\0';
    return s;
}

// Own case-insensitive compare: _stricmp/strcasecmp are hidden by
// -std=c11 on MinGW, and an implicit declaration would truncate the result.
static bool cap_ieq(const char* a, const char* b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++; b++;
    }
    return *a == *b;
}

static bool cap_listed(const CapList* l, const char* want) {
    for (int i = 0; i < l->n; i++) {
        if (strcmp(l->items[i], "*") == 0) return true;
        if (cap_ieq(l->items[i], want)) return true;
    }
    return false;
}

// Absolute + normalised, so "./data/../secret" cannot slip out of a granted
// root. Separators are folded to '/' so the comparison is uniform.
// Absolute + normalised, written by hand: _fullpath and strtok_r are both
// hidden by -std=c11 on MinGW. Separators fold to '/', "." is dropped and
// ".." pops a segment — that last part is what stops "./data/../secret"
// slipping out of a granted root.
static void cap_abs(const char* path, char* out, size_t osz) {
    char joined[4096];
    bool absolute = (path[0] == '/' || path[0] == '\\') ||
                    (path[0] && path[1] == ':');
    if (absolute) {
        snprintf(joined, sizeof(joined), "%s", path);
    } else {
        char cwd[2048];
        if (!pyro_getcwd(cwd, sizeof(cwd))) cwd[0] = '\0';
        snprintf(joined, sizeof(joined), "%s/%s", cwd, path);
    }
    for (char* p = joined; *p; p++) if (*p == '\\') *p = '/';

    // keep a leading "C:" or "" prefix, then rebuild from the segments
    char prefix[8] = "";
    char* body = joined;
    if (joined[0] && joined[1] == ':') {
        prefix[0] = joined[0]; prefix[1] = ':'; prefix[2] = '\0';
        body = joined + 2;
    }

    char* seg[256];
    int nseg = 0;
    char* p = body;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        char* st = p;
        while (*p && *p != '/') p++;
        char saved = *p;
        *p = '\0';
        if (strcmp(st, ".") == 0) {
            /* skip */
        } else if (strcmp(st, "..") == 0) {
            if (nseg > 0) nseg--;
        } else if (nseg < 256) {
            seg[nseg++] = st;
        }
        // Do NOT restore the separator: seg[] points into this buffer and
        // each entry must stay NUL-terminated. Restoring it made every
        // segment read to the end of the string.
        if (saved) p++;
    }

    size_t used = (size_t)snprintf(out, osz, "%s", prefix);
    for (int i = 0; i < nseg && used + 1 < osz; i++) {
        used += (size_t)snprintf(out + used, osz - used, "/%s", seg[i]);
    }
    if (used == 0 || (used == strlen(prefix) && osz > used + 1)) {
        snprintf(out + used, osz - used, "/");
    }
}

static bool cap_path_allowed(const CapList* roots, const char* target) {
    char abs[4096];
    cap_abs(target, abs, sizeof(abs));
    for (int i = 0; i < roots->n; i++) {
        if (strcmp(roots->items[i], "*") == 0) return true;
        char root[4096];
        cap_abs(roots->items[i], root, sizeof(root));
        size_t rl = strlen(root);
        if (rl && root[rl - 1] == '/') root[--rl] = '\0';
        if (strncmp(abs, root, rl) == 0 && (abs[rl] == '\0' || abs[rl] == '/')) {
            return true;
        }
    }
    return false;
}

static void cap_denied(const char* what, const char* capability, const char* subject) {
    char msg[1024];
    if (!g_policy_active) {
        snprintf(msg, sizeof(msg),
                 "[Cryo Security] Sandbox: %s blocked by sandbox policy", what);
    } else {
        snprintf(msg, sizeof(msg),
                 "[Cryo Security] Sandbox: %s denied for %s — grant it with %s=%s "
                 "in PYRO_POLICY", what, subject, capability, subject);
    }
    fatal(msg);
}

// Splits on `sep`, in place, returning the next token and advancing `*cur`.
// strtok_r is hidden by -std=c11 on MinGW and strtok is not reentrant, so the
// parser carries its own.
static char* cap_next(char** cur, char sep) {
    if (!*cur || !**cur) return NULL;
    char* start = *cur;
    char* p = start;
    while (*p && *p != sep) p++;
    if (*p == sep) { *p = '\0'; *cur = p + 1; } else { *cur = p; }
    return start;
}

static void policy_parse(CapPolicy* dst, const char* spec) {
    if (!spec || !*spec) return;
    dst->active = true;
    pyro_sandboxed = true;
    char* buf = pyro_strdup(spec);
    char* cur = buf;
    char* clause_raw;
    while ((clause_raw = cap_next(&cur, ';')) != NULL) {
        char* clause = cap_trim(clause_raw);
        if (!*clause) continue;
        char* eq = strchr(clause, '=');
        if (!eq) fatal("PYRO_POLICY: expected key=value in clause");
        *eq = '\0';
        char* key = cap_trim(clause);
        CapList* target = NULL;
        if      (strcmp(key, "fs.read")  == 0) target = &dst->fsread;
        else if (strcmp(key, "fs.write") == 0) target = &dst->fswrite;
        else if (strcmp(key, "net")      == 0) target = &dst->net;
        else if (strcmp(key, "exec")     == 0) target = &dst->exec;
        else if (strcmp(key, "env")      == 0) target = &dst->env;
        else {
            char msg[256];
            snprintf(msg, sizeof(msg),
                     "PYRO_POLICY: unknown capability '%s' "
                     "(known: fs.read, fs.write, net, exec, env)", key);
            fatal(msg);
        }
        char* items = eq + 1;
        char* it;
        while ((it = cap_next(&items, ',')) != NULL) {
            char* v = cap_trim(it);
            if (*v) cap_add(target, v);
        }
    }
    free(buf);
}

void pyro_policy_init(const char* spec)     { policy_parse(&g_env_policy, spec); }
void pyro_policy_artifact(const char* spec) { policy_parse(&g_artifact_policy, spec); }

// Every ACTIVE policy must allow — the operator's and the artifact's.
// Mirrors bothAllow() in main.go. The offset picks which CapList to consult,
// so one helper serves all five capabilities.
static bool cap_both_paths(size_t off, const char* path) {
    const CapPolicy* pols[2] = { &g_env_policy, &g_artifact_policy };
    for (int i = 0; i < 2; i++) {
        if (!pols[i]->active) continue;
        const CapList* l = (const CapList*)((const char*)pols[i] + off);
        if (!cap_path_allowed(l, path)) return false;
    }
    return g_policy_active;
}

static bool cap_both_listed(size_t off, const char* want) {
    const CapPolicy* pols[2] = { &g_env_policy, &g_artifact_policy };
    for (int i = 0; i < 2; i++) {
        if (!pols[i]->active) continue;
        const CapList* l = (const CapList*)((const char*)pols[i] + off);
        if (!cap_listed(l, want)) return false;
    }
    return g_policy_active;
}

void cap_fs(bool read, const char* path, const char* what) {
    if (!pyro_sandboxed && !g_policy_active) return;
    size_t off = read ? offsetof(CapPolicy, fsread) : offsetof(CapPolicy, fswrite);
    const char* name = read ? "fs.read" : "fs.write";
    if (!cap_both_paths(off, path)) cap_denied(what, name, path);
}

// The host out of a URL, for the net allowlist. Unparseable means refused:
// failing open here would defeat the allowlist.
static void cap_host_of(const char* rawurl, char* out, size_t osz) {
    const char* p = strstr(rawurl, "://");
    p = p ? p + 3 : rawurl;
    size_t i = 0;
    while (p[i] && p[i] != '/' && p[i] != ':' && i < osz - 1) { out[i] = p[i]; i++; }
    out[i] = '\0';
}

void cap_net(const char* target, const char* what) {
    if (!pyro_sandboxed && !g_policy_active) return;
    char host[512];
    cap_host_of(target, host, sizeof(host));
    if (!host[0]) snprintf(host, sizeof(host), "%s", target);
    if (!cap_both_listed(offsetof(CapPolicy, net), host)) cap_denied(what, "net", host);
}

void cap_exec(const char* cmd, const char* what) {
    if (!pyro_sandboxed && !g_policy_active) return;
    char bin[512];
    size_t i = 0;
    while (cmd[i] && cmd[i] != ' ' && i < sizeof(bin) - 1) { bin[i] = cmd[i]; i++; }
    bin[i] = '\0';
    const char* base = bin;
    for (const char* p = bin; *p; p++) if (*p == '/' || *p == '\\') base = p + 1;
    if (!cap_both_listed(offsetof(CapPolicy, exec), base)) cap_denied(what, "exec", base);
}

void cap_env(const char* name, const char* what) {
    if (!pyro_sandboxed && !g_policy_active) return;
    if (!cap_both_listed(offsetof(CapPolicy, env), name)) cap_denied(what, "env", name);
}

// ── embedded assets (roadmap 11.9) ─────────────────────────
// Filled by the loader (C VM) or by the generated program (AOT), so both
// engines answer asset() from the same table. Names are kept sorted so
// asset_names() matches the Go VM's ordering.
typedef struct { char* name; char* data; int64_t len; } PyroAsset;
static PyroAsset* g_assets = NULL;
static int g_nassets = 0;

static int pyro_asset_cmp(const void* a, const void* b) {
    return strcmp(((const PyroAsset*)a)->name, ((const PyroAsset*)b)->name);
}

// Takes ownership of `name` and `data`.
void pyro_asset_add(char* name, char* data, int64_t len) {
    PyroAsset* grown = (PyroAsset*)realloc(g_assets,
                                           (size_t)(g_nassets + 1) * sizeof(PyroAsset));
    if (!grown) return;
    g_assets = grown;
    g_assets[g_nassets].name = name;
    g_assets[g_nassets].data = data;
    g_assets[g_nassets].len = len;
    g_nassets++;
    qsort(g_assets, (size_t)g_nassets, sizeof(PyroAsset), pyro_asset_cmp);
}

// ── filesystem helpers (roadmap 11.7) ──────────────────────
#include <dirent.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#include <wchar.h>
#endif

// ── M1: a Cryo path is UTF-8; a Windows path is UTF-16 ─────
//
// fopen, stat, remove, rename and _mkdir take a path in the process ANSI
// codepage, so the UTF-8 bytes of an accented path reached the filesystem as
// their cp1252 reading: pyro_write_file("build/Produção.txt", …) created
// "ProduÃ§Ã£o.txt" on disk.
//
// IT DID NOT FAIL. file_exists, read_file and file_size all agreed
// afterwards, because they mangled the name the same way — so the program
// saw a clean round trip while the file was unreachable under the name it
// believed it had. The GO VM gets this right for free, because Go's os
// package converts to UTF-16 on Windows, so the same .pyro file produced
// two different filenames depending on which VM ran it.
//
// The POSIX build is untouched: there a path is bytes and fopen already
// takes UTF-8.
#ifdef _WIN32
static char* pyro_utf8(const wchar_t* w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (n <= 0) return NULL;
    char* s = (char*)malloc((size_t)n);
    if (!s) return NULL;
    if (WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL) <= 0) { free(s); return NULL; }
    return s;
}
static wchar_t* pyro_wpath(const char* s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 0) return NULL;
    wchar_t* w = (wchar_t*)malloc((size_t)n * sizeof(wchar_t));
    if (!w) return NULL;
    if (MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n) <= 0) { free(w); return NULL; }
    return w;
}
static FILE* pyro_fopen(const char* path, const char* mode) {
    wchar_t* wp = pyro_wpath(path);
    if (!wp) return NULL;
    wchar_t wm[8];
    size_t i = 0;
    for (; mode[i] && i < 7; i++) wm[i] = (wchar_t)(unsigned char)mode[i];
    wm[i] = L'\0';
    FILE* f = _wfopen(wp, wm);
    free(wp);
    return f;
}
// Win32 rather than a CRT stat: MinGW.org's headers do not expose
// `struct _stat64`, and existence, directory-ness and size are all in one
// attribute query.
static int pyro_attrs(const char* path, WIN32_FILE_ATTRIBUTE_DATA* out) {
    wchar_t* wp = pyro_wpath(path);
    if (!wp) return -1;
    BOOL ok = GetFileAttributesExW(wp, GetFileExInfoStandard, out);
    free(wp);
    return ok ? 0 : -1;
}
static int pyro_remove(const char* path) {
    wchar_t* wp = pyro_wpath(path);
    if (!wp) return -1;
    int r = _wremove(wp);
    free(wp);
    return r;
}
static int pyro_rename(const char* a, const char* b) {
    wchar_t* wa = pyro_wpath(a);
    wchar_t* wb = pyro_wpath(b);
    int r = (wa && wb) ? _wrename(wa, wb) : -1;
    free(wa); free(wb);
    return r;
}
static int pyro_mkdir(const char* path) {
    wchar_t* wp = pyro_wpath(path);
    if (!wp) return -1;
    int r = _wmkdir(wp);
    free(wp);
    return r;
}
#else
#define pyro_fopen  fopen
#define pyro_remove remove
#define pyro_rename rename
#define pyro_mkdir(p) mkdir((p), 0755)
#endif

// list_dir sorts its names so the Go VM and this runtime return the same
// order. Go uses sort.Strings; strcmp gives the same byte ordering.
static int pyro_name_cmp(const void* a, const void* b) {
    return strcmp(*(const char* const*)a, *(const char* const*)b);
}

static int pyro_is_dir(const char* path) {
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (pyro_attrs(path, &d) != 0) return 0;
    return (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
#else
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    return (st.st_mode & S_IFMT) == S_IFDIR;
#endif
}

// Creates every missing component, like Go's os.MkdirAll. Returns 1 on
// success or if the directory already exists.
static int pyro_mkdir_all(const char* path) {
    char buf[1024];
    size_t n = strlen(path);
    if (n >= sizeof(buf)) return 0;
    memcpy(buf, path, n + 1);
    for (size_t i = 1; i < n; i++) {
        if (buf[i] == '/' || buf[i] == '\\') {
            char save = buf[i];
            buf[i] = '\0';
            if (buf[0] && !pyro_is_dir(buf)) {
                pyro_mkdir(buf);
            }
            buf[i] = save;
        }
    }
    if (pyro_is_dir(buf)) return 1;
    return pyro_mkdir(buf) == 0 || pyro_is_dir(buf);
}

// ── HTTP server (roadmap 11.6) ─────────────────────────────
// One listener, one in-flight connection: requests are served strictly one at
// a time, which is what makes this safe without any locking. Mirrors the Go
// VM's implementation in main.go, field for field.
static pyro_sock g_http_srv  = PYRO_BADSOCK;
static pyro_sock g_http_conn = PYRO_BADSOCK;

// One hex digit -> its value, or -1. Mirrors unhex() in main.go so the two
// engines agree on what counts as a valid escape.
static int pyro_unhex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static const char* http_status_text(int64_t code) {
    switch (code) {
        case 200: return "OK";
        case 201: return "Created";
        case 204: return "No Content";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 500: return "Internal Server Error";
        default:  return "Status";
    }
}

// Reads one HTTP/1.1 request. Returns 0 on a malformed or closed connection,
// on a request that is not complete by `deadline` (L-09: an idle or trickling
// client must not hold the sequential server), on a body shorter than its
// Content-Length, and on a body above PYRO_HTTP_MAX_BODY.
// Kept deliberately minimal and behaviour-identical to httpParseRequest in Go.
// Headers are handed back as a single "name: value\n" blob, which the caller
// splits into the request map. A blob keeps this signature from growing a
// parallel array pair, and the map keys end up identical to the Go VM's.
static int http_read_request(pyro_sock c, char* method, size_t msz,
                             char* path, size_t psz, char* query, size_t qsz,
                             char** body_out, char** hdrs_out, int64_t deadline) {
    static char buf[65536];
    int total = 0;
    int header_end = -1;
    *body_out = NULL;
    if (hdrs_out) *hdrs_out = NULL;

    // read until the end of the headers
    while (total < (int)sizeof(buf) - 1) {
        int got = sock_recv(c, buf + total, (int)sizeof(buf) - 1 - total, deadline);
        if (got <= 0) return 0;
        total += got;
        buf[total] = '\0';
        char* p = strstr(buf, "\r\n\r\n");
        if (p) { header_end = (int)(p - buf) + 4; break; }
    }
    if (header_end < 0) return 0;

    // request line: METHOD TARGET HTTP/1.1
    const char* sp1 = strchr(buf, ' ');
    if (!sp1) return 0;
    size_t mlen = (size_t)(sp1 - buf);
    if (mlen >= msz) mlen = msz - 1;
    memcpy(method, buf, mlen); method[mlen] = '\0';

    const char* target = sp1 + 1;
    const char* sp2 = strchr(target, ' ');
    if (!sp2) return 0;
    size_t tlen = (size_t)(sp2 - target);

    const char* q = (const char*)memchr(target, '?', tlen);
    size_t plen = q ? (size_t)(q - target) : tlen;
    if (plen >= psz) plen = psz - 1;
    memcpy(path, target, plen); path[plen] = '\0';
    query[0] = '\0';
    if (q) {
        size_t qlen = tlen - plen - 1;
        if (qlen >= qsz) qlen = qsz - 1;
        memcpy(query, q + 1, qlen); query[qlen] = '\0';
    }

    // Walk the header block once: collect every header AND find
    // Content-Length. Names are lowercased so lookups match the Go VM.
    long clen = 0;
    size_t hcap = 1024, hlen = 0;
    char* hblob = (char*)malloc(hcap);
    if (hblob) hblob[0] = '\0';
    const char* first_eol = strstr(buf, "\r\n");
    for (const char* h = first_eol ? first_eol + 2 : NULL;
         h && h < buf + header_end; ) {
        const char* eol = strstr(h, "\r\n");
        if (!eol || eol > buf + header_end) break;
        size_t linelen = (size_t)(eol - h);
        if (linelen == 0) break;                     // end of headers
        const char* colon = (const char*)memchr(h, ':', linelen);
        if (colon) {
            size_t nlen = (size_t)(colon - h);
            const char* v = colon + 1;
            while (v < eol && (*v == ' ' || *v == '\t')) v++;
            size_t vlen = (size_t)(eol - v);

            char lname[128];
            size_t keep = nlen < sizeof(lname) - 1 ? nlen : sizeof(lname) - 1;
            for (size_t i = 0; i < keep; i++)
                lname[i] = (char)tolower((unsigned char)h[i]);
            lname[keep] = '\0';

            if (strcmp(lname, "content-length") == 0)
                clen = strtol(v, NULL, 10);

            if (hblob) {
                size_t need = hlen + keep + vlen + 3;
                if (need > hcap) {
                    while (need > hcap) hcap *= 2;
                    char* grown = (char*)realloc(hblob, hcap);
                    if (grown) { hblob = grown; }
                    else { free(hblob); hblob = NULL; }
                }
                if (hblob) {
                    memcpy(hblob + hlen, lname, keep); hlen += keep;
                    hblob[hlen++] = ':';
                    memcpy(hblob + hlen, v, vlen); hlen += vlen;
                    hblob[hlen++] = '\n';
                    hblob[hlen] = '\0';
                }
            }
        }
        h = eol + 2;
    }
    if (hdrs_out) *hdrs_out = hblob; else free(hblob);
    if (clen > PYRO_HTTP_MAX_BODY) return 0;
    if (clen > 0) {
        char* body = (char*)malloc((size_t)clen + 1);
        if (!body) return 0;
        int have = total - header_end;
        if (have > clen) have = (int)clen;
        if (have > 0) memcpy(body, buf + header_end, (size_t)have);
        while (have < clen) {
            int got = sock_recv(c, body + have, (int)(clen - have), deadline);
            if (got <= 0) { free(body); return 0; }   // timed out or cut short
            have += got;
        }
        body[have] = '\0';
        *body_out = body;
    }
    return 1;
}

void http_serve_dir(const char* dir, int port) {
    if (!http_wsa_ready()) fatal("http_serve: WSAStartup failed");
    pyro_sock srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv == PYRO_BADSOCK) fatal("http_serve: socket() failed");
    int yes = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((unsigned short)port);
    if (bind(srv, (struct sockaddr*)&addr, sizeof(addr)) != 0) fatal("http_serve: bind failed");
    if (listen(srv, 16) != 0) fatal("http_serve: listen failed");

    for (;;) {
        pyro_sock c = accept(srv, NULL, NULL);
        if (c == PYRO_BADSOCK) continue;
        sock_set_nonblocking(c);

        char req[2048];
        int got = sock_recv(c, req, (int)sizeof(req) - 1, http_clock_ms() +
                            http_env_ms("PYRO_HTTP_TIMEOUT_MS", PYRO_HTTP_SERVER_TIMEOUT_MS));
        if (got <= 0) { pyro_closesock(c); continue; }
        req[got] = '\0';

        // parse "GET /path HTTP/1.1"
        char path[1024] = "/";
        if (strncmp(req, "GET ", 4) == 0) {
            const char* s = req + 4;
            const char* e = strchr(s, ' ');
            size_t len = e ? (size_t)(e - s) : strlen(s);
            if (len >= sizeof(path)) len = sizeof(path) - 1;
            memcpy(path, s, len);
            path[len] = '\0';
        } else {
            const char* m = "method not allowed";
            http_send(c, 405, "Method Not Allowed", "text/plain", m, (long)strlen(m));
            pyro_closesock(c);
            continue;
        }
        char* q = strchr(path, '?');            // drop the query string
        if (q) *q = '\0';
        if (strcmp(path, "/") == 0) strcpy(path, "/index.html");

        if (!path_is_safe(path + 1)) {
            const char* m = "forbidden";
            http_send(c, 403, "Forbidden", "text/plain", m, (long)strlen(m));
            pyro_closesock(c);
            continue;
        }

        char full[2048];
        snprintf(full, sizeof(full), "%s/%s", dir, path + 1);
        FILE* f = pyro_fopen(full, "rb");
        if (!f) {
            const char* m = "404 page not found";
            http_send(c, 404, "Not Found", "text/plain", m, (long)strlen(m));
            pyro_closesock(c);
            continue;
        }
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        char* body = (char*)malloc((size_t)(n > 0 ? n : 1));
        size_t rd = body ? fread(body, 1, (size_t)n, f) : 0;
        fclose(f);
        if (!body) {
            const char* m = "out of memory";
            http_send(c, 500, "Internal Server Error", "text/plain", m, (long)strlen(m));
        } else {
            http_send(c, 200, "OK", mime_for(full), body, (long)rd);
            free(body);
        }
        pyro_closesock(c);
    }
}

static uint64_t g_c_prng_state = 0x853c49e6748fea9bULL;
static int64_t g_c_start_ms = 0;

static uint64_t splitmix64_next(void) {
    g_c_prng_state += 0x9e3779b97f4a7c15ULL;
    uint64_t z = g_c_prng_state;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static int64_t pyro_get_now_ms(void) {
#ifdef _WIN32
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return (int64_t)((t - 116444736000000000ULL) / 10000ULL);
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)ts.tv_nsec / 1000000;
#endif
}

static int64_t pyro_get_mono_ms(void) {
    if (g_c_start_ms == 0) {
        g_c_start_ms = pyro_get_now_ms();
    }
    return pyro_get_now_ms() - g_c_start_ms;
}

// native_pad: pad_start/pad_end with Unicode character counting (#30). Caller frees.
static char* native_pad(const char* s, int width, const char* pad, bool at_start) {
    size_t sl = strlen(s), pl = strlen(pad);
    int64_t sc = pyro_utf8_char_len(s, (int64_t)sl);
    int64_t pc = pyro_utf8_char_len(pad, (int64_t)pl);
    if (sc >= width || pc == 0) {
        char* out = (char*)malloc(sl + 1);
        memcpy(out, s, sl + 1);
        return out;
    }
    int64_t need = (int64_t)width - sc;
    int64_t full = need / pc;
    int64_t rem = need % pc;
    int64_t rem_bs = 0, rem_be = 0;
    if (rem > 0) pyro_utf8_substr_bounds(pad, (int64_t)pl, 0, rem, &rem_bs, &rem_be);
    size_t fill_bytes = (size_t)full * pl + (size_t)(rem_be - rem_bs);
    char* out = (char*)malloc(fill_bytes + sl + 1);
    size_t pos = 0;
    if (!at_start) { memcpy(out + pos, s, sl); pos += sl; }
    for (int64_t i = 0; i < full; i++) { memcpy(out + pos, pad, pl); pos += pl; }
    if (rem_be > rem_bs) { memcpy(out + pos, pad + rem_bs, (size_t)(rem_be - rem_bs)); pos += (size_t)(rem_be - rem_bs); }
    if (at_start) { memcpy(out + pos, s, sl); pos += sl; }
    out[pos] = '\0';
    return out;
}

// native_less: the total order used by sort() — numbers compare numerically,
// everything else by its string form. Matches the Go VM's nativeLess exactly.
static bool native_less(Value a, Value b) {
    bool an = a.kind == VAL_INT || a.kind == VAL_FLOAT;
    bool bn = b.kind == VAL_INT || b.kind == VAL_FLOAT;
    if (an && bn) return value_as_float(a) < value_as_float(b);
    char* sa = value_to_string(a);
    char* sb = value_to_string(b);
    bool r = strcmp(sa, sb) < 0;
    free(sa); free(sb);
    return r;
}

// ── Native Builtins ──────────────────────────────────────────
/* ── Phase 16 / B2 (L-04): standalone FIPS 180-4 SHA-256 & RFC 4231 HMAC-SHA256 ── */
static const uint32_t _pyro_sha256_k[64] = {
    0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
    0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
    0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
    0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
    0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
    0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
    0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
    0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
};
static inline uint32_t _pyro_rotr32(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }
static void _pyro_sha256_transform(uint32_t st[8], const unsigned char blk[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)blk[i*4]<<24)|((uint32_t)blk[i*4+1]<<16)|((uint32_t)blk[i*4+2]<<8)|((uint32_t)blk[i*4+3]);
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = _pyro_rotr32(w[i-15],7) ^ _pyro_rotr32(w[i-15],18) ^ (w[i-15] >> 3);
        uint32_t s1 = _pyro_rotr32(w[i-2],17) ^ _pyro_rotr32(w[i-2],19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=st[0],b=st[1],c=st[2],d=st[3],e=st[4],f=st[5],g=st[6],h=st[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = _pyro_rotr32(e,6) ^ _pyro_rotr32(e,11) ^ _pyro_rotr32(e,25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + _pyro_sha256_k[i] + w[i];
        uint32_t S0 = _pyro_rotr32(a,2) ^ _pyro_rotr32(a,13) ^ _pyro_rotr32(a,22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
    }
    st[0]+=a; st[1]+=b; st[2]+=c; st[3]+=d; st[4]+=e; st[5]+=f; st[6]+=g; st[7]+=h;
}
static void _pyro_sha256_raw(const unsigned char* data, size_t len, unsigned char out[32]) {
    uint32_t st[8] = {0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u};
    unsigned char buf[64];
    size_t i = 0;
    while (len - i >= 64) { _pyro_sha256_transform(st, data + i); i += 64; }
    size_t rem = len - i;
    memcpy(buf, data + i, rem);
    buf[rem++] = 0x80;
    if (rem > 56) { memset(buf + rem, 0, 64 - rem); _pyro_sha256_transform(st, buf); rem = 0; }
    memset(buf + rem, 0, 56 - rem);
    uint64_t bitlen = (uint64_t)len * 8ULL;
    for (int j = 0; j < 8; j++) buf[56 + j] = (unsigned char)(bitlen >> (56 - j * 8));
    _pyro_sha256_transform(st, buf);
    for (int j = 0; j < 8; j++) {
        out[j*4]   = (unsigned char)(st[j] >> 24);
        out[j*4+1] = (unsigned char)(st[j] >> 16);
        out[j*4+2] = (unsigned char)(st[j] >> 8);
        out[j*4+3] = (unsigned char)(st[j]);
    }
}
static void _pyro_hex_encode(const unsigned char* src, size_t n, char* dst) {
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        dst[i*2]   = hx[src[i] >> 4];
        dst[i*2+1] = hx[src[i] & 0x0F];
    }
    dst[n*2] = '\0';
}
static void _pyro_hmac_sha256_raw(const unsigned char* key, size_t klen,
                                  const unsigned char* msg, size_t mlen, unsigned char out[32]) {
    unsigned char kblk[64];
    memset(kblk, 0, 64);
    if (klen > 64) { _pyro_sha256_raw(key, klen, kblk); } else { memcpy(kblk, key, klen); }
    unsigned char* inner = (unsigned char*)malloc(64 + mlen);
    for (int i = 0; i < 64; i++) inner[i] = kblk[i] ^ 0x36;
    if (mlen > 0) memcpy(inner + 64, msg, mlen);
    unsigned char ihash[32];
    _pyro_sha256_raw(inner, 64 + mlen, ihash);
    free(inner);
    unsigned char outer[96];
    for (int i = 0; i < 64; i++) outer[i] = kblk[i] ^ 0x5c;
    memcpy(outer + 64, ihash, 32);
    _pyro_sha256_raw(outer, 96, out);
}

static const uint64_t _PYRO_K512[80] = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
    0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL, 0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
    0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL, 0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
    0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
    0xd192e819d6ef5218ULL, 0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
    0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
    0xca273eceea26619cULL, 0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
    0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
    0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
    0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL,
};
#define PYRO_ROR64(x, n) (((x) >> (n)) | ((x) << (64 - (n))))
static void _pyro_sha512_block(uint64_t st[8], const unsigned char* p) {
    uint64_t w[80], v[8];
    for (int i = 0; i < 16; i++) {
        w[i] = 0;
        for (int j = 0; j < 8; j++) w[i] = (w[i] << 8) | p[i * 8 + j];
    }
    for (int i = 16; i < 80; i++) {
        uint64_t a = w[i - 15], b = w[i - 2];
        w[i] = w[i - 16] + w[i - 7]
             + (PYRO_ROR64(a, 1) ^ PYRO_ROR64(a, 8) ^ (a >> 7))
             + (PYRO_ROR64(b, 19) ^ PYRO_ROR64(b, 61) ^ (b >> 6));
    }
    memcpy(v, st, sizeof v);
    for (int i = 0; i < 80; i++) {
        uint64_t t1 = v[7] + (PYRO_ROR64(v[4], 14) ^ PYRO_ROR64(v[4], 18) ^ PYRO_ROR64(v[4], 41))
                    + ((v[4] & v[5]) ^ (~v[4] & v[6])) + _PYRO_K512[i] + w[i];
        uint64_t t2 = (PYRO_ROR64(v[0], 28) ^ PYRO_ROR64(v[0], 34) ^ PYRO_ROR64(v[0], 39))
                    + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
        for (int j = 7; j > 0; j--) v[j] = v[j - 1];
        v[4] += t1;
        v[0] = t1 + t2;
    }
    for (int i = 0; i < 8; i++) st[i] += v[i];
}
static void _pyro_sha512_raw(const unsigned char* data, size_t len, unsigned char out[64]) {
    uint64_t st[8] = {
        0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
        0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, 0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL};
    unsigned char buf[256];
    size_t i = 0;
    while (len - i >= 128) { _pyro_sha512_block(st, data + i); i += 128; }
    size_t rem = len - i;
    size_t total = rem + 17 <= 128 ? 128 : 256;
    memset(buf, 0, sizeof buf);
    if (rem) memcpy(buf, data + i, rem);
    buf[rem] = 0x80;
    uint64_t bits = (uint64_t)len * 8ULL;
    for (int j = 0; j < 8; j++) buf[total - 1 - j] = (unsigned char)(bits >> (8 * j));
    for (size_t o = 0; o < total; o += 128) _pyro_sha512_block(st, buf + o);
    for (int k = 0; k < 8; k++)
        for (int j = 0; j < 8; j++) out[k * 8 + j] = (unsigned char)(st[k] >> (56 - 8 * j));
}
/* dklen <= 64, so at most two blocks. */
static void _pyro_pbkdf2_sha256_raw(const unsigned char* pw, size_t pwlen,
                                    const unsigned char* salt, size_t slen,
                                    int64_t iters, unsigned char* dk, size_t dklen) {
    unsigned char* first = (unsigned char*)malloc(slen + 4);
    if (!first) fatal("pbkdf2_sha256: out of memory");
    memcpy(first, salt, slen);
    size_t done = 0;
    for (uint32_t block = 1; done < dklen; block++) {
        unsigned char u[32], next[32], t[32];
        for (int j = 0; j < 4; j++) first[slen + j] = (unsigned char)(block >> (24 - 8 * j));
        _pyro_hmac_sha256_raw(pw, pwlen, first, slen + 4, u);
        memcpy(t, u, 32);
        for (int64_t n = 1; n < iters; n++) {
            _pyro_hmac_sha256_raw(pw, pwlen, u, 32, next);
            memcpy(u, next, 32);
            for (int j = 0; j < 32; j++) t[j] ^= u[j];
        }
        size_t take = dklen - done < 32 ? dklen - done : 32;
        memcpy(dk + done, t, take);
        done += take;
    }
    free(first);
}

Value native(int id, Value* a, int argc) {
    switch (id) {
        case 0: // sqrt
            return val_float(sqrt(value_as_float(a[0])));
        case 1: // pow
            return val_float(pow(value_as_float(a[0]), value_as_float(a[1])));
        case 2: // abs
            if (a[0].kind == VAL_INT) {
                return val_int(a[0].as.i < 0 ? -a[0].as.i : a[0].as.i);
            }
            return val_float(fabs(a[0].as.f));
        case 3: // min
            if (a[0].kind == VAL_INT && a[1].kind == VAL_INT) {
                return val_int(a[0].as.i < a[1].as.i ? a[0].as.i : a[1].as.i);
            }
            return val_float(fmin(value_as_float(a[0]), value_as_float(a[1])));
        case 4: // max
            if (a[0].kind == VAL_INT && a[1].kind == VAL_INT) {
                return val_int(a[0].as.i > a[1].as.i ? a[0].as.i : a[1].as.i);
            }
            return val_float(fmax(value_as_float(a[0]), value_as_float(a[1])));
        case 5: // floor
            return val_float(floor(value_as_float(a[0])));
        case 6: // ceil
            return val_float(ceil(value_as_float(a[0])));
        case 7: // round
            return val_float(round(value_as_float(a[0])));
        case 8: // to_string
            {
                char* s = value_to_string(a[0]);
                Value res = val_str(s, strlen(s));
                free(s);
                return res;
            }
        case 9: // to_int
            switch (a[0].kind) {
                case VAL_INT: return a[0];
                case VAL_FLOAT: return val_int((int64_t)a[0].as.f);
                case VAL_BOOL: return val_int(a[0].as.b ? 1 : 0);
                case VAL_STR:
                    {
                        const char* s = a[0].as.str->chars;
                        while (*s && isspace((unsigned char)*s)) s++;
                        char* end;
                        // errno for OUT OF RANGE. Without it strtoll SATURATES
                        // — to_int("99999999999999999999") returned
                        // 9223372036854775807 here while the Go VM aborted, so
                        // the same program meant two different things on the
                        // two VMs, and the C one silently turned a typo into
                        // the largest representable quantity. The Go VM uses
                        // strconv.ParseInt and fails on any error, range
                        // included; this now matches it.
                        errno = 0;
                        long long val = strtoll(s, &end, 10);
                        int out_of_range = (errno == ERANGE);
                        while (*end && isspace((unsigned char)*end)) end++;
                        if (*end != '\0' || end == s || out_of_range) {
                            char err[1024];
                            sprintf(err, "[Cryo Security] to_int: '%s' is not a valid integer", a[0].as.str->chars);
                            fatal(err);   // parity with the Go VM: fail-fast (uncatchable)
                            return val_null();
                        }
                        return val_int(val);
                    }
                default:
                    fatal("to_int: non-convertible type");
            }
            break;
        case 10: // to_number
            switch (a[0].kind) {
                case VAL_FLOAT: return a[0];
                case VAL_INT: return val_float((double)a[0].as.i);
                case VAL_STR:
                    {
                        const char* s = a[0].as.str->chars;
                        while (*s && isspace((unsigned char)*s)) s++;
                        char* end;
                        // OVERFLOW only, which is what Go's ParseFloat calls a
                        // range error: to_number("1e999") returned +Inf here
                        // and aborted on the Go VM. strtod also sets ERANGE on
                        // UNDERFLOW, where it returns zero or a denormal — and
                        // there the two VMs already agreed that "1e-999" is 0,
                        // because Go does not treat underflow as an error. So
                        // the test is ERANGE *and* infinite, which separates
                        // the two exactly. A literal "Inf" is unaffected:
                        // strtod parses it without setting ERANGE.
                        errno = 0;
                        double val = strtod(s, &end);
                        int out_of_range = (errno == ERANGE && isinf(val));
                        while (*end && isspace((unsigned char)*end)) end++;
                        if (*end != '\0' || end == s || out_of_range) {
                            char err[1024];
                            sprintf(err, "[Cryo Security] to_number: '%s' is not a valid number", a[0].as.str->chars);
                            fatal(err);   // parity with the Go VM: fail-fast (uncatchable)
                            return val_null();
                        }
                        return val_float(val);
                    }
                default:
                    fatal("to_number: non-convertible type");
            }
            break;
        case 11: // remove(map, key)
            if (a[0].kind != VAL_MAP) {
                fatal("remove() applied to a non-map value");
            }
            rc_map_remove(a[0].as.map, a[1]);
            return val_null();
        case 12: // upper
            {
                char* s = value_to_string(a[0]);
                size_t len = strlen(s);
                char* out = (char*)malloc(len * 2 + 1);
                size_t pos = 0;
                for (size_t i = 0; i < len; ) {
                    unsigned char b0 = (unsigned char)s[i];
                    if ((b0 & 0x80) == 0) {
                        out[pos++] = (char)toupper(b0);
                        i += 1;
                    } else if ((b0 & 0xE0) == 0xC0 && i + 1 < len && ((unsigned char)s[i + 1] & 0xC0) == 0x80) {
                        uint32_t cp = ((uint32_t)(b0 & 0x1F) << 6) | (uint32_t)((unsigned char)s[i + 1] & 0x3F);
                        if ((cp >= 0x00E0 && cp <= 0x00F6) || (cp >= 0x00F8 && cp <= 0x00FE)) cp -= 0x20;
                        else if (cp == 0x00FF) cp = 0x0178;
                        else if ((cp >= 0x0100 && cp <= 0x012F) || (cp >= 0x0132 && cp <= 0x0137) || (cp >= 0x014A && cp <= 0x0177)) cp = (cp & 1) ? cp - 1 : cp;
                        else if ((cp >= 0x0139 && cp <= 0x0148) || (cp >= 0x0179 && cp <= 0x017E)) cp = (cp & 1) ? cp : cp - 1;
                        out[pos++] = (char)(0xC0 | (cp >> 6));
                        out[pos++] = (char)(0x80 | (cp & 0x3F));
                        i += 2;
                    } else { out[pos++] = (char)b0; i += 1; }
                }
                out[pos] = '\0';
                free(s); s = out;
                Value res = val_str(s, strlen(s));
                free(s);
                return res;
            }
        case 13: // lower
            {
                char* s = value_to_string(a[0]);
                size_t len = strlen(s);
                char* out = (char*)malloc(len * 2 + 1);
                size_t pos = 0;
                for (size_t i = 0; i < len; ) {
                    unsigned char b0 = (unsigned char)s[i];
                    if ((b0 & 0x80) == 0) {
                        out[pos++] = (char)tolower(b0);
                        i += 1;
                    } else if ((b0 & 0xE0) == 0xC0 && i + 1 < len && ((unsigned char)s[i + 1] & 0xC0) == 0x80) {
                        uint32_t cp = ((uint32_t)(b0 & 0x1F) << 6) | (uint32_t)((unsigned char)s[i + 1] & 0x3F);
                        if ((cp >= 0x00C0 && cp <= 0x00D6) || (cp >= 0x00D8 && cp <= 0x00DE)) cp += 0x20;
                        else if (cp == 0x0178) cp = 0x00FF;
                        else if ((cp >= 0x0100 && cp <= 0x012F) || (cp >= 0x0132 && cp <= 0x0137) || (cp >= 0x014A && cp <= 0x0177)) cp = (cp & 1) ? cp : cp + 1;
                        else if ((cp >= 0x0139 && cp <= 0x0148) || (cp >= 0x0179 && cp <= 0x017E)) cp = (cp & 1) ? cp + 1 : cp;
                        out[pos++] = (char)(0xC0 | (cp >> 6));
                        out[pos++] = (char)(0x80 | (cp & 0x3F));
                        i += 2;
                    } else { out[pos++] = (char)b0; i += 1; }
                }
                out[pos] = '\0';
                free(s); s = out;
                Value res = val_str(s, strlen(s));
                free(s);
                return res;
            }
        case 14: // trim
            {
                char* s = value_to_string(a[0]);
                char* start = s;
                while (*start && isspace((unsigned char)*start)) start++;
                size_t len = strlen(start);
                while (len > 0 && isspace((unsigned char)start[len - 1])) len--;
                Value res = val_str(start, len);
                free(s);
                return res;
            }
        case 15: // contains
            {
                char* sa = value_to_string(a[0]);
                char* sb = value_to_string(a[1]);
                bool res = strstr(sa, sb) != NULL;
                free(sa); free(sb);
                return val_bool(res);
            }
        case 16: // find -> character index (#30)
            {
                char* sa = value_to_string(a[0]);
                char* sb = value_to_string(a[1]);
                char* loc = strstr(sa, sb);
                int64_t idx = loc ? pyro_utf8_char_len(sa, (int64_t)(loc - sa)) : -1;
                free(sa); free(sb);
                return val_int(idx);
            }
        case 17: // replace(s, old, new)
            {
                char* s = value_to_string(a[0]);
                char* old = value_to_string(a[1]);
                char* new_str = value_to_string(a[2]);
                size_t old_len = strlen(old);
                size_t new_len = strlen(new_str);
                
                if (old_len == 0) {
                    int64_t slen = (int64_t)strlen(s);
                    int64_t nchars = pyro_utf8_char_len(s, slen);
                    size_t res_cap = (size_t)(nchars + 1) * new_len + (size_t)slen + 1;
                    char* res = malloc(res_cap);
                    size_t pos = 0;
                    for (int64_t i = 0; i < slen; ) {
                        int64_t step = pyro_utf8_step(s, slen, i);
                        memcpy(res + pos, new_str, new_len); pos += new_len;
                        memcpy(res + pos, s + i, (size_t)step); pos += (size_t)step;
                        i += step;
                    }
                    memcpy(res + pos, new_str, new_len); pos += new_len;
                    res[pos] = '\0';
                    Value rval = val_str(res, pos);
                    free(s); free(old); free(new_str); free(res);
                    return rval;
                }

                size_t capacity = strlen(s) + 1;
                char* res = malloc(capacity);
                res[0] = '\0';
                size_t rlen = 0;
                
                char* curr = s;
                char* next;
                while ((next = strstr(curr, old)) != NULL) {
                    size_t diff = next - curr;
                    if (rlen + diff + new_len + 1 >= capacity) {
                        capacity = (capacity + diff + new_len) * 2;
                        res = realloc(res, capacity);
                    }
                    memcpy(res + rlen, curr, diff);
                    rlen += diff;
                    memcpy(res + rlen, new_str, new_len);
                    rlen += new_len;
                    curr = next + old_len;
                }
                size_t tail_len = strlen(curr);
                if (rlen + tail_len + 1 >= capacity) {
                    res = realloc(res, rlen + tail_len + 1);
                }
                strcpy(res + rlen, curr);
                Value rval = val_str(res, strlen(res));
                free(s); free(old); free(new_str); free(res);
                return rval;
            }
        case 18: // substr -> Unicode character slice (#30)
            {
                char* s = value_to_string(a[0]);
                int64_t i = a[1].as.i;
                int64_t n = a[2].as.i;
                int64_t bs = 0, be = 0;
                pyro_utf8_substr_bounds(s, (int64_t)strlen(s), i, n, &bs, &be);
                Value res = val_str(s + bs, be - bs);
                free(s);
                return res;
            }
        case 19: // split
            {
                char* s = value_to_string(a[0]);
                char* sep = value_to_string(a[1]);
                RcArray* arr = split_str(s, sep);
                free(s); free(sep);
                return val_array(arr);
            }
        case 20: // join
            {
                if (a[0].kind != VAL_ARRAY) {
                    fatal("join() applied to a non-array value");
                }
                char* sep = value_to_string(a[1]);
                RcString* rstr = join_arr(a[0].as.arr, sep);
                free(sep);
                return val_str_rc(rstr);
            }
        case 21: // input
            {
                char* p = value_to_string(a[0]);
                printf("%s", p);
                free(p);
                fflush(stdout);
                char buf[4096];
                if (fgets(buf, sizeof(buf), stdin)) {
                    size_t len = strlen(buf);
                    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) {
                        buf[len - 1] = '\0';
                        len--;
                    }
                    return val_str(buf, len);
                }
                return val_str("", 0);
            }
        case 22: // json_encode
            {
                char* js = value_to_json(a[0]);
                Value res = val_str(js, strlen(js));
                free(js);
                return res;
            }
        case 23: // json_decode
            {
                char* s = value_to_string(a[0]);
                const char* p = s;
                Value v = parse_json_value(&p);
                free(s);
                return v;
            }
        case 24: // http_get
            {
                { char* u = value_to_string(a[0]); cap_net(u, "http_get()"); free(u); }
                char* url = value_to_string(a[0]);
                char* res = http_client_request(url, NULL, 0);
                Value rval = val_str(res, strlen(res));
                free(url); free(res);
                return rval;
            }
        case 25: // http_post
            {
                { char* u = value_to_string(a[0]); cap_net(u, "http_post()"); free(u); }
                char* url = value_to_string(a[0]);
                char* body = value_to_string(a[1]);
                char* res = http_client_request(url, body, strlen(body));
                Value rval = val_str(res, strlen(res));
                free(url); free(body); free(res);
                return rval;
            }
        case 26: // sleep
            {
                int64_t ms = (a[0].kind == VAL_FLOAT) ? (int64_t)a[0].as.f : a[0].as.i;
                if (ms > 0) sleep_ms(ms);
                return val_null();
            }
        case 27: // write_bytes(path, int[]) -> bool: writes bytes to a file
            {
                { char* wp = value_to_string(a[0]);
                  cap_fs(false, wp, "write_bytes()"); free(wp); }
                if (a[1].kind != VAL_ARRAY) return val_bool(false);
                char* path = value_to_string(a[0]);
                FILE* fp = pyro_fopen(path, "wb");
                free(path);
                if (!fp) return val_bool(false);
                RcArray* arr = a[1].as.arr;
                for (int64_t i = 0; i < arr->length; i++) {
                    Value e = arr->data[i];
                    int byte = (int)((e.kind == VAL_FLOAT ? (int64_t)e.as.f : e.as.i) & 0xFF);
                    fputc(byte, fp);
                }
                fclose(fp);
                return val_bool(true);
            }
        case 28: // read_file(path) -> string ("" on error)
            {
                { char* rp = value_to_string(a[0]);
                  cap_fs(true, rp, "read_file()"); free(rp); }
                char* path = value_to_string(a[0]);
                FILE* fp = pyro_fopen(path, "rb");
                free(path);
                if (!fp) return val_str("", 0);
                fseek(fp, 0, SEEK_END);
                long n = ftell(fp);
                fseek(fp, 0, SEEK_SET);
                if (n < 0) { fclose(fp); return val_str("", 0); }
                char* buf = (char*)malloc((size_t)n + 1);
                if (!buf) { fclose(fp); return val_str("", 0); }
                size_t got = fread(buf, 1, (size_t)n, fp);
                fclose(fp);
                buf[got] = '\0';
                Value v = val_str(buf, (int64_t)got);
                free(buf);
                return v;
            }
        case 29: // args() -> string[]: program args after the .pyro path
            {
                RcArray* arr = rc_array_new();
                for (int i = 0; i < pyro_argc; i++) {
                    Value s = val_str(pyro_argv[i], (int64_t)strlen(pyro_argv[i]));
                    rc_array_push(arr, s);
                    release_value(s);
                }
                return val_array(arr);
            }
        case 30: // http_serve(port, dir) -> serve a static directory (blocking)
            {
                // Binding a port is a net capability; the directory served
                  // is also a read capability, so both are required.
                  { char* sd = value_to_string(a[1]);
                    cap_net("listen", "http_serve()");
                    cap_fs(true, sd, "http_serve()"); free(sd); }
                char* dir = value_to_string(a[1]);
                int64_t port = (a[0].kind == VAL_FLOAT) ? (int64_t)a[0].as.f : a[0].as.i;
                printf("[pyro] serving %s on http://localhost:%lld\n", dir, (long long)port);
                fflush(stdout);
                http_serve_dir(dir, (int)port);   // only returns on fatal error
                free(dir);
                return val_null();
            }
        case 31: // clamp(x, lo, hi)
            if (a[0].kind == VAL_INT && a[1].kind == VAL_INT && a[2].kind == VAL_INT) {
                int64_t x = a[0].as.i, lo = a[1].as.i, hi = a[2].as.i;
                if (x < lo) return val_int(lo);
                if (x > hi) return val_int(hi);
                return val_int(x);
            } else {
                double x = value_as_float(a[0]), lo = value_as_float(a[1]), hi = value_as_float(a[2]);
                if (x < lo) return val_float(lo);
                if (x > hi) return val_float(hi);
                return val_float(x);
            }
        case 32: // sign(x) -> int (-1, 0, 1)
            {
                double f = value_as_float(a[0]);
                return val_int(f < 0 ? -1 : (f > 0 ? 1 : 0));
            }
        case 33: // gcd(a, b) -> int
            {
                int64_t gx = (a[0].kind == VAL_INT) ? a[0].as.i : (int64_t)value_as_float(a[0]);
                int64_t gy = (a[1].kind == VAL_INT) ? a[1].as.i : (int64_t)value_as_float(a[1]);
                if (gx < 0) gx = -gx;
                if (gy < 0) gy = -gy;
                while (gy != 0) { int64_t t = gx % gy; gx = gy; gy = t; }
                return val_int(gx);
            }
        case 34: // hypot(a, b) -> number
            return val_float(hypot(value_as_float(a[0]), value_as_float(a[1])));
        case 35: // starts_with(s, prefix) -> bool
            {
                char* s = value_to_string(a[0]);
                char* p = value_to_string(a[1]);
                size_t pl = strlen(p);
                bool r = strlen(s) >= pl && strncmp(s, p, pl) == 0;
                free(s); free(p);
                return val_bool(r);
            }
        case 36: // ends_with(s, suffix) -> bool
            {
                char* s = value_to_string(a[0]);
                char* p = value_to_string(a[1]);
                size_t sl = strlen(s), pl = strlen(p);
                bool r = sl >= pl && strcmp(s + sl - pl, p) == 0;
                free(s); free(p);
                return val_bool(r);
            }
        case 37: // repeat(s, n) -> string  (n<0 treated as 0)
            {
                char* s = value_to_string(a[0]);
                int64_t n = (a[1].kind == VAL_INT) ? a[1].as.i : (int64_t)value_as_float(a[1]);
                if (n < 0) n = 0;
                size_t sl = strlen(s);
                char* buf = (char*)malloc(sl * (size_t)n + 1);
                if (!buf) { free(s); return val_str("", 0); }
                for (int64_t i = 0; i < n; i++) memcpy(buf + i * sl, s, sl);
                buf[sl * (size_t)n] = '\0';
                Value res = val_str(buf, (int64_t)(sl * (size_t)n));
                free(buf); free(s);
                return res;
            }
        case 38: // sort(arr) -> new array sorted ascending (stable)
            {
                if (a[0].kind != VAL_ARRAY) fatal("sort() expects an array");
                RcArray* src = a[0].as.arr;
                RcArray* out = rc_array_new();
                for (int64_t i = 0; i < src->length; i++) rc_array_push(out, src->data[i]);
                // stable insertion sort (matches Go's SliceStable ordering)
                for (int64_t i = 1; i < out->length; i++) {
                    Value key = out->data[i];
                    int64_t j = i - 1;
                    while (j >= 0 && native_less(key, out->data[j])) {
                        out->data[j + 1] = out->data[j];
                        j--;
                    }
                    out->data[j + 1] = key;
                }
                return val_array(out);
            }
        case 39: // reverse(arr) -> new reversed array
            {
                if (a[0].kind != VAL_ARRAY) fatal("reverse() expects an array");
                RcArray* src = a[0].as.arr;
                RcArray* out = rc_array_new();
                for (int64_t i = src->length - 1; i >= 0; i--) rc_array_push(out, src->data[i]);
                return val_array(out);
            }
        case 40: // slice(x, start, end) -> subarray/substring [start, end), safe bounds
            {
                // Polymorphic over array|string so `xs[a..b]` and `s[a..b]` can
                // lower to the SAME call — the parser cannot know the operand's
                // type (10.9). Must mirror main.go case 40 exactly.
                if (a[0].kind == VAL_STR) {
                    char* s = value_to_string(a[0]);
                    int64_t st = (a[1].kind == VAL_INT) ? a[1].as.i : (int64_t)value_as_float(a[1]);
                    int64_t en = (a[2].kind == VAL_INT) ? a[2].as.i : (int64_t)value_as_float(a[2]);
                    if (st < 0) st = 0;
                    int64_t bs = 0, be = 0;
                    if (en > st) pyro_utf8_substr_bounds(s, (int64_t)strlen(s), st, en - st, &bs, &be);
                    Value res = val_str(s + bs, be - bs);
                    free(s);
                    return res;
                }
                if (a[0].kind != VAL_ARRAY) fatal("slice() expects an array or a string");
                RcArray* src = a[0].as.arr;
                int64_t n = src->length;
                int64_t start = (a[1].kind == VAL_INT) ? a[1].as.i : (int64_t)value_as_float(a[1]);
                int64_t end   = (a[2].kind == VAL_INT) ? a[2].as.i : (int64_t)value_as_float(a[2]);
                if (start < 0) start = 0;
                if (end > n) end = n;
                if (start > end) start = end;
                RcArray* out = rc_array_new();
                for (int64_t i = start; i < end; i++) rc_array_push(out, src->data[i]);
                return val_array(out);
            }
        case 41: // index_of(arr, x) -> first index by value equality, else -1
            {
                if (a[0].kind != VAL_ARRAY) fatal("index_of() expects an array");
                RcArray* src = a[0].as.arr;
                for (int64_t i = 0; i < src->length; i++) {
                    if (value_eq(src->data[i], a[1])) return val_int(i);
                }
                return val_int(-1);
            }
        case 42: // pad_start(s, width, pad) -> string
        case 43: // pad_end(s, width, pad) -> string
            {
                char* s = value_to_string(a[0]);
                char* pad = value_to_string(a[2]);
                int width = (a[1].kind == VAL_INT) ? (int)a[1].as.i : (int)value_as_float(a[1]);
                char* padded = native_pad(s, width, pad, id == 42);
                Value res = val_str(padded, (int64_t)strlen(padded));
                free(s); free(pad); free(padded);
                return res;
            }
        case 44: // concat(a, b) -> new array (elements of a then b)
            {
                if (a[0].kind != VAL_ARRAY || a[1].kind != VAL_ARRAY)
                    fatal("concat() expects two arrays");
                RcArray* out = rc_array_new();
                for (int64_t i = 0; i < a[0].as.arr->length; i++) rc_array_push(out, a[0].as.arr->data[i]);
                for (int64_t i = 0; i < a[1].as.arr->length; i++) rc_array_push(out, a[1].as.arr->data[i]);
                return val_array(out);
            }
        case 45: // count(arr, x) -> number of elements equal to x
            {
                if (a[0].kind != VAL_ARRAY) fatal("count() expects an array");
                RcArray* src = a[0].as.arr;
                int64_t n = 0;
                for (int64_t i = 0; i < src->length; i++)
                    if (value_eq(src->data[i], a[1])) n++;
                return val_int(n);
            }
        case 46: // sum(arr) -> int if all int, else number
            {
                if (a[0].kind != VAL_ARRAY) fatal("sum() expects an array");
                RcArray* src = a[0].as.arr;
                bool all_int = true;
                for (int64_t i = 0; i < src->length; i++)
                    if (src->data[i].kind == VAL_FLOAT) all_int = false;
                if (all_int) {
                    int64_t t = 0;
                    for (int64_t i = 0; i < src->length; i++) t += src->data[i].as.i;
                    return val_int(t);
                }
                double t = 0;
                for (int64_t i = 0; i < src->length; i++) t += value_as_float(src->data[i]);
                return val_float(t);
            }
        case 47: // now_ms() -> int
            return val_int(pyro_get_now_ms());
        case 48: // monotonic_ms() -> int
            return val_int(pyro_get_mono_ms());
        case 49: // random() -> number [0.0, 1.0)
            {
                double r = (double)(splitmix64_next() >> 11) / 9007199254740992.0;
                return val_float(r);
            }
        case 50: // random_int(lo, hi) -> int inclusive
            {
                int64_t lo = (a[0].kind == VAL_INT) ? a[0].as.i : (int64_t)value_as_float(a[0]);
                int64_t hi = (a[1].kind == VAL_INT) ? a[1].as.i : (int64_t)value_as_float(a[1]);
                if (hi < lo) { int64_t tmp = lo; lo = hi; hi = tmp; }
                uint64_t span = (uint64_t)(hi - lo + 1);
                int64_t res = lo + (int64_t)(splitmix64_next() % span);
                return val_int(res);
            }
        case 51: // seed(n) -> void/null
            {
                int64_t n = (a[0].kind == VAL_INT) ? a[0].as.i : (int64_t)value_as_float(a[0]);
                g_c_prng_state = (uint64_t)n;
                return val_null();
            }
        // ── HTTP server, roadmap 11.6 ──
        case 52: // http_listen(port) -> bool
            {
                cap_net("listen", "http_listen()");
                if (!http_wsa_ready()) return val_bool(false);
                if (g_http_srv != PYRO_BADSOCK) pyro_closesock(g_http_srv);
                int64_t port = (a[0].kind == VAL_INT) ? a[0].as.i : (int64_t)value_as_float(a[0]);
                pyro_sock srv = socket(AF_INET, SOCK_STREAM, 0);
                if (srv == PYRO_BADSOCK) return val_bool(false);
                int yes = 1;
                setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof(yes));
                struct sockaddr_in addr;
                memset(&addr, 0, sizeof(addr));
                addr.sin_family = AF_INET;
                addr.sin_addr.s_addr = htonl(INADDR_ANY);
                addr.sin_port = htons((unsigned short)port);
                if (bind(srv, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
                    pyro_closesock(srv); return val_bool(false);
                }
                if (listen(srv, 16) != 0) { pyro_closesock(srv); return val_bool(false); }
                g_http_srv = srv;
                return val_bool(true);
            }
        case 53: // http_accept() -> map{method,path,query,body} or null
            {
                if (g_http_srv == PYRO_BADSOCK)
                    fatal("http_accept() called before http_listen()");
                if (g_http_conn != PYRO_BADSOCK) {
                    // previous request never answered: close rather than leak
                    pyro_closesock(g_http_conn);
                    g_http_conn = PYRO_BADSOCK;
                }
                // Always returns a MAP, never null — mirrors main.go. `req == null`
                // cannot be written reliably today (equality compares containers
                // by their zero int), so a failed or malformed accept is signalled
                // by an empty method instead.
                char method[16], path[2048], query[2048];
                char* body = NULL;
                method[0] = '\0'; path[0] = '\0'; query[0] = '\0';
                pyro_sock c = accept(g_http_srv, NULL, NULL);
                char* hdrs = NULL;
                if (c != PYRO_BADSOCK) sock_set_nonblocking(c);
                if (c != PYRO_BADSOCK &&
                    !http_read_request(c, method, sizeof(method), path, sizeof(path),
                                       query, sizeof(query), &body, &hdrs,
                                       http_clock_ms() + http_env_ms("PYRO_HTTP_TIMEOUT_MS",
                                                                     PYRO_HTTP_SERVER_TIMEOUT_MS))) {
                    pyro_closesock(c);
                    c = PYRO_BADSOCK;
                    method[0] = '\0'; path[0] = '\0'; query[0] = '\0';
                    if (body) { free(body); body = NULL; }
                    if (hdrs) { free(hdrs); hdrs = NULL; }
                }
                g_http_conn = c;
                RcMap* m = rc_map_new();
                rc_map_set(m, val_str("method", 6), val_str(method, (int64_t)strlen(method)));
                rc_map_set(m, val_str("path",   4), val_str(path,   (int64_t)strlen(path)));
                rc_map_set(m, val_str("query",  5), val_str(query,  (int64_t)strlen(query)));
                rc_map_set(m, val_str("body",   4), val_str(body ? body : "",
                                                            body ? (int64_t)strlen(body) : 0));
                if (body) free(body);
                // Headers share the flat map under a `header:` prefix — same
                // keys the Go VM produces.
                if (hdrs) {
                    char* line = hdrs;
                    while (line && *line) {
                        char* nl = strchr(line, '\n');
                        if (nl) *nl = '\0';
                        char* colon = strchr(line, ':');
                        if (colon) {
                            *colon = '\0';
                            char key[160];
                            snprintf(key, sizeof(key), "header:%s", line);
                            rc_map_set(m, val_str(key, (int64_t)strlen(key)),
                                       val_str(colon + 1, (int64_t)strlen(colon + 1)));
                        }
                        line = nl ? nl + 1 : NULL;
                    }
                    free(hdrs);
                }
                return val_map(m);
            }
        case 54: // http_respond(status, content_type, body) -> bool
            {
                if (g_http_conn == PYRO_BADSOCK) return val_bool(false);
                int64_t status = (a[0].kind == VAL_INT) ? a[0].as.i : (int64_t)value_as_float(a[0]);
                char* ctype = value_to_string(a[1]);
                char* payload = value_to_string(a[2]);
                size_t plen = strlen(payload);
                size_t need = plen + strlen(ctype) + 256;
                char* resp = (char*)malloc(need);
                int ok = 0;
                if (resp) {
                    int n = snprintf(resp, need,
                        "HTTP/1.1 %lld %s\r\nContent-Type: %s\r\nContent-Length: %lld\r\n"
                        "Connection: close\r\n\r\n%s",
                        (long long)status, http_status_text(status), ctype,
                        (long long)plen, payload);
                    // A client that stops reading must not hold the server either.
                    ok = n > 0 && sock_send_all(g_http_conn, resp, (size_t)n,
                             http_clock_ms() + http_env_ms("PYRO_HTTP_TIMEOUT_MS",
                                                           PYRO_HTTP_SERVER_TIMEOUT_MS));
                    free(resp);
                }
                free(ctype); free(payload);
                pyro_closesock(g_http_conn);
                g_http_conn = PYRO_BADSOCK;
                return val_bool(ok);
            }
        // ── filesystem & process, roadmap 11.7 ──
        // Pure queries are ungated; anything that mutates the machine or reads
        // its environment is sandbox-gated, matching read_file/write_bytes.
        case 55: // file_exists(path) -> bool
            {
                char* p = value_to_string(a[0]);
#ifdef _WIN32
                WIN32_FILE_ATTRIBUTE_DATA d;
                bool ok = (pyro_attrs(p, &d) == 0);
#else
                struct stat st;
                bool ok = (stat(p, &st) == 0);
#endif
                free(p);
                return val_bool(ok);
            }
        case 56: // is_dir(path) -> bool
            {
                char* p = value_to_string(a[0]);
                bool ok = pyro_is_dir(p) != 0;
                free(p);
                return val_bool(ok);
            }
        case 57: // list_dir(path) -> string[] (names only, sorted; empty on error)
#ifdef _WIN32
            {
                char* p = value_to_string(a[0]);
                RcArray* out = rc_array_new();
                char** names = NULL;
                int n = 0, cap = 0;
                size_t plen = strlen(p);
                char* pat = (char*)malloc(plen + 3);
                if (!pat) { free(p); return val_array(out); }
                memcpy(pat, p, plen);
                pat[plen] = '\\'; pat[plen + 1] = '*'; pat[plen + 2] = '\0';
                free(p);
                wchar_t* wp = pyro_wpath(pat);
                free(pat);
                if (!wp) return val_array(out);
                WIN32_FIND_DATAW fd;
                HANDLE h = FindFirstFileW(wp, &fd);
                free(wp);
                if (h == INVALID_HANDLE_VALUE) return val_array(out);
                do {
                    if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                    char* u8 = pyro_utf8(fd.cFileName);
                    if (!u8) continue;
                    if (n == cap) {
                        cap = cap ? cap * 2 : 16;
                        char** grown = (char**)realloc(names, (size_t)cap * sizeof(char*));
                        if (!grown) { free(u8); break; }
                        names = grown;
                    }
                    names[n++] = u8;
                } while (FindNextFileW(h, &fd));
                FindClose(h);
                if (names) {
                    qsort(names, (size_t)n, sizeof(char*), pyro_name_cmp);
                    for (int i = 0; i < n; i++) {
                        rc_array_push(out, val_str(names[i], (int64_t)strlen(names[i])));
                        free(names[i]);
                    }
                    free(names);
                }
                return val_array(out);
            }
#else
            {
                char* p = value_to_string(a[0]);
                RcArray* out = rc_array_new();
                DIR* d = opendir(p);
                free(p);
                if (!d) return val_array(out);
                char** names = NULL;
                int n = 0, cap = 0;
                struct dirent* e;
                while ((e = readdir(d)) != NULL) {
                    if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
                    if (n == cap) {
                        cap = cap ? cap * 2 : 16;
                        char** grown = (char**)realloc(names, (size_t)cap * sizeof(char*));
                        if (!grown) break;
                        names = grown;
                    }
                    names[n++] = pyro_strdup(e->d_name);
                }
                closedir(d);
                if (names) {
                    qsort(names, (size_t)n, sizeof(char*), pyro_name_cmp);
                    for (int i = 0; i < n; i++) {
                        rc_array_push(out, val_str(names[i], (int64_t)strlen(names[i])));
                        free(names[i]);
                    }
                    free(names);
                }
                return val_array(out);
            }
#endif
        case 58: // make_dir(path) -> bool (creates parents)
            {
                char* p = value_to_string(a[0]);
                cap_fs(false, p, "make_dir()");
                bool ok = pyro_mkdir_all(p) != 0;
                free(p);
                return val_bool(ok);
            }
        case 59: // delete_file(path) -> bool  (deliberately NOT recursive)
            {
                // FILES ONLY — see the note in main.go case 59. POSIX remove()
                // would delete an empty directory; MSVCRT's would not.
                char* p = value_to_string(a[0]);
                cap_fs(false, p, "delete_file()");
                bool ok = false;
                if (!pyro_is_dir(p)) ok = (pyro_remove(p) == 0);
                free(p);
                return val_bool(ok);
            }
        case 60: // file_size(path) -> int (-1 when it cannot be read)
            {
                char* p = value_to_string(a[0]);
#ifdef _WIN32
                WIN32_FILE_ATTRIBUTE_DATA d;
                int64_t sz = (pyro_attrs(p, &d) == 0)
                    ? (((int64_t)d.nFileSizeHigh << 32) | (int64_t)d.nFileSizeLow)
                    : -1;
#else
                struct stat st;
                int64_t sz = (stat(p, &st) == 0) ? (int64_t)st.st_size : -1;
#endif
                free(p);
                return val_int(sz);
            }
        case 61: // write_file(path, content) -> bool
            {
                char* p = value_to_string(a[0]);
                cap_fs(false, p, "write_file()");
                char* c = value_to_string(a[1]);
                FILE* f = pyro_fopen(p, "wb");
                bool ok = false;
                if (f) {
                    size_t len = strlen(c);
                    ok = (fwrite(c, 1, len, f) == len);
                    fclose(f);
                }
                free(p); free(c);
                return val_bool(ok);
            }
        case 62: // env(name) -> string ("" when unset)
            {
                char* n = value_to_string(a[0]);
                cap_env(n, "env()");
                const char* v = getenv(n);
                free(n);
                return val_str(v ? v : "", v ? (int64_t)strlen(v) : 0);
            }
        case 63: // exec(cmd) -> string (stdout; "" on failure)
            {
                char* cmd = value_to_string(a[0]);
                cap_exec(cmd, "exec()");
#ifdef _WIN32
                FILE* pipe = _popen(cmd, "r");
#else
                FILE* pipe = popen(cmd, "r");
#endif
                free(cmd);
                if (!pipe) return val_str("", 0);
                char* buf = NULL;
                size_t len = 0, cap = 0;
                char chunk[4096];
                size_t got;
                while ((got = fread(chunk, 1, sizeof(chunk), pipe)) > 0) {
                    if (len + got + 1 > cap) {
                        size_t want = (len + got + 1) * 2;
                        char* grown = (char*)realloc(buf, want);
                        if (!grown) break;
                        buf = grown; cap = want;
                    }
                    memcpy(buf + len, chunk, got);
                    len += got;
                }
#ifdef _WIN32
                _pclose(pipe);
#else
                pclose(pipe);
#endif
                if (!buf) return val_str("", 0);
                buf[len] = '\0';
                Value res = val_str(buf, (int64_t)len);
                free(buf);
                return res;
            }
        // ── persistence, roadmap 11.8 ──
        case 64: // write_file_atomic(path, content) -> bool
            {
                // Sibling temp file + flush + rename. See the note in main.go:
                // a reader sees the old file or the new one, never the
                // truncated middle a plain write leaves after a crash.
                char* path = value_to_string(a[0]);
                cap_fs(false, path, "write_file_atomic()");
                char* data = value_to_string(a[1]);
                size_t plen = strlen(path);
                char* tmp = (char*)malloc(plen + 5);
                bool ok = false;
                if (tmp) {
                    memcpy(tmp, path, plen);
                    memcpy(tmp + plen, ".tmp", 5);
                    FILE* f = pyro_fopen(tmp, "wb");
                    if (f) {
                        size_t dlen = strlen(data);
                        ok = (fwrite(data, 1, dlen, f) == dlen);
                        if (ok) ok = (fflush(f) == 0);
                        fclose(f);
                        if (ok) {
#ifdef _WIN32
                            // rename() fails on Windows when the target exists;
                            // MoveFileEx replaces it in one step.
                            ok = MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING) != 0;
#else
                            ok = (pyro_rename(tmp, path) == 0);
#endif
                        }
                        if (!ok) pyro_remove(tmp);
                    }
                    free(tmp);
                }
                free(path); free(data);
                return val_bool(ok);
            }
        case 65: // url_decode(s) -> string ('+' is a space; bad escapes pass through)
            {
                char* in = value_to_string(a[0]);
                size_t n = strlen(in);
                char* out = (char*)malloc(n + 1);
                size_t j = 0;
                for (size_t i = 0; i < n; i++) {
                    if (in[i] == '+') {
                        out[j++] = ' ';
                    } else if (in[i] == '%' && i + 2 < n) {
                        int hi = pyro_unhex(in[i + 1]), lo = pyro_unhex(in[i + 2]);
                        if (hi >= 0 && lo >= 0) { out[j++] = (char)(hi * 16 + lo); i += 2; }
                        else                    { out[j++] = in[i]; }
                    } else {
                        out[j++] = in[i];
                    }
                }
                out[j] = '\0';
                Value res = val_str(out, (int64_t)j);
                free(in); free(out);
                return res;
            }
        case 66: // url_encode(s) -> string
            {
                static const char* HEXD = "0123456789ABCDEF";
                char* in = value_to_string(a[0]);
                size_t n = strlen(in);
                char* out = (char*)malloc(n * 3 + 1);
                size_t j = 0;
                for (size_t i = 0; i < n; i++) {
                    unsigned char ch = (unsigned char)in[i];
                    if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                        (ch >= '0' && ch <= '9') ||
                        ch == '-' || ch == '_' || ch == '.' || ch == '~') {
                        out[j++] = (char)ch;
                    } else {
                        out[j++] = '%';
                        out[j++] = HEXD[ch >> 4];
                        out[j++] = HEXD[ch & 0x0F];
                    }
                }
                out[j] = '\0';
                Value res = val_str(out, (int64_t)j);
                free(in); free(out);
                return res;
            }
        // ── embedded assets, roadmap 11.9 ──
        case 67: // asset(name) -> string ("" when absent)
            {
                char* want = value_to_string(a[0]);
                Value res = val_str("", 0);
                for (int i = 0; i < g_nassets; i++) {
                    if (strcmp(g_assets[i].name, want) == 0) {
                        res = val_str(g_assets[i].data, g_assets[i].len);
                        break;
                    }
                }
                free(want);
                return res;
            }
        case 68: // asset_names() -> string[] (sorted, as in the Go VM)
            {
                RcArray* out = rc_array_new();
                for (int i = 0; i < g_nassets; i++) {
                    rc_array_push(out, val_str(g_assets[i].name,
                                               (int64_t)strlen(g_assets[i].name)));
                }
                return val_array(out);
            }
        case 69: // sha256(s) -> lowercase hex string
            {
                char* s = value_to_string(a[0]);
                unsigned char dig[32];
                char hex[65];
                _pyro_sha256_raw((const unsigned char*)s, strlen(s), dig);
                free(s);
                _pyro_hex_encode(dig, 32, hex);
                return val_str(hex, 64);
            }
        case 70: // hmac_sha256(key, msg) -> lowercase hex string
            {
                char* k = value_to_string(a[0]);
                char* m = value_to_string(a[1]);
                unsigned char dig[32];
                char hex[65];
                _pyro_hmac_sha256_raw((const unsigned char*)k, strlen(k),
                                      (const unsigned char*)m, strlen(m), dig);
                free(k); free(m);
                _pyro_hex_encode(dig, 32, hex);
                return val_str(hex, 64);
            }
        case 71: // random_token(n) -> 2*n lowercase hex chars from OS CSPRNG
            {
                int64_t n = (a[0].kind == VAL_FLOAT ? (int64_t)a[0].as.f : a[0].as.i);
                if (n <= 0) return val_str("", 0);
                unsigned char* buf = (unsigned char*)malloc((size_t)n);
                char* hex = (char*)malloc((size_t)n * 2 + 1);
                if (!buf || !hex) { free(buf); free(hex); fatal("random_token: out of memory"); }
                bool ok = false;
#ifdef _WIN32
                typedef unsigned char (WINAPI *RtlGenRandomFn)(void*, unsigned long);
                HMODULE adv = LoadLibraryA("advapi32.dll");
                if (adv) {
                    RtlGenRandomFn rgr = (RtlGenRandomFn)GetProcAddress(adv, "SystemFunction036");
                    if (rgr && rgr(buf, (unsigned long)n)) ok = true;
                    FreeLibrary(adv);
                }
#else
                FILE* ur = fopen("/dev/urandom", "rb");
                if (ur) {
                    ok = (fread(buf, 1, (size_t)n, ur) == (size_t)n);
                    fclose(ur);
                }
#endif
                if (!ok) { free(buf); free(hex); fatal("random_token: OS CSPRNG failed"); }
                _pyro_hex_encode(buf, (size_t)n, hex);
                Value res = val_str(hex, n * 2);
                free(buf); free(hex);
                return res;
            }
        case 72: // append_file(path, text) -> bool (UTF-8 path via pyro_fopen)
            {
                char* path = value_to_string(a[0]);
                cap_fs(false, path, "append_file()");
                char* data = value_to_string(a[1]);
                FILE* f = pyro_fopen(path, "ab");
                bool ok = false;
                if (f) {
                    size_t dlen = strlen(data);
                    ok = (fwrite(data, 1, dlen, f) == dlen);
                    fclose(f);
                }
                free(path); free(data);
                return val_bool(ok);
            }
        case 73: // typeof(v) -> string
            {
                const char* tn = "unknown";
                switch (a[0].kind) {
                    case VAL_NULL:  tn = "null"; break;
                    case VAL_BOOL:  tn = "bool"; break;
                    case VAL_INT:   tn = "int"; break;
                    case VAL_FLOAT: tn = "number"; break;
                    case VAL_STR:   tn = "string"; break;
                    case VAL_ARRAY: tn = "array"; break;
                    case VAL_MAP:   tn = "map"; break;
                    case VAL_FUNC:  tn = "fn"; break;
                }
                return val_str(tn, (int64_t)strlen(tn));
            }
        case 74: // byte_len(s) -> UTF-8 byte length (#30)
            {
                if (a[0].kind == VAL_STR && a[0].as.str) return val_int(a[0].as.str->length);
                char* s = value_to_string(a[0]);
                int64_t n = (int64_t)strlen(s);
                free(s);
                return val_int(n);
            }
        case 75: // read_bytes(path) -> int[] (0..255; empty on error)
            {
                char* path = value_to_string(a[0]);
                cap_fs(true, path, "read_bytes()");
                RcArray* arr = rc_array_new();
                FILE* f = pyro_fopen(path, "rb");
                if (f) {
                    fseek(f, 0, SEEK_END);
                    long sz = ftell(f);
                    fseek(f, 0, SEEK_SET);
                    if (sz > 0) {
                        unsigned char* buf = (unsigned char*)malloc((size_t)sz);
                        if (buf) {
                            size_t nr = fread(buf, 1, (size_t)sz, f);
                            for (size_t i = 0; i < nr; i++) {
                                Value bv = val_int((int64_t)buf[i]);
                                rc_array_push(arr, bv);
                            }
                            free(buf);
                        }
                    }
                    fclose(f);
                }
                free(path);
                Value out = { .kind = VAL_ARRAY, .as.arr = arr };
                return out;
            }
        case 76: // self_exe() -> string
            {
#ifdef _WIN32
                wchar_t wbuf[4096];
                DWORD n = GetModuleFileNameW(NULL, wbuf, 4096);
                if (n == 0 || n >= 4096) return val_str("", 0);
                int ulen = WideCharToMultiByte(CP_UTF8, 0, wbuf, (int)n, NULL, 0, NULL, NULL);
                if (ulen <= 0) return val_str("", 0);
                char* ubuf = (char*)malloc((size_t)ulen + 1);
                if (!ubuf) return val_str("", 0);
                WideCharToMultiByte(CP_UTF8, 0, wbuf, (int)n, ubuf, ulen, NULL, NULL);
                ubuf[ulen] = '\0';
                Value res = val_str(ubuf, (int64_t)ulen);
                free(ubuf);
                return res;
#else
                char buf[4096];
                ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
                if (n <= 0) return val_str("", 0);
                buf[n] = '\0';
                return val_str(buf, (int64_t)n);
#endif
            }
        case 77: // run_pyro(path, args) -> int
            {
                char* path = value_to_string(a[0]);
                cap_fs(true, path, "run_pyro()");
                int rc = 1;
                if (g_run_hook) {
                    int c_argc = 0;
                    char** c_argv = NULL;
                    if (a[1].kind == VAL_ARRAY && a[1].as.arr && a[1].as.arr->length > 0) {
                        c_argc = (int)a[1].as.arr->length;
                        c_argv = (char**)malloc(sizeof(char*) * (size_t)c_argc);
                        for (int i = 0; i < c_argc; i++) {
                            c_argv[i] = value_to_string(a[1].as.arr->data[i]);
                        }
                    }
                    rc = g_run_hook(path, c_argc, c_argv);
                    for (int i = 0; i < c_argc; i++) free(c_argv[i]);
                    free(c_argv);
                } else {
                    fprintf(stderr, "[Pyro VM] run_pyro() is only supported inside the Pyro VM\n");
                }
                free(path);
                return val_int((int64_t)rc);
            }
        case 78: // pyro_run_capture(path, args, force_sandbox) -> map
            {
                char* path = value_to_string(a[0]);
                cap_fs(true, path, "pyro_run_capture()");
                free(path);
                RcMap* m = rc_map_new();
                Value k_ok = val_str("ok", 2), k_ec = val_str("exit_code", 9);
                Value k_out = val_str("stdout", 6), k_err = val_str("error", 5), k_dur = val_str("duration_ms", 11);
                Value v_err = val_str("pyro_run_capture() requires the Go or C# Pyro VM host", 53);
                rc_map_set(m, k_ok, val_bool(false));
                rc_map_set(m, k_ec, val_int(1));
                rc_map_set(m, k_out, val_str("", 0));
                rc_map_set(m, k_err, v_err);
                rc_map_set(m, k_dur, val_int(0));
                release_value(k_ok); release_value(k_ec); release_value(k_out); release_value(k_err); release_value(k_dur); release_value(v_err);
                Value out = { .kind = VAL_MAP, .as.map = m };
                return out;
            }
        case 79: // pyro_call(path, fn_name, fn_args, force_sandbox) -> map
            {
                char* path = value_to_string(a[0]);
                cap_fs(true, path, "pyro_call()");
                free(path);
                RcMap* m = rc_map_new();
                Value k_ok = val_str("ok", 2), k_ec = val_str("exit_code", 9), k_res = val_str("result", 6);
                Value k_out = val_str("stdout", 6), k_err = val_str("error", 5), k_dur = val_str("duration_ms", 11);
                Value v_err = val_str("pyro_call() requires the Go or C# Pyro VM host", 46);
                rc_map_set(m, k_ok, val_bool(false));
                rc_map_set(m, k_ec, val_int(1));
                rc_map_set(m, k_res, val_null());
                rc_map_set(m, k_out, val_str("", 0));
                rc_map_set(m, k_err, v_err);
                rc_map_set(m, k_dur, val_int(0));
                release_value(k_ok); release_value(k_ec); release_value(k_res); release_value(k_out); release_value(k_err); release_value(k_dur); release_value(v_err);
                Value out = { .kind = VAL_MAP, .as.map = m };
                return out;
            }
        case 80: // polyglot_exec(lang, code, input_json) -> map
            {
                char* lang = value_to_string(a[0]);
                cap_exec(lang, "polyglot_exec()");
                free(lang);
                RcMap* m = rc_map_new();
                Value k_ok = val_str("ok", 2), k_ec = val_str("exit_code", 9);
                Value k_out = val_str("stdout", 6), k_err = val_str("stderr", 6), k_dur = val_str("duration_ms", 11);
                Value v_err = val_str("polyglot_exec() requires the Go/C# Pyro VM or go/node/python backend", 68);
                rc_map_set(m, k_ok, val_bool(false));
                rc_map_set(m, k_ec, val_int(1));
                rc_map_set(m, k_out, val_str("", 0));
                rc_map_set(m, k_err, v_err);
                rc_map_set(m, k_dur, val_int(0));
                release_value(k_ok); release_value(k_ec); release_value(k_out); release_value(k_err); release_value(k_dur); release_value(v_err);
                Value out = { .kind = VAL_MAP, .as.map = m };
                return out;
            }
        case 81: // cpu_count() -> int
            {
#ifdef _WIN32
                SYSTEM_INFO si;
                GetSystemInfo(&si);
                return val_int(si.dwNumberOfProcessors > 0 ? (int64_t)si.dwNumberOfProcessors : 1);
#else
                long n = sysconf(_SC_NPROCESSORS_ONLN);
                return val_int(n > 0 ? (int64_t)n : 1);
#endif
            }
        case 82: case 83: case 84: case 85: case 86: case 87: case 88:
        case 89: case 90: case 91: case 92: case 93: case 94: case 95: case 96:
            fatal("multi-threading natives (82-96) require the Go or C# Pyro VM, or --backend go");
            return val_null();
        case 97: return val_float(sin(value_as_float(a[0])));
        case 98: return val_float(cos(value_as_float(a[0])));
        case 99: return val_float(tan(value_as_float(a[0])));
        case 100: return val_float(atan2(value_as_float(a[0]), value_as_float(a[1])));
        case 101: return val_float(exp(value_as_float(a[0])));
        case 102: return val_float(log(value_as_float(a[0])));
        case 103: return val_int(pyro_get_mono_ms() * 1000LL);
        case 104: case 105: case 106: case 107: case 108:
        case 109: case 110: case 111: case 112: case 113:
        case 114: case 115: case 116: case 117: case 118: case 119:
            {
                /* Shared typed float buffers (104-108) & native RGBA surfaces (109-119) */
                typedef struct { double* data; int64_t len; } PyroFBuf;
                typedef struct { int w, h; uint32_t* pix; float* zbuf; } PyroSurf;
                static PyroFBuf g_fbufs[256];
                static int g_nfbufs = 0;
                static PyroSurf g_surfs[128];
                static int g_nsurfs = 0;
                if (id == 104) {
                    int64_t n = (a[0].kind == VAL_INT) ? a[0].as.i : (int64_t)value_as_float(a[0]);
                    if (n < 0) n = 0;
                    if (n > 16777216) { fatal("[Cryo Security] ResourceLimit: fbuf_new exceeds max elements (16777216)"); return val_int(0); }
                    if (g_nfbufs >= 256) { fatal("[Cryo Security] ResourceLimit: maximum fbuf handles (256) exceeded"); return val_int(0); }
                    int idx = g_nfbufs++;
                    g_fbufs[idx].data = (double*)calloc((size_t)(n > 0 ? n : 1), sizeof(double));
                    g_fbufs[idx].len = n;
                    return val_int((int64_t)(idx + 1));
                }
                if (id == 105) {
                    int64_t h = a[0].as.i - 1, ix = a[1].as.i;
                    if (h >= 0 && h < g_nfbufs && g_fbufs[h].data && ix >= 0 && ix < g_fbufs[h].len)
                        return val_float(g_fbufs[h].data[ix]);
                    return val_float(0.0);
                }
                if (id == 106) {
                    int64_t h = a[0].as.i - 1, ix = a[1].as.i;
                    if (h >= 0 && h < g_nfbufs && g_fbufs[h].data && ix >= 0 && ix < g_fbufs[h].len)
                        g_fbufs[h].data[ix] = value_as_float(a[2]);
                    return val_null();
                }
                if (id == 107) {
                    int64_t h = a[0].as.i - 1;
                    return val_int((h >= 0 && h < g_nfbufs && g_fbufs[h].data) ? g_fbufs[h].len : 0);
                }
                if (id == 108) {
                    int64_t h = a[0].as.i - 1;
                    if (h >= 0 && h < g_nfbufs && g_fbufs[h].data) { free(g_fbufs[h].data); g_fbufs[h].data = NULL; g_fbufs[h].len = 0; }
                    return val_null();
                }
                if (id == 109) {
                    int64_t w64 = a[0].as.i, h64 = a[1].as.i;
                    if (w64 < 1) w64 = 1;
                    if (h64 < 1) h64 = 1;
                    if (w64 > 8192 || h64 > 8192 || w64 * h64 > 16777216) {
                        fatal("[Cryo Security] ResourceLimit: surf_new exceeds safe limit (8192x8192 / 16777216 px)");
                        return val_int(0);
                    }
                    int w = (int)w64, hh = (int)h64;
                    if (g_nsurfs >= 128) { fatal("[Cryo Security] ResourceLimit: maximum surface handles (128) exceeded"); return val_int(0); }
                    int idx = g_nsurfs++;
                    size_t np = (size_t)w * (size_t)hh;
                    g_surfs[idx].w = w; g_surfs[idx].h = hh;
                    g_surfs[idx].pix = (uint32_t*)calloc(np, sizeof(uint32_t));
                    g_surfs[idx].zbuf = (float*)malloc(np * sizeof(float));
                    for (size_t i = 0; i < np; i++) g_surfs[idx].zbuf[i] = 1e30f;
                    return val_int((int64_t)(idx + 1));
                }
                int64_t sh = a[0].as.i - 1;
                if (sh < 0 || sh >= g_nsurfs || !g_surfs[sh].pix) return (id == 112) ? val_int(0) : (id == 118 ? val_bool(false) : val_null());
                PyroSurf* s = &g_surfs[sh];
                if (id == 110) {
                    uint32_t col = (uint32_t)a[1].as.i;
                    size_t np = (size_t)s->w * (size_t)s->h;
                    for (size_t i = 0; i < np; i++) { s->pix[i] = col; s->zbuf[i] = 1e30f; }
                    return val_null();
                }
                if (id == 111) {
                    int x = (int)a[1].as.i, y = (int)a[2].as.i;
                    if (x >= 0 && y >= 0 && x < s->w && y < s->h) s->pix[y * s->w + x] = (uint32_t)a[3].as.i;
                    return val_null();
                }
                if (id == 112) {
                    int x = (int)a[1].as.i, y = (int)a[2].as.i;
                    return val_int((x >= 0 && y >= 0 && x < s->w && y < s->h) ? (int64_t)s->pix[y * s->w + x] : 0);
                }
                if (id == 113) {
                    int x0 = (int)a[1].as.i, y0 = (int)a[2].as.i, x1 = x0 + (int)a[3].as.i, y1 = y0 + (int)a[4].as.i;
                    uint32_t col = (uint32_t)a[5].as.i;
                    if (x0 < 0) x0 = 0;
                    if (y0 < 0) y0 = 0;
                    if (x1 > s->w) x1 = s->w;
                    if (y1 > s->h) y1 = s->h;
                    for (int py = y0; py < y1; py++) for (int px = x0; px < x1; px++) s->pix[py * s->w + px] = col;
                    return val_null();
                }
                if (id == 114) {
                    int64_t x0 = a[1].as.i, y0 = a[2].as.i, x1 = a[3].as.i, y1 = a[4].as.i;
                    uint32_t col = (uint32_t)a[5].as.i;
                    int64_t dx = llabs(x1 - x0), dy = llabs(y1 - y0), sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1, err = dx - dy;
                    while (1) {
                        if (x0 >= 0 && y0 >= 0 && x0 < s->w && y0 < s->h) s->pix[y0 * s->w + x0] = col;
                        if (x0 == x1 && y0 == y1) break;
                        int64_t e2 = err * 2;
                        if (e2 > -dy) { err -= dy; x0 += sx; }
                        if (e2 < dx) { err += dx; y0 += sy; }
                    }
                    return val_null();
                }
                if (id == 115) {
                    int64_t cx = a[1].as.i, cy = a[2].as.i, r = a[3].as.i;
                    uint32_t col = (uint32_t)a[4].as.i;
                    if (r >= 0) {
                        int y0 = (int)(cy - r); if (y0 < 0) y0 = 0;
                        int y1 = (int)(cy + r); if (y1 >= s->h) y1 = s->h - 1;
                        for (int py = y0; py <= y1; py++) {
                            int64_t dy = py - cy, rem = r * r - dy * dy;
                            if (rem < 0) continue;
                            int sp = (int)sqrt((double)rem);
                            int x0 = (int)cx - sp; if (x0 < 0) x0 = 0;
                            int x1 = (int)cx + sp; if (x1 >= s->w) x1 = s->w - 1;
                            for (int px = x0; px <= x1; px++) s->pix[py * s->w + px] = col;
                        }
                    }
                    return val_null();
                }
                if (id == 116) {
                    if (a[1].kind == VAL_ARRAY && a[1].as.arr && a[1].as.arr->length >= 6) {
                        RcArray* arr = a[1].as.arr;
                        uint32_t col = (uint32_t)a[2].as.i;
                        bool useZ = arr->length >= 9;
                        double x0 = value_as_float(arr->data[0]), y0 = value_as_float(arr->data[1]), z0 = useZ ? value_as_float(arr->data[2]) : 0;
                        double x1 = value_as_float(arr->data[useZ ? 3 : 2]), y1 = value_as_float(arr->data[useZ ? 4 : 3]), z1 = useZ ? value_as_float(arr->data[5]) : 0;
                        double x2 = value_as_float(arr->data[useZ ? 6 : 4]), y2 = value_as_float(arr->data[useZ ? 7 : 5]), z2 = useZ ? value_as_float(arr->data[8]) : 0;
                        double area = (x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0);
                        if (area != 0) {
                            if (area < 0) { double t; t=x1;x1=x2;x2=t; t=y1;y1=y2;y2=t; t=z1;z1=z2;z2=t; area = -area; }
                            double invA = 1.0 / area;
                            int minX = (int)floor(fmin(x0, fmin(x1, x2))), maxX = (int)ceil(fmax(x0, fmax(x1, x2)));
                            int minY = (int)floor(fmin(y0, fmin(y1, y2))), maxY = (int)ceil(fmax(y0, fmax(y1, y2)));
                            if (minX < 0) minX = 0; if (minY < 0) minY = 0;
                            if (maxX >= s->w) maxX = s->w - 1; if (maxY >= s->h) maxY = s->h - 1;
                            for (int py = minY; py <= maxY; py++) {
                                double fy = py + 0.5;
                                for (int px = minX; px <= maxX; px++) {
                                    double fx = px + 0.5;
                                    double w0 = (x2-x1)*(fy-y1)-(y2-y1)*(fx-x1);
                                    double w1 = (x0-x2)*(fy-y2)-(y0-y2)*(fx-x2);
                                    double w2 = (x1-x0)*(fy-y0)-(y1-y0)*(fx-x0);
                                    if (w0 >= 0 && w1 >= 0 && w2 >= 0) {
                                        int idx = py * s->w + px;
                                        if (useZ) {
                                            float z = (float)((w0*z0 + w1*z1 + w2*z2) * invA);
                                            if (z >= s->zbuf[idx]) continue;
                                            s->zbuf[idx] = z;
                                        }
                                        s->pix[idx] = col;
                                    }
                                }
                            }
                        }
                    }
                    return val_null();
                }
                if (id == 117) {
                    int64_t srch = a[1].as.i - 1;
                    if (srch >= 0 && srch < g_nsurfs && g_surfs[srch].pix) {
                        PyroSurf* src = &g_surfs[srch];
                        int dx0 = (int)a[2].as.i, dy0 = (int)a[3].as.i;
                        for (int r = 0; r < src->h; r++) {
                            int dy = dy0 + r; if (dy < 0 || dy >= s->h) continue;
                            for (int c = 0; c < src->w; c++) {
                                int dx = dx0 + c; if (dx < 0 || dx >= s->w) continue;
                                uint32_t px = src->pix[r * src->w + c];
                                if (px >> 24) s->pix[dy * s->w + dx] = px;
                            }
                        }
                    }
                    return val_null();
                }
                if (id == 118) {
                    char* path = value_to_string(a[1]);
                    cap_fs(false, path, "surf_save_bmp()");
                    int w = s->w, h = s->h, stride = (w * 3 + 3) & ~3, imgSz = stride * h, fSz = 54 + imgSz;
                    unsigned char* buf = (unsigned char*)calloc((size_t)fSz, 1);
                    bool ok = false;
                    if (buf) {
                        buf[0] = 'B'; buf[1] = 'M';
                        buf[2]=(unsigned char)(fSz); buf[3]=(unsigned char)(fSz>>8); buf[4]=(unsigned char)(fSz>>16); buf[5]=(unsigned char)(fSz>>24);
                        buf[10]=54; buf[14]=40;
                        buf[18]=(unsigned char)(w); buf[19]=(unsigned char)(w>>8); buf[20]=(unsigned char)(w>>16); buf[21]=(unsigned char)(w>>24);
                        buf[22]=(unsigned char)(h); buf[23]=(unsigned char)(h>>8); buf[24]=(unsigned char)(h>>16); buf[25]=(unsigned char)(h>>24);
                        buf[26]=1; buf[28]=24;
                        buf[34]=(unsigned char)(imgSz); buf[35]=(unsigned char)(imgSz>>8); buf[36]=(unsigned char)(imgSz>>16); buf[37]=(unsigned char)(imgSz>>24);
                        for (int y = 0; y < h; y++) {
                            int sr = (h - 1 - y) * w, dof = 54 + y * stride;
                            for (int x = 0; x < w; x++) {
                                uint32_t c = s->pix[sr + x];
                                buf[dof + x*3 + 0] = (unsigned char)(c & 0xFF);
                                buf[dof + x*3 + 1] = (unsigned char)((c >> 8) & 0xFF);
                                buf[dof + x*3 + 2] = (unsigned char)((c >> 16) & 0xFF);
                            }
                        }
                        FILE* f = pyro_fopen(path, "wb");
                        if (f) { ok = (fwrite(buf, 1, (size_t)fSz, f) == (size_t)fSz); fclose(f); }
                        free(buf);
                    }
                    free(path);
                    return val_bool(ok);
                }
                if (id == 119) {
                    free(s->pix); free(s->zbuf); s->pix = NULL; s->zbuf = NULL; s->w = 0; s->h = 0;
                    return val_null();
                }
                return val_null();
            }
        case 126: case 127: case 128: case 129:
        case 130: case 131: case 132: case 133: case 134: case 135:
            pyro_fault("[Cryo] db_*, pfx_*, digest_b64, http_request, http_start and http_poll need the Go VM (cryoc bundle, not AOT C)");
            return val_null();
        case 120: case 121: case 122: case 123: case 124: case 125:
            {
                /* Phase 26: production crypto (120=sha512, 121=pbkdf2_sha256,
                 * 122=aes_gcm_encrypt, 123=aes_gcm_decrypt, 124=base64url_encode,
                 * 125=base64url_decode). AES-GCM is refused by name here: a portable
                 * C AES leaks its key through cache timing, so it stays with the VMs
                 * that have a vetted library underneath. */
                if (id == 120) {
                    char* s = value_to_string(a[0]);
                    unsigned char dig[64];
                    char hex[129];
                    _pyro_sha512_raw((const unsigned char*)s, strlen(s), dig);
                    free(s);
                    _pyro_hex_encode(dig, 64, hex);
                    return val_str(hex, 128);
                }
                if (id == 121) {
                    int64_t iters = a[2].kind == VAL_FLOAT ? (int64_t)a[2].as.f : a[2].as.i;
                    int64_t dklen = a[3].kind == VAL_FLOAT ? (int64_t)a[3].as.f : a[3].as.i;
                    if (iters < 1 || iters > 1000000 || dklen < 1 || dklen > 64) {
                        pyro_fault("[Cryo Crypto] pbkdf2_sha256: invalid parameters (iterations 1..1000000, dk_len 1..64)");
                        return val_null();
                    }
                    char* pw = value_to_string(a[0]);
                    char* salt = value_to_string(a[1]);
                    unsigned char dk[64];
                    char hex[129];
                    _pyro_pbkdf2_sha256_raw((const unsigned char*)pw, strlen(pw),
                                            (const unsigned char*)salt, strlen(salt),
                                            iters, dk, (size_t)dklen);
                    free(pw); free(salt);
                    _pyro_hex_encode(dk, (size_t)dklen, hex);
                    return val_str(hex, dklen * 2);
                }
                if (id == 124) {
                    static const char B64U[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
                    char* s = value_to_string(a[0]);
                    size_t n = strlen(s);
                    char* out = (char*)malloc((n * 4) / 3 + 8);
                    size_t oi = 0, i = 0;
                    while (i < n) {
                        uint32_t v = ((uint32_t)(unsigned char)s[i]) << 16;
                        int rem = (int)(n - i);
                        if (rem > 1) v |= ((uint32_t)(unsigned char)s[i + 1]) << 8;
                        if (rem > 2) v |= ((uint32_t)(unsigned char)s[i + 2]);
                        out[oi++] = B64U[(v >> 18) & 63];
                        out[oi++] = B64U[(v >> 12) & 63];
                        if (rem > 1) out[oi++] = B64U[(v >> 6) & 63];
                        if (rem > 2) out[oi++] = B64U[v & 63];
                        i += 3;
                    }
                    out[oi] = '\0';
                    Value r = val_str(out, (int64_t)oi);
                    free(out);
                    free(s);
                    return r;
                }
                if (id == 125) {
                    char* s = value_to_string(a[0]);
                    size_t n = strlen(s);
                    while (n > 0 && s[n - 1] == '=') n--;
                    char* out = (char*)malloc(n + 4);
                    size_t oi = 0;
                    uint32_t acc = 0; int bits = 0;
                    for (size_t i = 0; i < n; i++) {
                        unsigned char c = (unsigned char)s[i];
                        int v = -1;
                        if (c >= 'A' && c <= 'Z') v = c - 'A';
                        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
                        else if (c >= '0' && c <= '9') v = c - '0' + 52;
                        else if (c == '-' || c == '+') v = 62;
                        else if (c == '_' || c == '/') v = 63;
                        else { free(out); free(s); pyro_fault("[Cryo Crypto] base64url_decode: invalid base64url"); return val_null(); }
                        acc = (acc << 6) | (uint32_t)v;
                        bits += 6;
                        if (bits >= 8) { bits -= 8; out[oi++] = (char)((acc >> bits) & 0xFF); }
                    }
                    out[oi] = '\0';
                    Value r = val_str(out, (int64_t)oi);
                    free(out);
                    free(s);
                    return r;
                }
                fatal("[Cryo Crypto] aes_gcm_encrypt/aes_gcm_decrypt requires Pyro Go/C# VM or --backend go|node|python");
                return val_null();
            }
    }
    fatal("unknown native builtin");
    return val_null();
}

RcArray* split_str(const char* s, const char* sep) {
    RcArray* arr = rc_array_new();
    int64_t slen = strlen(s);
    int64_t seplen = strlen(sep);
    if (seplen == 0) {
        /* ONE CHARACTER per element, not one byte. The Go VM reaches this
         * through Go's strings.Split, whose empty separator steps RUNES, so
         * split("Ação", "") is four elements there and was six here — with
         * four half-characters in the middle. chars() is built on this, and
         * so is every helper built on chars(), which made the C VM corrupt
         * text that the Go VM handled correctly.
         *
         * A malformed sequence yields one byte and moves on, so data read
         * from a file or a socket cannot stall the loop. */
        for (int64_t i = 0; i < slen; ) {
            unsigned char c = (unsigned char)s[i];
            int64_t n = 1;
            if      ((c & 0xE0) == 0xC0) n = 2;
            else if ((c & 0xF0) == 0xE0) n = 3;
            else if ((c & 0xF8) == 0xF0) n = 4;
            if (i + n > slen) n = 1;              /* truncated at the end */
            Value ch = val_str(s + i, (size_t)n);
            rc_array_push(arr, ch);
            release_value(ch);
            i += n;
        }
        return arr;
    }
    const char* curr = s;
    const char* next;
    while ((next = strstr(curr, sep)) != NULL) {
        Value part = val_str(curr, next - curr);
        rc_array_push(arr, part);
        release_value(part);
        curr = next + seplen;
    }
    Value part = val_str(curr, strlen(curr));
    rc_array_push(arr, part);
    release_value(part);
    return arr;
}

RcString* join_arr(RcArray* arr, const char* sep) {
    size_t capacity = 1004;
    size_t length = 0;
    char* result = malloc(capacity);
    result[0] = '\0';
    size_t seplen = strlen(sep);
    for (int64_t i = 0; i < arr->length; i++) {
        if (i > 0) {
            if (length + seplen + 2 >= capacity) {
                capacity = (capacity + seplen) * 2;
                result = realloc(result, capacity);
            }
            strcat(result, sep);
            length += seplen;
        }
        char* estr = value_to_string(arr->data[i]);
        size_t elen = strlen(estr);
        if (length + elen + 2 >= capacity) {
            capacity = (capacity + elen) * 2;
            result = realloc(result, capacity);
        }
        strcat(result, estr);
        length += elen;
        free(estr);
    }
    RcString* rstr = new_rc_string(result, length);
    free(result);
    return rstr;
}

// ── Binary Operations Implementation ──────────────────────────
// Checked int64 arithmetic: 1 on overflow, else 0 with the result in *r.
// Signed overflow is undefined behaviour in C, so the portable branch detects
// it without performing it (CERT INT32-C); gcc/clang have builtins for it.
static int pyro_add_ovf(int64_t a, int64_t b, int64_t* r) {
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_add_overflow(a, b, r);
#else
    if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b)) return 1;
    *r = a + b;
    return 0;
#endif
}

static int pyro_sub_ovf(int64_t a, int64_t b, int64_t* r) {
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_sub_overflow(a, b, r);
#else
    if ((b < 0 && a > INT64_MAX + b) || (b > 0 && a < INT64_MIN + b)) return 1;
    *r = a - b;
    return 0;
#endif
}

static int pyro_mul_ovf(int64_t a, int64_t b, int64_t* r) {
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_mul_overflow(a, b, r);
#else
    if (a > 0) {
        if (b > 0) { if (a > INT64_MAX / b) return 1; }
        else       { if (b < INT64_MIN / a) return 1; }
    } else {
        if (b > 0) { if (a < INT64_MIN / b) return 1; }
        else       { if (a != 0 && b < INT64_MAX / a) return 1; }
    }
    *r = a * b;
    return 0;
#endif
}

Value bin_op(uint8_t op, Value a, Value b) {
    if (op == opADD && (a.kind == VAL_STR || b.kind == VAL_STR)) {
        return str_concat(a, b);
    }
    if (op == opEQ || op == opNE) {
        bool eq = value_eq(a, b);
        if (op == opNE) eq = !eq;
        return val_bool(eq);
    }
    if (a.kind == VAL_STR || b.kind == VAL_STR) {
        char* sa = value_to_string(a);
        char* sb = value_to_string(b);
        int cmp = strcmp(sa, sb);
        free(sa); free(sb);
        switch (op) {
            case opLT: return val_bool(cmp < 0);
            case opGT: return val_bool(cmp > 0);
            case opLE: return val_bool(cmp <= 0);
            case opGE: return val_bool(cmp >= 0);
        }
    }
    if (a.kind == VAL_FLOAT || b.kind == VAL_FLOAT) {
        double x = value_as_float(a);
        double y = value_as_float(b);
        switch (op) {
            case opADD: return val_float(x + y);
            case opSUB: return val_float(x - y);
            case opMUL: return val_float(x * y);
            case opDIV: return val_float(x / y);
            case opMOD: return val_float(fmod(x, y));
            case opLT:  return val_bool(x < y);
            case opGT:  return val_bool(x > y);
            case opLE:  return val_bool(x <= y);
            case opGE:  return val_bool(x >= y);
        }
    }
    int64_t x = a.as.i;
    int64_t y = b.as.i;
    switch (op) {
        // `+ - *` abort on overflow, with the go/c backends' messages.
        // Shared by the C VM, the C++ VM and the AOT route.
        case opADD: {
            int64_t r;
            if (pyro_add_ovf(x, y, &r)) pyro_fault("[Cryo Security] Overflow: integer addition");
            return val_int(r);
        }
        case opSUB: {
            int64_t r;
            if (pyro_sub_ovf(x, y, &r)) pyro_fault("[Cryo Security] Overflow: integer subtraction");
            return val_int(r);
        }
        case opMUL: {
            int64_t r;
            if (pyro_mul_ovf(x, y, &r)) pyro_fault("[Cryo Security] Overflow: integer multiplication");
            return val_int(r);
        }
        case opDIV:
            if (y == 0) {
                pyro_fault("[Cryo Security] DivByZero: integer division");
            }
            if (x == INT64_MIN && y == -1) {
                pyro_fault("[Cryo Security] Overflow: INT64_MIN / -1");
            }
            return val_int(x / y);
        case opMOD:
            if (y == 0) {
                pyro_fault("[Cryo Security] DivByZero: modulo");
            }
            if (x == INT64_MIN && y == -1) {
                return val_int(0);
            }
            return val_int(x % y);
        case opBAND: return val_int(x & y);
        case opBOR:  return val_int(x | y);
        case opBXOR: return val_int(x ^ y);
        case opSHL:  return val_int(x << y);
        case opSHR:  return val_int(x >> y);
        case opLT:   return val_bool(x < y);
        case opGT:   return val_bool(x > y);
        case opLE:   return val_bool(x <= y);
        case opGE:   return val_bool(x >= y);
    }
    fatal("invalid opcode in bytecode");
    return val_null();
}

Value str_concat(Value a, Value b) {
    char* sa = value_to_string(a);
    char* sb = value_to_string(b);
    int64_t len_a = strlen(sa);
    int64_t len_b = strlen(sb);
    RcString* s = new_rc_string(NULL, len_a + len_b);
    memcpy(s->chars, sa, len_a);
    memcpy(s->chars + len_a, sb, len_b);
    free(sa); free(sb);
    Value v = { .kind = VAL_STR, .as.str = s };
    return v;
}


// VM keys(): array with map keys, sorted by their textual representation
// (deterministic, Go VM parity). Encapsulates MapPair/compare_map_pairs.
RcArray* rc_map_keys_sorted(RcMap* m) {
    RcArray* keys_arr = rc_array_new();
    int64_t count = 0;
    MapPair* pairs = malloc(sizeof(MapPair) * m->size);
    for (int64_t i = 0; i < m->capacity; i++) {
        MapNode* curr = m->buckets[i];
        while (curr) {
            pairs[count].key = curr->key;
            pairs[count].val = curr->val;
            pairs[count].key_str = value_to_string(curr->key);
            count++;
            curr = curr->next;
        }
    }
    qsort(pairs, count, sizeof(MapPair), compare_map_pairs);
    for (int64_t i = 0; i < count; i++) {
        rc_array_push(keys_arr, pairs[i].key);
        free(pairs[i].key_str);
    }
    free(pairs);
    return keys_arr;
}
