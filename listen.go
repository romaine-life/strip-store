package stripstore

import (
	"net"
	"os"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

// listen takes the socket; a crashed owner leaves its file behind. Only the holder of
// the owner's lock calls it, so the file is never a live owner's.
func listen() (net.Listener, error) {
	os.Remove(records.SocketPath())
	return net.Listen("unix", records.SocketPath())
}

// Listen is what the owner answers on.
func Listen() (net.Listener, error) { return listen() }

// LabelSocket labels the owner's socket file Low on Windows, so a Claude session's tools,
// which run at Low integrity, can connect; the server answers them only what they need
// (lowpeer.go). Nothing else in the owner's folder is labelled.
func LabelSocket() error { return labelLow(records.SocketPath()) }
