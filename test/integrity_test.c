// integrity_windows_test.go, as the Rust carried it over (tests/integrity_test.rs), for what
// platform can do: a peer at Medium or above stops the owner, and a peer whose level can't be read
// is Low. The Rust's run of a copy of this test at Low integrity waits on a platform call that
// starts a process at Low, which platform hasn't got yet (ORD-349).
#include "serving.h"

static void stopped(void *context) {
    *(int *)context += 1;
}

static void refused(void *context, str method, str why) {
    (void)why;
    buf_put(context, method);
}

// A peer at this process's level, Medium or above, is answered what only the owner's own may ask,
// and nothing is refused it.
TEST(a_peer_at_medium_still_stops_the_owner) {
    if (platform_own_integrity() < PLATFORM_INTEGRITY_MEDIUM) return; // run from a Low session
    struct opened o = open_store();
    int stops = 0;
    struct buf refusals = fresh();
    struct sstore_hooks hooks = {.context = &stops, .stop = stopped};
    struct serving s;
    serving_start(&s, o.s, &hooks);
    struct error err;
    must(sproto_call(STR("stop"), STR("null"), nullptr, nullptr, alloc_heap(), &err), &err);
    EXPECT_EQ(stops, 1);
    serving_stop(&s);
    // The same server with a refusal hook: none comes.
    hooks = (struct sstore_hooks){.context = &refusals, .refused = refused};
    serving_start(&s, o.s, &hooks);
    must(sproto_call(STR("account-reading"), STR("\"claude\""), nullptr, nullptr, alloc_heap(), &err), &err);
    EXPECT_EQ(refusals.len, 0);
    serving_stop(&s);
    buf_drop(&refusals);
    opened_drop(&o);
}

// A connection with no AF_UNIX peer to ask for is Low on Windows, and Medium elsewhere, where there
// are no levels.
TEST(an_unreadable_peer_is_low) {
    struct platform_tcp_listener l;
    uint16_t port = 0;
    bool in_use = false;
    struct error err;
    must(platform_tcp_listen(0, &l, &port, &in_use, &err), &err);
    struct platform_stream c;
    must(platform_tcp_connect(port, &c, &err), &err);
    struct platform_stream a;
    must(platform_tcp_accept(&l, &a, &err), &err);
#ifdef _WIN32
    EXPECT_EQ(platform_unix_peer_integrity(a), PLATFORM_INTEGRITY_LOW);
#else
    EXPECT_EQ(platform_unix_peer_integrity(a), PLATFORM_INTEGRITY_MEDIUM);
#endif
    platform_stream_close(&a);
    platform_stream_close(&c);
    platform_tcp_listener_stop(&l);
    platform_tcp_listener_close(&l);
}
