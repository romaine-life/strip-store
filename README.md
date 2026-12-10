# strip-store

strip-owner's side of the strip's data: the SQLite store of which conversation holds which
pull request and how each lands and is delivered, its work packages, approvals, runs and
timings, and the server that answers [strip-protocol](https://forgejo.romaine.life/ix/strip-protocol)'s
`sproto_call` over strip-owner's socket.

In C (ported from Rust in [ORD-326](https://openproject.home.romaine.life/wp/ORD-326), part of
ORD-129), the world component `ix/strip-store`, prefix `sstore_`, its API in
[`include/sstore.h`](include/sstore.h). The Rust is in this repository's history; the Go
package before it went with [ORD-50](https://openproject.home.romaine.life/wp/ORD-50) (v0.1.30
is the last tag with it).

- `sstore_open` and `sstore_close`: the records on disk. strip-owner keeps them in `state.db`
  in the strip's state folder, opened as the Rust and the Go did (WAL, synchronous NORMAL, a
  busy timeout of 5 s, the same tables, migrations and JSON in them), so any of the three opens
  the others' `state.db`. The records, timings, readings, cursors, ticket records, the landing
  and the import are the rest of the `sstore_` calls on a `struct sstore_store`.
- `sstore_server_new` and `struct sstore_server`: answers each request
  (`sstore_server_dispatch`), holds (`sstore_server_hold`, the held block of
  `sstore_server_waiting_on`), waits (`sstore_server_wait`) and pr-wake hooks
  (`sstore_server_wake_hook`). `sstore_server_local` is strip-protocol's `sproto_local`, so
  strip-owner answers its own calls in process; `sstore_server_serve` answers a listener's
  connections, each on its own thread. What the server can't do itself (a rerun, a remote wait,
  an approval, a stop) goes to strip-owner through `struct sstore_hooks`.
- `sstore_listen` and `sstore_label_socket`: the socket (or `sstore_listener_adopt`, the one a
  release handed across, ORD-728), labelled so a Claude session's
  Low-integrity tools reach it, but only for what they may ask: a peer below Medium is answered
  only the methods `sstore_low_request` allows, for its own session's records, and anything
  else is refused, saying why.
- `sstore_take_lock`: one strip-owner per state folder.

Only strip-owner and claude-pane (which starts the server beside itself) use it; every other
program needs only strip-protocol. The socket's methods and JSON are the Rust's and the Go's,
byte for byte: answers go out HTML-escaped, as Go's Encoder wrote them.

It sits on [ix/base](https://forgejo.romaine.life/ix/base),
[ix/decl](https://forgejo.romaine.life/ix/decl), strip-protocol,
[ix/platform](https://forgejo.romaine.life/ix/platform) (the socket, the lock, threads and the
clock), sqlite.org's own amalgamation, the world's one SQLite, and
[ix/sqlite-world](https://forgejo.romaine.life/ix/sqlite-world), which gives SQLite ix/base's heap,
all named in `uses`.

## The layout

| Path | What it is |
|---|---|
| `include/sstore.h` | the interface |
| `src/*.c` | the component, compiled as one unit; `src/internal.h` is what its files share |
| `src/store.c`, `src/land.c`, `src/import.c` | the records, the landing and the import |
| `src/server.c`, `src/sys.c`, `src/lowpeer.c` | the server, the socket and lock, and what a Low peer may ask |
| `test/*.c` | the Rust's tests, ported; each a program |
| `uses` | the components it builds against |
| `prefix` | `sstore_`, which every non-static name carries |

## Building and testing

With [Ammon](https://forgejo.romaine.life/romaine-life/ammon) and its pinned toolchain, and
checkouts of its uses beside this one: `ammon .` builds it and runs `test/` under the
sanitizers. The tests use temporary state folders and sockets of their own; nothing reaches
the live store or socket. Every wait in them is bounded, so a server that never answers fails
the test rather than hanging it.

Two Go behaviours are kept: a save with no state and an account reading with none are SQL
NULLs the store's columns refuse, in the Go driver's words; a saved state whose `cleared` is
`null` keeps it `null`. One Go bug is kept on purpose, since strip-owners of each language
share one database ([RLSS-1](https://openproject.home.romaine.life/wp/RLSS-1)): recording a
PR's state drops, in memory, the commit its problem was found on, until the store is next
opened.

The test that runs a copy of itself at Low integrity waits on a platform call that starts a
process at Low ([ORD-349](https://openproject.home.romaine.life/wp/ORD-349)); until then the
integrity tests check a Medium peer and an unreadable one.
