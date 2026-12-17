// What the server's tests share: a server's held block now, holds, and a server answering
// this process's calls, as strip-owner's does (the Rust's wakehook_test.rs Serving).
#ifndef SSTORE_TEST_SERVING_H
#define SSTORE_TEST_SERVING_H

#include "support.h"

[[maybe_unused]] static struct sproto_clock right_now(void) {
    return (struct sproto_clock){.now = platform_unix_ns() / 1000000000};
}

// What the server's held block shows for session now, into a fresh buf.
[[maybe_unused]] static struct buf waiting_on(struct sstore_server *sv, const char *session) {
    struct buf out = fresh();
    sstore_server_waiting_on(sv, str_from(session), right_now(), &out);
    return out;
}

// The held block a server of its own on s shows for session now, into a fresh buf.
[[maybe_unused]] static struct buf held_block(struct sstore_store *s, const char *session) {
    struct sstore_server *sv;
    sstore_server_new(s, nullptr, &sv);
    struct buf out = waiting_on(sv, session);
    sstore_server_free(sv);
    return out;
}

// Holds session's window for label until let_go.
[[maybe_unused]] static struct sproto_release hold_on(struct sstore_server *sv, const char *session,
                                                      const char *label) {
    struct sproto_hold_request h = {0};
    set(&h.session, session);
    set(&h.label, label);
    struct sproto_release r = sstore_server_hold(sv, &h);
    decl_drop(&sproto_hold_request_decl, &h);
    return r;
}

[[maybe_unused]] static void let_go(struct sproto_release r) {
    r.release(r.context);
}

// What the server's dispatch answers method with params, faulting on an error, into a fresh buf.
[[maybe_unused]] static struct buf answer(struct sstore_server *sv, const char *method, str params) {
    struct buf result = fresh();
    struct error err;
    must(sstore_server_dispatch(sv, str_from(method), params, &result, &err), &err);
    return result;
}

// Whether dispatch refuses method with params.
[[maybe_unused]] static bool refuses(struct sstore_server *sv, const char *method, str params) {
    struct buf result = fresh();
    struct error err;
    bool refused = sstore_server_dispatch(sv, str_from(method), params, &result, &err) != status_ok;
    buf_drop(&result);
    return refused;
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
