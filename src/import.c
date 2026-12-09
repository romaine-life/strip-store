// Moving the files kept before the store (pr-strip, tmux-strip) into it: the Go's import.go
// (import.rs).
#include "internal.h"

#include <stdlib.h>

// A strip state's fields, and its cleared rows, as Go reads them into maps: in key order, a key
// given twice keeping its last value.
#define SSTORE_STATE_FIELDS(X) X(map(raw), fields, "f")
DECL_RECORD(sstore_state_fields, SSTORE_STATE_FIELDS);
DECL_DESCRIBE(sstore_state_fields, SSTORE_STATE_FIELDS);
#define SSTORE_CLEARED(X) X(opt(map(i64)), cleared, "c")
DECL_RECORD(sstore_cleared, SSTORE_CLEARED);
DECL_DESCRIBE(sstore_cleared, SSTORE_CLEARED);

static int compare_names(const void *x, const void *y) {
    return str_compare(buf_str(x), buf_str(y));
}

// The files in dir whose names end in ext, sorted: Go's filepath.Glob of dir joined with *ext.
static void glob(str dir, str ext, struct platform_buf_list *out) {
    platform_buf_list_init(out, alloc_heap());
    struct platform_buf_list names;
    platform_buf_list_init(&names, alloc_heap());
    struct error ignored;
    if (platform_dir_list(dir, &names, &ignored) == status_ok) {
        if (names.len > 1) qsort(names.items, names.len, sizeof names.items[0], compare_names);
        struct buf path;
        buf_init(&path, alloc_heap());
        for (size_t i = 0; i < names.len; i++) {
            str name = buf_str(&names.items[i]);
            if (name.len < ext.len || !str_eq(str_slice(name, name.len - ext.len, ext.len), ext)) continue;
            buf_clear(&path);
            buf_put(&path, dir);
            buf_put_byte(&path, '/');
            buf_put(&path, name);
            platform_buf_list_push(out, buf_str(&path));
        }
        buf_drop(&path);
    }
    platform_buf_list_drop(&names);
}

// The path's last element.
static str base_name(str path) {
    size_t start = path.len;
    while (start > 0 && path.ptr[start - 1] != '/' && path.ptr[start - 1] != '\\') {
        start--;
    }
    return str_slice(path, start, path.len - start);
}

static str without_suffix(str s, str suffix) {
    if (s.len >= suffix.len && str_eq(str_slice(s, s.len - suffix.len, suffix.len), suffix)) {
        return str_slice(s, 0, s.len - suffix.len);
    }
    return s;
}

// A history file's notes, each line one, skipping any that doesn't read or has no URL.
STATUS static enum status read_history(str path, struct sstore_notes *list, struct error *err) {
    *list = (struct sstore_notes){0};
    struct buf data;
    buf_init(&data, alloc_heap());
    if (platform_file_read(path, &data, err) != status_ok) {
        buf_drop(&data);
        return status_failed;
    }
    str rest = buf_str(&data);
    enum status st = status_ok;
    for (bool more = true; more && st == status_ok;) {
        size_t nl = str_find(rest, STR("\n"));
        more = nl < rest.len;
        str line = str_slice(rest, 0, nl);
        rest = more ? str_slice(rest, nl + 1, rest.len) : (str){0};
        if (line.len > 0 && line.ptr[line.len - 1] == '\r') line = str_slice(line, 0, line.len - 1);
        if (line.len > (size_t)1024 * 1024) {
            error_set(err, "bufio.Scanner: token too long");
            st = status_failed;
            break;
        }
        struct sproto_note n = {0};
        struct error ignored;
        if (decl_json_read(&sproto_note_decl, line, &n, alloc_heap(), &ignored) != status_ok) continue;
        if (n.url.len > 0) {
            sstore_copy(&sproto_note_decl, &n, DECL_PUSH(*list, alloc_heap()), alloc_heap());
        }
        decl_drop(&sproto_note_decl, &n);
    }
    buf_drop(&data);
    if (st != status_ok) sstore_notes_drop(list);
    return st;
}

// A strip state's cleared rows as they are moved, in key order.
struct sstore_time {
    struct buf key;
    int64_t value;
};
struct sstore_times {
    struct allocator *a;
    struct sstore_time *items;
    size_t len;
    size_t cap;
};

// A strip state whose cleared rows are named by their PR's URL, not its file's name, into out.
STATUS static enum status named_by_url(str state, const struct sstore_pairs *urls, struct buf *out, struct error *err) {
    struct buf text;
    buf_init(&text, alloc_heap());
    buf_put(&text, STR("{\"f\":"));
    buf_put(&text, state);
    buf_put_byte(&text, '}');
    struct sstore_state_fields fields = {0};
    if (decl_json_read(&sstore_state_fields_decl, buf_str(&text), &fields, alloc_heap(), err) != status_ok) {
        buf_drop(&text);
        return status_failed;
    }
    size_t at = fields.fields.len;
    for (size_t i = 0; i < fields.fields.len; i++) {
        if (sstore_is(buf_str(&fields.fields.items[i].key), "cleared")) at = i;
    }
    struct sstore_cleared cleared = {0};
    bool keep = at == fields.fields.len;
    if (!keep) {
        buf_clear(&text);
        buf_put(&text, STR("{\"c\":"));
        buf_put(&text, buf_str(&fields.fields.items[at].value));
        buf_put_byte(&text, '}');
        struct error ignored;
        keep = decl_json_read(&sstore_cleared_decl, buf_str(&text), &cleared, alloc_heap(), &ignored) != status_ok;
    }
    buf_drop(&text);
    if (keep) {
        buf_put(out, state);
        decl_drop(&sstore_state_fields_decl, &fields);
        return status_ok;
    }
    // None is Go's nil map, from "cleared": null, which stays null. Each row named by a file whose
    // PR's URL is known goes under the URL, the later of the two times if one is there already.
    struct sstore_times moved = {0};
    if (cleared.cleared.some) {
        for (size_t i = 0; i < cleared.cleared.value.len; i++) {
            str name = buf_str(&cleared.cleared.value.items[i].key);
            int64_t when = cleared.cleared.value.items[i].value;
            const struct buf *url = sstore_pairs_get(urls, name);
            str to = url != nullptr && url->len > 0 ? buf_str(url) : name;
            bool found = false;
            size_t place = SSTORE_SEARCH(moved, to, &found);
            if (!found) {
                struct sstore_time *e = SSTORE_INSERT(moved, alloc_heap(), place);
                buf_init(&e->key, alloc_heap());
                buf_put(&e->key, to);
                e->value = when;
            } else if (moved.items[place].value < when) {
                moved.items[place].value = when;
            }
        }
    }
    struct decl_json_writer w;
    decl_json_writer_init(&w, out, decl_json_compact);
    decl_json_object_begin(&w);
    for (size_t i = 0; i < fields.fields.len; i++) {
        decl_json_key(&w, buf_str(&fields.fields.items[i].key));
        if (i != at) {
            decl_json_raw(&w, buf_str(&fields.fields.items[i].value));
            continue;
        }
        if (!cleared.cleared.some) {
            decl_json_null(&w);
            continue;
        }
        decl_json_object_begin(&w);
        for (size_t k = 0; k < moved.len; k++) {
            decl_json_key(&w, buf_str(&moved.items[k].key));
            decl_json_i64(&w, moved.items[k].value);
        }
        decl_json_object_end(&w);
    }
    decl_json_object_end(&w);
    for (size_t k = 0; k < moved.len; k++) {
        buf_drop(&moved.items[k].key);
    }
    if (moved.cap > 0) ALLOC_DROP(moved.a, moved.items, moved.cap);
    decl_drop(&sstore_cleared_decl, &cleared);
    decl_drop(&sstore_state_fields_decl, &fields);
    return status_ok;
}

struct sstore_added {
    struct allocator *a;
    struct sstore_keyed_row *items;
    size_t len;
    size_t cap;
};

struct sstore_kept {
    struct allocator *a;
    struct sstore_history *items;
    size_t len;
    size_t cap;
};

struct sstore_saved {
    struct allocator *a;
    struct sstore_conv *items;
    size_t len;
    size_t cap;
};

STATUS static enum status read_prs(struct sstore_store *s, str pr_dir, struct sstore_pairs *urls, struct sstore_added *added,
                            struct error *err) {
    struct platform_buf_list files;
    glob(pr_dir, STR(".json"), &files);
    enum status st = status_ok;
    struct buf data;
    struct buf key;
    buf_init(&data, alloc_heap());
    buf_init(&key, alloc_heap());
    for (size_t i = 0; st == status_ok && i < files.len; i++) {
        str f = buf_str(&files.items[i]);
        buf_clear(&data);
        struct error ignored;
        if (platform_file_read(f, &data, &ignored) != status_ok) continue;
        struct sproto_note n = {0};
        if (decl_json_read(&sproto_note_decl, buf_str(&data), &n, alloc_heap(), &ignored) != status_ok) continue;
        if (n.url.len == 0) {
            decl_drop(&sproto_note_decl, &n);
            continue;
        }
        sstore_pairs_set(urls, base_name(f), buf_str(&n.url));
        buf_clear(&key);
        sproto_note_key(&n, &key);
        bool found = false;
        size_t at = SSTORE_SEARCH(*added, buf_str(&key), &found);
        if (n.session.len == 0 || sstore_row_at(s, buf_str(&key)) != nullptr || found) {
            decl_drop(&sproto_note_decl, &n);
            continue;
        }
        struct sstore_keyed_row *e = SSTORE_INSERT(*added, s->a, at);
        buf_init(&e->key, s->a);
        buf_put(&e->key, buf_str(&key));
        struct sstore_row *r = &e->row;
        sstore_copy(&sproto_note_decl, &n, &r->note, s->a);
        r->stale = !sproto_note_done(&n);
        sstore_pairs_set(&r->links, buf_str(&n.session), buf_str(&n.pane));
        buf_clear(&r->note.session);
        buf_clear(&r->note.pane);
        buf_init(&r->problem, s->a);
        buf_init(&r->problem_head, s->a);
        buf_init(&r->owner, s->a);
        st = sstore_write_row(s->db, r, err);
        if (st == status_ok) st = sstore_write_link(s->db, buf_str(&key), buf_str(&n.session), buf_str(&n.pane), err);
        decl_drop(&sproto_note_decl, &n);
    }
    buf_drop(&data);
    buf_drop(&key);
    platform_buf_list_drop(&files);
    return st;
}

STATUS static enum status read_histories(struct sstore_store *s, str pr_dir, struct sstore_kept *kept, struct error *err) {
    struct buf dir;
    buf_init(&dir, alloc_heap());
    buf_put(&dir, pr_dir);
    buf_put(&dir, STR("/history"));
    struct platform_buf_list files;
    glob(buf_str(&dir), STR(".jsonl"), &files);
    buf_drop(&dir);
    enum status st = status_ok;
    for (size_t i = 0; st == status_ok && i < files.len; i++) {
        str f = buf_str(&files.items[i]);
        str session = without_suffix(base_name(f), STR(".jsonl"));
        bool found = false;
        size_t at = SSTORE_SEARCH(s->history, session, &found);
        if (found && s->history.items[at].list.len > 0) continue;
        struct sstore_notes list;
        st = read_history(f, &list, err);
        if (st != status_ok) break;
        if (list.len > SSTORE_HISTORY_KEPT) {
            size_t cut = list.len - SSTORE_HISTORY_KEPT;
            for (size_t k = 0; k < cut; k++) {
                decl_drop(&sproto_note_decl, &list.items[0]);
                SSTORE_REMOVE(list, 0);
            }
        }
        for (size_t k = 0; st == status_ok && k < list.len; k++) {
            buf_clear(&list.items[k].session);
            buf_put(&list.items[k].session, session);
            st = sstore_write_history(s->db, session, &list.items[k], err);
        }
        at = SSTORE_SEARCH(*kept, session, &found);
        struct sstore_history *h = SSTORE_INSERT(*kept, s->a, at);
        buf_init(&h->session, s->a);
        buf_put(&h->session, session);
        h->list = list;
    }
    platform_buf_list_drop(&files);
    return st;
}

STATUS static enum status read_states(struct sstore_store *s, str strip_dir, const struct sstore_pairs *urls, struct sstore_saved *saved,
                               struct error *err) {
    struct platform_buf_list files;
    glob(strip_dir, STR(".json"), &files);
    enum status st = status_ok;
    struct buf data;
    struct buf state;
    buf_init(&data, alloc_heap());
    buf_init(&state, alloc_heap());
    for (size_t i = 0; st == status_ok && i < files.len; i++) {
        str f = buf_str(&files.items[i]);
        str id = without_suffix(base_name(f), STR(".json"));
        bool found = false;
        size_t at = SSTORE_SEARCH(s->conversations, id, &found);
        if (str_starts_with(id, STR(".")) || (found && s->conversations.items[at].version != 0)) continue;
        buf_clear(&data);
        st = platform_file_read(f, &data, err);
        if (st != status_ok) break;
        struct buf check = {0};
        struct error ignored;
        if (decl_json_read(&decl_raw, buf_str(&data), &check, alloc_heap(), &ignored) != status_ok) continue;
        buf_drop(&check);
        buf_clear(&state);
        struct error why;
        if (named_by_url(buf_str(&data), urls, &state, &why) != status_ok) {
            error_set(err, "%.*s: %s", (int)f.len, f.ptr, why.text);
            st = status_failed;
            break;
        }
        st = sstore_exec(s->db, "INSERT INTO conversations (id, version, state) VALUES (?, ?, ?)",
                     SSTORE_ARGS(SSTORE_TEXT(id), SSTORE_INT(1), SSTORE_BLOB(buf_str(&state))), err);
        if (st != status_ok) break;
        at = SSTORE_SEARCH(*saved, id, &found);
        struct sstore_conv *c = found ? &saved->items[at] : SSTORE_INSERT(*saved, s->a, at);
        if (!found) {
            buf_init(&c->id, s->a);
            buf_put(&c->id, id);
            buf_init(&c->state, s->a);
        }
        c->version = 1;
        buf_clear(&c->state);
        buf_put(&c->state, buf_str(&state));
    }
    buf_drop(&data);
    buf_drop(&state);
    platform_buf_list_drop(&files);
    return st;
}

static void drop_found(struct sstore_added *added, struct sstore_kept *kept, struct sstore_saved *saved) {
    for (size_t i = 0; i < added->len; i++) {
        buf_drop(&added->items[i].key);
        sstore_row_drop(&added->items[i].row);
    }
    if (added->cap > 0) ALLOC_DROP(added->a, added->items, added->cap);
    for (size_t i = 0; i < kept->len; i++) {
        buf_drop(&kept->items[i].session);
        sstore_notes_drop(&kept->items[i].list);
    }
    if (kept->cap > 0) ALLOC_DROP(kept->a, kept->items, kept->cap);
    for (size_t i = 0; i < saved->len; i++) {
        buf_drop(&saved->items[i].id);
        buf_drop(&saved->items[i].state);
    }
    if (saved->cap > 0) ALLOC_DROP(saved->a, saved->items, saved->cap);
}

// What was read goes into the store's memory once it is in the database.
static void take_found(struct sstore_store *s, struct sstore_added *added, struct sstore_kept *kept, struct sstore_saved *saved) {
    for (size_t i = 0; i < added->len; i++) {
        sstore_put_row(s, buf_str(&added->items[i].key), &added->items[i].row);
        buf_drop(&added->items[i].key);
    }
    added->len = 0;
    for (size_t i = 0; i < kept->len; i++) {
        struct sstore_history *k = &kept->items[i];
        bool found = false;
        size_t at = SSTORE_SEARCH(s->history, buf_str(&k->session), &found);
        if (found) {
            sstore_notes_drop(&s->history.items[at].list);
            buf_drop(&k->session);
        } else {
            struct sstore_history *h = SSTORE_INSERT(s->history, s->a, at);
            h->session = k->session;
        }
        s->history.items[at].list = k->list;
    }
    kept->len = 0;
    for (size_t i = 0; i < saved->len; i++) {
        sstore_put_conv(s, buf_str(&saved->items[i].id), saved->items[i].version, buf_str(&saved->items[i].state));
    }
}

STATUS enum status sstore_import(struct sstore_store *s, str base, struct error *err) {
    struct buf pr_dir;
    struct buf strip_dir;
    buf_init(&pr_dir, alloc_heap());
    buf_init(&strip_dir, alloc_heap());
    buf_put(&pr_dir, base);
    buf_put(&pr_dir, STR("/pr-strip"));
    buf_put(&strip_dir, base);
    buf_put(&strip_dir, STR("/tmux-strip"));
    platform_mutex_lock(&s->lock);
    struct sstore_pairs urls = {0};
    struct sstore_added added = {0};
    struct sstore_kept kept = {0};
    struct sstore_saved saved = {0};
    enum status st = sstore_begin(s->db, err);
    if (st == status_ok) {
        st = read_prs(s, buf_str(&pr_dir), &urls, &added, err);
        if (st == status_ok) st = read_histories(s, buf_str(&pr_dir), &kept, err);
        if (st == status_ok) st = read_states(s, buf_str(&strip_dir), &urls, &saved, err);
        if (st == status_ok) {
            st = sstore_commit(s->db, err);
        } else {
            sstore_rollback(s->db);
        }
    }
    if (st == status_ok) take_found(s, &added, &kept, &saved);
    drop_found(&added, &kept, &saved);
    sstore_pairs_drop(&urls);
    for (size_t i = 0; st == status_ok && i < 2; i++) {
        str d = buf_str(i == 0 ? &pr_dir : &strip_dir);
        if (platform_file_exists(d)) st = platform_dir_remove_all(d, err);
    }
    platform_mutex_unlock(&s->lock);
    buf_drop(&pr_dir);
    buf_drop(&strip_dir);
    return st;
}
