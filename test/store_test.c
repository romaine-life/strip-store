// A session is given back whole.
#include "serving.h"

static struct sproto_conversation conversation(struct sstore_store *s, const char *id) {
    struct sproto_conversation c;
    sstore_conversation(s, str_from(id), alloc_heap(), &c);
    return c;
}

// Stands for strip's own: both states, the newer first.
static bool beside(str newer, str older, struct buf *out) {
    if (str_eq(older, STR("bad"))) return false;
    buf_put(out, newer);
    buf_put(out, older);
    return true;
}

// What a session's window keeps, given back to a store that starts empty: nothing of the session's is
// lost, and giving it again says the same; once the window closes, the session's part goes.
TEST(a_session_is_given_back_whole) {
    struct opened o = open_store();
    struct error err;
    CHECK(sstore_save(o.s, STR("claude-one"), 0, STR("{\"focus\":{\"team\":\"x\"}}")));
    sstore_ask(o.s, STR("one"), STR("look again"));
    struct buf kept = fresh();
    sstore_keep(o.s, STR("one"), &kept);
    opened_drop(&o);

    o = open_store();
    must(sstore_take(o.s, STR("one"), B(kept), beside, &err), &err);
    struct buf again = fresh();
    sstore_keep(o.s, STR("one"), &again);
    EXPECT_STR_EQ(B(again), B(kept));
    struct sstore_tell t;
    CHECK(sstore_next(o.s, STR("one"), alloc_heap(), &t));
    EXPECT_STR_EQ(B(t.text), STR("look again"));
    EXPECT(sstore_told(o.s, &t));
    sstore_tell_drop(&t);
    EXPECT(!sstore_next(o.s, STR("one"), alloc_heap(), &t));

    sstore_end(o.s, STR("one"));
    struct sproto_conversation c = conversation(o.s, "claude-one");
    EXPECT_EQ(c.version, 0);
    EXPECT(!c.state.some);
    decl_drop(&sproto_conversation_decl, &c);
    buf_drop(&kept);
    buf_drop(&again);
    opened_drop(&o);
}
