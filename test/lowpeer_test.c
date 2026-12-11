// lowpeer_test.go, as the Rust carried it over (tests/lowpeer_test.rs).
#include "support.h"

// A note's JSON whole, as a session's tools send it: its host, repo, number, head and merge.
static struct buf note_params(const char *host, const char *repo, int64_t number, const char *head,
                              const char *merge) {
    char json[1024];
    (void)snprintf(json, sizeof json,
                   "{\"host\":\"%s\",\"repo\":\"%s\",\"number\":%lld,\"title\":\"\",\"url\":\"\",\"state\":\"\","
                   "\"detail\":\"\",\"updated\":0,\"pane\":\"\",\"session\":\"\",\"head\":\"%s\",\"merge\":\"%s\"}",
                   host, repo, (long long)number, head, merge);
    struct sproto_note n = note_json(json);
    struct buf out = fresh();
    decl_json_write(&sproto_note_decl, &n, decl_json_compact, &out);
    decl_drop(&sproto_note_decl, &n);
    return out;
}

// The params of method carrying the note (JSON) n, as each request carries one.
static struct buf carrying(const char *method, str n) {
    struct buf out = fresh();
    if (strcmp(method, "note") == 0 || strcmp(method, "land") == 0) {
        buf_put(&out, n);
    } else if (strcmp(method, "own") == 0 || strcmp(method, "remote-wait") == 0) {
        buf_format(&out, "{\"note\":%.*s,\"session\":\"s\"}", (int)n.len, n.ptr);
    } else if (strcmp(method, "give") == 0) {
        buf_format(&out, "{\"note\":%.*s,\"from\":\"s\",\"to\":\"t\"}", (int)n.len, n.ptr);
    } else {
        buf_format(&out, "{\"note\":%.*s,\"reason\":\"runner died\"}", (int)n.len, n.ptr);
    }
    return out;
}

static bool taken(const char *method, str params) {
    struct error err;
    bool ok = sstore_low_request(str_from(method), params, &err) == status_ok;
    if (!ok) printf("%s: %s\n", method, err.text);
    return ok;
}

static bool refused_saying(const char *method, const char *params, const char *says) {
    struct error err;
    if (sstore_low_request(str_from(method), str_from(params), &err) == status_ok) {
        printf("%s was taken\n", method);
        return false;
    }
    bool said = str_find(error_text(&err), str_from(says)) < error_text(&err).len;
    if (!said) printf("%s: %s, want it saying %s\n", method, err.text, says);
    return said;
}

static const char *const carriers[] = {"note", "land", "own", "give", "rerun", "remote-wait"};

// A Low peer may make the requests a session's tools make, with notes whose repo, host and commits
// can't become a path or an option; it may not stop the owner, report the account's limits, or
// make a request no session tool makes.
TEST(low_requests) {
    struct buf good =
        note_params("forgejo.romaine.life", "romaine-life/agent-tools", 7, "0123456789abcdef0123456789abcdef01234567", "");
    struct buf commit = note_params("forgejo.romaine.life", "ix/fzt-frontend", 0, "", "abcdef0");
    for (size_t i = 0; i < sizeof carriers / sizeof carriers[0]; i++) {
        struct buf p = carrying(carriers[i], i == 1 ? B(commit) : B(good));
        EXPECT(taken(carriers[i], B(p)));
        buf_drop(&p);
    }
    static const struct {
        const char *method;
        const char *params;
    } allowed[] = {
        {"continue", "{\"note\":null,\"session\":\"s\"}"},
        {"approval", "null"},
        {"conversation", "{\"ID\":\"claude-s\",\"Session\":\"s\"}"},
        {"save", "{\"ID\":\"claude-s\",\"Version\":0,\"State\":null}"},
        {"ask", "{\"session\":\"s\",\"text\":\"hi\"}"},
        {"changed", "null"},
        {"pr", "\"https://forgejo.romaine.life/o/r/pulls/1\""},
        {"ci", "null"},
        {"mark", "\"" SPROTO_WORK_PACKAGES "\""},
        {"wait", "{\"Repo\":\"o/r\",\"Seq\":0,\"Seconds\":0}"},
        {"hold", "{\"session\":\"s\",\"label\":\"pull-request watch\"}"},
        {"check-hold", "\"s\""},
        {"wake", "\"s\""},
    };
    for (size_t i = 0; i < sizeof allowed / sizeof allowed[0]; i++) {
        EXPECT(taken(allowed[i].method, str_from(allowed[i].params)));
    }
    EXPECT(refused_saying("stop", "null", "can't stop strip-owner"));
    EXPECT(refused_saying("account", "{\"provider\":\"claude\",\"observed\":0,\"reading\":null}",
                          "claude-harness's host"));
    EXPECT(refused_saying("landing", "null", "no tool a session runs"));
    EXPECT(refused_saying("account-reading", "\"claude\"", "side panel"));
    EXPECT(refused_saying("new-one", "null", "isn't one of the requests"));

    struct buf bad[] = {
        // repo outside owner/name, a repo of dots, a host with a path, a head an option, a merge an
        // option, a number below 0
        note_params("forgejo.romaine.life", "o/r/../../admin", 7, "", ""),
        note_params("forgejo.romaine.life", "../r", 7, "", ""),
        note_params("evil.example/x?", "romaine-life/agent-tools", 7, "", ""),
        note_params("forgejo.romaine.life", "romaine-life/agent-tools", 7, "--upload-pack=calc", ""),
        note_params("forgejo.romaine.life", "ix/fzt-frontend", 0, "", "-o"),
        note_params("forgejo.romaine.life", "romaine-life/agent-tools", -1, "", ""),
    };
    for (size_t b = 0; b < sizeof bad / sizeof bad[0]; b++) {
        for (size_t i = 0; i < sizeof carriers / sizeof carriers[0]; i++) {
            struct buf p = carrying(carriers[i], B(bad[b]));
            struct error err;
            EXPECT(sstore_low_request(str_from(carriers[i]), B(p), &err) != status_ok);
            buf_drop(&p);
        }
        buf_drop(&bad[b]);
    }
    // The Go's map of refusals, here a function: none of them is also allowed.
    static const char *const refused[] = {"stop", "account", "landing", "account-reading"};
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        EXPECT(sstore_low_refusal(str_from(refused[i])).len > 0);
        EXPECT(!sstore_low_method(str_from(refused[i])));
    }
    buf_drop(&commit);
    buf_drop(&good);
}

// The refusal names the PR and the request, and why, with Go's %q.
TEST(a_refused_note_says_why) {
    struct buf bad = note_params("h", "o/r", 1, "--upload-pack=calc", "");
    struct error err;
    CHECK(sstore_low_request(STR("note"), B(bad), &err) != status_ok);
    EXPECT_STR_EQ(error_text(&err), STR("strip-owner doesn't take h/o/r#1's \"note\" from a process at Low integrity: "
                                        "the head \"--upload-pack=calc\" isn't a commit id"));
    buf_drop(&bad);
    struct buf q = fresh();
    sstore_go_quote(STR("a\"b\\c\n\x01\x7f\xc2\x85\xe2\x80\x8b\xff é"), &q);
    EXPECT_STR_EQ(B(q), STR("\"a\\\"b\\\\c\\n\\x01\\x7f\\u0085\\u200b\\xff é\""));
    buf_drop(&q);
}
