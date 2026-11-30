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
