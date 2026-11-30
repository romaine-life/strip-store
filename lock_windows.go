//go:build windows

package stripstore

import (
	"os"

	"golang.org/x/sys/windows"
)

// lock stays referenced: a file nothing refers to is closed, which frees the lock.
var lock *os.File

// TakeLock holds path while this process lives, and reports false if another does.
func TakeLock(path string) (bool, error) {
	f, err := os.OpenFile(path, os.O_CREATE|os.O_RDWR, 0600)
	if err != nil {
		return false, err
	}
	err = windows.LockFileEx(windows.Handle(f.Fd()), windows.LOCKFILE_EXCLUSIVE_LOCK|windows.LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &windows.Overlapped{})
	if err == windows.ERROR_LOCK_VIOLATION || err == windows.ERROR_IO_PENDING {
		f.Close()
		return false, nil
	}
	lock = f
	return err == nil, err
}
