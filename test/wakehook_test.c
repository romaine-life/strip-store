// wakehook_test.go, as the Rust carried it over (tests/wakehook_test.rs): the server on a socket of
// its own, and pr-wake hooks calling it. Every wait is bounded, so a wake that never comes fails
// rather than hangs.
#include "serving.h"

// The sessions whose hooks came, as the server tells it.
static void hook_came(void *context, str session) {
    struct buf b = fresh();
    buf_put(&b, session);
    if (!platform_queue_send(context, &b)) buf_drop(&b);
}

// A pr-wake hook waiting for session's next wake, which it sends to heard.
struct hook {
    struct buf session;
    struct platform_queue *heard;
    struct platform_thread *thread;
};

static void hook_run(void *arg) {
    struct hook *h = arg;
    struct buf text = fresh();
    struct error err;
    if (sproto_wait_wake(B(h->session), &text, &err) != status_ok) {
        buf_clear(&text);
        buf_format(&text, "error: %s", err.text);
    }
    if (!platform_queue_send(h->heard, &text)) buf_drop(&text);
}

// Starts a pr-wake hook for session and waits until the server has it.
static struct hook *wait_hook(struct platform_queue *came, const char *session) {
    struct hook *h = ALLOC(alloc_heap(), struct hook, 1);
    *h = (struct hook){.session = fresh(), .heard = platform_queue_new(alloc_heap(), sizeof(struct buf))};
    buf_put(&h->session, str_from(session));
    struct error err;
    must(platform_thread_start(hook_run, h, 0, "pr-wake hook", &h->thread, &err), &err);
    struct buf got;
    if (platform_queue_recv_ms(came, &got, 5000) != platform_recv_got) fault("the hook never came");
    if (!str_eq(B(got), str_from(session))) fault("a hook came for %.*s", (int)got.len, got.ptr);
    buf_drop(&got);
    return h;
}

// Whether the hook heard want within 5 s; ends the hook.
static bool heard(struct hook *h, const char *want) {
    struct buf got;
    if (platform_queue_recv_ms(h->heard, &got, 5000) != platform_recv_got) fault("the hook heard nothing");
    platform_thread_join(h->thread);
    bool same = str_eq(B(got), str_from(want));
    if (!same) printf("heard %.*s, want %s\n", (int)got.len, got.ptr, want);
    buf_drop(&got);
    buf_drop(&h->session);
    platform_queue_unref(h->heard);
    ALLOC_DROP(alloc_heap(), h, 1);
    return same;
}

static bool wake_refused(struct sstore_server *sv, const char *session, const char *text) {
    struct error err;
    return sstore_server_wake_hook(sv, str_from(session), str_from(text), &err) != status_ok;
}

// A Claude in a tmux pane hears its wake through its waiting pr-wake hook; a newer hook takes over
// from an older one, which ends with nothing, and with no hook waiting the wake is refused, so
// strip-owner keeps it for the next.
TEST(a_wake_goes_to_the_sessions_newest_hook) {
    struct opened o = open_store();
    struct platform_queue *came = platform_queue_new(alloc_heap(), sizeof(struct buf));
    struct sstore_hooks hooks = {.context = came, .hook_came = hook_came};
    struct serving s;
    serving_start(&s, o.s, &hooks);
    EXPECT(wake_refused(s.sv, "one", "CI failed"));
    struct hook *older = wait_hook(came, "one");
    struct hook *newer = wait_hook(came, "one");
    EXPECT(heard(older, ""));
    struct error err;
    must(sstore_server_wake_hook(s.sv, STR("one"), STR("CI failed"), &err), &err);
    EXPECT(heard(newer, "CI failed"));
    EXPECT(wake_refused(s.sv, "one", "again"));
    serving_stop(&s);
    platform_queue_unref(came);
    opened_drop(&o);
}
