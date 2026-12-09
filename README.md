# strip-store

strip-owner's side of the strip's data: the SQLite store of which conversation holds which
pull request and how each lands and is delivered, its work packages, approvals, runs and
timings, and the server that answers [strip-protocol](https://forgejo.romaine.life/ix/strip-protocol)'s
`Call` over strip-owner's socket.

- `Open` and `Store`: the records on disk (strip-owner keeps them in `state.db` in the strip's state folder).
- `NewServer` and `Server`: answers each request (`Dispatch`), holds and wakes; it satisfies
  strip-protocol's `Local`, so strip-owner answers its own calls in process.
- `Listen` and `LabelSocket`: the socket, labelled so a Claude session's Low-integrity tools
  reach it only for what they may ask.
- `TakeLock`, `Import` and the approval, run, cursor and ticket records only strip-owner reads.

Package `stripstore`. strip-owner and claude-pane (which starts the server beside itself)
import it; every other program needs only strip-protocol. The two were agent-tools' `records`
package until the split ([AGT-85](https://openproject.home.romaine.life/wp/AGT-85),
[AHT-258](https://openproject.home.romaine.life/wp/AHT-258)).

## Using it

The crate `strip-store` in `rust/` ([ATT-102](https://openproject.home.romaine.life/wp/ATT-102)):
the Go package's tables, columns and JSON in them, so a Go and a Rust strip-owner open each
other's `state.db`; the server answers over the same socket with the same Low-integrity rules.
It takes [strip-protocol](https://forgejo.romaine.life/ix/strip-protocol)'s crate and
[gojson](https://forgejo.romaine.life/ix/gojson). The Go package went with
[ORD-50](https://openproject.home.romaine.life/wp/ORD-50), once no Go program imported it;
v0.1.30 is the last tag with it.

```toml
strip-store = { git = "https://forgejo.romaine.life/ix/strip-store", tag = "<this repo's newest tag>" }
```

## The C port

[ORD-326](https://openproject.home.romaine.life/wp/ORD-326) ports the crate to C, in three
steps; the Rust stays until the last. `include/sstore.h` is the store so far: it opens
`state.db` as the Rust does (WAL, synchronous NORMAL, a busy timeout of 5 s, the same tables,
migrations and JSON) on sqlite.org's own amalgamation, the world's one SQLite, and holds the
records, timings, readings, cursors, ticket records and the import. The landing and the server
follow. Built with Ammon (`ammon .`), its tests in `test/`.

## Testing

`cargo test`, on temporary state folders; nothing reaches the live store or socket.

Two Go behaviours are kept: a save with no state and an account reading with none are SQL
NULLs the store's columns refuse, in the Go driver's words; a saved state whose `cleared` is
`null` keeps it `null`. One Go bug is kept on purpose, since a Go and a Rust strip-owner
share one database ([RLSS-1](https://openproject.home.romaine.life/wp/RLSS-1)): recording a
PR's state drops, in memory, the commit its problem was found on, until the store is next
opened.

## Shipping

A library: the `release-module` topic tags each merge that changes the code, and a user takes
the crate by that tag.
