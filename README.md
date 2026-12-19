# strip-store

strip-owner's side of the strip's data, in memory: which conversation holds which
pull request and how each lands and is delivered, its work packages, approvals, runs and
timings, and the server that answers [strip-protocol](https://forgejo.romaine.life/ix/strip-protocol)'s
`sproto_call` in ix's one process.

In C (ported from Rust in [ORD-326](https://openproject.home.romaine.life/wp/ORD-326), part of
ORD-129), the world component `ix/strip-store`, prefix `sstore_`, its API in
[`include/sstore.h`](include/sstore.h). The Rust is in this repository's history; the Go
package before it went with [ORD-50](https://openproject.home.romaine.life/wp/ORD-50) (v0.1.30
is the last tag with it).

- `sstore_new` and `sstore_free`: a store, which starts empty and is in memory alone. The records,
  timings, readings, ticket records and the landing are the rest of the `sstore_` calls on a
  `struct sstore_store`.
- `sstore_keep`, `sstore_take` and `sstore_end`: a session's own part as one text for its window to
  keep, put back from it, and dropped once the window has closed.
- `sstore_server_new` and `struct sstore_server`: answers each request
  (`sstore_server_dispatch`), holds (`sstore_server_hold`, the held block of
  `sstore_server_waiting_on`), waits (`sstore_server_wait`) and pr-wake hooks (`sstore_server_wake`,
  answered by `sstore_server_wake_hook`). `sstore_server_local` is strip-protocol's `sproto_local`,
  which strip-owner registers, so the process's calls are answered here; `sstore_server_end` has the
  waits return before the server goes. What the server can't do itself (a rerun, a remote wait, an
  approval, a stop) goes to strip-owner through `struct sstore_hooks`.

Only strip-owner uses it, and strip's tests; every other program needs only strip-protocol. The
methods and their JSON are the Rust's and the Go's.

It sits on [ix/base](https://forgejo.romaine.life/ix/base), [ix/retry](https://forgejo.romaine.life/ix/retry),
[ix/decl](https://forgejo.romaine.life/ix/decl), strip-protocol,
[ix/platform](https://forgejo.romaine.life/ix/platform) (locks and the clock), all named in `uses`.

## The layout

| Path | What it is |
|---|---|
| `include/sstore.h` | the interface |
| `src/*.c` | the component, compiled as one unit; `src/internal.h` is what its files share |
| `src/store.c`, `src/land.c`, `src/kept.c` | the records, the landing, and a session's own part |
| `src/server.c` | the server |
| `test/*.c` | the Rust's tests, ported; each a program |
| `uses` | the components it builds against |
| `prefix` | `sstore_`, which every non-static name carries |

## Building and testing

In an ix/ix checkout (its ix.md, §8.1), `bootstrap test ix/strip-store=<this checkout>` builds it and
runs `test/` under the sanitizers. The tests use temporary folders of their own; nothing reaches
the live store. Every wait in them is bounded, so a server that never answers fails
the test rather than hanging it.

Kept from the Go: a save with no state is refused; a saved state whose `cleared` is `null`
keeps it `null`; and recording a PR's state drops the commit its problem was found on, as the
Go's row literal did. It keeps nothing on disk: no database, file or save of its own (SQLite went
in 2022b59); a session's own part lives in its window's save, through `sstore_keep` and `sstore_take`.

Its UTF-8 (Go's `%q`) is ix/base's `utf8_decode`, and the server's waits (`wait`,
`sstore_server_wait_moved`) are ix/retry's `retry_ready_wait`, told at each bump and at
`sstore_server_end`.
