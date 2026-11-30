//go:build !windows

package stripstore

import (
	"net"
	"time"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

func peerLevel(net.Conn, time.Time) records.Level { return records.LevelMedium }

func labelLow(string) error { return nil }
