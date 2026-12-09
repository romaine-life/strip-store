// commit_test.go, as the Rust carried it over (tests/commit_test.rs).
#include "landing.h"

// A commit handed over is followed by its key across a restart, as a PR is.
TEST(a_commit_handed_over_is_still_delivering_after_a_restart) {
    struct opened o = open_store();
    struct sproto_note n = note_json("{\"host\":\"h\",\"repo\":\"o/at\",\"number\":0,\"title\":\"Update menu to "
                                     "v66\",\"url\":\"https://h/o/at/commit/7520489aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\","
                                     "\"state\":\"merged\",\"detail\":\"\",\"updated\":0,\"pane\":\"%1\","
                                     "\"session\":\"s1\",\"head\":\"7520489aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\","
                                     "\"merge\":\"7520489aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\",\"merged\":1000}");
    note_copy(o.s, &n);
    struct sproto_note handing = note_json("{\"host\":\"h\",\"repo\":\"o/at\",\"number\":0,\"title\":\"\",\"url\":\"\","
                                           "\"state\":\"\",\"detail\":\"\",\"updated\":0,\"pane\":\"\","
                                           "\"session\":\"s1\",\"merge\":\"7520489aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"}");
    hand(o.s, &handing);
    reopen(&o);
    struct sstore_delivering_prs d;
    sstore_delivering(o.s, alloc_heap(), &d);
    CHECK_EQ(d.len, 1);
    struct buf key = fresh();
    sproto_note_key(&d.items[0].note, &key);
    EXPECT_STR_EQ(B(key), STR("h/o/at@7520489aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"));
    EXPECT(owner_is(o.s, &n, "s1"));
    buf_drop(&key);
    sstore_delivering_prs_drop(&d);
    decl_drop(&sproto_note_decl, &handing);
    decl_drop(&sproto_note_decl, &n);
    opened_drop(&o);
}
