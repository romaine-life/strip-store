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

// Moves what pr-strip and tmux-strip kept in files under base into the store, then removes their
// folders.
STATUS enum status sstore_import(struct sstore_store *s, str base, struct error *err);

// A release record as it goes on a work package: the post without at-claude's layout marks, a
// line holding only an HTML comment (Go's `(?m)^<!--.*-->\n?`), trimmed; appended to out.
void sstore_ticket_text(str post, struct buf *out);

#endif
