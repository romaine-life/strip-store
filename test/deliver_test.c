// deliver_test.go, as the Rust carried it over (tests/deliver_test.rs): the delivered post and the
// step a delivery waits on, as strip-protocol says them for the store, and a late step in the store.
#include "landing.h"

static int32_t pst(int64_t unix_seconds) {
    (void)unix_seconds;
    return -8 * 3600;
}

// Days from 1970-01-01 to y-m-d (proleptic Gregorian).
static int64_t days_from_civil(int64_t y, int64_t m, int64_t d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

// Seconds since 1970 at a wall-clock time in PST.
static int64_t day(int64_t y, int64_t m, int64_t d, int64_t h, int64_t min) {
    return days_from_civil(y, m, d) * 86400 + h * 3600 + min * 60 + (int64_t)8 * 3600;
}

static struct sproto_clock at(int64_t s) {
    return (struct sproto_clock){.now = s, .offset = pst};
}

static int64_t usual_post(void *context, str repo, str stage) {
    (void)context;
    (void)repo;
    if (sstore_is(stage, SPROTO_STAGE_CI)) return 300;
    if (sstore_is(stage, SPROTO_WHOLE_PR)) return 1200;
    if (sstore_is(stage, SPROTO_STAGE_RELEASE)) return 360;
    if (sstore_is(stage, SPROTO_STAGE_INSTALL)) return 300;
    return 0;
}

static struct sproto_note note_at(const char *fields) {
    char json[1024];
    (void)snprintf(json, sizeof json,
                   "{%s,\"number\":0,\"state\":\"\",\"detail\":\"\",\"updated\":0,\"pane\":\"\",\"session\":\"\"}",
                   fields);
    return note_json(json);
}

static struct buf post(const struct sproto_delivery *d, const struct sproto_note *n, struct sproto_usual usual,
                       struct sproto_clock now) {
    struct buf out = fresh();
    sproto_delivery_post(d, n, usual, now, &out);
    return out;
}

// The post for a finished release (ATC-155) is data under "Release complete": a table, its header
// empty (ATC-159), of each release linked, the PR by its title cut to fit and linked, and its work
// package; then a row per step from opening the PR, in the order they finished, with when, how
// long and how long it usually takes. The PR's own release is its release run, as the strip times
// it; a step that took none of ours shows no time; complete is timed from the merge.
TEST(post_lists_each_step) {
    int64_t d0 = day(2026, 11, 18, 16, 30);
    char fields[1024];
    (void)snprintf(fields, sizeof fields,
                   "\"repo\":\"o/at-claude\",\"title\":\"Find-the-problem reviews: send gives Claude only the "
                   "[reviewer's] | part for it (ATC-153)\",\"url\":\"https://forgejo/o/at-claude/pulls/154\","
                   "\"opened\":%lld,\"ciStarted\":%lld,\"ciFinished\":%lld,\"merged\":%lld,\"releaseStarted\":%lld,"
                   "\"released\":%lld",
                   (long long)d0, (long long)(d0 + 60), (long long)(d0 + 420), (long long)(d0 + 1080),
                   (long long)(d0 + 1100), (long long)(d0 + 1500));
    struct sproto_note n = note_at(fields);
    char json[2048];
    (void)snprintf(
        json, sizeof json,
        "{\"done\":true,\"ticket\":\"https://openproject.home.romaine.life/wp/ATC-153\",\"targets\":["
        "{\"repo\":\"o/at-claude\",\"tag\":\"v0.1.149\",\"releaseURL\":\"https://forgejo/o/at-claude/releases/tag/"
        "v0.1.149\",\"tool\":\"at-claude\",\"since\":0,\"steps\":[{\"stage\":\"" SPROTO_STAGE_RELEASE
        "\",\"at\":%lld,\"took\":440},{\"stage\":\"" SPROTO_STAGE_INSTALL "\",\"at\":%lld,\"took\":340}]},"
        "{\"repo\":\"o/at-home-tools\",\"needs\":\"o/at-claude v0.1.149\",\"tag\":\"v0.3.2\",\"released\":true,"
        "\"since\":0,\"steps\":[{\"stage\":\"" SPROTO_STAGE_DOWNSTREAM "\",\"at\":%lld,\"took\":0}]},"
        "{\"repo\":\"o/mgba\",\"needs\":\"o/at-claude v0.1.149\",\"unreleased\":\"https://run/8\",\"released\":true,"
        "\"since\":0,\"steps\":[{\"stage\":\"" SPROTO_STAGE_DOWNSTREAM "\",\"at\":%lld,\"took\":100}]}]}",
        (long long)(d0 + 1520), (long long)(d0 + 1860), (long long)(d0 + 1600), (long long)(d0 + 1700));
    struct sproto_delivery d = delivery_json(json);
    struct sproto_usual usual = {.seconds = usual_post};
    const char *want =
        "**Release complete**\n"
        "\n"
        "| | |\n"
        "|---|---|\n"
        "| release | at-claude [v0.1.149](https://forgejo/o/at-claude/releases/tag/v0.1.149) |\n"
        "| release | at-home-tools v0.3.2 |\n"
        "| release | mgba: none ([run](https://run/8)) |\n"
        "| PR | [Find-the-problem reviews: send gives Claude only the \\[revie…](https://forgejo/o/at-claude/pulls/154) "
        "|\n"
        "| ticket | [ATC-153](https://openproject.home.romaine.life/wp/ATC-153) |\n"
        "\n"
        "<!-- side-by-side -->\n"
        "\n"
        "| step | at | took | usual |\n"
        "|---|---|---|---|\n"
        "| opened | 4:30 PM |  |  |\n"
        "| CI | 4:37 PM | 6m | 5m |\n"
        "| merged | 4:48 PM | 18m | 20m |\n"
        "| release at-claude | 4:55 PM | 7m | 6m |\n"
        "| release at-home-tools | 4:56 PM |  |  |\n"
        "| release mgba | 4:58 PM | 2m |  |\n"
        "| install at-claude | 5:01 PM | 6m | 5m |\n"
        "| complete | 5:01 PM | 13m |  |\n"
        "\n"
        "<!-- for-claude -->\n"
        "\n"
        "| | |\n"
        "|---|---|\n"
        "| release at-claude | at-claude's release run published v0.1.149 |\n"
        "| release at-home-tools | at-home-tools's main took up at-claude v0.1.149; at-home-tools's release run "
        "published v0.3.2 |\n"
        "| release mgba | mgba's main took up at-claude v0.1.149; its run passed and made no release of it, so "
        "nothing of mgba is released or installed |\n"
        "| install at-claude | this PC's at-update list (at-update's record) listed at-claude at v0.1.149 or later; "
        "strip-owner read no other PC's installs |";
    struct buf got = post(&d, &n, usual, at(d0 + 1900));
    EXPECT_STR_EQ(B(got), str_from(want));
    buf_drop(&got);
    set(&n.title, "Fix | the box");
    got = post(&d, &n, usual, at(d0 + 1900));
    EXPECT_CONTAINS(B(got), "| PR | [Fix \\| the box](https://forgejo/o/at-claude/pulls/154) |");
    buf_drop(&got);
    struct sproto_note untitled = note_at("\"repo\":\"\",\"title\":\"\",\"url\":\"https://forgejo/o/at-claude/pulls/154\"");
    struct buf cell = fresh();
    sproto_note_cell(&untitled, &cell);
    EXPECT_STR_EQ(B(cell), B(n.url));
    buf_drop(&cell);
    decl_drop(&sproto_note_decl, &untitled);
    decl_drop(&sproto_delivery_decl, &d);
    decl_drop(&sproto_note_decl, &n);
}

static int64_t usual_picker(void *context, str repo, str stage) {
    (void)context;
    return sstore_is(repo, "o/picker") && sstore_is(stage, SPROTO_STAGE_DOWNSTREAM) ? 240 : 0;
}

// Now names the step a delivery waits on and what it acts on, which the strip draws as an icon and
// its subject (AGT-34), matching what Doing says in words.
TEST(now_names_the_step_and_its_subject) {
    struct {
        const char *target;
        const char *doing;
        const char *step;
        const char *subject;
        int64_t took;
    } cases[] = {
        {"\"repo\":\"o/picker\",\"needs\":\"o/lib v0.1.135\"", "picker taking lib v0.1.135 · usually 4m",
         SPROTO_STEP_TAKING, "picker ← lib v0.1.135", 240},
        {"\"repo\":\"o/home\",\"needs\":\"o/lib aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"", "Forgejo copying lib aaaaaaa",
         SPROTO_STEP_COPYING, "lib aaaaaaa", 0},
        {"\"repo\":\"o/tool\"", "releasing tool", SPROTO_STEP_RELEASING, "tool", 0},
        {"\"repo\":\"o/site\",\"released\":true,\"apps\":[\"web\"]", "web rolling out on the cluster",
         SPROTO_STEP_ROLLING_OUT, "web", 0},
        {"\"repo\":\"o/infra\",\"released\":true", "reading the cluster for infra", SPROTO_STEP_READING, "infra", 0},
        {"\"repo\":\"o/backup\",\"released\":true,\"deployed\":true,\"applier\":\"homesvc/nas\"",
         "homesvc/nas applying backup", SPROTO_STEP_APPLYING, "backup", 0},
        {"\"repo\":\"o/avatar-pack\",\"released\":true,\"deployed\":true,\"applier\":\"avatars/home\","
         "\"tag\":\"v0.1.0\"",
         "avatars/home applying avatar-pack", SPROTO_STEP_APPLYING, "avatar-pack", 0},
        {"\"repo\":\"o/at-home-tools\",\"released\":true,\"deployed\":true,\"applier\":\"homesvc/nas\","
         "\"onNAS\":true,\"tool\":\"at-home-tools\",\"tag\":\"v0.3.2\"",
         "installing at-home-tools v0.3.2", SPROTO_STEP_INSTALLING, "at-home-tools v0.3.2", 0},
        {"\"repo\":\"o/tool\",\"released\":true,\"deployed\":true,\"tool\":\"tool\",\"tag\":\"v1.0.4\"",
         "installing tool v1.0.4", SPROTO_STEP_INSTALLING, "tool v1.0.4", 0},
        {"\"repo\":\"o/done\",\"released\":true,\"deployed\":true", "delivering", "", "", 0},
    };
    struct sproto_usual usual = {.seconds = usual_picker};
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char json[512];
        (void)snprintf(json, sizeof json, "{\"targets\":[{%s,\"since\":0}]}", cases[i].target);
        struct sproto_delivery d = delivery_json(json);
        struct sproto_now now;
        sproto_delivery_now(&d, usual, alloc_heap(), &now);
        struct buf words = fresh();
        sproto_delivery_doing(&d, usual, &words);
        EXPECT_STR_EQ(B(words), str_from(cases[i].doing));
        EXPECT_STR_EQ(now.step, str_from(cases[i].step));
        EXPECT_STR_EQ(B(now.subject), str_from(cases[i].subject));
        EXPECT_EQ(now.usual, cases[i].took);
        EXPECT_EQ(now.late, 0);
        buf_drop(&words);
        buf_drop(&now.subject);
        decl_drop(&sproto_delivery_decl, &d);
    }
}

// A late step reaches the strip's view of the PR, and its being late isn't a problem: the session
// isn't woken and stays held, waiting on strip-owner (AGT-83).
TEST(a_late_step_is_in_the_view_and_no_problem) {
    struct opened o = open_store();
    struct sproto_note n = note_json("{\"host\":\"forge\",\"repo\":\"o/tool\",\"number\":1,\"title\":\"\","
                                     "\"url\":\"https://pr/1\",\"state\":\"merged\",\"detail\":\"\",\"updated\":0,"
                                     "\"merge\":\"m1\",\"merged\":100,\"session\":\"s\",\"pane\":\"%1\"}");
    note_copy(o.s, &n);
    hand(o.s, &n);
    (void)deliver(o.s, &n, delivery_json("{\"targets\":[{\"repo\":\"o/tool\",\"since\":100,\"late\":1800}]}"), "");
    struct sproto_note v;
    CHECK(sstore_pr(o.s, B(n.url), alloc_heap(), &v));
    EXPECT_STR_EQ(B(v.delivery_step), STR(SPROTO_STEP_RELEASING));
    EXPECT_EQ(v.delivery_late, 1800);
    EXPECT_EQ(v.problem.len, 0);
    EXPECT(waiting_is(o.s, "s", "releasing tool"));
    decl_drop(&sproto_note_decl, &v);
    decl_drop(&sproto_note_decl, &n);
    opened_drop(&o);
}

static int64_t usual_none(void *context, str repo, str stage) {
    (void)context;
    (void)repo;
    (void)stage;
    return 0;
}

// A repo that publishes no release, delivered by the runs on its merge commit, shows that run as
// main CI, both in the table of what released and in the steps, rather than "none" beside a step
// called its release (AGT-42).
TEST(post_names_main_ci_for_a_repo_with_no_release) {
    int64_t d0 = day(2026, 11, 18, 18, 55);
    char fields[512];
    (void)snprintf(fields, sizeof fields,
                   "\"repo\":\"o/home\",\"title\":\"Wake the window\",\"url\":\"https://forgejo/o/home/pulls/522\","
                   "\"opened\":%lld,\"merged\":%lld,\"releaseStarted\":%lld,\"released\":%lld,"
                   "\"releaseRun\":\"https://forgejo/o/home/actions/runs/1227\"",
                   (long long)d0, (long long)(d0 + 780), (long long)(d0 + 940), (long long)(d0 + 976));
    struct sproto_note n = note_at(fields);
    char json[512];
    (void)snprintf(json, sizeof json,
                   "{\"done\":true,\"targets\":[{\"repo\":\"o/home\",\"released\":true,\"since\":0,\"steps\":[{"
                   "\"stage\":\"" SPROTO_STAGE_RELEASE "\",\"at\":%lld,\"took\":36}]}]}",
                   (long long)(d0 + 976));
    struct sproto_delivery d = delivery_json(json);
    struct buf got = post(&d, &n, (struct sproto_usual){.seconds = usual_none}, at(d0 + 1400));
    EXPECT_CONTAINS(B(got), "| main CI | home [passed](https://forgejo/o/home/actions/runs/1227) |");
    EXPECT_CONTAINS(B(got), "| main CI home | 7:11 PM | 36s |  |");
    EXPECT_NOT_CONTAINS(B(got), "none");
    EXPECT_NOT_CONTAINS(B(got), "| release");
    buf_drop(&got);
    decl_drop(&sproto_delivery_decl, &d);
    decl_drop(&sproto_note_decl, &n);
}

static int64_t usual_apply(void *context, str repo, str stage) {
    (void)context;
    (void)repo;
    return sstore_is(stage, SPROTO_STAGE_APPLY) ? 90 : 0;
}

// A repo homesvc applies on the NAS with no release of its own is delivered by that apply: the
// post names the commit it applied and the applier, not a release of none, and lists the applier's
// step (AHT-177).
TEST(post_names_the_commit_the_nas_applied) {
    int64_t d0 = day(2026, 11, 19, 10, 0);
    char fields[512];
    (void)snprintf(fields, sizeof fields,
                   "\"host\":\"forgejo.romaine.life\",\"repo\":\"o/nas-backup\",\"title\":\"Back up the photos\","
                   "\"url\":\"https://forgejo.romaine.life/o/nas-backup/pulls/12\",\"opened\":%lld,\"merged\":%lld",
                   (long long)d0, (long long)(d0 + 600));
    struct sproto_note n = note_at(fields);
    char json[1024];
    (void)snprintf(json, sizeof json,
                   "{\"done\":true,\"targets\":[{\"repo\":\"o/nas-backup\",\"released\":true,\"followed\":true,"
                   "\"deployed\":true,\"onNAS\":true,\"applier\":\"homesvc/nas\",\"nasCommit\":"
                   "\"0123456789abcdef0123456789abcdef01234567\",\"since\":0,\"steps\":[{\"stage\":\"" SPROTO_STAGE_RELEASE
                   "\",\"at\":%lld,\"took\":0},{\"stage\":\"" SPROTO_STAGE_APPLY "\",\"at\":%lld,\"took\":120}]}]}",
                   (long long)(d0 + 605), (long long)(d0 + 725));
    struct sproto_delivery d = delivery_json(json);
    struct buf got = post(&d, &n, (struct sproto_usual){.seconds = usual_apply}, at(d0 + 800));
    // The applier's row links the commit it applied; how it words it is strip-protocol's, pinned
    // there (SO-12).
    EXPECT_CONTAINS(B(got), "| homesvc/nas | nas-backup ");
    EXPECT_CONTAINS(B(got), "](https://forgejo.romaine.life/o/nas-backup/commit/0123456789abcdef0123456789abcdef01234567) |");
    EXPECT_CONTAINS(B(got), "| homesvc/nas nas-backup | 10:12 AM | 2m | 2m |");
    EXPECT_CONTAINS(B(got), "| complete | 10:12 AM | 2m |  |");
    EXPECT_NOT_CONTAINS(B(got), "none");
    buf_drop(&got);
    decl_drop(&sproto_delivery_decl, &d);
    decl_drop(&sproto_note_decl, &n);
}
