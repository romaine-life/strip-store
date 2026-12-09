// tocome_test.go, as the Rust carried it over (tests/tocome_test.rs): rows put straight into a
// fresh store's memory, as the Rust's test put them.
#include "landing.h"

// A row landing n (JSON), with its delivery (JSON, "" for none); the caller puts or drops it.
static struct sstore_row row(const char *note, const char *delivery) {
    struct sstore_row r = {0};
    r.note = note_json(note);
    r.land = true;
    if (delivery[0] != '\0') r.delivery = delivery_json(delivery);
    return r;
}

static void put(struct sstore_store *s, const char *key, struct sstore_row *r) {
    sstore_put_row(s, str_from(key), r);
}

// The steps to come of r as the strip shows it, joined by commas.
static struct buf steps(struct sstore_store *s, const struct sstore_row *r) {
    struct sproto_note n;
    sstore_view(s, r, alloc_heap(), &n);
    struct buf out = fresh();
    for (size_t i = 0; i < n.to_come.len; i++) {
        if (i > 0) buf_put(&out, STR(","));
        buf_put(&out, B(n.to_come.items[i].step));
    }
    decl_drop(&sproto_note_decl, &n);
    return out;
}

#define NOTE_TAIL "\"title\":\"\",\"url\":\"\",\"detail\":\"\",\"updated\":0,\"pane\":\"\",\"session\":\"\""
#define DELIVERED(repo, tool, stage, at, took)                                                                         \
    "{\"done\":true,\"targets\":[{\"repo\":\"" repo "\",\"tool\":\"" tool "\",\"since\":0,\"steps\":[{\"stage\":\"" stage \
    "\",\"at\":" #at ",\"took\":" #took "}]}]}"

// ATC-223: a PR's steps to come are the ones the last PR delivered on its repo went through that it
// hasn't reached, in their order, named as they show once done.
TEST(steps_to_come_follow_the_last_delivery) {
    struct opened o = open_store();
    struct sstore_row last = row("{\"host\":\"forgejo\",\"repo\":\"o/r\",\"number\":1,\"state\":\"merged\","
                                 "\"opened\":100,\"ciStarted\":110,\"ciFinished\":200,\"merged\":300,"
                                 "\"release\":\"" SPROTO_CHECK_PASSED "\",\"releaseStarted\":310,\"released\":400," NOTE_TAIL
                                 "}",
                                 DELIVERED("o/r", "r", SPROTO_STAGE_INSTALL, 500, 60));
    struct sstore_row older = row("{\"host\":\"forgejo\",\"repo\":\"o/r\",\"number\":0,\"state\":\"merged\","
                                  "\"opened\":10,\"merged\":20," NOTE_TAIL "}",
                                  DELIVERED("o/r", "r", SPROTO_STAGE_CLUSTER, 30, 0));
    struct sstore_row elsewhere = row("{\"host\":\"forgejo\",\"repo\":\"o/other\",\"number\":9,\"state\":\"merged\","
                                      "\"opened\":100,\"merged\":900," NOTE_TAIL "}",
                                      DELIVERED("o/other", "x", SPROTO_STAGE_INSTALL, 950, 0));
    struct sstore_row now = row("{\"host\":\"forgejo\",\"repo\":\"o/r\",\"number\":2,\"state\":\"CI running\","
                                "\"opened\":1000,\"ciStarted\":1010," NOTE_TAIL "}",
                                "");
    put(o.s, "1", &last);
    put(o.s, "0", &older);
    put(o.s, "9", &elsewhere);
    put(o.s, "2", &now);
    struct sproto_timing t = {0};
    t.repo = fresh();
    t.name = fresh();
    buf_put(&t.repo, STR("o/r"));
    buf_put(&t.name, STR(SPROTO_STAGE_INSTALL));
    t.seconds = 60;
    sstore_add_timing(o.s, &t);
    decl_drop(&sproto_timing_decl, &t);

    EXPECT(is(steps(o.s, sstore_row_at(o.s, STR("2"))), "merged,release,install r"));
    struct buf post = fresh();
    sstore_hold_post(o.s, STR("2"), false, (struct sproto_hide){0}, (struct sproto_clock){.now = 1100}, &post);
    EXPECT_CONTAINS(B(post), "| CI | ");
    EXPECT_CONTAINS(B(post), "| merged |  |  | ");
    EXPECT_CONTAINS(B(post), "| install r |  |  | 1m |");
    buf_drop(&post);

    struct sstore_row next;
    sstore_row_copy(sstore_row_at(o.s, STR("2")), &next, alloc_heap());
    set(&next.note.state, "merged");
    next.note.merged = 1100;
    set(&next.note.release, SPROTO_CHECK_WAITING);
    next.note.release_started = 1110;
    decl_drop(&sproto_delivery_decl, &next.delivery);
    next.delivery = delivery_json("{\"targets\":[{\"repo\":\"o/r\",\"tool\":\"r\",\"since\":0}]}");
    put(o.s, "2", &next);
    EXPECT(is(steps(o.s, sstore_row_at(o.s, STR("2"))), "install r"));
    sstore_row_at(o.s, STR("2"))->delivery.done = true;
    EXPECT(is(steps(o.s, sstore_row_at(o.s, STR("2"))), ""));

    struct sstore_row fresh_row = row("{\"host\":\"forgejo\",\"repo\":\"o/new\",\"number\":1,"
                                      "\"state\":\"CI running\"," NOTE_TAIL "}",
                                      "");
    fresh_row.land = false;
    EXPECT(is(steps(o.s, &fresh_row), ""));
    sstore_row_drop(&fresh_row);
    opened_drop(&o);
}
