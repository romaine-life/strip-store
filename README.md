# strip-store

strip-owner's side of the strip's data: the SQLite store of which conversation holds which
pull request and how each lands and is delivered, its work packages, approvals, runs and
timings, and the server that answers [strip-protocol](https://forgejo.romaine.life/ix/strip-protocol)'s
`sproto_call` in ix's one process.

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
  `sstore_server_waiting_on`), waits (`sstore_server_wait`) and pr-wake hooks (`sstore_server_wake`,
  answered by `sstore_server_wake_hook`). `sstore_server_local` is strip-protocol's `sproto_local`,
  which strip-owner registers, so the process's calls are answered here; `sstore_server_end` has the
  waits return before the server goes. What the server can't do itself (a rerun, a remote wait, an
  approval, a stop) goes to strip-owner through `struct sstore_hooks`.

Only strip-owner uses it, and strip's tests; every other program needs only strip-protocol. The
methods and their JSON are the Rust's and the Go's.

It sits on [ix/base](https://forgejo.romaine.life/ix/base),
[ix/decl](https://forgejo.romaine.life/ix/decl), strip-protocol,
[ix/platform](https://forgejo.romaine.life/ix/platform) (files, locks and the clock), sqlite.org's own amalgamation, the world's one SQLite, and
[ix/sqlite-world](https://forgejo.romaine.life/ix/sqlite-world), which gives SQLite ix/base's heap,
all named in `uses`.

## The layout

| Path | What it is |
|---|---|
| `include/sstore.h` | the interface |
| `src/*.c` | the component, compiled as one unit; `src/internal.h` is what its files share |
| `src/store.c`, `src/land.c`, `src/import.c` | the records, the landing and the import |
| `src/server.c` | the server |
| `test/*.c` | the Rust's tests, ported; each a program |
| `uses` | the components it builds against |
| `prefix` | `sstore_`, which every non-static name carries |

## Building and testing

In an ix/ix checkout (its ix.md, §8.1), `bootstrap test ix/strip-store=<this checkout>` builds it and
runs `test/` under the sanitizers. The tests use temporary folders of their own; nothing reaches
the live store. Every wait in them is bounded, so a server that never answers fails
the test rather than hanging it.

Two Go behaviours are kept: a save with no state and an account reading with none are SQL
NULLs the store's columns refuse, in the Go driver's words; a saved state whose `cleared` is
`null` keeps it `null`. One Go bug is kept on purpose, since strip-owners of each language
share one database ([RLSS-1](https://openproject.home.romaine.life/wp/RLSS-1)): recording a
PR's state drops, in memory, the commit its problem was found on, until the store is next
opened.
