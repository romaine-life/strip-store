// What a peer below Medium integrity, a Claude session's tools on Windows, may ask: the Go's
// lowpeer.go, as lowpeer.rs carried it.
#include "internal.h"

// The requests a Low peer may make.
static const char *const low_methods[] = {
    "note", "land", "own",  "give",    "rerun", "remote-wait", "continue", "approval", "conversation", "save",
    "ask",  "changed", "pr", "ci", "mark", "wait", "hold", "check-hold", "wake",
};

bool sstore_low_method(str method) {
    for (size_t i = 0; i < sizeof low_methods / sizeof low_methods[0]; i++) {
        if (str_eq(method, str_from(low_methods[i]))) return true;
    }
    return false;
}

str sstore_low_refusal(str method) {
    if (str_eq(method, STR("stop"))) {
        return STR("a session can't stop strip-owner, since nothing it runs can start it again");
    }
    if (str_eq(method, STR("account"))) {
        return STR("the account's limits come from at-claude's host, as each turn ends, not from a session");
    }
    if (str_eq(method, STR("landing"))) return STR("no tool a session runs asks it");
    if (str_eq(method, STR("account-reading"))) {
        return STR("the account's reading is read by the side panel, not a session's tools");
    }
    return STR("");
}

// The code point at the front of s and its length in bytes; a byte that doesn't begin one is
// itself with *len 1 and *valid false.
static uint32_t low_rune(str s, size_t *len, bool *valid) {
    const unsigned char *p = (const unsigned char *)s.ptr;
    *valid = true;
    *len = 1;
    uint32_t c = p[0];
    if (c < 0x80) return c;
    size_t n = c >= 0xF0 && c <= 0xF4 ? 4 : c >= 0xE0 ? 3 : c >= 0xC2 && c < 0xE0 ? 2 : 0;
    if (n == 0 || n > s.len) {
        *valid = false;
        return c;
    }
    uint32_t r = c & (n == 2 ? 0x1Fu : n == 3 ? 0x0Fu : 0x07u);
    for (size_t i = 1; i < n; i++) {
        if ((p[i] & 0xC0u) != 0x80u) {
            *valid = false;
            return c;
        }
        r = (r << 6) | (p[i] & 0x3Fu);
    }
    uint32_t least = n == 2 ? 0x80u : n == 3 ? 0x800u : 0x10000u;
    if (r < least || r > 0x10FFFFu || (r >= 0xD800u && r <= 0xDFFFu)) {
        *valid = false;
        return c;
    }
    *len = n;
    return r;
}

void sstore_go_quote(str s, struct buf *out) {
    buf_put_byte(out, '"');
    size_t i = 0;
    while (i < s.len) {
        size_t n = 0;
        bool valid = false;
        uint32_t c = low_rune(str_slice(s, i, s.len - i), &n, &valid);
        if (!valid) {
            buf_format(out, "\\x%02x", (unsigned)c);
        } else if (c == '"') {
            buf_put(out, STR("\\\""));
        } else if (c == '\\') {
            buf_put(out, STR("\\\\"));
        } else if (c == 0x07) {
            buf_put(out, STR("\\a"));
        } else if (c == 0x08) {
            buf_put(out, STR("\\b"));
        } else if (c == 0x0C) {
            buf_put(out, STR("\\f"));
        } else if (c == '\n') {
            buf_put(out, STR("\\n"));
        } else if (c == '\r') {
            buf_put(out, STR("\\r"));
        } else if (c == '\t') {
            buf_put(out, STR("\\t"));
        } else if (c == 0x0B) {
            buf_put(out, STR("\\v"));
        } else if (c < 0x20 || c == 0x7F) {
            buf_format(out, "\\x%02x", (unsigned)c);
        } else if ((c >= 0x80 && c <= 0x9F) || c == 0xAD || (c >= 0x200B && c <= 0x200F) ||
                   (c >= 0x2028 && c <= 0x202E) || (c >= 0x2060 && c <= 0x2064) || c == 0xFEFF) {
            buf_format(out, "\\u%04x", (unsigned)c);
        } else {
            buf_put(out, str_slice(s, i, n));
        }
        i += n;
    }
    buf_put_byte(out, '"');
}

// Every byte of s passes ok, and there is one.
static bool low_all(str s, bool (*ok)(unsigned char)) {
    if (s.len == 0) return false;
    for (size_t i = 0; i < s.len; i++) {
        if (!ok((unsigned char)s.ptr[i])) return false;
    }
    return true;
}

static bool low_alnum(unsigned char b) {
    return (b >= '0' && b <= '9') || (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z');
}

static bool low_name_byte(unsigned char b) {
    return low_alnum(b) || b == '_' || b == '.' || b == '-';
}

static bool low_host_byte(unsigned char b) {
    return low_alnum(b) || b == '.' || b == '-';
}

static bool low_digit(unsigned char b) {
    return b >= '0' && b <= '9';
}

static bool low_hex(unsigned char b) {
    return low_digit(b) || (b >= 'a' && b <= 'f') || (b >= 'A' && b <= 'F');
}

// `^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$`
static bool low_repo_name(str s) {
    size_t i = str_find(s, STR("/"));
    if (i >= s.len) return false;
    return low_all(str_slice(s, 0, i), low_name_byte) && low_all(str_slice(s, i + 1, s.len), low_name_byte);
}

// `^[A-Za-z0-9.-]+(:[0-9]+)?$`
static bool low_host_name(str s) {
    size_t i = str_find(s, STR(":"));
    if (i >= s.len) return low_all(s, low_host_byte);
    return low_all(str_slice(s, 0, i), low_host_byte) && low_all(str_slice(s, i + 1, s.len), low_digit);
}

// `^[0-9a-fA-F]{7,64}$`
static bool low_commit_id(str s) {
    return s.len >= 7 && s.len <= 64 && low_all(s, low_hex);
}

// Checks the parts of a Low peer's note the owner puts into API paths and commands; why not, in
// why.
static bool low_note(const struct sproto_note *n, struct buf *why) {
    str repo = buf_str(&n->repo);
    struct buf wrapped;
    buf_init(&wrapped, alloc_heap());
    buf_format(&wrapped, "/%.*s/", (int)repo.len, repo.ptr);
    bool dots = str_find(buf_str(&wrapped), STR("/./")) < wrapped.len ||
                str_find(buf_str(&wrapped), STR("/../")) < wrapped.len;
    buf_drop(&wrapped);
    if (!low_repo_name(repo) || dots) {
        buf_put(why, STR("the repo "));
        sstore_go_quote(repo, why);
        buf_put(why, STR(" isn't owner/name"));
        return false;
    }
    if (n->host.len > 0 && !low_host_name(buf_str(&n->host))) {
        buf_put(why, STR("the host "));
        sstore_go_quote(buf_str(&n->host), why);
        buf_put(why, STR(" isn't a host name"));
        return false;
    }
    if (n->number < 0) {
        buf_format(why, "the PR number %lld is below 0", (long long)n->number);
        return false;
    }
    if (n->head.len > 0 && !low_commit_id(buf_str(&n->head))) {
        buf_put(why, STR("the head "));
        sstore_go_quote(buf_str(&n->head), why);
        buf_put(why, STR(" isn't a commit id"));
        return false;
    }
    if (n->merge.len > 0 && !low_commit_id(buf_str(&n->merge))) {
        buf_put(why, STR("the merge commit "));
        sstore_go_quote(buf_str(&n->merge), why);
        buf_put(why, STR(" isn't a commit id"));
        return false;
    }
    return true;
}

// The note a request of method carries into *out; false for a method carrying none, or a request
// that doesn't read.
static bool low_read_note(str method, str params, struct sproto_note *out) {
    struct error ignored;
    if (str_eq(method, STR("note")) || str_eq(method, STR("land"))) {
        return sstore_unmarshal(&sproto_note_decl, params, out, &ignored) == status_ok;
    }
    const struct decl_type *type = nullptr;
    union {
        struct sproto_own_request own;
        struct sproto_give_request give;
        struct sproto_rerun_request rerun;
        struct sproto_remote_wait_request wait;
    } r = {0};
    struct sproto_note *note = nullptr;
    if (str_eq(method, STR("own"))) {
        type = &sproto_own_request_decl;
        note = &r.own.note;
    } else if (str_eq(method, STR("give"))) {
        type = &sproto_give_request_decl;
        note = &r.give.note;
    } else if (str_eq(method, STR("rerun"))) {
        type = &sproto_rerun_request_decl;
        note = &r.rerun.note;
    } else if (str_eq(method, STR("remote-wait"))) {
        type = &sproto_remote_wait_request_decl;
        note = &r.wait.note;
    } else {
        return false;
    }
    if (sstore_unmarshal(type, params, &r, &ignored) != status_ok) return false;
    *out = *note;
    *note = (struct sproto_note){0};
    decl_drop(type, &r);
    return true;
}

STATUS enum status sstore_low_request(str method, str params, struct error *err) {
    struct buf quoted;
    buf_init(&quoted, alloc_heap());
    sstore_go_quote(method, &quoted);
    if (!sstore_low_method(method)) {
        str why = sstore_low_refusal(method);
        if (why.len == 0) why = STR("it isn't one of the requests a session's tools make (records/lowpeer.go)");
        error_set(err,
                  "strip-owner doesn't take %.*s from a process at Low integrity, as a Claude session's tools run: "
                  "%.*s",
                  (int)quoted.len, quoted.ptr, (int)why.len, why.ptr);
        buf_drop(&quoted);
        return status_failed;
    }
    enum status st = status_ok;
    struct sproto_note n = {0};
    if (low_read_note(method, params, &n)) {
        struct buf why;
        buf_init(&why, alloc_heap());
        if (!low_note(&n, &why)) {
            struct buf key;
            buf_init(&key, alloc_heap());
            sproto_note_key(&n, &key);
            error_set(err, "strip-owner doesn't take %.*s's %.*s from a process at Low integrity: %.*s",
                      (int)key.len, key.ptr, (int)quoted.len, quoted.ptr, (int)why.len, why.ptr);
            buf_drop(&key);
            st = status_failed;
        }
        buf_drop(&why);
        decl_drop(&sproto_note_decl, &n);
    }
    buf_drop(&quoted);
    return st;
}
