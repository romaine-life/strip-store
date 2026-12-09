// What the server's tests share: a server's held block now, holds, and a server serving a store on
// a socket of its own, as strip-owner serves it (the Rust's wakehook_test.rs Serving).
#ifndef SSTORE_TEST_SERVING_H
#define SSTORE_TEST_SERVING_H

#include "landing.h"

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

// A store's server on a socket of its own in a state folder of its own (XDG_STATE_HOME), served on
// a thread until serving_stop; a call that finds no owner fails rather than starting one.
struct serving {
    struct sstore_server *sv;
    struct sstore_listener *l;
    struct platform_thread *thread;
    enum status served;
    struct error err;
    struct temp base;
};

[[maybe_unused]] static void serving_run(void *arg) {
    struct serving *s = arg;
    s->served = sstore_server_serve(s->sv, s->l, &s->err);
}

STATUS [[maybe_unused]] static enum status serving_no_owner(uint64_t within_ms, struct error *err) {
    (void)within_ms;
    error_set(err, "the test's owner isn't listening");
    return status_failed;
}

// Points this process's calls at a state folder of its own; serving_state_drop undoes it.
[[maybe_unused]] static struct temp serving_state(void) {
    struct temp base = temp_new();
    platform_env_set(platform_env_xdg_state, B(base.path));
    struct buf dir = fresh();
    sproto_dir(&dir);
    struct error err;
    must(platform_dir_create_all(B(dir), &err), &err);
    buf_drop(&dir);
    sproto_set_settings(&(struct sproto_settings){
        .await_owner = serving_no_owner,
        .await_by_host = serving_no_owner,
        .restart_within_ms = 1000,
        .own_level = platform_own_integrity,
    });
    return base;
}

[[maybe_unused]] static void serving_state_drop(struct temp *base) {
    sproto_set_settings(nullptr);
    platform_env_remove(platform_env_xdg_state);
    temp_drop(base);
}

[[maybe_unused]] static void serving_start(struct serving *s, struct sstore_store *store,
                                           const struct sstore_hooks *hooks) {
    *s = (struct serving){.base = serving_state()};
    struct error err;
    must(sstore_listen(&s->l, &err), &err);
    sstore_server_new(store, hooks, &s->sv);
    must(platform_thread_start(serving_run, s, 0, "serve", &s->thread, &err), &err);
}

// Closes the socket, waits for serving to end, and frees the server.
[[maybe_unused]] static void serving_stop(struct serving *s) {
    sstore_listener_close(s->l);
    platform_thread_join(s->thread);
    if (s->served != status_ok) fault("serving: %s", s->err.text);
    sstore_server_free(s->sv);
    sstore_listener_free(s->l);
    serving_state_drop(&s->base);
}

#endif
