// hold_test.go, as the Rust carried it over (tests/hold_test.rs), with server.rs's own test of the
// hold labels.
#include "serving.h"

// Whether a PR in state, with extra fields (JSON, "" for none), is in phase want.
static bool phase_is(const char *state, const char *extra, const char *want) {
    char json[512];
    (void)snprintf(json, sizeof json,
                   "{\"host\":\"\",\"repo\":\"\",\"number\":0,\"title\":\"\",\"url\":\"\",\"state\":\"%s\","
                   "\"detail\":\"\",\"updated\":0,\"pane\":\"\",\"session\":\"\"%s%s}",
                   state, extra[0] != '\0' ? "," : "", extra);
    struct sproto_note n = note_json(json);
    str got = sproto_note_phase(&n);
    bool same = str_eq(got, str_from(want));
    if (!same) printf("%s %s: %.*s, want %s\n", state, extra, (int)got.len, got.ptr, want);
    decl_drop(&sproto_note_decl, &n);
    return same;
}

#define CHECKS(state) "\"checks\":[{\"name\":\"test\",\"state\":\"" state "\"}]"

// AGT-48: a PR handed over is waited on by where it stands: its CI, anvil's merge, the run on its
// merge commit, then the rest of its delivery.
TEST(a_pr_handed_over_is_waited_on_by_its_phase) {
    EXPECT(phase_is("CI running", "", SPROTO_PHASE_CI));
    EXPECT(phase_is("APPROVED", CHECKS(SPROTO_CHECK_RUNNING), SPROTO_PHASE_CI));
    EXPECT(phase_is("awaiting", CHECKS(SPROTO_CHECK_WAITING), SPROTO_PHASE_CI));
    EXPECT(phase_is("awaiting", CHECKS(SPROTO_CHECK_PASSED), SPROTO_PHASE_MERGE));
    EXPECT(phase_is("APPROVED", "\"queue\":\"2nd in line, behind #41: its title\"", SPROTO_PHASE_MERGE));
    EXPECT(phase_is("merged", "\"release\":\"" SPROTO_CHECK_RUNNING "\"", SPROTO_PHASE_MAIN_CI));
    EXPECT(phase_is("merged", "\"release\":\"" SPROTO_CHECK_WAITING "\"", SPROTO_PHASE_MAIN_CI));
    EXPECT(phase_is("merged", "\"release\":\"" SPROTO_CHECK_PASSED "\"", SPROTO_PHASE_DELIVERY));
    EXPECT(phase_is("merged", "", SPROTO_PHASE_DELIVERY));
}

// Hands a PR over from session, which owns it (the caller drops it).
static struct sproto_note hand_over_from(struct sstore_store *s, const char *session, int64_t number,
                                         const char *state) {
    char json[512];
    (void)snprintf(json, sizeof json,
                   "{\"host\":\"h\",\"repo\":\"o/r\",\"number\":%lld,\"title\":\"t\",\"url\":\"u\",\"state\":\"%s\","
                   "\"detail\":\"\",\"updated\":0,\"pane\":\"%%1\",\"session\":\"%s\"}",
                   (long long)number, state, session);
    struct sproto_note n = note_json(json);
    note_copy(s, &n);
    hand(s, &n);
    return n;
}

// Whether a fresh buf starts with want, dropping it.
static bool starts(struct buf got, const char *want) {
    bool same = str_starts_with(B(got), str_from(want));
    if (!same) printf("got %.*s, want it to start %s\n", (int)got.len, got.ptr, want);
    buf_drop(&got);
    return same;
}

static bool sv_waiting_is(struct sstore_server *sv, const char *session, const char *want) {
    struct buf out = fresh();
    sstore_server_waiting(sv, str_from(session), &out);
    return is(out, want);
}

// ATC-183: what at-claude's held block shows is one PR as its post, one tool's hold as a sentence,
// and more than one thing as a table of each; a PR with something to fix is none, and @claude-hold
// stays as it was.
TEST(waiting_on_shows_one_thing_or_a_table_of_each) {
    struct opened o = open_store();
    struct sstore_server *sv;
    sstore_server_new(o.s, nullptr, &sv);
    EXPECT(is(waiting_on(sv, "one"), ""));
    struct sproto_note first = hand_over_from(o.s, "one", 1, "CI running");
    EXPECT(starts(waiting_on(sv, "one"), "**Checks running** · [t](u)\n"));
    struct sproto_release release = hold_on(sv, "one", "wp wait AGT-1");
    struct buf got = waiting_on(sv, "one");
    EXPECT_CONTAINS(B(got), "**Waiting on 2 things**");
    EXPECT_CONTAINS(B(got), "| [t](u) | checks running |");
    EXPECT_CONTAINS(B(got), "| Waiting for AGT-1 to close | |");
    buf_drop(&got);
    EXPECT(sv_waiting_is(sv, "one", "wp wait AGT-1"));
    let_go(release);
    struct sproto_note second = hand_over_from(o.s, "one", 2, "awaiting");
    EXPECT(starts(waiting_on(sv, "one"), "**Waiting on 2 things**"));
    bool news = false;
    struct error err;
    must(sstore_trouble(o.s, &first, STR("CI failed: test"), STR("aaaaaaa1"), &news, &err), &err);
    EXPECT(starts(waiting_on(sv, "one"), "**Waiting to merge** · "));
    EXPECT(sv_waiting_is(sv, "one", "landing r #2"));
    // A read of the whole PR, as one carrying its head is: it sets the release stage.
    struct sproto_note merged = with(&second, "", "", "merged");
    set(&merged.head, "bbbbbbb2");
    set(&merged.release, SPROTO_CHECK_RUNNING);
    (void)note(o.s, merged);
    EXPECT(starts(waiting_on(sv, "one"), "**Release running** · "));
    EXPECT(is(waiting_on(sv, "other"), ""));
    sstore_server_free(sv);
    decl_drop(&sproto_note_decl, &second);
    decl_drop(&sproto_note_decl, &first);
    opened_drop(&o);
}

// ATC-183: a hold on a PR the records hold (pr land's, or a tool's such as pull-request ready's) is
// that PR, not a second thing; one on a PR they don't is a sentence naming no tool.
TEST(a_hold_on_a_held_pr_is_that_pr) {
    struct opened o = open_store();
    struct sstore_server *sv;
    sstore_server_new(o.s, nullptr, &sv);
    struct sproto_note n = hand_over_from(o.s, "one", 1, "awaiting");
    static const char *const labels[] = {"landing r #1", "pull-request ready o/r#1"};
    for (size_t i = 0; i < sizeof labels / sizeof labels[0]; i++) {
        struct sproto_release release = hold_on(sv, "one", labels[i]);
        EXPECT(starts(waiting_on(sv, "one"), "**Waiting to merge** · "));
        let_go(release);
    }
    struct sproto_release release = hold_on(sv, "two", "delivering other #7");
    EXPECT(is(waiting_on(sv, "two"), "Waiting for other #7 to be delivered"));
    struct sproto_release other = hold_on(sv, "two", "pull-request watch o/other#8");
    EXPECT(starts(waiting_on(sv, "two"), "**Waiting on 2 things**"));
    let_go(other);
    let_go(release);
    sstore_server_free(sv);
    decl_drop(&sproto_note_decl, &n);
    opened_drop(&o);
}

static bool sentence_is(const char *label, const char *want) {
    struct buf got = fresh();
    sstore_hold_sentence(str_from(label), &got);
    return is(got, want);
}

// ATC-183: no tool's name reaches the held block.
TEST(a_tools_hold_is_said_without_its_name) {
    EXPECT(sentence_is("wp wait AGT-1", "Waiting for AGT-1 to close"));
    EXPECT(sentence_is("wp wait AGT-1 AGT-2 X-3", "Waiting for AGT-1, AGT-2 and X-3 to close"));
    EXPECT(sentence_is("pull-request logs", "Following a CI job's log"));
    EXPECT(sentence_is("pull-request apply-watch o/r#4", "Waiting for r #4's apply"));
    EXPECT(sentence_is("pull-request manual-apply o/r#4", "Waiting for r #4's manual apply"));
    EXPECT(sentence_is("pull-request merge-watch o/r#4", "Waiting for r #4 to merge"));
    EXPECT(sentence_is("pull-request watch o/r#4", "Waiting for r #4's checks"));
    EXPECT(sentence_is("pull-request ready o/r#4", "Waiting for r #4 to be ready"));
    EXPECT(sentence_is("landing r #4", "Waiting for r #4 to land"));
}

// server.rs's own test: the hold labels read as the Go's patterns.
TEST(hold_labels_read_as_the_gos_patterns) {
    EXPECT(sentence_is("landing pr #12", "Waiting for pr #12 to land"));
    EXPECT(sentence_is("delivering pr #12", "Waiting for pr #12 to be delivered"));
    EXPECT(sentence_is("wp wait ATT-1 ATT-2 ATT-3", "Waiting for ATT-1, ATT-2 and ATT-3 to close"));
    EXPECT(sentence_is("pull-request watch ordos/pr#7", "Waiting for pr #7's checks"));
    EXPECT(sentence_is("pull-request ordos/pr#7", "Waiting on pull-request ordos/pr#7"));
    EXPECT(sentence_is("x a/b#1#2", "Waiting on x a/b#1#2"));
    // A watch on a/b#1#2 is a/b#1's number 2; one on /b#1 has no owner, so names no PR.
    EXPECT(sentence_is("pull-request watch a/b#1#2", "Waiting for b#1 #2's checks"));
    EXPECT(sentence_is("pull-request watch /b#1", "Waiting on pull-request watch /b#1"));
}
