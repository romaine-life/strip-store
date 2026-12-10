// The socket, its Low label and the owner's lock: the Go's listen.go, integrity_windows.go and
// lock_*.go, as sys.rs carried them. A peer's level is platform's (platform_unix_peer_integrity).
#include "internal.h"
#include <stdatomic.h>

// What the owner answers on: the socket, until close.
struct sstore_listener {
    struct platform_unix_listener l;
    struct buf path;
    _Atomic bool closed;
};

STATUS enum status sstore_listen(struct sstore_listener **out, struct error *err) {
    struct buf path;
    buf_init(&path, alloc_heap());
    sproto_socket_path(&path);
    struct error ignored;
    (void)platform_file_remove(buf_str(&path), &ignored);
    struct sstore_listener *l = ALLOC(alloc_heap(), struct sstore_listener, 1);
    *l = (struct sstore_listener){.path = path};
    atomic_init(&l->closed, false);
    struct error why;
    if (platform_unix_listen(buf_str(&path), &l->l, &why) != status_ok) {
        error_set(err, "listen unix %.*s: %s", (int)path.len, path.ptr, why.text);
        buf_drop(&l->path);
        ALLOC_DROP(alloc_heap(), l, 1);
        return status_failed;
    }
    *out = l;
    return status_ok;
}

STATUS enum status sstore_listener_accept(struct sstore_listener *l, struct platform_stream *out, bool *none,
                                   struct error *err) {
    *none = false;
    struct error why;
    enum status st = platform_unix_accept(&l->l, out, &why);
    if (atomic_load(&l->closed)) {
        if (st == status_ok) platform_stream_close(out);
        *none = true;
        return status_ok;
    }
    if (st != status_ok) {
        error_set(err, "accept unix %.*s: %s", (int)l->path.len, l->path.ptr, why.text);
        return status_failed;
    }
    return status_ok;
}

void sstore_listener_adopt(intptr_t socket, struct sstore_listener **out) {
    struct buf path;
    buf_init(&path, alloc_heap());
    sproto_socket_path(&path);
    struct sstore_listener *l = ALLOC(alloc_heap(), struct sstore_listener, 1);
    *l = (struct sstore_listener){.path = path};
    atomic_init(&l->closed, false);
    atomic_init(&l->l.socket, socket);
    *out = l;
}

intptr_t sstore_listener_socket(struct sstore_listener *l) {
    return atomic_load(&l->l.socket);
}

void sstore_listener_close(struct sstore_listener *l) {
    if (atomic_exchange(&l->closed, true)) return;
    platform_unix_listener_stop(&l->l);
}

void sstore_listener_free(struct sstore_listener *l) {
    if (l == nullptr) return;
    platform_unix_listener_close(&l->l);
    buf_drop(&l->path);
    ALLOC_DROP(alloc_heap(), l, 1);
}

STATUS enum status sstore_label_socket(struct error *err) {
    struct buf path;
    buf_init(&path, alloc_heap());
    sproto_socket_path(&path);
    enum status st = platform_file_label_low(buf_str(&path), err);
    buf_drop(&path);
    return st;
}

// The lock file, held while this process lives.
static struct platform_mutex sys_lock_mu = PLATFORM_MUTEX_INIT;
static struct platform_file sys_lock = {.handle = -1};

STATUS enum status sstore_take_lock(str path, bool *held, struct error *err) {
    struct platform_file f;
    struct error why;
    if (platform_file_open(path, platform_open_write, &f, &why) != status_ok) {
        error_set(err, "open %.*s: %s", (int)path.len, path.ptr, why.text);
        return status_failed;
    }
    if (platform_file_try_lock(f, held, err) != status_ok) {
        platform_file_close(&f);
        return status_failed;
    }
    if (!*held) {
        platform_file_close(&f);
        return status_ok;
    }
    platform_mutex_lock(&sys_lock_mu);
    if (sys_lock.handle != -1) platform_file_close(&sys_lock);
    sys_lock = f;
    platform_mutex_unlock(&sys_lock_mu);
    return status_ok;
}
