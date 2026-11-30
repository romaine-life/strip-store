//go:build windows

package stripstore

import (
	"fmt"
	"net"
	"syscall"
	"time"
	"unsafe"

	"forgejo.romaine.life/romaine-life/strip-protocol"
	"golang.org/x/sys/windows"
)

// Windows' mandatory integrity control keeps a process from writing to anything labelled
// above it (no-write-up). Claude sessions run at Low integrity under Nelson's own account,
// so what they run can write only where a folder is labelled Low; strip-owner and the rest
// of his processes run at Medium. A Low process can't connect to a socket file a Medium one
// made, so the owner labels its socket Low and asks each connection's peer its level
// (peerLevel), answering a Low one only what session tools need (lowpeer.go).

// sioAFUnixGetPeerPID is afunix.h's SIO_AF_UNIX_GETPEERPID, _WSAIOR(IOC_VENDOR, 256):
// the process at the other end of an AF_UNIX socket, as it was when it connected.
const sioAFUnixGetPeerPID = windows.IOC_OUT | windows.IOC_VENDOR | 256

// processLevel is the integrity level of process pid, which connected at accepted. Anything
// unreadable is Low: a process gone, one Medium can't open, or one that started after the
// connection came, which is another process given the peer's reused id.
func processLevel(pid uint32, accepted time.Time) records.Level {
	p, err := records.OpenProcess(int(pid))
	if err != nil {
		return records.LevelLow
	}
	defer p.Close()
	if created, err := p.Created(); err != nil || created.After(accepted) {
		return records.LevelLow
	}
	return p.Level()
}

// peerPID is the process at the other end of conn.
func peerPID(conn net.Conn) (uint32, error) {
	sc, ok := conn.(syscall.Conn)
	if !ok {
		return 0, fmt.Errorf("a %T has no socket to ask", conn)
	}
	raw, err := sc.SyscallConn()
	if err != nil {
		return 0, err
	}
	var pid, n uint32
	var ioctlErr error
	if err := raw.Control(func(fd uintptr) {
		ioctlErr = windows.WSAIoctl(windows.Handle(fd), sioAFUnixGetPeerPID, nil, 0,
			(*byte)(unsafe.Pointer(&pid)), uint32(unsafe.Sizeof(pid)), &n, nil, 0)
	}); err != nil {
		return 0, err
	}
	if ioctlErr != nil {
		return 0, fmt.Errorf("asking the socket for its peer: %w", ioctlErr)
	}
	return pid, nil
}

// peerLevel is the integrity level of whoever is at the other end of conn, accepted at
// accepted; one that can't be read is Low.
func peerLevel(conn net.Conn, accepted time.Time) records.Level {
	pid, err := peerPID(conn)
	if err != nil || pid == 0 {
		return records.LevelLow
	}
	return processLevel(pid, accepted)
}

// lowLabel is a SACL holding one mandatory label: Low, no write up.
const lowLabel = "S:(ML;;NW;;;LW)"

// labelLow labels path Low, so a Low process can connect to the socket it is. Only the
// file is labelled: the folder around it, the database and the log stay Medium, so no
// session can change them. A socket file is a reparse point, so it is opened as one.
func labelLow(path string) error {
	name, err := windows.UTF16PtrFromString(path)
	if err != nil {
		return err
	}
	h, err := windows.CreateFile(name, windows.WRITE_OWNER|windows.READ_CONTROL,
		windows.FILE_SHARE_READ|windows.FILE_SHARE_WRITE|windows.FILE_SHARE_DELETE, nil,
		windows.OPEN_EXISTING, windows.FILE_FLAG_OPEN_REPARSE_POINT|windows.FILE_FLAG_BACKUP_SEMANTICS, 0)
	if err != nil {
		return fmt.Errorf("opening the socket file to label it Low: %w", err)
	}
	defer windows.CloseHandle(h)
	sd, err := windows.SecurityDescriptorFromString(lowLabel)
	if err != nil {
		return err
	}
	sacl, _, err := sd.SACL()
	if err != nil {
		return err
	}
	if err := windows.SetSecurityInfo(h, windows.SE_FILE_OBJECT, windows.LABEL_SECURITY_INFORMATION, nil, nil, nil, sacl); err != nil {
		return fmt.Errorf("labelling the socket file Low: %w", err)
	}
	return nil
}
