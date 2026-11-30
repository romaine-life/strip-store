//go:build !windows

package stripstore

import (
	"errors"
	"os"
	"syscall"
)

// lock stays referenced: a file nothing refers to is closed, which frees the lock.
var lock *os.File

// TakeLock holds path while this process lives, and reports false if another does.
func TakeLock(path string) (bool, error) {
	f, err := os.OpenFile(path, os.O_CREATE|os.O_RDWR, 0600)
	if err != nil {
		return false, err
	}
	err = syscall.Flock(int(f.Fd()), syscall.LOCK_EX|syscall.LOCK_NB)
	if errors.Is(err, syscall.EWOULDBLOCK) {
		f.Close()
		return false, nil
	}
	lock = f
	return err == nil, err
}
