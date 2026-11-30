// Package stripstore is strip-owner's side of the strip's data: the SQLite store of which
// conversation holds which pull request and how each lands and is delivered, and the
// server that answers records.Call over the owner's socket. The messages, the state
// types and the client are the protocol's (forgejo.romaine.life/romaine-life/strip-protocol,
// package records); only strip-owner, claude-pane (which starts the server beside
// itself) and tests import this.
package stripstore
