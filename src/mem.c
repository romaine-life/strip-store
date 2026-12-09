// house: pointer-arithmetic
// The store's memory: the sorted lists' places, a declared value copied or compared field by
// field (the Rust's derived Clone and PartialEq), and SQLite's allocation through ix/base's heap.
#include "internal.h"

static const void *at_const(const void *base, size_t offset) {
    return (const char *)base + offset;
}

static void *at(void *base, size_t offset) {
    return (char *)base + offset;
}

size_t sstore_search(const void *items, size_t len, size_t size, str key, bool *found) {
    size_t lo = 0;
    size_t hi = len;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const struct buf *k = at_const(items, mid * size);
        int c = str_compare(buf_str(k), key);
        if (c == 0) {
            *found = true;
            return mid;
        }
        if (c < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    *found = false;
    return lo;
}

void *sstore_list_insert(struct allocator **a, void *items, size_t *len, size_t *cap, size_t size, size_t align,
                     struct allocator *alloc, size_t at_index) {
    void **ptr = (void **)items;
    if (*a == nullptr) *a = alloc;
    if (*len == *cap) {
        size_t next = *cap == 0 ? 4 : *cap * 2;
        *ptr = *cap == 0 ? alloc_grab(*a, next, size, align, ALLOC_SITE)
                         : alloc_resize(*a, *ptr, *cap, next, size, align, ALLOC_SITE);
        *cap = next;
    }
    char *base = *ptr;
    memmove(base + (at_index + 1) * size, base + at_index * size, (*len - at_index) * size);
    memset(base + at_index * size, 0, size);
    *len += 1;
    return base + at_index * size;
}

void sstore_list_remove(void *items, size_t *len, size_t size, size_t at_index) {
    char *base = items;
    memmove(base + at_index * size, base + (at_index + 1) * size, (*len - at_index - 1) * size);
    *len -= 1;
}

// ---- copying and comparing declared values

static void copy_one(const struct decl_type *t, const void *src, void *dst, struct allocator *a);

static void copy_held(const struct decl_type *t, enum decl_holder holder, const void *src, void *dst,
                      struct allocator *a) {
    switch (holder) {
    case decl_holder_one:
        copy_one(t, src, dst, a);
        return;
    case decl_holder_list: {
        const struct decl_list_layout *from = src;
        struct decl_list_layout to = {0};
        if (from->len > 0) {
            to.a = a;
            to.items = alloc_grab(a, from->len, t->size, t->align, ALLOC_SITE);
            memset(to.items, 0, from->len * t->size);
            for (size_t i = 0; i < from->len; i++) {
                copy_one(t, at_const(from->items, i * t->size), at(to.items, i * t->size), a);
            }
            to.len = from->len;
            to.cap = from->len;
        }
        memcpy(dst, &to, sizeof to);
        return;
    }
    case decl_holder_map:
        fault("strip-store copies no maps");
    }
}

static void copy_one(const struct decl_type *t, const void *src, void *dst, struct allocator *a) {
    switch (t->kind) {
    case decl_kind_bool:
    case decl_kind_i8:
    case decl_kind_i16:
    case decl_kind_i32:
    case decl_kind_i64:
    case decl_kind_u8:
    case decl_kind_u16:
    case decl_kind_u32:
    case decl_kind_u64:
    case decl_kind_usize:
    case decl_kind_f32:
    case decl_kind_f64:
    case decl_kind_choice:
        memcpy(dst, src, t->size);
        return;
    case decl_kind_string:
    case decl_kind_raw: {
        struct buf *b = dst;
        buf_init(b, a);
        buf_put(b, buf_str(src));
        return;
    }
    case decl_kind_record: {
        size_t count = 0;
        const struct decl_field *fields = t->fields(&count);
        for (size_t i = 0; i < count; i++) {
            const struct decl_field *f = &fields[i];
            if (f->opt) {
                bool some = *(const bool *)at_const(src, f->some);
                *(bool *)at(dst, f->some) = some;
                if (!some) continue;
            }
            copy_held(f->type, f->holder, at_const(src, f->offset), at(dst, f->offset), a);
        }
        return;
    }
    case decl_kind_custom:
        fault("strip-store copies no custom values");
    }
}

void sstore_copy(const struct decl_type *type, const void *src, void *dst, struct allocator *a) {
    memset(dst, 0, type->size);
    copy_one(type, src, dst, a);
}

static bool equal_one(const struct decl_type *t, const void *x, const void *y);

static bool equal_held(const struct decl_type *t, enum decl_holder holder, const void *x, const void *y) {
    switch (holder) {
    case decl_holder_one:
        return equal_one(t, x, y);
    case decl_holder_list: {
        const struct decl_list_layout *lx = x;
        const struct decl_list_layout *ly = y;
        if (lx->len != ly->len) return false;
        for (size_t i = 0; i < lx->len; i++) {
            if (!equal_one(t, at_const(lx->items, i * t->size), at_const(ly->items, i * t->size))) return false;
        }
        return true;
    }
    case decl_holder_map:
        fault("strip-store compares no maps");
    }
    return false;
}

static bool equal_one(const struct decl_type *t, const void *x, const void *y) {
    switch (t->kind) {
    case decl_kind_bool:
        return *(const bool *)x == *(const bool *)y;
    case decl_kind_i8:
    case decl_kind_i16:
    case decl_kind_i32:
    case decl_kind_i64:
    case decl_kind_u8:
    case decl_kind_u16:
    case decl_kind_u32:
    case decl_kind_u64:
    case decl_kind_usize:
    case decl_kind_choice:
        return memcmp(x, y, t->size) == 0;
    case decl_kind_f32:
        return *(const float *)x == *(const float *)y;
    case decl_kind_f64:
        return *(const double *)x == *(const double *)y;
    case decl_kind_string:
    case decl_kind_raw:
        return str_eq(buf_str(x), buf_str(y));
    case decl_kind_record: {
        size_t count = 0;
        const struct decl_field *fields = t->fields(&count);
        for (size_t i = 0; i < count; i++) {
            const struct decl_field *f = &fields[i];
            if (f->opt) {
                bool sx = *(const bool *)at_const(x, f->some);
                bool sy = *(const bool *)at_const(y, f->some);
                if (sx != sy) return false;
                if (!sx) continue;
            }
            if (!equal_held(f->type, f->holder, at_const(x, f->offset), at_const(y, f->offset))) return false;
        }
        return true;
    }
    case decl_kind_custom:
        fault("strip-store compares no custom values");
    }
    return false;
}

bool sstore_equal(const struct decl_type *type, const void *x, const void *y) {
    return equal_one(type, x, y);
}

// ---- SQLite's memory (SQLITE_CONFIG_MALLOC)
//
// Each block keeps its size in a header of SSTORE_HEADER bytes, which SQLite's xSize reads.

enum : size_t { SSTORE_HEADER = 16 };

static void *sqlite_grab(int n) {
    size_t size = (size_t)n;
    char *p = alloc_grab(alloc_heap(), 1, size + SSTORE_HEADER, SSTORE_HEADER, ALLOC_SITE);
    memcpy(p, &size, sizeof size);
    return p + SSTORE_HEADER;
}

static size_t sqlite_size_of(void *p) {
    size_t size = 0;
    memcpy(&size, (char *)p - SSTORE_HEADER, sizeof size);
    return size;
}

static void sqlite_free(void *p) {
    if (p == nullptr) return;
    size_t size = sqlite_size_of(p);
    alloc_drop(alloc_heap(), (char *)p - SSTORE_HEADER, 1, size + SSTORE_HEADER, SSTORE_HEADER, ALLOC_SITE);
}

static void *sqlite_resize(void *p, int n) {
    size_t size = (size_t)n;
    size_t old = sqlite_size_of(p);
    char *q = alloc_resize(alloc_heap(), (char *)p - SSTORE_HEADER, old + SSTORE_HEADER, size + SSTORE_HEADER, 1, SSTORE_HEADER,
                           ALLOC_SITE);
    memcpy(q, &size, sizeof size);
    return q + SSTORE_HEADER;
}

static int sqlite_size(void *p) {
    return (int)sqlite_size_of(p);
}

static int sqlite_roundup(int n) {
    return (n + 7) & ~7;
}

static int sqlite_init(void *context) {
    (void)context;
    return SQLITE_OK;
}

static void sqlite_shutdown(void *context) {
    (void)context;
}

static const sqlite3_mem_methods sqlite_memory = {
    .xMalloc = sqlite_grab,
    .xFree = sqlite_free,
    .xRealloc = sqlite_resize,
    .xSize = sqlite_size,
    .xRoundup = sqlite_roundup,
    .xInit = sqlite_init,
    .xShutdown = sqlite_shutdown,
};

static struct platform_mutex sqlite_once = PLATFORM_MUTEX_INIT;
static bool sqlite_set;

void sstore_sqlite_memory(void) {
    platform_mutex_lock(&sqlite_once);
    if (!sqlite_set) {
        // SQLITE_MISUSE when SQLite was started already in this process, which keeps its own.
        (void)sqlite3_config(SQLITE_CONFIG_MALLOC, &sqlite_memory);
        sqlite_set = true;
    }
    platform_mutex_unlock(&sqlite_once);
}

void sstore_list_drop(const struct decl_type *type, void *list) {
    struct decl_list_layout *l = list;
    for (size_t i = 0; i < l->len; i++) {
        decl_drop(type, at(l->items, i * type->size));
    }
    if (l->cap > 0) alloc_drop(l->a, l->items, l->cap, type->size, type->align, ALLOC_SITE);
    memset(l, 0, sizeof *l);
}
