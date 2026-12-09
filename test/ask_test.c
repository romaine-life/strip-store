// ask_test.go, as the Rust carried it over (tests/ask_test.rs).
#include "landing.h"

static void ask(struct sstore_store *s, const char *session, const char *text) {
    struct error err;
    must(sstore_ask(s, str_from(session), str_from(text), &err), &err);
}

static struct sstore_tell next(struct sstore_store *s, const char *session) {
    struct sstore_tell t;
    bool some = false;
    struct error err;
    must(sstore_next(s, str_from(session), alloc_heap(), &t, &some, &err), &err);
    if (!some) fault("nothing to tell");
    return t;
}

TEST(asks_are_heard_together_and_only_once_the_window_took_them) {
    struct opened o = open_store();
    ask(o.s, "one", "first");
    ask(o.s, "one", "second");
    struct sstore_tell tell = next(o.s, "one");
    EXPECT_STR_EQ(B(tell.text), STR("first\n\nsecond"));
    EXPECT(tell.asks != 0);
    // The window didn't take it: it is still there to tell.
    struct sstore_tell again = next(o.s, "one");
    EXPECT_STR_EQ(B(again.text), B(tell.text));
    sstore_tell_drop(&again);
    // One sent while the first two went out is kept for the next wake.
    ask(o.s, "one", "third");
    bool marked = false;
    struct error err;
    must(sstore_told(o.s, &tell, &marked, &err), &err);
    EXPECT(marked);
    sstore_tell_drop(&tell);
    EXPECT(took(o.s, "one", "third"));
    EXPECT(took(o.s, "one", ""));
    opened_drop(&o);
}

TEST(an_ask_survives_the_owner_restarting) {
    struct opened o = open_store();
    ask(o.s, "one", "kept");
    reopen(&o);
    EXPECT(took(o.s, "one", "kept"));
    opened_drop(&o);
}
