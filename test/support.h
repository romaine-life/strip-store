// What the tests share (the Rust's tests/mod.rs): a store in memory.
#ifndef SSTORE_TEST_SUPPORT_H
#define SSTORE_TEST_SUPPORT_H

#include "../src/internal.h"

#include <test_harness.h>

#define B(b) buf_str(&(b))

[[maybe_unused]] static void must(enum status s, const struct error *err) {
    if (s != status_ok) fault("%s", err->text);
}

[[maybe_unused]] static struct buf fresh(void) {
    struct buf b;
    buf_init(&b, alloc_heap());
    return b;
}

struct opened {
    struct sstore_store *s;
};

[[maybe_unused]] static struct opened open_store(void) {
    return (struct opened){.s = sstore_new()};
}

[[maybe_unused]] static void opened_drop(struct opened *o) {
    sstore_free(o->s);
    o->s = nullptr;
}

#endif
