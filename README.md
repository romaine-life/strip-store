# strip-store

strip-owner's side of the strip's data: the SQLite store of which conversation holds which
pull request and how each lands and is delivered, its work packages, approvals, runs and
timings, and the server that answers [strip-protocol](https://forgejo.romaine.life/romaine-life/strip-protocol)'s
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

```text
require forgejo.romaine.life/romaine-life/strip-store v0.1.0
```

```go
import (
    "forgejo.romaine.life/romaine-life/strip-protocol"
    "forgejo.romaine.life/romaine-life/strip-store"
)

store, err := stripstore.Open(filepath.Join(records.Dir(), "state.db"))
server := stripstore.NewServer(store)
records.UseLocal(server)
```

## Testing

`go test ./...`, on temporary state folders; nothing reaches the live store or socket.

## Shipping

A library: the `release-module` topic in
[pipeline-templates](https://forgejo.romaine.life/romaine-life/pipeline-templates)' `fleet.json`
tags each merge that changes the code, and every fleet repository whose `go.mod` requires it
gets a take-up. Forgejo pushes it to its public GitHub copy, which `proxy.golang.org` serves to
builds outside CI.

## Rust

The same package as a Rust crate, in `rust/` beside the Go
([ATT-102](https://openproject.home.romaine.life/wp/ATT-102)): the same tables, columns and
JSON in them, so a Go and a Rust strip-owner open each other's `state.db`; the server answers
over the same socket with the same Low-integrity rules. It takes
[strip-protocol](https://forgejo.romaine.life/romaine-life/strip-protocol)'s crate and
[gojson](https://forgejo.romaine.life/romaine-life/gojson). The Go stays until strip-owner and
claude-pane have converted.

```toml
strip-store = { git = "https://forgejo.romaine.life/romaine-life/strip-store", tag = "v0.1.11" }
```

The comparison runs a sequence of operations on a Go and a Rust store and compares every
answer and the final state, has each read the other's database, and has the Go read and write
the Rust's while the Rust store holds it open:

```text
mkdir cmp
CMP_DIR=$PWD/cmp go test ./compare/ -run TestCompareStore
CMP_DIR=$PWD/cmp cargo test --release --test compare compare_with_go -- --nocapture
```

The import of the old `pr-strip` and `tmux-strip` folders, 300 cases of them, each imported
by the Go and the Rust into a store a few operations ran on first:

```text
CMP_IMPORT=1 CMP_DIR=$PWD/cmp go test ./compare/ -run TestCompareImport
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
