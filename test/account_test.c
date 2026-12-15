// account_test.go, as the Rust carried it over (tests/account_test.rs).
#include "serving.h"

static struct sproto_account_reading reading(int64_t observed, const char *json) {
    char text[256];
    (void)snprintf(text, sizeof text, "{\"provider\":\"claude\",\"observed\":%lld,\"reading\":%s}",
                   (long long)observed, json);
    struct sproto_account_reading r = {0};
    struct error err;
    must(decl_json_read(&sproto_account_reading_decl, str_from(text), &r, alloc_heap(), &err), &err);
    return r;
}

// The newest reading of the account's limits is kept, an older one arriving late is not, and the
// reading outlives strip-owner (ATC-96).
TEST(the_account_keeps_the_newest_reading) {
    struct opened o = open_store();
    struct sproto_account_reading got;
    EXPECT(!sstore_account(o.s, STR("claude"), alloc_heap(), &got)); // a new store has a reading
    const struct {
        int64_t observed;
        const char *json;
        bool kept;
    } cases[] = {{10, "{\"a\":1}", true}, {5, "{\"a\":0}", false}, {10, "{\"a\":2}", false}, {11, "{\"a\":3}", true}};
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        struct sproto_account_reading r = reading(cases[i].observed, cases[i].json);
        bool kept = false;
        struct error err;
        must(sstore_set_account(o.s, &r, &kept, &err), &err);
        EXPECT_EQ(kept, cases[i].kept);
        decl_drop(&sproto_account_reading_decl, &r);
    }
    close_store(o.s);
    struct error err;
    must(sstore_open(B(o.path), &o.s, &err), &err);
    CHECK(sstore_account(o.s, STR("claude"), alloc_heap(), &got)); // after reopening
    EXPECT_EQ(got.observed, 11);
    CHECK(got.reading.some);
    EXPECT_STR_EQ(B(got.reading.value), STR("{\"a\":3}"));
    decl_drop(&sproto_account_reading_decl, &got);
    opened_drop(&o);
}

// The side panel reads the newest reading whole, and nothing before one is held (ATC-252).
TEST(the_account_reading_is_read_whole) {
    struct opened o = open_store();
    struct sstore_server *sv;
    sstore_server_new(o.s, nullptr, &sv);
    EXPECT(is(answer(sv, "account-reading", STR("\"claude\"")), "null"));
    struct sproto_account_reading r = reading(7, "{\"five_hour\":null}");
    bool kept = false;
    struct error err;
    must(sstore_set_account(o.s, &r, &kept, &err), &err);
    decl_drop(&sproto_account_reading_decl, &r);
    struct buf got = answer(sv, "account-reading", STR("\"claude\""));
    struct sproto_account_reading back = {0};
    must(decl_json_read(&sproto_account_reading_decl, B(got), &back, alloc_heap(), &err), &err);
    EXPECT(back.observed == 7 && back.reading.some);
    EXPECT_STR_EQ(B(back.reading.value), STR("{\"five_hour\":null}"));
    decl_drop(&sproto_account_reading_decl, &back);
    buf_drop(&got);
    sstore_server_free(sv);
    opened_drop(&o);
}

static void stopped(void *context) {
    *(int *)context += 1;
}

// A call over the socket stops the owner, once.
TEST(a_call_stops_the_owner) {
    struct opened o = open_store();
    int stops = 0;
    struct sstore_hooks hooks = {.context = &stops, .stop = stopped};
    struct serving s;
    serving_start(&s, o.s, &hooks);
    struct error err;
    must(sproto_call(STR("stop"), STR("null"), nullptr, nullptr, alloc_heap(), &err), &err);
    EXPECT_EQ(stops, 1);
    serving_stop(&s);
    opened_drop(&o);
}
