// quietland_test.go, as the Rust carried it over (tests/quietland_test.rs). AGT-83: a clean landing
// wakes nobody. These are a session's PRs, each linking the same work package, as handed over by
// session one.
#include "serving.h"

#define QUIET_TICKET "https://openproject.home.romaine.life/wp/AGT-83"

// Hands over PR number for session (the caller drops it).
static struct sproto_note handed_pr(struct sstore_store *s, const char *session, int number) {
    char json[256];
    (void)snprintf(json, sizeof json,
                   "{\"host\":\"h\",\"repo\":\"o/r\",\"number\":%d,\"title\":\"t%d\",\"url\":\"u%d\","
                   "\"state\":\"CI running\",\"detail\":\"\",\"updated\":0,\"session\":\"%s\",\"pane\":\"%%1\"}",
                   number, number, number, session);
    struct sproto_note n = note_json(json);
    note_copy(s, &n);
    hand(s, &n);
    return n;
}

// Merges n and has its delivery done, linking ticket.
static void deliver_pr(struct sstore_store *s, const struct sproto_note *n, const char *ticket) {
    struct sproto_note merged = with(n, "", "", "merged");
    note_copy(s, &merged);
    char json[512];
    (void)snprintf(json, sizeof json,
                   "{\"done\":true,\"ticket\":\"%s\",\"targets\":[{\"repo\":\"%.*s\",\"tag\":\"v1.0.%lld\","
                   "\"since\":0,\"released\":true,\"followed\":true,\"done\":true}]}",
                   ticket, (int)n->repo.len, n->repo.ptr, (long long)n->number);
    if (!deliver(s, &merged, delivery_json(json), "")) fault("no news");
    decl_drop(&sproto_note_decl, &merged);
}

static bool continues(struct sstore_store *s, const struct sproto_note *n) {
    return sstore_continues(s, n);
}

// Has session choose to go on once n lands (ATC-295, SES-465), which holds nothing beyond what it
// waited on already and wakes nobody now.
static void choose_continue(struct sstore_store *s, const char *session, const struct sproto_note *n) {
    struct buf before = fresh();
    sstore_waiting(s, str_from(session), &before);
    struct buf said = fresh();
    struct error err;
    must(sstore_choose_continue(s, str_from(session), n, &said, &err), &err);
    if (!is(said, SSTORE_CONTINUE_LINE)) fault("said otherwise");
    struct buf after = fresh();
    sstore_waiting(s, str_from(session), &after);
    if (!str_eq(B(before), B(after))) fault("held after choosing to continue");
    if (!took(s, session, "")) fault("choosing to continue woke the session");
    if (!continues(s, n)) fault("the PR doesn't continue");
    buf_drop(&before);
    buf_drop(&after);
}

static bool alert_is(struct sstore_store *s, const struct sproto_note *n, const char *want) {
    struct buf out = fresh();
    sstore_alert_for(s, n, &out);
    return is(out, want);
}

// A session chooses to continue with no one to approve it, naming a PR it handed over that is
// still in flight: never one it doesn't own, one strip-owner isn't landing, one that finished, or
// none (SES-465).
TEST(a_continue_names_a_pr_the_session_has_in_flight) {
    struct opened o = open_store();
    struct sproto_note mine = handed_pr(o.s, "one", 1);
    struct sproto_note theirs = handed_pr(o.s, "two", 2);
    struct sproto_note landed = handed_pr(o.s, "one", 3);
    deliver_pr(o.s, &landed, QUIET_TICKET);
    struct sproto_note unhanded = note_json("{\"host\":\"h\",\"repo\":\"o/r\",\"number\":4,\"title\":\"\","
                                            "\"url\":\"\",\"state\":\"\",\"detail\":\"\",\"updated\":0,"
                                            "\"pane\":\"\",\"session\":\"\"}");
    const struct sproto_note *refused[] = {&theirs, &landed, &unhanded};
    for (size_t i = 0; i < 3; i++) {
        struct buf said = fresh();
        struct error err;
        EXPECT(sstore_choose_continue(o.s, STR("one"), refused[i], &said, &err) == status_failed);
        EXPECT(!continues(o.s, refused[i]));
        buf_drop(&said);
    }
    struct sstore_server *sv;
    sstore_server_new(o.s, nullptr, &sv);
    EXPECT(refuses(sv, "continue", STR("{\"session\":\"one\"}")));
    struct buf params = fresh();
    buf_put(&params, STR("{\"note\":"));
    decl_json_write(&sproto_note_decl, &mine, decl_json_compact, &params);
    buf_put(&params, STR(",\"session\":\"one\"}"));
    struct buf said = answer(sv, "continue", B(params));
    struct buf line = fresh();
    struct buf want = fresh();
    buf_put(&line, STR(SSTORE_CONTINUE_LINE));
    decl_json_write(&decl_string, &line, decl_json_compact, &want);
    EXPECT_STR_EQ(B(said), B(want));
    buf_drop(&want);
    buf_drop(&line);
    buf_drop(&said);
    EXPECT(continues(o.s, &mine) && !continues(o.s, &theirs));
    buf_clear(&params);
    buf_put(&params, STR("{\"note\":"));
    decl_json_write(&sproto_note_decl, &theirs, decl_json_compact, &params);
    buf_put(&params, STR(",\"session\":\"\"}"));
    EXPECT(refuses(sv, "continue", B(params)));
    buf_drop(&params);
    sstore_server_free(sv);
    EXPECT_EQ(o.s->approvals.len, 0);
    decl_drop(&sproto_note_decl, &unhanded);
    decl_drop(&sproto_note_decl, &landed);
    decl_drop(&sproto_note_decl, &theirs);
    decl_drop(&sproto_note_decl, &mine);
    opened_drop(&o);
}

// A continue a session chose for all its PRs before they were named (ATC-295) is taken, as the
// store opens, as one on each PR it still has in flight; the table that kept it goes (SES-465).
TEST(a_sessions_continue_kept_from_before_names_its_prs_in_flight) {
    struct opened o = open_store();
    struct sproto_note flying = handed_pr(o.s, "one", 1);
    struct sproto_note landed = handed_pr(o.s, "one", 2);
    struct sproto_note other = handed_pr(o.s, "two", 3);
    deliver_pr(o.s, &landed, QUIET_TICKET);
    exec(o.s, "CREATE TABLE land_continue (session TEXT PRIMARY KEY); INSERT INTO land_continue (session) VALUES "
              "('one')");
    reopen(&o);
    EXPECT(continues(o.s, &flying) && !continues(o.s, &landed) && !continues(o.s, &other));
    EXPECT_EQ(count(o.s, "SELECT count(*) FROM sqlite_master WHERE name = 'land_continue'"), 0);
    reopen(&o);
    EXPECT(continues(o.s, &flying));
    decl_drop(&sproto_note_decl, &other);
    decl_drop(&sproto_note_decl, &landed);
    decl_drop(&sproto_note_decl, &flying);
    opened_drop(&o);
}

static struct sstore_approval approval(const char *kind, const char *id, const char *reason) {
    struct sstore_approval a;
    sstore_copy(&sstore_approval_decl, &(struct sstore_approval){0}, &a, alloc_heap());
    set(&a.kind, kind);
    set(&a.id, id);
    set(&a.reason, reason);
    return a;
}

static struct sstore_decision decision(const char *status, const char *by) {
    struct sstore_decision d;
    sstore_copy(&sstore_decision_decl, &(struct sstore_decision){0}, &d, alloc_heap());
    set(&d.status, status);
    set(&d.decided_by, by);
    return d;
}

// A request to continue kept from when Nelson approved them (AGT-83, ATC-267) is taken as the
// session's choice as the store opens: pending or approved, the session continues on each PR it
// has in flight (SES-465); refused, it doesn't; and none is followed, held on or told (ATC-295).
TEST(a_continue_request_kept_from_before_is_the_sessions_choice) {
    struct opened o = open_store();
    const char *sessions[] = {"pending", "approved", "denied"};
    const char *statuses[] = {"", SSTORE_APPROVAL_APPROVED, SSTORE_APPROVAL_DENIED};
    struct sproto_note prs[3];
    for (int i = 0; i < 3; i++) {
        prs[i] = handed_pr(o.s, sessions[i], i + 1);
    }
    struct error err;
    for (int i = 0; i < 3; i++) {
        char id[32];
        (void)snprintf(id, sizeof id, "ct%s", sessions[i]);
        struct sstore_approval a = approval("continue", id, "why");
        must(sstore_add_approval(o.s, str_from(sessions[i]), &a, i, &err), &err);
        if (statuses[i][0] != '\0') {
            struct sstore_decision d = decision(statuses[i], "");
            bool news = false;
            must(sstore_decide(o.s, &a, &d, &news, &err), &err);
            decl_drop(&sstore_decision_decl, &d);
        }
        decl_drop(&sstore_approval_decl, &a);
    }
    struct sstore_approval bg = approval(SPROTO_APPROVAL_BREAK_GLASS, "bg9", "r");
    must(sstore_add_approval(o.s, STR("pending"), &bg, 9, &err), &err);
    reopen(&o);
    EXPECT(continues(o.s, &prs[0]));
    EXPECT(continues(o.s, &prs[1]));
    EXPECT(!continues(o.s, &prs[2]));
    CHECK_EQ(o.s->approvals.len, 1);
    EXPECT_STR_EQ(B(o.s->approvals.items[0].key), STR("approval break-glass bg9"));
    EXPECT(waiting_is(o.s, "pending", "break-glass approval"));
    EXPECT(took(o.s, "denied", ""));
    decl_drop(&sstore_approval_decl, &bg);
    for (int i = 0; i < 3; i++) {
        decl_drop(&sproto_note_decl, &prs[i]);
    }
    opened_drop(&o);
}

static struct sstore_ticket_records ticket_records(struct sstore_store *s) {
    struct sstore_ticket_records all;
    struct error err;
    must(sstore_ticket_records(s, alloc_heap(), &all, &err), &err);
    return all;
}

static struct buf key_of(const struct sproto_note *n) {
    struct buf k = fresh();
    sproto_note_key(n, &k);
    return k;
}

// A session's PRs land without waking it; its window is alerted once, when its last PR in flight
// is delivered, and each release record is kept for the work package, to close it.
TEST(a_clean_landing_wakes_nobody_and_alerts_once_at_the_last) {
    struct opened o = open_store();
    struct sproto_note first = handed_pr(o.s, "one", 1);
    struct sproto_note second = handed_pr(o.s, "one", 2);
    EXPECT(waiting_is(o.s, "one", "landing r #1"));

    deliver_pr(o.s, &first, QUIET_TICKET);
    EXPECT(took(o.s, "one", ""));
    EXPECT(alert_is(o.s, &first, ""));
    // Each clean landing's release record shows in its window, the first too (SES-360).
    struct buf session = fresh();
    struct buf post = fresh();
    sstore_show_for(o.s, &first, &session, &post);
    EXPECT_STR_EQ(B(session), STR("one"));
    EXPECT(str_starts_with(B(post), STR("**Release complete**")));
    EXPECT_CONTAINS(B(post), "| ticket | [AGT-83](" QUIET_TICKET ") |");
    buf_drop(&session);
    buf_drop(&post);
    EXPECT(waiting_is(o.s, "one", "landing r #2"));

    deliver_pr(o.s, &second, QUIET_TICKET);
    EXPECT(took(o.s, "one", ""));
    EXPECT(alert_is(o.s, &second, "one"));
    EXPECT(alert_is(o.s, &first, "one"));
    EXPECT(waiting_is(o.s, "one", ""));

    struct sstore_ticket_records all = ticket_records(o.s);
    CHECK_EQ(all.len, 2);
    for (size_t i = 0; i < all.len; i++) {
        const struct sstore_ticket_record *r = &all.items[i];
        EXPECT_STR_EQ(B(r->ticket), STR(QUIET_TICKET));
        EXPECT_STR_EQ(sstore_ticket_id(r), STR("AGT-83"));
        EXPECT(r->close && !r->commented);
        EXPECT(str_starts_with(B(r->text), STR("**Release complete**")));
        EXPECT_NOT_CONTAINS(B(r->text), "<!--");
        EXPECT_CONTAINS(B(r->text), "| ticket | [AGT-83](" QUIET_TICKET ") |");
    }
    sstore_ticket_records_drop(&all);

    // A restart keeps what is left to write, and what it wrote.
    struct buf k1 = key_of(&first);
    struct buf k2 = key_of(&second);
    struct error err;
    must(sstore_ticket_commented(o.s, B(k1), &err), &err);
    must(sstore_ticket_recorded(o.s, B(k2), &err), &err);
    reopen(&o);
    all = ticket_records(o.s);
    CHECK_EQ(all.len, 1);
    EXPECT_STR_EQ(B(all.items[0].key), B(k1));
    EXPECT(all.items[0].commented);
    sstore_ticket_records_drop(&all);
    EXPECT(took(o.s, "one", ""));
    buf_drop(&k1);
    buf_drop(&k2);
    decl_drop(&sproto_note_decl, &second);
    decl_drop(&sproto_note_decl, &first);
    opened_drop(&o);
}

// A PR closed without landing still wakes its session, and alerts nobody; a PR linking no work
// package keeps no record.
TEST(a_pr_closed_without_landing_still_wakes) {
    struct opened o = open_store();
    struct sproto_note closed = handed_pr(o.s, "one", 1);
    struct sproto_note landed = handed_pr(o.s, "one", 2);
    deliver_pr(o.s, &landed, "");
    struct sproto_note gone = with(&closed, "", "", "closed");
    note_copy(o.s, &gone);
    struct buf got = take(o.s, "one");
    EXPECT(str_starts_with(B(got), STR("**Closed without landing**")));
    buf_drop(&got);
    EXPECT(took(o.s, "one", ""));
    struct buf kc = key_of(&closed);
    struct buf kl = key_of(&landed);
    EXPECT(!sstore_quiet(o.s, B(kc)) && sstore_quiet(o.s, B(kl)));
    EXPECT(alert_is(o.s, &closed, ""));
    struct buf session = fresh();
    struct buf post = fresh();
    sstore_show_for(o.s, &closed, &session, &post);
    EXPECT(session.len == 0 && post.len == 0);
    sstore_show_for(o.s, &landed, &session, &post);
    EXPECT_STR_EQ(B(session), STR("one"));
    struct sstore_ticket_records all = ticket_records(o.s);
    EXPECT_EQ(all.len, 0);
    sstore_ticket_records_drop(&all);
    buf_drop(&session);
    buf_drop(&post);
    buf_drop(&kc);
    buf_drop(&kl);
    decl_drop(&sproto_note_decl, &gone);
    decl_drop(&sproto_note_decl, &landed);
    decl_drop(&sproto_note_decl, &closed);
    opened_drop(&o);
}

// A session that continues on PRs is woken once, when those have all landed, with their release
// records together, not waiting on a PR it didn't name; its window isn't alerted, their work
// package is left open, and the continue ends with that wake.
TEST(a_continuing_session_is_woken_once_with_every_release_record) {
    struct opened o = open_store();
    struct sproto_note first = handed_pr(o.s, "one", 1);
    struct sproto_note second = handed_pr(o.s, "one", 2);
    struct sproto_note unnamed = handed_pr(o.s, "one", 4);
    choose_continue(o.s, "one", &first);
    choose_continue(o.s, "one", &second);
    reopen(&o);
    EXPECT(continues(o.s, &first) && continues(o.s, &second) && !continues(o.s, &unnamed));

    deliver_pr(o.s, &second, QUIET_TICKET);
    EXPECT(took(o.s, "one", ""));
    deliver_pr(o.s, &first, QUIET_TICKET);
    EXPECT(alert_is(o.s, &first, ""));
    struct buf session = fresh();
    struct buf post = fresh();
    sstore_show_for(o.s, &first, &session, &post);
    EXPECT(session.len == 0 && post.len == 0);
    buf_drop(&session);
    buf_drop(&post);
    struct sstore_tell tell;
    bool some = false;
    struct error err;
    must(sstore_next(o.s, STR("one"), alloc_heap(), &tell, &some, &err), &err);
    CHECK(some);
    EXPECT_STR_EQ(B(tell.key), STR(SSTORE_LANDED_KEY));
    str text = B(tell.text);
    str sep = STR("\n\n**Release complete**");
    size_t cut = str_find(text, sep);
    CHECK_LT(cut, text.len);
    str one = str_slice(text, 0, cut);
    str two = str_slice(text, cut + sep.len, text.len);
    EXPECT_EQ(str_find(two, sep), two.len);
    EXPECT(str_starts_with(one, STR("**Release complete**")));
    EXPECT_CONTAINS(one, "v1.0.1");
    EXPECT_CONTAINS(two, "v1.0.2");
    EXPECT_CONTAINS(one, "| continues |");
    EXPECT_CONTAINS(two, "| continues |");
    bool marked = false;
    must(sstore_told(o.s, &tell, &marked, &err), &err);
    EXPECT(marked);
    sstore_tell_drop(&tell);
    EXPECT(!continues(o.s, &first) && !continues(o.s, &second));
    EXPECT(took(o.s, "one", ""));
    struct sstore_ticket_records all = ticket_records(o.s);
    for (size_t i = 0; i < all.len; i++) {
        EXPECT(!all.items[i].close);
    }
    sstore_ticket_records_drop(&all);

    // The PRs it didn't name land as any other: quietly, their work package closed, the window
    // alerted at the last, however long after (SES-465).
    struct sproto_note third = handed_pr(o.s, "one", 3);
    deliver_pr(o.s, &unnamed, QUIET_TICKET);
    EXPECT(took(o.s, "one", ""));
    deliver_pr(o.s, &third, QUIET_TICKET);
    EXPECT(took(o.s, "one", ""));
    EXPECT(alert_is(o.s, &third, "one"));
    struct buf ku = key_of(&unnamed);
    struct buf kt = key_of(&third);
    all = ticket_records(o.s);
    for (size_t i = 0; i < all.len; i++) {
        str key = B(all.items[i].key);
        EXPECT(!(str_eq(key, B(ku)) || str_eq(key, B(kt))) || all.items[i].close);
    }
    sstore_ticket_records_drop(&all);
    buf_drop(&ku);
    buf_drop(&kt);
    decl_drop(&sproto_note_decl, &third);
    decl_drop(&sproto_note_decl, &unnamed);
    decl_drop(&sproto_note_decl, &second);
    decl_drop(&sproto_note_decl, &first);
    opened_drop(&o);
}

// A PR that closes without landing is told as ever, and the continue on it ends there.
TEST(a_continue_ends_with_its_pr_closing_unlanded) {
    struct opened o = open_store();
    struct sproto_note n = handed_pr(o.s, "one", 1);
    choose_continue(o.s, "one", &n);
    struct sproto_note closed = with(&n, "", "", "closed");
    note_copy(o.s, &closed);
    struct buf got = take(o.s, "one");
    EXPECT_CONTAINS(B(got), "Closed without landing");
    buf_drop(&got);
    EXPECT(!continues(o.s, &n));
    decl_drop(&sproto_note_decl, &closed);
    decl_drop(&sproto_note_decl, &n);
    opened_drop(&o);
}

// A PR given to another session leaves its continue behind: that was the giver's choice.
TEST(a_continue_ends_when_its_pr_is_given) {
    struct opened o = open_store();
    struct sproto_note n = handed_pr(o.s, "one", 1);
    choose_continue(o.s, "one", &n);
    struct error err;
    must(sstore_give(o.s, &n, STR("one"), STR("two"), &err), &err);
    EXPECT(!continues(o.s, &n));
    decl_drop(&sproto_note_decl, &n);
    opened_drop(&o);
}
