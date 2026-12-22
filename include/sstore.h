// strip-owner's side of the strip's data (ix/strip-store, ORD-129), in memory alone: each
// conversation's saved state, the account's readings and the lines waiting for a session. Nothing of
// it is on the disk: a session's own part is its window's to keep (sstore_keep, sstore_take), and
// the rest is asked for again. A conversation's pull requests are ix's own records, which the strip
// reads itself (ix/pull-request).
//
// Strings are base's str; owned text is base's struct buf. A record a function gives (a
// conversation, a reading) is the caller's, made from the allocator it passes, and given back by
// decl_drop with the record's type.
#ifndef SSTORE_H
#define SSTORE_H

#include <base.h>
#include <decl.h>
#include <sproto.h>
#include <stdint.h>

// Something a session hasn't heard: the lines waiting for it from its card, joined, and the newest
// one's id. unsent: one line instead that isn't to be sent by itself (sstore_unsent); unsure: it was being sent as the
// owner before this one ended.
struct sstore_tell {
    struct buf session;
    struct buf text;
    int64_t asks;
    bool unsent;
    bool unsure;
};
void sstore_tell_drop(struct sstore_tell *t);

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

// A store holding nothing, and its end.
struct sstore_store *sstore_new(void);
void sstore_free(struct sstore_store *s);
// Has moved called after each change to what a session's window keeps, with the store's lock held.
void sstore_on_moved(struct sstore_store *s, void (*moved)(void *context), void *context);

// What session's window keeps of it (kept.c), appended to out.
void sstore_keep(struct sstore_store *s, str session, struct buf *out);
// Appends to out the state newer with what older has that it hasn't; false, nothing appended, when one doesn't read.
typedef bool sstore_under_fn(str newer, str older, struct buf *out);
// What session's window kept, put back beside what has come since: a state saved since stays, what was kept laid under
// it by under. Fails when it doesn't read; the lines waiting are put back all the same when only its state doesn't.
STATUS enum status sstore_take(struct sstore_store *s, str session, str kept, sstore_under_fn *under,
                               struct error *err);
// Whether anything of session's is held: a state saved, or a line waiting.
bool sstore_holds(struct sstore_store *s, str session);
// session's window has closed: what is its alone goes.
void sstore_end(struct sstore_store *s, str session);

// id's saved state into *out (a's).
void sstore_conversation(struct sstore_store *s, str id, struct allocator *a, struct sproto_conversation *out);
// Replaces id's state if nobody saved since version was read, and says whether it did.
bool sstore_save(struct sstore_store *s, str id, int64_t version, str state);
// Every conversation's saved state, into *out (a's).
void sstore_states(struct sstore_store *s, struct allocator *a, struct sstore_states *out);
// Passes every conversation's state to change, in the ids' order, and saves each one it changes
// (change appends the new state to out and returns true), saying whether it changed any.
bool sstore_rewrite(struct sstore_store *s, bool (*change)(void *context, str id, str state, struct buf *out),
                    void *context);
// Keeps r unless a reading as new is held, and says whether it kept it.
bool sstore_set_account(struct sstore_store *s, const struct sproto_account_reading *r);
// The newest reading of provider's limits; false for none.
bool sstore_account(struct sstore_store *s, str provider, struct allocator *a, struct sproto_account_reading *out);
// Keeps text for session.
void sstore_ask(struct sstore_store *s, str session, str text);
// The first thing session hasn't heard, into *out (false for nothing).
bool sstore_next(struct sstore_store *s, str session, struct allocator *a, struct sstore_tell *out);
// Marks t heard by its session, once its window has taken it, and says whether it marked anything. For one of
// sstore_unsent's: it is on its card, and waits here no more.
bool sstore_told(struct sstore_store *s, const struct sstore_tell *t);
// t is about to be sent: from here its window keeps it as being sent, and an owner that starts from that never sends it
// again. sstore_refused: it surely wasn't heard, and waits as before.
void sstore_begin(struct sstore_store *s, const struct sstore_tell *t);
void sstore_refused(struct sstore_store *s, const struct sstore_tell *t);
// The first line of session's that sstore_next never gives, so it doesn't go to a Claude by itself, into *out (false for
// none): kept with no time, sent back when no session was ever woken; or kept as being sent (unsure).
bool sstore_unsent(struct sstore_store *s, str session, struct allocator *a, struct sstore_tell *out);

// ---- the server (server.rs): what answers strip-protocol's calls

// What strip-owner hangs on the server, called with context. A null one does nothing.
struct sstore_hooks {
    void *context;
    void (*changed)(void *context);
    void (*stop)(void *context);
    // A session's turn ended (claude-pane's check-hold).
    void (*check_hold)(void *context, str session);
};

struct sstore_server;

// A server answering from store, which it borrows; hooks nullptr for none. It is freed once nothing
// is inside it, with every wake on it let go, which sproto_use_local(nullptr) waits for.
void sstore_server_new(struct sstore_store *store, const struct sstore_hooks *hooks, struct sstore_server **out);
void sstore_server_free(struct sstore_server *sv);
// Has every wait on it return now, and each after it at once: it is about to go.
void sstore_server_end(struct sstore_server *sv);
// Says something a session may hear came.
void sstore_server_bump(struct sstore_server *sv);
// The count of bumps so far, which sstore_server_wait_moved waits past (Go's Moved channel), and
// the wait: whether a bump past moved came within ms.
uint64_t sstore_server_moved(struct sstore_server *sv);
bool sstore_server_wait_moved(struct sstore_server *sv, uint64_t moved, uint64_t ms);
// Answers one request, method with params (JSON, empty for none), appending its answer's JSON to
// result. From any thread, many at once.
STATUS enum status sstore_server_dispatch(struct sstore_server *sv, str method, str params, struct buf *result,
                                          struct error *err);
// Tells to of session's next wake, until release; a newer one takes over from it, which is then told
// "". to.told is called under the server's lock.
struct sproto_release sstore_server_wake(struct sstore_server *sv, str session, const struct sproto_wake_to *to);
// Answers session's waiting pr-wake hook with text; fails when none waits.
STATUS enum status sstore_server_wake_hook(struct sstore_server *sv, str session, str text, struct error *err);
// The server as what answers its process's calls (sproto_use_local).
struct sproto_local sstore_server_local(struct sstore_server *sv);

// Go's %q of s, appended to out: ix/gotext's gotext_quote, under the name ix/strip-owner calls.
void sstore_go_quote(str s, struct buf *out);

#endif
