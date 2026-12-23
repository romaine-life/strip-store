// What the store's files share (store.c, api.c, kept.c, mem.c, server.c): the records in memory and
// the sorted lists they are kept in.
#ifndef SSTORE_INTERNAL_H
#define SSTORE_INTERNAL_H

#include "../include/sstore.h"
#include <platform/thread.h>
#include <string.h>

// ---- sorted lists (mem.c)
//
// A list whose items begin with a struct buf, their key, kept in the keys' byte order: the Rust's
// BTreeMap and BTreeSet. SSTORE_SEARCH finds key's place, *found whether it is there; SSTORE_INSERT makes
// a zeroed item at a place, moving the rest up; SSTORE_REMOVE takes one out once its contents are
// dropped.
size_t sstore_search(const void *items, size_t len, size_t size, str key, bool *found);
void *sstore_list_insert(struct allocator **a, void *items, size_t *len, size_t *cap, size_t size, size_t align,
                     struct allocator *alloc, size_t at);
void sstore_list_remove(void *items, size_t *len, size_t size, size_t at);
// A list with no items yet finds nothing, which this says where the analyzer sees it.
static inline size_t sstore_search_in(const void *items, size_t len, size_t size, str key, bool *found) {
    if (items == nullptr) {
        *found = false;
        return 0;
    }
    return sstore_search(items, len, size, key, found);
}
#define SSTORE_SEARCH(list, key, found) sstore_search_in((list).items, (list).len, sizeof *(list).items, (key), (found))
#define SSTORE_INSERT(list, alloc, at)                                                                                 \
    ((typeof((list).items))sstore_list_insert(&(list).a, (void *)&(list).items, &(list).len, &(list).cap,             \
                                          sizeof *(list).items, alignof(typeof(*(list).items)), (alloc), (at)))
#define SSTORE_REMOVE(list, at) sstore_list_remove((list).items, &(list).len, sizeof *(list).items, (at))

// A value of a declared type copied whole into dst (which owns nothing yet), its text and lists
// from a: the Rust's clone.
void sstore_copy(const struct decl_type *type, const void *src, void *dst, struct allocator *a);

// ---- the records in memory (store.rs)

struct sstore_conv {
    struct buf id;
    int64_t version;
    struct buf state;
};

struct sstore_account_rec {
    struct buf provider;
    struct sproto_account_reading reading;
};

// A line waiting for a session (strip's ask), and when it was sent back (Unix seconds): 0 for one kept before a line
// had its time, which isn't sent. begun: it is being sent now; unsure: it was, by the owner before.
struct sstore_ask_rec {
    int64_t id;
    int64_t at;
    struct buf session;
    struct buf text;
    bool begun;
    bool unsure;
};

// The state, under the store's lock.
struct sstore_store {
    struct platform_mutex lock;
    struct allocator *a;
    void (*moved)(void *context); // sstore_on_moved's
    void *moved_context;
    struct {
        struct allocator *a;
        struct sstore_conv *items;
        size_t len;
        size_t cap;
    } conversations;
    struct {
        struct allocator *a;
        struct sstore_account_rec *items;
        size_t len;
        size_t cap;
    } accounts;
    struct {
        struct allocator *a;
        struct sstore_ask_rec *items;
        size_t len;
        size_t cap;
    } asks;
    int64_t last_ask;
};

// ---- a session's own part, as its window keeps it (kept.c)

// A line waiting, with when it was sent back; begun: it was being sent.
#define SSTORE_KEPT_LINE(X)                                                                                            \
    X(string, text, "text")                                                                                            \
    X(i64, at, "at")                                                                                                   \
    X(bool, begun, "begun", .flags = DECL_OMIT_EMPTY)
DECL_RECORD(sstore_kept_line, SSTORE_KEPT_LINE);

// version and state are the conversation's, lines those waiting for it, asks those kept with no time, till they are on
// its card.
#define SSTORE_KEPT(X)                                                                                                 \
    X(i64, version, "version", .flags = DECL_OMIT_EMPTY)                                                               \
    X(string, state, "state", .flags = DECL_OMIT_EMPTY)                                                                \
    X(list(string), asks, "asks", .flags = DECL_OMIT_EMPTY)                                                            \
    X(list(record(sstore_kept_line)), lines, "lines", .flags = DECL_OMIT_EMPTY)
DECL_RECORD(sstore_kept, SSTORE_KEPT);

void sstore_put_conv(struct sstore_store *s, str id, int64_t version, str state);

// Says a session's own part changed (sstore_on_moved); the records' ends.
void sstore_moved(struct sstore_store *s);
void sstore_ask_drop(struct sstore_ask_rec *a);
// Every line with its time waiting for session, but those that are or were being sent, joined by blank lines, into text, and the newest one's id; 0 for none.
int64_t sstore_asks(const struct sstore_store *s, str session, struct buf *text);

// Go's json.Unmarshal of params into value (which owns nothing yet) as type: no text fails
// "unexpected end of JSON input", null leaves the zero value, anything else reads as decl reads.
STATUS enum status sstore_unmarshal(const struct decl_type *type, str params, void *value, struct error *err);

#endif
