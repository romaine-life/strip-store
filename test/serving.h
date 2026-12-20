// What the server's tests share: a server answering this process's calls, as strip-owner's does
// (the Rust's wakehook_test.rs Serving).
#ifndef SSTORE_TEST_SERVING_H
#define SSTORE_TEST_SERVING_H

#include "support.h"

// What the server's dispatch answers method with params, faulting on an error, into a fresh buf.
[[maybe_unused]] static struct buf answer(struct sstore_server *sv, const char *method, str params) {
    struct buf result = fresh();
    struct error err;
    must(sstore_server_dispatch(sv, str_from(method), params, &result, &err), &err);
    return result;
}

// A server on store that answers this process's calls until serving_stop, which frees it.
[[maybe_unused]] static struct sstore_server *serving_start(struct sstore_store *store,
                                                            const struct sstore_hooks *hooks) {
    struct sstore_server *sv;
    sstore_server_new(store, hooks, &sv);
    struct sproto_local local = sstore_server_local(sv);
    sproto_use_local(&local);
    return sv;
}

[[maybe_unused]] static void serving_stop(struct sstore_server *sv) {
    sproto_use_local(nullptr);
    sstore_server_free(sv);
}

#endif
