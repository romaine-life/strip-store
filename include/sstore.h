// strip-owner's side of the strip's data (ix/strip-store, ORD-129): the SQLite store of which
// conversation holds which pull request and how each lands and is delivered, its work packages,
// approvals, runs and timings. The C port of the Rust crate, which ported the Go package
// stripstore; the Rust is in this repository's history. The database's tables and columns and
// every JSON value in them are the Go's and the Rust's, so each reads the file the others wrote.
//
// Strings are base's str; owned text is base's struct buf. A record a function gives (a note, a
// conversation, a reading) is the caller's, made from the allocator it passes, and given back by
// decl_drop with the record's type. Every change is written through to SQLite before it returns.
#ifndef SSTORE_H
#define SSTORE_H

#include <base.h>
#include <decl.h>
#include <sproto.h>
#include <stdint.h>

// ---- the records only strip-owner reads

// A topic's last applied ntfy message.
#define SSTORE_CURSOR(X)                                                                                           \
    X(string, id, "id")                                                                                            \
    X(i64, time, "time")
DECL_RECORD(sstore_cursor, SSTORE_CURSOR);

// A grant filed with auth.
#define SSTORE_APPROVAL(X)                                                                                         \
    X(string, kind, "kind")                                                                                        \
    X(string, scope, "scope", .flags = DECL_OMIT_EMPTY)                                                            \
    X(string, id, "id")                                                                                            \
    X(string, approve_url, "approveUrl")                                                                           \
    X(i64, request_expires_at, "requestExpiresAt")                                                                 \
    X(string, reason, "reason")                                                                                    \
    X(i64, minutes, "minutes")
DECL_RECORD(sstore_approval, SSTORE_APPROVAL);

// A grant's decision.
#define SSTORE_DECISION(X)                                                                                         \
    X(string, status, "status")                                                                                    \
    X(string, decided_by, "decidedBy")                                                                             \
    X(i64, grant_expires_at, "grantExpiresAt")
DECL_RECORD(sstore_decision, SSTORE_DECISION);

// A grant's outcomes.
#define SSTORE_APPROVAL_APPROVED "approved"
#define SSTORE_APPROVAL_DENIED "denied"
#define SSTORE_APPROVAL_EXPIRED "expired"
#define SSTORE_APPROVAL_REVOKED "revoked"
#define SSTORE_APPROVAL_GONE "gone"

// "approval <kind> <id>", appended to out.
void sstore_approval_key(const struct sstore_approval *a, struct buf *out);
// The decision is made: a status other than "" and "pending".
bool sstore_decided(const struct sstore_decision *d);

// The key of the one wake that tells a session that continues its PRs have all landed.
#define SSTORE_LANDED_KEY "landed"

// One unfinished PR and the sessions holding it, in their order.
struct sstore_open_pr {
    struct sproto_note note;
    bool stale;
    bool land;
    struct sstore_names {
        struct allocator *a;
        struct buf *items;
        size_t len;
        size_t cap;
    } sessions;
};
struct sstore_open_prs {
    struct allocator *a;
    struct sstore_open_pr *items;
    size_t len;
    size_t cap;
};
void sstore_open_prs_drop(struct sstore_open_prs *l);
void sstore_names_drop(struct sstore_names *l);

// A delivered PR's release record still to go on its work package.
struct sstore_ticket_record {
    struct buf key;
    struct buf ticket;
    struct buf text;
    bool close;
    bool commented;
};
struct sstore_ticket_records {
    struct allocator *a;
    struct sstore_ticket_record *items;
    size_t len;
    size_t cap;
};
void sstore_ticket_records_drop(struct sstore_ticket_records *l);
// The work package's project-based ID, as its URL ends (Go's path.Base).
str sstore_ticket_id(const struct sstore_ticket_record *r);

// A list of notes, laid out as decl's list(record(sproto_note)).
struct sstore_notes {
    struct allocator *a;
    struct sproto_note *items;
    size_t len;
    size_t cap;
};
void sstore_notes_drop(struct sstore_notes *l);

// A merged PR still on its way to delivered.
struct sstore_delivering_prs {
    struct allocator *a;
    struct sstore_delivering_pr {
        struct sproto_note note;
        struct sproto_delivery delivery;
    } *items;
    size_t len;
    size_t cap;
};
void sstore_delivering_prs_drop(struct sstore_delivering_prs *l);

// A PR landing with something for its session to fix, found on head.
struct sstore_problems {
    struct allocator *a;
    struct sstore_problem {
        struct sproto_note note;
        struct buf head;
    } *items;
    size_t len;
    size_t cap;
};
void sstore_problems_drop(struct sstore_problems *l);

// Something a session hasn't heard (land.go's Tell). key is the PR it tells of, the approval, or
// SSTORE_LANDED_KEY, "" for lines from the card (asks is then the newest one's id, not 0). The rest
// is what sstore_told checks it against.
struct sstore_tell {
    struct buf session;
    struct buf text;
    struct buf key;
    struct buf problem;
    bool done;
    bool has_landed;
    struct sstore_names landed;
    int64_t asks;
    bool remote;
    bool approval;
};
void sstore_tell_drop(struct sstore_tell *t);

// A PR's key and the phase it is in, in the keys' order.
struct sstore_phases {
    struct allocator *a;
    struct sstore_phase {
        struct buf key;
        struct buf phase;
    } *items;
    size_t len;
    size_t cap;
};
void sstore_phases_drop(struct sstore_phases *l);

// A grant waiting for Nelson, and the session that asked.
struct sstore_pending_approvals {
    struct allocator *a;
    struct sstore_pending_approval {
        struct buf session;
        struct sstore_approval approval;
    } *items;
    size_t len;
    size_t cap;
};
void sstore_pending_approvals_drop(struct sstore_pending_approvals *l);

// A workflow run as its events said it: first is the status its first event said, seen when that
// was sent, started when an event first said it was running, stopped when one first said it was
// over.
#define SSTORE_RUN(X)                                                                                              \
    X(string, repo, "repo")                                                                                        \
    X(i64, number, "number")                                                                                       \
    X(i64, id, "id")                                                                                               \
    X(string, workflow, "workflow")                                                                                \
    X(string, event, "event")                                                                                      \
    X(string, status, "status")                                                                                    \
    X(string, first, "first")                                                                                      \
    X(string, sha, "sha")                                                                                          \
    X(i64, seen, "seen")                                                                                           \
    X(i64, started, "started")                                                                                     \
    X(i64, stopped, "stopped")
DECL_RECORD(sstore_run, SSTORE_RUN);
struct sstore_runs {
    struct allocator *a;
    struct sstore_run *items;
    size_t len;
    size_t cap;
};
void sstore_runs_drop(struct sstore_runs *l);
// Whether a run's status says it is over; whether the run is over; whether its first event came
// while it waited, so it was seen from its start.
bool sstore_run_over(str status);
bool sstore_run_is_over(const struct sstore_run *r);
bool sstore_run_whole(const struct sstore_run *r);

// What a session that chose to continue hears it will get.
#define SSTORE_CONTINUE_LINE                                                                                       \
    "strip-owner wakes this session once the PRs it named have all landed, with their release records "         \
    "together, and leaves their work package open. A PR it didn't name lands as any other, waking nobody."

// Every conversation's saved state, by its id, in the ids' order.
struct sstore_states {
    struct allocator *a;
    struct sstore_state {
        struct buf id;
        struct buf state;
    } *items;
    size_t len;
    size_t cap;
};
void sstore_states_drop(struct sstore_states *l);

// ---- the store

struct sstore_store;

// How many PR changes a conversation keeps, as many as the panel lists; how many recent times
// "usual" is the median of; how many whole PRs make a repo's times worth trusting.
#define SSTORE_HISTORY_KEPT 300u
#define SSTORE_TIMINGS_KEPT 20u
#define SSTORE_TIMED_ENOUGH 5u

// Loads the database at path, making it the first time: WAL, synchronous NORMAL, and a busy
// timeout of 5 s, as the Rust and the Go open it. Fails "opening <path>: <why>".
STATUS enum status sstore_open(str path, struct sstore_store **out, struct error *err);
// Closes the database and frees the store.
STATUS enum status sstore_close(struct sstore_store *s, struct error *err);

// Records a tool's decision and says (*changed) whether anything the strip shows changed. A note
// with no URL is refused.
STATUS enum status sstore_note(struct sstore_store *s, const struct sproto_note *n, bool *changed, struct error *err);
// id's saved state, with the PRs (newest first) and history of its session, into *out (a's).
void sstore_conversation(struct sstore_store *s, str id, str session, struct allocator *a,
                         struct sproto_conversation *out);
// The PR at url as a strip shows it, whichever conversation holds it; false for none.
bool sstore_pr(struct sstore_store *s, str url, struct allocator *a, struct sproto_note *out);
// Replaces id's state if nobody saved since version was read, and says (*saved) whether it did.
// A null state is Go's nil, which the database refuses, as it refuses the Go's.
STATUS enum status sstore_save(struct sstore_store *s, str id, int64_t version, const str *state, bool *saved,
                               struct error *err);
// Every conversation's saved state, into *out (a's).
void sstore_states(struct sstore_store *s, struct allocator *a, struct sstore_states *out);
// Passes every conversation's state to change, in the ids' order, and saves each one it changes
// (change appends the new state to out and returns true), saying (*any) whether it changed any.
STATUS enum status sstore_rewrite(struct sstore_store *s, bool (*change)(void *context, str id, str state, struct buf *out),
                                  void *context, bool *any, struct error *err);
// Every PR still open as far as the records know, into *out (a's).
void sstore_unfinished(struct sstore_store *s, struct allocator *a, struct sstore_open_prs *out);
// Marks whether a PR's saved state may be out of date.
STATUS enum status sstore_set_stale(struct sstore_store *s, const struct sproto_note *n, bool stale, struct error *err);
// Saves times, ones already held counting once.
STATUS enum status sstore_add_timings(struct sstore_store *s, const struct sproto_timing *times, size_t count,
                                      struct error *err);
// Whether the store holds enough whole PRs' times on repo to go on.
bool sstore_timed(struct sstore_store *s, str repo);
// The median of name's recent times on repo, 0 with none.
int64_t sstore_usual(struct sstore_store *s, str repo, str name);
// Keeps r unless a reading as new is held, and says (*kept) whether it kept it. A reading with no
// JSON is Go's nil, which the column refuses.
STATUS enum status sstore_set_account(struct sstore_store *s, const struct sproto_account_reading *r, bool *kept,
                                      struct error *err);
// The newest reading of provider's limits; false for none.
bool sstore_account(struct sstore_store *s, str provider, struct allocator *a, struct sproto_account_reading *out);
// Keeps text for session.
STATUS enum status sstore_ask(struct sstore_store *s, str session, str text, struct error *err);
// Keeps l as the newest CI load reading.
STATUS enum status sstore_set_ci_load(struct sstore_store *s, const struct sproto_ci_load *l, struct error *err);
// The newest CI load reading; false for none.
bool sstore_ci_load(struct sstore_store *s, struct allocator *a, struct sproto_ci_load *out);
// Keeps c as topic's last applied message; topic's, if one is kept (false for none); forgets it.
STATUS enum status sstore_set_cursor(struct sstore_store *s, str topic, const struct sstore_cursor *c, struct error *err);
bool sstore_cursor_of(struct sstore_store *s, str topic, struct allocator *a, struct sstore_cursor *out);
STATUS enum status sstore_drop_cursor(struct sstore_store *s, str topic, struct error *err);
// The release records still to go on their work packages, oldest key first, into *out (a's).
STATUS enum status sstore_ticket_records(struct sstore_store *s, struct allocator *a, struct sstore_ticket_records *out,
                                         struct error *err);
// Records that key's release record is on its work package; ends key's record.
STATUS enum status sstore_ticket_commented(struct sstore_store *s, str key, struct error *err);
STATUS enum status sstore_ticket_recorded(struct sstore_store *s, str key, struct error *err);

// ---- landing (api.rs's second half)
//
// A note names its PR by its key (sproto_note_key); what a function gives is from a, or appended
// to out.

// Every PR handed over that hasn't finished, into *out.
void sstore_in_flight(struct sstore_store *s, struct allocator *a, struct sstore_notes *out);
// session claims the PR if nobody owns it; fails "<key> isn't recorded" for one not recorded.
STATUS enum status sstore_own(struct sstore_store *s, const struct sproto_note *n, str session, struct error *err);
// The session that owns the PR, "" for none.
void sstore_owner(struct sstore_store *s, const struct sproto_note *n, struct buf *out);
// The owner, from, gives the PR's landing to to, "" to free it. A continue on it is dropped: it
// was the giver's choice, not the new owner's (SES-465).
STATUS enum status sstore_give(struct sstore_store *s, const struct sproto_note *n, str from, str to,
                               struct error *err);
// Has session go on once the PR lands (ATC-295): it must be one the session handed over, still in
// flight. Appends what it will hear (SSTORE_CONTINUE_LINE) to said.
STATUS enum status sstore_choose_continue(struct sstore_store *s, str session, const struct sproto_note *n,
                                          struct buf *said, struct error *err);
// Whether the PR has its session go on once it lands.
bool sstore_continues(struct sstore_store *s, const struct sproto_note *n);
// The session whose window is alerted now the PR is delivered, "" for none.
void sstore_alert_for(struct sstore_store *s, const struct sproto_note *n, struct buf *out);
// The session whose window shows the PR's release record, and that record; neither for none.
void sstore_show_for(struct sstore_store *s, const struct sproto_note *n, struct buf *session, struct buf *record);
// Marks a recorded PR for landing; its note's session owns it if nobody does.
STATUS enum status sstore_hand(struct sstore_store *s, const struct sproto_note *n, struct error *err);
// Whether a GitHub PR is next to land in its repo; whether a PR is marked for landing and not
// finished.
bool sstore_front(struct sstore_store *s, const struct sproto_note *n);
bool sstore_landing(struct sstore_store *s, const struct sproto_note *n);
// Records what stops a PR landing, with the head it was found on, and says (*news) whether that is
// news.
STATUS enum status sstore_trouble(struct sstore_store *s, const struct sproto_note *n, str problem, str head,
                                  bool *news, struct error *err);
// What stops a PR landing or delivering that its session is to hear.
void sstore_problem(struct sstore_store *s, const struct sproto_note *n, struct buf *out);
// The PR with key has nothing for its owner to hear under its own key.
bool sstore_quiet(struct sstore_store *s, str key);
// session's PRs landing with a problem found on a head, into *out.
void sstore_problems(struct sstore_store *s, str session, struct allocator *a, struct sstore_problems *out);
// Clears a PR's problem once its head is no longer the one it was found on (*cleared).
STATUS enum status sstore_moot(struct sstore_store *s, const struct sproto_note *n, str head, bool *cleared,
                               struct error *err);
// The first thing session hasn't heard, into *out (*some false for nothing).
STATUS enum status sstore_next(struct sstore_store *s, str session, struct allocator *a, struct sstore_tell *out,
                               bool *some, struct error *err);
// Marks t heard by its session, once its window has taken it, and says (*marked) whether it marked
// anything.
STATUS enum status sstore_told(struct sstore_store *s, const struct sstore_tell *t, bool *marked, struct error *err);
// Whether the PR is on its way to delivered; every merged PR still on its way, into *out.
bool sstore_is_delivering(struct sstore_store *s, const struct sproto_note *n);
void sstore_delivering(struct sstore_store *s, struct allocator *a, struct sstore_delivering_prs *out);
// Records how far the PR's delivery has come and what stops it, and says (*news) whether that is
// news.
STATUS enum status sstore_deliver(struct sstore_store *s, const struct sproto_note *n, const struct sproto_delivery *d,
                                  str problem, bool *news, struct error *err);
// What session waits for, as its window's hold names it, "" for nothing.
void sstore_waiting(struct sstore_store *s, str session, struct buf *out);
// The phase of each PR session waits on, by key.
void sstore_waiting_phases(struct sstore_store *s, str session, struct allocator *a, struct sstore_phases *out);
// The PRs session waits on from outside, by key.
void sstore_remote_waits(struct sstore_store *s, str session, struct allocator *a, struct sstore_names *out);
// The PR named repo #number that session most likely means, its key and phase; false for none.
bool sstore_phase_of(struct sstore_store *s, str session, str repo, int64_t number, struct buf *key,
                     struct buf *phase);
// session waits on the PR from outside (AGT-59).
STATUS enum status sstore_wait(struct sstore_store *s, const struct sproto_note *n, str session, struct error *err);
// Marks a PR someone waits on for following, and says (*delivering) whether it is delivering.
STATUS enum status sstore_follow_waited(struct sstore_store *s, const struct sproto_note *n, bool *delivering,
                                        struct error *err);
// Whether session's remote wait on the PR is over.
bool sstore_remote_over(struct sstore_store *s, const struct sproto_note *n, str session);

// Records a grant session asked for, filed at filed.
STATUS enum status sstore_add_approval(struct sstore_store *s, str session, const struct sstore_approval *ap,
                                       int64_t filed, struct error *err);
// session's pending grant of kind, if any.
bool sstore_pending_kind(struct sstore_store *s, str session, str kind, struct allocator *a,
                         struct sstore_approval *out);
// Every pending grant, by key, into *out.
void sstore_pending_approvals(struct sstore_store *s, struct allocator *a, struct sstore_pending_approvals *out);
// Records ap's decision, and says (*news) whether it was news.
STATUS enum status sstore_decide(struct sstore_store *s, const struct sstore_approval *ap,
                                 const struct sstore_decision *d, bool *news, struct error *err);
// session's first pending grant as JSON, for its window, "" for none.
void sstore_window_approval(struct sstore_store *s, str session, struct buf *out);
// The posts and table rows of session's pending grants that hold it.
void sstore_approval_posts(struct sstore_store *s, str session, struct sproto_clock now, struct allocator *a,
                           struct sstore_names *posts, struct sstore_names *rows);

// Records a run's event, sent at at, and gives the run as kept (*out, a's).
STATUS enum status sstore_put_run(struct sstore_store *s, str repo, str sha, const struct sproto_run_event *e,
                                  int64_t at, struct allocator *a, struct sstore_run *out, struct error *err);
// The run repo's number, if it is kept whole since runs were kept.
bool sstore_known_run(struct sstore_store *s, str repo, int64_t number, struct allocator *a, struct sstore_run *out);
// Every run on repo's commit sha, newest first; every whole run of repo's workflow seen since
// since, newest first. Each says (*complete) whether the list is complete since since.
void sstore_runs_on(struct sstore_store *s, str repo, str sha, int64_t since, struct allocator *a,
                    struct sstore_runs *out, bool *complete);
void sstore_runs_of(struct sstore_store *s, str repo, str workflow, int64_t since, struct allocator *a,
                    struct sstore_runs *out, bool *complete);
// Records from when runs are kept.
STATUS enum status sstore_set_runs_from(struct sstore_store *s, int64_t at, struct error *err);

// The held block's post for the PR with key, "" for none; hide drops the head's checks that say
// nothing (a null check for none).
void sstore_hold_post(struct sstore_store *s, str key, bool remote, struct sproto_hide hide, struct sproto_clock now,
                      struct buf *out);
// The PR's row in a held block's table (link) and what is under way for it (heading); false for
// none.
bool sstore_hold_line(struct sstore_store *s, str key, bool remote, struct buf *link, struct buf *heading);

// Moves what pr-strip and tmux-strip kept in files under base into the store, then removes their
// folders.
STATUS enum status sstore_import(struct sstore_store *s, str base, struct error *err);

// A release record as it goes on a work package: the post without claude-harness's layout marks, a
// line holding only an HTML comment (Go's `(?m)^<!--.*-->\n?`), trimmed; appended to out.
void sstore_ticket_text(str post, struct buf *out);

// ---- the server (server.rs): what answers strip-protocol's calls

// What strip-owner hangs on the server, each the Go Server's field of the same name, called with
// context. A null one does what the Go's zero Server did: nothing, false, or for rerun,
// remote_wait and approval the error "no owner to rerun it", "... to wait on it", "... to file
// it". rerun, remote_wait and approval append what the session hears to said.
struct sstore_hooks {
    void *context;
    void (*changed)(void *context);
    bool (*listening)(void *context);
    void (*stop)(void *context);
    void (*check_hold)(void *context, str session);
    void (*handed)(void *context, const struct sproto_note *n);
    void (*hook_came)(void *context, str session);
    enum status (*rerun)(void *context, const struct sproto_rerun_request *r, struct buf *said, struct error *err);
    enum status (*remote_wait)(void *context, const struct sproto_remote_wait_request *r, struct buf *said,
                               struct error *err);
    enum status (*approval)(void *context, const struct sproto_approval_request *r, struct buf *said,
                            struct error *err);
    // Which checks a held post leaves out (a null check for none).
    struct sproto_hide hide_check;
    // A Low peer's request refused, and why.
    void (*refused)(void *context, str method, str why);
};

struct sstore_server;
struct sstore_listener;

// A server answering from store, which it borrows; hooks nullptr for none. Freeing it ends every
// connection still open and waits for their threads.
void sstore_server_new(struct sstore_store *store, const struct sstore_hooks *hooks, struct sstore_server **out);
void sstore_server_free(struct sstore_server *sv);
// Says repo has news; with repo "", anything may have changed, so every wait looks again.
void sstore_server_bump(struct sstore_server *sv, str repo);
// The count of bumps so far, which sstore_server_wait_moved waits past (Go's Moved channel), and
// the wait: whether a bump past moved came within ms.
uint64_t sstore_server_moved(struct sstore_server *sv);
bool sstore_server_wait_moved(struct sstore_server *sv, uint64_t moved, uint64_t ms);
// Where repo's events stand; and waits for the next event on w's repo after its seq, for at most its
// seconds, giving where they stand then.
uint64_t sstore_server_mark(struct sstore_server *sv, str repo);
uint64_t sstore_server_wait(struct sstore_server *sv, const struct sproto_wait_request *w);
// Answers one request, method with params (JSON, empty for none), appending its answer's JSON to
// result: the socket's, and calls inside strip-owner.
STATUS enum status sstore_server_dispatch(struct sstore_server *sv, str method, str params, struct buf *result,
                                          struct error *err);
// Holds h's session while the caller runs, until release.
struct sproto_release sstore_server_hold(struct sstore_server *sv, const struct sproto_hold_request *h);
// The label of the newest hold on session, "" for none; what holds session's window as it names
// it, "" for nothing; and what claude-harness's held block shows for it (ATC-183). Appended to out.
void sstore_server_held(struct sstore_server *sv, str session, struct buf *out);
void sstore_server_waiting(struct sstore_server *sv, str session, struct buf *out);
void sstore_server_waiting_on(struct sstore_server *sv, str session, struct sproto_clock now, struct buf *out);
// Answers session's waiting pr-wake hook with text; fails when none waits.
STATUS enum status sstore_server_wake_hook(struct sstore_server *sv, str session, str text, struct error *err);
// Answers one request per connection, each on a thread of its own, until the listener closes.
STATUS enum status sstore_server_serve(struct sstore_server *sv, struct sstore_listener *l, struct error *err);
// The server as strip-protocol's local, so strip-owner answers its own calls.
struct sproto_local sstore_server_local(struct sstore_server *sv);

// What a tool's hold on no PR is waiting for, as a sentence; appended to out.
void sstore_hold_sentence(str label, struct buf *out);

// ---- the socket, its Low label and the owner's lock (sys.rs)

// Takes the socket at sproto_socket_path; a crashed owner leaves its file behind. Only the holder
// of the owner's lock calls it. Fails "listen unix <path>: <why>".
STATUS enum status sstore_listen(struct sstore_listener **out, struct error *err);
// A listener on socket, a listening socket at sproto_socket_path this process already holds: the
// one an owner before a release listened on, handed across (strip-owner's save, ORD-728). The
// path is left as it is, so callers that found the old owner find this one with no gap. It owns
// socket from now on.
void sstore_listener_adopt(intptr_t socket, struct sstore_listener **out);
// The socket l listens on, for the move to hand across (ix/save's save_handle_keep); still l's.
intptr_t sstore_listener_socket(struct sstore_listener *l);
// Stops serve: the next accept gives none. From any thread.
void sstore_listener_close(struct sstore_listener *l);
// Frees it once nothing serves on it.
void sstore_listener_free(struct sstore_listener *l);
// Labels the owner's socket file Low on Windows, so a Claude session's tools can connect.
STATUS enum status sstore_label_socket(struct error *err);
// Holds path while this process lives, and says (*held) false if another does.
STATUS enum status sstore_take_lock(str path, bool *held, struct error *err);

// ---- what a peer below Medium integrity may ask (lowpeer.rs)

// Why the owner refuses a Low peer's request method with params, in err; status_ok when it may
// make it. A request that doesn't read is left for dispatch to refuse.
STATUS enum status sstore_low_request(str method, str params, struct error *err);
// Why a Low peer can't make a request the server has; "" for one it can, or one the server
// doesn't have.
str sstore_low_refusal(str method);
// Whether method is one of the requests a Low peer may make.
bool sstore_low_method(str method);
// Go's %q of s, appended to out.
void sstore_go_quote(str s, struct buf *out);

#endif
