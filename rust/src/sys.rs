//! The socket, its Low label and peers' levels, and the owner's lock: the Go's listen.go,
//! integrity_windows.go and lock_*.go.

use crate::Error;
use socket2::{Domain, SockAddr, Socket, Type};
use std::sync::Mutex;
use std::sync::atomic::{AtomicBool, Ordering};
#[cfg(not(windows))]
use strip_protocol::LEVEL_MEDIUM;
use strip_protocol::{LEVEL_LOW, Level, socket_path};

/// What the owner answers on: the socket, until close.
pub struct Listener {
    sock: Socket,
    path: String,
    closed: AtomicBool,
}

impl Listener {
    /// The next connection, none once closed.
    pub(crate) fn accept(&self) -> Result<Option<Socket>, Error> {
        loop {
            let got = self.sock.accept();
            if self.closed.load(Ordering::SeqCst) {
                return Ok(None);
            }
            match got {
                Ok((c, _)) => return Ok(Some(c)),
                Err(e) if e.kind() == std::io::ErrorKind::Interrupted => {}
                Err(e) => return Err(Error(format!("accept unix {}: {}", self.path, e))),
            }
        }
    }

    /// Stops serve: the next accept returns none.
    pub fn close(&self) {
        if self.closed.swap(true, Ordering::SeqCst) {
            return;
        }
        // Wakes an accept waiting on another thread.
        if let Ok(s) = Socket::new(Domain::UNIX, Type::STREAM, None)
            && let Ok(a) = SockAddr::unix(&self.path)
        {
            let _ = s.connect(&a);
        }
    }
}

/// Takes the socket; a crashed owner leaves its file behind. Only the holder of the
/// owner's lock calls it.
pub fn listen() -> Result<Listener, Error> {
    let path = socket_path();
    let _ = std::fs::remove_file(&path);
    let wrap = |e: std::io::Error| Error(format!("listen unix {path}: {e}"));
    let sock = Socket::new(Domain::UNIX, Type::STREAM, None).map_err(wrap)?;
    sock.bind(&SockAddr::unix(&path).map_err(wrap)?)
        .map_err(wrap)?;
    sock.listen(128).map_err(wrap)?;
    Ok(Listener {
        sock,
        path,
        closed: AtomicBool::new(false),
    })
}

/// Labels the owner's socket file Low on Windows, so a Claude session's tools can connect.
pub fn label_socket() -> Result<(), Error> {
    label_low(&socket_path())
}

/// The lock file, held while this process lives.
static LOCK: Mutex<Option<std::fs::File>> = Mutex::new(None);

/// Holds path while this process lives, and reports false if another does.
pub fn take_lock(path: &str) -> Result<bool, Error> {
    let f = std::fs::OpenOptions::new()
        .create(true)
        .read(true)
        .write(true)
        .truncate(false)
        .open(path)
        .map_err(|e| Error(format!("open {path}: {}", strip_protocol_os(&e))))?;
    match f.try_lock() {
        Ok(()) => {
            *LOCK.lock().unwrap_or_else(|e| e.into_inner()) = Some(f);
            Ok(true)
        }
        Err(std::fs::TryLockError::WouldBlock) => Ok(false),
        Err(std::fs::TryLockError::Error(e)) => Err(Error(e.to_string())),
    }
}

fn strip_protocol_os(e: &std::io::Error) -> String {
    let s = e.to_string();
    match s.rfind(" (os error ") {
        Some(i) => s[..i].to_string(),
        None => s,
    }
}

#[cfg(not(windows))]
pub(crate) fn peer_level(_: &Socket, _: jiff::Timestamp) -> Level {
    LEVEL_MEDIUM
}

#[cfg(not(windows))]
fn label_low(_: &str) -> Result<(), Error> {
    Ok(())
}

/// The integrity level of whoever is at the other end of conn, accepted at accepted; one
/// that can't be read is Low.
#[cfg(windows)]
pub(crate) fn peer_level(conn: &Socket, accepted: jiff::Timestamp) -> Level {
    use std::os::windows::io::AsRawSocket;
    use windows_sys::Win32::Networking::WinSock::WSAIoctl;
    // afunix.h's SIO_AF_UNIX_GETPEERPID, _WSAIOR(IOC_VENDOR, 256).
    const SIO_AF_UNIX_GETPEERPID: u32 = 0x4000_0000 | 0x1800_0000 | 256;
    let mut pid: u32 = 0;
    let mut n: u32 = 0;
    // SAFETY: pid is the 4-byte buffer the ioctl fills.
    let rc = unsafe {
        WSAIoctl(
            conn.as_raw_socket() as usize,
            SIO_AF_UNIX_GETPEERPID,
            std::ptr::null(),
            0,
            (&mut pid as *mut u32).cast(),
            4,
            &mut n,
            std::ptr::null_mut(),
            None,
        )
    };
    if rc != 0 || pid == 0 {
        return LEVEL_LOW;
    }
    process_level(pid, accepted)
}

/// The integrity level of process pid, which must have started by accepted, when its
/// connection came; one that can't be read, or started since (a reused id), is Low.
#[cfg(windows)]
pub(crate) fn process_level(pid: u32, accepted: jiff::Timestamp) -> Level {
    let Ok(p) = strip_protocol::Process::open(pid as i64) else {
        return LEVEL_LOW;
    };
    match p.created() {
        Ok(created) if created <= accepted => p.level(),
        _ => LEVEL_LOW,
    }
}

/// Labels path Low, no write up: `S:(ML;;NW;;;LW)`.
#[cfg(windows)]
fn label_low(path: &str) -> Result<(), Error> {
    use windows_sys::Win32::Foundation::{CloseHandle, INVALID_HANDLE_VALUE, LocalFree};
    use windows_sys::Win32::Security::Authorization::{
        ConvertStringSecurityDescriptorToSecurityDescriptorW, SE_FILE_OBJECT, SetSecurityInfo,
    };
    use windows_sys::Win32::Security::{
        ACL, GetSecurityDescriptorSacl, LABEL_SECURITY_INFORMATION,
    };
    use windows_sys::Win32::Storage::FileSystem::{
        CreateFileW, FILE_FLAG_BACKUP_SEMANTICS, FILE_FLAG_OPEN_REPARSE_POINT, FILE_SHARE_DELETE,
        FILE_SHARE_READ, FILE_SHARE_WRITE, OPEN_EXISTING, READ_CONTROL, WRITE_OWNER,
    };
    let wide = |s: &str| s.encode_utf16().chain([0]).collect::<Vec<u16>>();
    let name = wide(path);
    let last = || strip_protocol_os(&std::io::Error::last_os_error());
    // SAFETY: plain kernel calls on buffers of the sizes given; every handle and buffer
    // made is freed.
    unsafe {
        let h = CreateFileW(
            name.as_ptr(),
            WRITE_OWNER | READ_CONTROL,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            std::ptr::null(),
            OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS,
            std::ptr::null_mut(),
        );
        if h == INVALID_HANDLE_VALUE {
            return Err(Error(format!(
                "opening the socket file to label it Low: {}",
                last()
            )));
        }
        let mut sd = std::ptr::null_mut();
        let label = wide("S:(ML;;NW;;;LW)");
        if ConvertStringSecurityDescriptorToSecurityDescriptorW(
            label.as_ptr(),
            1,
            &mut sd,
            std::ptr::null_mut(),
        ) == 0
        {
            CloseHandle(h);
            return Err(Error(last()));
        }
        let (mut present, mut defaulted) = (0, 0);
        let mut sacl: *mut ACL = std::ptr::null_mut();
        GetSecurityDescriptorSacl(sd, &mut present, &mut sacl, &mut defaulted);
        let rc = SetSecurityInfo(
            h,
            SE_FILE_OBJECT,
            LABEL_SECURITY_INFORMATION,
            std::ptr::null_mut(),
            std::ptr::null_mut(),
            std::ptr::null(),
            sacl,
        );
        LocalFree(sd as _);
        CloseHandle(h);
        if rc != 0 {
            return Err(Error(format!(
                "labelling the socket file Low: {}",
                strip_protocol_os(&std::io::Error::from_raw_os_error(rc as i32))
            )));
        }
    }
    Ok(())
}
