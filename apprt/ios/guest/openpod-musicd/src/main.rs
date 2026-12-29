// Purplish's iOS 9 arm64 music helper: imports songs through Apple's AirTraffic / ATC and AFC services,
// using the same protocol as OpenPod (https://github.com/Jdquimbiulco/OpenPod). The device's own
// medialibraryd writes MediaLibrary.sqlitedb; this helper never edits the library database.

mod atc;

use anyhow::{anyhow, Context, Result};
use idevice::pairing_file::PairingFile;
use idevice::provider::IdeviceProvider;
use idevice::services::lockdown::LockdownClient;
use idevice::{Idevice, IdeviceError};
use std::fs::{self, File, OpenOptions};
use std::future::Future;
use std::io::{Read, Write};
use std::path::{Path, PathBuf};
use std::pin::Pin;
use std::time::{Duration, SystemTime, UNIX_EPOCH};
#[cfg(unix)]
use tokio::net::UnixStream;
use tokio::net::TcpStream;

const INBOX: &str = "/private/var/mobile/Media/Purplish/music-inbox";
const WORK: &str = "/private/var/mobile/Media/Purplish/music-work";
const STATUS: &str = "/private/var/mobile/Media/Purplish/music-status";
const PIDFILE: &str = "/private/var/mobile/Media/Purplish/musicimportd.pid";
const PAIRING: &str = "/private/var/mobile/Media/Purplish/pairing.plist";

// lockdownd's USB endpoint is its AF_UNIX listener; the emulator presents this helper to that socket as the
// kernel USB mux, so the official Pair/StartSession path works. Service ports (AFC/ATC) are still TCP.
#[derive(Clone, Debug)]
struct PurplishProvider { pairing_file: PairingFile, label: String }
impl IdeviceProvider for PurplishProvider {
    fn connect(&self, port: u16) -> Pin<Box<dyn Future<Output = Result<Idevice, IdeviceError>> + Send>> {
        let label = self.label.clone();
        Box::pin(async move {
            if port == 62078 {
                #[cfg(unix)]
                {
                    let stream: Box<dyn idevice::ReadWrite> = Box::new(UnixStream::connect("/var/run/lockdown.sock").await?);
                    Ok(Idevice::new(stream, label))
                }
                #[cfg(not(unix))]
                {
                    let stream: Box<dyn idevice::ReadWrite> = Box::new(TcpStream::connect(("127.0.0.1", 62078)).await?);
                    Ok(Idevice::new(stream, label))
                }
            } else {
                let stream: Box<dyn idevice::ReadWrite> = Box::new(TcpStream::connect(("127.0.0.1", port)).await?);
                Ok(Idevice::new(stream, label))
            }
        })
    }
    fn label(&self) -> &str { &self.label }
    fn get_pairing_file(&self) -> Pin<Box<dyn Future<Output = Result<PairingFile, IdeviceError>> + Send>> {
        let pairing_file = self.pairing_file.clone();
        Box::pin(async move { Ok(pairing_file) })
    }
}

fn write_status(state: &str, name: &str, detail: &str) {
    let text = format!("{}\t{}\t{}\n", state, name, detail.replace('\n', " "));
    let tmp = format!("{}.tmp", STATUS);
    if let Ok(mut f) = File::create(&tmp) {
        let _ = f.write_all(text.as_bytes());
        let _ = f.sync_all();
        drop(f);
        let _ = fs::rename(&tmp, STATUS);
    }
}

fn claim_pid() -> bool {
    for _ in 0..2 {
        match OpenOptions::new().write(true).create_new(true).open(PIDFILE) {
            Ok(mut f) => {
                let _ = write!(f, "{}\n", std::process::id());
                return true;
            }
            Err(_) => {
                let alive = {
                    #[cfg(unix)]
                    {
                        fs::read_to_string(PIDFILE)
                            .ok()
                            .and_then(|s| s.trim().parse::<i32>().ok())
                            .map(|pid| {
                                let r = unsafe { libc::kill(pid, 0) };
                                r == 0 || std::io::Error::last_os_error().raw_os_error() == Some(libc::EPERM)
                            })
                            .unwrap_or(false)
                    }
                    #[cfg(not(unix))]
                    { false }
                };
                if alive { return false; }
                let _ = fs::remove_file(PIDFILE);
            }
        }
    }
    false
}

fn percent_decode(s: &str) -> String {
    let b = s.as_bytes();
    let mut out = Vec::with_capacity(b.len());
    let mut i = 0;
    while i < b.len() {
        if b[i] == b'%' && i + 2 < b.len() {
            if let (Some(h), Some(l)) = (hex(b[i + 1]), hex(b[i + 2])) {
                out.push((h << 4) | l);
                i += 3;
                continue;
            }
        }
        out.push(b[i]);
        i += 1;
    }
    String::from_utf8_lossy(&out).into_owned()
}
fn hex(c: u8) -> Option<u8> {
    match c { b'0'..=b'9' => Some(c - b'0'), b'a'..=b'f' => Some(c - b'a' + 10), b'A'..=b'F' => Some(c - b'A' + 10), _ => None }
}

#[derive(Clone)]
pub struct LocalTrack {
    pub path: PathBuf,
    pub title: String,
    pub artist: String,
    pub album: String,
    pub album_artist: String,
    pub genre: String,
    pub year: u32,
    pub track: u32,
    pub disc: u32,
    pub duration_ms: u64,
    pub cover: Option<Vec<u8>>,
}

fn read_sidecar(audio: &Path) -> Option<(LocalTrack, Option<PathBuf>)> {
    let meta_path = PathBuf::from(format!("{}.meta", audio.display()));
    let raw = fs::read_to_string(&meta_path).ok()?;
    let line = raw.lines().next().unwrap_or("");
    let f: Vec<&str> = line.split('\t').collect();
    if f.len() < 10 { return None; }
    let num = |i: usize| -> u32 { f.get(i).and_then(|s| s.trim().parse().ok()).unwrap_or(0) };
    let title = percent_decode(f[0]);
    let art = percent_decode(f[9]);
    let cover = if art.is_empty() { None } else { fs::read(Path::new(INBOX).join(&art)).ok() };
    Some((
        LocalTrack {
            path: audio.to_path_buf(),
            title: if title.is_empty() { audio.file_stem().map(|s| s.to_string_lossy().into_owned()).unwrap_or_default() } else { title },
            artist: percent_decode(f[1]),
            album: percent_decode(f[2]),
            album_artist: percent_decode(f[3]),
            genre: percent_decode(f[4]),
            year: num(5),
            track: num(6),
            disc: num(7),
            duration_ms: num(8) as u64,
            cover,
        },
        if art.is_empty() { None } else { Some(Path::new(INBOX).join(art)) },
    ))
}

fn scan_inbox() -> Vec<(PathBuf, LocalTrack, Option<PathBuf>)> {
    let mut out = Vec::new();
    let Ok(rd) = fs::read_dir(INBOX) else { return out; };
    for e in rd.flatten() {
        let p = e.path();
        let name = e.file_name().to_string_lossy().into_owned();
        if name.starts_with('.') { continue; }
        let ext = p.extension().and_then(|s| s.to_str()).unwrap_or("").to_ascii_lowercase();
        if ext != "mp3" && ext != "m4a" { continue; }
        if let Some((t, art)) = read_sidecar(&p) { out.push((p, t, art)); }
    }
    out.sort_by(|a, b| a.0.cmp(&b.0));
    out
}

fn uuid_like() -> String {
    let mut b = [0u8; 16];
    let ok = File::open("/dev/urandom").and_then(|mut f| f.read_exact(&mut b)).is_ok();
    if !ok {
        let t = SystemTime::now().duration_since(UNIX_EPOCH).unwrap_or_default().as_nanos();
        b = (t as u128 ^ ((std::process::id() as u128) << 64)).to_le_bytes();
    }
    b[6] = (b[6] & 0x0f) | 0x40;
    b[8] = (b[8] & 0x3f) | 0x80;
    format!("{:02x}{:02x}{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}",
        b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15])
}

async fn ensure_pairing() -> Result<PairingFile> {
    if Path::new(PAIRING).exists() {
        return PairingFile::read_from_file(PAIRING).map_err(|e| anyhow!("pairing file: {e}"));
    }
    // Pair with the guest's own lockdownd over its USB (AF_UNIX) endpoint. This is the normal host Pair flow:
    // iOS shows a Trust dialog; after the user accepts, lockdownd stores the pair record and we keep it in the overlay.
    let stream: Box<dyn idevice::ReadWrite> = {
        #[cfg(unix)]
        { Box::new(UnixStream::connect("/var/run/lockdown.sock").await.context("lockdownd USB socket is not available")?) }
        #[cfg(not(unix))]
        { Box::new(TcpStream::connect(("127.0.0.1", 62078)).await.context("lockdownd is not listening on 62078")?) }
    };
    let idevice = Idevice::new(stream, "Purplish");
    let mut lockdown = LockdownClient::new(idevice);
    write_status("pairing", "", "tap Trust on this iPhone to allow Purplish to import music");
    let host_id = uuid_like();
    let system_buid = uuid_like();
    let pairing = lockdown.pair(&host_id, &system_buid, Some("Purplish")).await.context("Pair failed")?;
    let bytes = pairing.clone().serialize().map_err(|e| anyhow!("pairing serialize: {e}"))?;
    fs::write(PAIRING, bytes).context("save pairing file")?;
    write_status("paired", "", "trusted this iPhone");
    Ok(pairing)
}

fn move_to_work(audio: &Path, art: Option<&Path>) {
    let _ = fs::create_dir_all(WORK);
    let Some(name) = audio.file_name() else { return; };
    let _ = fs::rename(audio, Path::new(WORK).join(name));
    let meta = format!("{}.meta", audio.display());
    let _ = fs::rename(&meta, Path::new(WORK).join(format!("{}.meta", name.to_string_lossy())));
    if let Some(a) = art {
        if let Some(an) = a.file_name() { let _ = fs::rename(a, Path::new(WORK).join(an)); }
    }
}

// Rust 1.97's precompiled iOS std calls clock_gettime, which iOS 9 does not export (it arrived in iOS 10).
// Supply the symbol in the executable: realtime comes from gettimeofday, monotonic from mach_absolute_time.
// Newer iOS keeps using this implementation; the ABI and clock ids are the same.
#[cfg(target_os = "ios")]
#[no_mangle]
pub extern "C" fn clock_gettime(clk_id: libc::clockid_t, tp: *mut libc::timespec) -> libc::c_int {
    if tp.is_null() { return -1; }
    let clk = clk_id as i32;
    if clk == 0 {
        let mut tv: libc::timeval = unsafe { std::mem::zeroed() };
        if unsafe { libc::gettimeofday(&mut tv, std::ptr::null_mut()) } != 0 { return -1; }
        unsafe {
            (*tp).tv_sec = tv.tv_sec as _;
            (*tp).tv_nsec = (tv.tv_usec as i64) * 1000;
        }
        return 0;
    }
    if clk == 6 || clk == 4 || clk == 8 {
        #[repr(C)]
        struct TimebaseInfo { numer: u32, denom: u32 }
        extern "C" {
            fn mach_absolute_time() -> u64;
            fn mach_timebase_info(info: *mut TimebaseInfo) -> i32;
        }
        let mut info = TimebaseInfo { numer: 1, denom: 1 };
        unsafe { mach_timebase_info(&mut info); }
        if info.denom == 0 { info.denom = 1; }
        let ticks = unsafe { mach_absolute_time() } as u128;
        let ns = ticks * info.numer as u128 / info.denom as u128;
        unsafe {
            (*tp).tv_sec = (ns / 1_000_000_000) as _;
            (*tp).tv_nsec = (ns % 1_000_000_000) as _;
        }
        return 0;
    }
    -1
}

// APFS cloning (fclonefileat) is iOS 10+. Rust std's fs::copy tries it first and falls back to fcopyfile
// when it fails with ENOTSUP. Report that, so file copies work on iOS 9's HFS+.
#[cfg(target_os = "ios")]
#[no_mangle]
pub extern "C" fn fclonefileat(_srcfd: libc::c_int, _dst_dirfd: libc::c_int, _dst: *const libc::c_char, _flags: u32) -> libc::c_int {
    unsafe { *libc::__error() = libc::ENOTSUP; }
    -1
}

fn main() {
    let _ = fs::create_dir_all(INBOX);
    let _ = fs::create_dir_all(WORK);
    if !claim_pid() { return; }
    write_status("starting", "", "music helper starting");
    let rt = match tokio::runtime::Builder::new_current_thread().enable_all().build() {
        Ok(r) => r,
        Err(e) => { write_status("failed", "", &format!("runtime: {e}")); return; }
    };
    loop {
        let files = scan_inbox();
        if files.is_empty() {
            std::thread::sleep(Duration::from_millis(500));
            continue;
        }
        let mut tracks = Vec::new();
        let mut art_paths = Vec::new();
        let mut audio_paths = Vec::new();
        for (audio, t, art) in files {
            audio_paths.push(audio);
            art_paths.push(art);
            tracks.push(t);
        }
        write_status("importing", "", &format!("{} song(s) through AirTraffic", tracks.len()));
        let pairing = match rt.block_on(ensure_pairing()) {
            Ok(p) => p,
            Err(e) => {
                write_status("failed", "", &format!("pairing: {e:#}"));
                std::thread::sleep(Duration::from_secs(3));
                continue;
            }
        };
        let provider = PurplishProvider { pairing_file: pairing, label: "Purplish".to_string() };
        match rt.block_on(atc::sync_tracks(&provider, &tracks)) {
            Ok((ok, failed)) => {
                for (i, audio) in audio_paths.iter().enumerate() {
                    move_to_work(audio, art_paths[i].as_deref());
                }
                let detail = if failed == 0 {
                    format!("{} song(s) imported", ok)
                } else {
                    format!("{} imported, {} failed", ok, failed)
                };
                write_status("done", "", &detail);
            }
            Err(e) => {
                write_status("failed", "", &format!("AirTraffic: {e:#}"));
                std::thread::sleep(Duration::from_secs(5));
            }
        }
    }
}
