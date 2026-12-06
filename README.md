# strip-store

strip-owner's side of the strip's data: the SQLite store of which conversation holds which
pull request and how each lands and is delivered, its work packages, approvals, runs and
timings, and the server that answers [strip-protocol](https://forgejo.romaine.life/ordos/strip-protocol)'s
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
It takes [strip-protocol](https://forgejo.romaine.life/ordos/strip-protocol)'s crate and
[gojson](https://forgejo.romaine.life/ordos/gojson). The Go package went with
[ORD-50](https://openproject.home.romaine.life/wp/ORD-50), once no Go program imported it;
v0.1.30 is the last tag with it.

```toml
strip-store = { git = "https://forgejo.romaine.life/ordos/strip-store", tag = "<this repo's newest tag>" }
```

## Testing

`cargo test`, on temporary state folders; nothing reaches the live store or socket.

`compare/` is the Go's recorder, a module of its own that takes the Go package at v0.1.30;
the comparisons below run it with Go on PATH.

The comparison runs a sequence of operations on a Go and a Rust store and compares every
answer and the final state, has each read the other's database, and has the Go read and write
the Rust's while the Rust store holds it open:

```text
mkdir cmp
(cd compare && CMP_DIR=$PWD/../cmp go test . -run TestCompareStore)
CMP_DIR=$PWD/cmp cargo test --release --test compare compare_with_go -- --nocapture
```

The import of the old `pr-strip` and `tmux-strip` folders, 300 cases of them, each imported
by the Go and the Rust into a store a few operations ran on first:

```text
(cd compare && CMP_IMPORT=1 CMP_DIR=$PWD/../cmp go test . -run TestCompareImport)
CMP_IMPORT=1 CMP_DIR=$PWD/cmp cargo test --release --test compare compare_import -- --nocapture
```

The socket round trip: 601 requests (every method but hold, wake and stop, some with params
of the wrong shape, one a state that isn't base64), then two holds, a wake and a stop, from a Go and a Rust client to a Go
and a Rust server, each on a fresh store and a socket in a short folder of the system's temp;
every answer, and what each server saw of the holds (its held block) and the wake, is
compared across the four pairings. Neither client can start a real strip-owner: no app is
registered and nothing is on PATH while it runs.

```text
CMP_DIR=$PWD/cmp cargo test --test compare_socket -- --nocapture
```

Last run (ATT-102): 4,000 operations, the final state, and each side reading the other's
database identical; 300 import cases identical; 606 socket answers and 25 server records
identical in every pairing. Two Go behaviours the comparison found are kept: a save with no
state and an account reading with none are SQL NULLs the store's columns refuse, in the Go
driver's words; a saved state whose `cleared` is `null` keeps it `null`. One Go bug is kept
on purpose, since a Go and a Rust strip-owner share one database
([RLSS-1](https://openproject.home.romaine.life/wp/RLSS-1)): recording a PR's state drops,
in memory, the commit its problem was found on, until the store is next opened.

## Shipping

A library: the `release-module` topic tags each merge that changes the code, and a user takes
the crate by that tag.
