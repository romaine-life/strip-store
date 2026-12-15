// What the tests share (the Rust's tests/mod.rs): a temp folder of their own, a store on a database
// in it, and the records they make.
#ifndef SSTORE_TEST_SUPPORT_H
#define SSTORE_TEST_SUPPORT_H

#include "../src/internal.h"

#include <test_harness.h>
#include <stdio.h>

#define B(b) buf_str(&(b))

[[maybe_unused]] static void must(enum status s, const struct error *err) {
    if (s != status_ok) fault("%s", err->text);
}

[[maybe_unused]] static struct buf fresh(void) {
    struct buf b;
    buf_init(&b, alloc_heap());
    return b;
}

// A temp folder of its own, removed by temp_drop.
struct temp {
    struct buf path;
};

[[maybe_unused]] static struct temp temp_new(void) {
    static int n;
    struct temp t = {fresh()};
    platform_temp_dir(&t.path);
    buf_format(&t.path, "/ss%u-%d", (unsigned)platform_process_id(), n++);
    struct error err;
    if (platform_file_exists(B(t.path))) must(platform_dir_remove_all(B(t.path), &err), &err);
    must(platform_dir_create_all(B(t.path), &err), &err);
    return t;
}

// The folder joined with parts, a null-terminated list, into a fresh buf.
[[maybe_unused]] static struct buf temp_join(const struct temp *t, const char *const *parts) {
    struct buf b = fresh();
    buf_put(&b, B(t->path));
    for (; *parts != nullptr; parts++) {
        buf_put_byte(&b, '/');
        buf_put(&b, str_from(*parts));
    }
    return b;
}
#define JOIN(t, ...) temp_join((t), (const char *const[]){__VA_ARGS__, nullptr})

[[maybe_unused]] static void temp_drop(struct temp *t) {
    struct error err;
    if (platform_file_exists(B(t->path))) (void)platform_dir_remove_all(B(t->path), &err);
    buf_drop(&t->path);
}

// A store on a database of its own, and its path; the folder goes with the temp.
struct opened {
    struct sstore_store *s;
    struct buf path;
    struct temp t;
};

[[maybe_unused]] static struct opened open_store(void) {
    struct opened o = {.t = temp_new()};
    o.path = JOIN(&o.t, "state.db");
    struct error err;
    must(sstore_open(B(o.path), &o.s, &err), &err);
    return o;
}

[[maybe_unused]] static void close_store(struct sstore_store *s) {
    struct error err;
    must(sstore_close(s, &err), &err);
}

[[maybe_unused]] static void opened_drop(struct opened *o) {
    if (o->s != nullptr) close_store(o->s);
    buf_drop(&o->path);
    temp_drop(&o->t);
}

[[maybe_unused]] static struct sproto_note note_json(const char *json) {
    struct sproto_note n = {0};
    struct error err;
    must(decl_json_read(&sproto_note_decl, str_from(json), &n, alloc_heap(), &err), &err);
    return n;
}

[[maybe_unused]] static struct sproto_note pr(const char *session, const char *state, int64_t updated) {
    char json[512];
    (void)snprintf(json, sizeof json,
                   "{\"host\":\"forge\",\"repo\":\"o/r\",\"number\":1,\"title\":\"T\",\"url\":\"https://x/1\","
                   "\"state\":\"%s\",\"detail\":\"d\",\"updated\":%lld,\"pane\":\"%%1\",\"session\":\"%s\"}",
                   state, (long long)updated, session);
    return note_json(json);
}

// Sets a field to text; a field a read left out has no allocator yet.
[[maybe_unused]] static void set(struct buf *b, const char *text) {
    if (b->a == nullptr) buf_init(b, alloc_heap());
    buf_clear(b);
    buf_put(b, str_from(text));
}

// Records n, saying whether anything changed; faults on an error.
[[maybe_unused]] static bool note(struct sstore_store *s, struct sproto_note n) {
    bool changed = false;
    struct error err;
    must(sstore_note(s, &n, &changed, &err), &err);
    decl_drop(&sproto_note_decl, &n);
    return changed;
}

// Writes text to path, making its folders.
[[maybe_unused]] static void write_file(struct buf path, str text) {
    str p = B(path);
    size_t cut = p.len;
    while (cut > 0 && p.ptr[cut - 1] != '/') {
        cut--;
    }
    struct error err;
    must(platform_dir_create_all(str_slice(p, 0, cut), &err), &err);
    must(platform_file_write(p, text, &err), &err);
    buf_drop(&path);
}

[[maybe_unused]] static void write_note(struct buf path, struct sproto_note n) {
    struct buf text = fresh();
    decl_json_write(&sproto_note_decl, &n, decl_json_compact, &text);
    write_file(path, B(text));
    buf_drop(&text);
    decl_drop(&sproto_note_decl, &n);
}

#endif
