//! AirTraffic / ATC + AFC music sync, adapted from OpenPod's `src/sync/atc.rs`.
//! OpenPod is GPL-3.0-or-later: https://github.com/Jdquimbiulco/OpenPod

use crate::LocalTrack;
use aes::cipher::{block_padding::NoPadding, BlockDecryptMut, BlockEncrypt, KeyInit, KeyIvInit};
use aes::Aes128;
use anyhow::{anyhow, bail, ensure, Context, Result};
use hmac::{Hmac, Mac};
use idevice::afc::opcode::AfcFopenMode;
use idevice::afc::AfcClient;
use idevice::provider::IdeviceProvider;
use idevice::{Idevice, IdeviceError, IdeviceService, ReadWrite};
use lofty::prelude::*;
use lofty::probe::Probe;
use plist::{Dictionary, Value};
use sha1::Sha1;
use sha2::{Digest, Sha256};
use std::borrow::Cow;
use std::collections::HashMap;
use std::ffi::{CStr, CString};
use std::io::{Cursor, Read};
use std::os::raw::{c_char, c_int, c_uchar};
use std::path::{Path, PathBuf};
use std::ptr;
use std::time::{Duration, SystemTime, UNIX_EPOCH};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::time::timeout;

const MAX_FRAME: usize = 16 * 1024 * 1024;
const MAX_OPERATION_BYTES: usize = 4 * 1024 * 1024;
const AFC_CHUNK: usize = 256 * 1024;
const SYNC_PLIST_PATH: &str = "iTunes_Control/Sync/Media/Sync_00000000.plist";
const SYNC_CIG_PATH: &str = "iTunes_Control/Sync/Media/Sync_00000000.plist.cig";

pub const HOST_REQUEST: [u8; 84] = [
    0x01, 0x01, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11,
    0x11, 0x11, 0x04, 0x40, 0xbc, 0x27, 0x85, 0xe0, 0xdb, 0xf1, 0x66, 0x36, 0x1e, 0x07, 0x98, 0x0a,
    0x5e, 0xa4, 0x8d, 0xba, 0x95, 0xb3, 0xb8, 0xea, 0x26, 0x5d, 0x62, 0xae, 0xfe, 0xa5, 0x1b, 0xb7,
    0xb1, 0x90, 0xe0, 0xb7, 0x71, 0x26, 0x29, 0x0a, 0xd3, 0x9b, 0xb1, 0x3f, 0xec, 0xc0, 0x8c, 0x25,
    0xa9, 0x56, 0x1c, 0x51, 0x7a, 0xc1, 0x1e, 0x64, 0x90, 0x5d, 0xa0, 0x29, 0xe6, 0x1b, 0xdf, 0xd0,
    0xba, 0x22, 0xc3, 0x13,
];
const WRAP_KEY: [u8; 16] = [0x77, 0x76, 0xeb, 0x98, 0xab, 0x6c, 0xe6, 0x02, 0xe8, 0xe8, 0x92, 0xe4, 0x1b, 0xa7, 0xe9, 0x15];
const KEY_XOR: [u8; 16] = [0xc6, 0xc7, 0xc4, 0xc5, 0xca, 0xcb, 0xc8, 0xc9, 0xce, 0xcf, 0xcc, 0xcd, 0xb2, 0xb3, 0xb0, 0xb1];
const TAG_XOR: [u8; 20] = [0xf9, 0xfa, 0xfb, 0xfc, 0xfd, 0xfe, 0xff, 0xf0, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xe8, 0xe9, 0xea, 0xeb, 0xec];

pub struct GrappaSession { key: [u8; 16], tag_mask: [u8; 20] }
impl GrappaSession {
    pub fn from_reply(reply: &[u8]) -> Result<Self> {
        ensure!(reply.len() == 83, "Grappa reply must be 83 bytes (got {})", reply.len());
        ensure!(reply[..2] == [1, 1] && reply[18] == 64, "unrecognized Grappa header");
        let mut decoded: [u8; 64] = reply[19..83].try_into()?;
        cbc::Decryptor::<Aes128>::new_from_slices(&[0x95; 16], &reply[2..18])
            .map_err(|_| anyhow!("invalid AES-CBC dimensions"))?
            .decrypt_padded_mut::<NoPadding>(&mut decoded)
            .map_err(|_| anyhow!("Grappa block decrypt failed"))?;
        let mut key = [0u8; 16];
        for i in 0..16 { key[i] = decoded[1 + i] ^ decoded[39 + i] ^ KEY_XOR[i]; }
        Aes128::new(&WRAP_KEY.into()).encrypt_block((&mut key).into());
        let mut tag_mask = [0u8; 20];
        for i in 0..20 { tag_mask[i] = decoded[18 + i] ^ TAG_XOR[i]; }
        Ok(Self { key, tag_mask })
    }
    pub fn sign(&self, plist_bytes: &[u8]) -> Result<[u8; 21]> {
        ensure!(!plist_bytes.is_empty() && plist_bytes.len() <= MAX_OPERATION_BYTES, "Sync plist out of range");
        let mut mac = <Hmac<Sha1> as Mac>::new_from_slice(&self.key).map_err(|_| anyhow!("bad HMAC key"))?;
        mac.update(plist_bytes);
        let tag = mac.finalize().into_bytes();
        let mut sidecar = [0u8; 21];
        sidecar[0] = 1;
        for i in 0..20 { sidecar[1 + i] = tag[i] ^ self.tag_mask[i]; }
        Ok(sidecar)
    }
}

pub struct AtcClient { stream: Box<dyn ReadWrite> }
impl IdeviceService for AtcClient {
    fn service_name() -> Cow<'static, str> { "com.apple.atc".into() }
    async fn from_stream(idevice: Idevice) -> Result<Self, IdeviceError> {
        Ok(Self { stream: idevice.get_socket().ok_or(IdeviceError::NoEstablishedConnection)? })
    }
}
impl AtcClient {
    pub async fn send(&mut self, value: &Value) -> Result<()> {
        let mut payload = Vec::new();
        value.to_writer_binary(&mut payload)?;
        ensure!(payload.len() <= MAX_FRAME, "ATC frame too large");
        self.stream.write_all(&(payload.len() as u32).to_le_bytes()).await?;
        self.stream.write_all(&payload).await?;
        self.stream.flush().await?;
        Ok(())
    }
    pub async fn recv(&mut self, wait: Duration) -> Result<Value> {
        let mut hdr = [0u8; 4];
        timeout(wait, self.stream.read_exact(&mut hdr)).await.context("timed out waiting for ATC reply")??;
        let len = u32::from_le_bytes(hdr) as usize;
        ensure!(len > 0 && len <= MAX_FRAME, "invalid ATC frame length: {len}");
        let mut buf = vec![0u8; len];
        timeout(wait, self.stream.read_exact(&mut buf)).await.context("timed out reading ATC frame")??;
        Value::from_reader(Cursor::new(&buf)).context("ATC frame is not a plist")
    }
}

pub fn parse_library_id(input: &[u8]) -> Result<String> {
    let doc;
    let raw = if input.starts_with(b"frpd") { input } else {
        doc = Value::from_reader(Cursor::new(input)).context("iTunesPrefs is not a plist")?;
        doc.as_dictionary().and_then(|d| d.get("iPodPrefs")).and_then(Value::as_data).context("iTunesPrefs has no iPodPrefs")?
    };
    ensure!(raw.len() >= 28 && &raw[..4] == b"frpd", "bad frpd header in iTunesPrefs");
    let catalog_id = u64::from_le_bytes(raw[12..20].try_into()?);
    let user_id = u64::from_le_bytes(raw[20..28].try_into()?);
    let combined = catalog_id ^ user_id;
    ensure!(combined != 0, "LibraryID in iTunesPrefs is zero");
    Ok(format!("{combined:016X}"))
}

#[derive(Clone, Debug)]
pub struct CatalogState { pub library_id: String, pub media_anchor: u32, pub db_pid: i64, pub primary_container_pid: i64 }

async fn afc_read_all(afc: &mut AfcClient, path: &str) -> Result<Vec<u8>> {
    let mut f = afc.open(path, AfcFopenMode::RdOnly).await?;
    let data = f.read_entire().await?;
    f.close().await?;
    Ok(data)
}
async fn afc_write_bytes(afc: &mut AfcClient, path: &str, bytes: &[u8]) -> Result<()> {
    let mut f = afc.open(path, AfcFopenMode::WrOnly).await?;
    for chunk in bytes.chunks(AFC_CHUNK) { f.write_entire(chunk).await?; }
    f.close().await?;
    Ok(())
}

#[repr(C)] struct sqlite3 { _private: [u8; 0] }
#[repr(C)] struct sqlite3_stmt { _private: [u8; 0] }
#[link(name = "sqlite3")]
extern "C" {
    fn sqlite3_open_v2(filename: *const c_char, ppDb: *mut *mut sqlite3, flags: c_int, zVfs: *const c_char) -> c_int;
    fn sqlite3_close(db: *mut sqlite3) -> c_int;
    fn sqlite3_prepare_v2(db: *mut sqlite3, zSql: *const c_char, nByte: c_int, ppStmt: *mut *mut sqlite3_stmt, pzTail: *mut *mut c_char) -> c_int;
    fn sqlite3_step(stmt: *mut sqlite3_stmt) -> c_int;
    fn sqlite3_column_int64(stmt: *mut sqlite3_stmt, iCol: c_int) -> i64;
    fn sqlite3_column_text(stmt: *mut sqlite3_stmt, iCol: c_int) -> *const c_uchar;
    fn sqlite3_finalize(stmt: *mut sqlite3_stmt) -> c_int;
}

fn sqlite_state(path: &Path) -> Result<(u32, i64, i64)> {
    let mut db: *mut sqlite3 = ptr::null_mut();
    let cpath = CString::new(path.to_string_lossy().as_bytes())?;
    let rc = unsafe { sqlite3_open_v2(cpath.as_ptr(), &mut db, 0x00000002, ptr::null()) };
    ensure!(rc == 0 && !db.is_null(), "open MediaLibrary.sqlitedb failed ({rc})");
    let result = (|| -> Result<(u32, i64, i64)> {
        let anchor_sql = CString::new("SELECT value FROM _MLDatabaseProperties WHERE key='MLSyncClientSyncAnchor'")?;
        let mut st: *mut sqlite3_stmt = ptr::null_mut();
        let mut anchor = 1u32;
        if unsafe { sqlite3_prepare_v2(db, anchor_sql.as_ptr(), -1, &mut st, ptr::null_mut()) } == 0 && !st.is_null() {
            if unsafe { sqlite3_step(st) } == 100 {
                let p = unsafe { sqlite3_column_text(st, 0) };
                if !p.is_null() {
                    let s = unsafe { CStr::from_ptr(p as *const c_char) }.to_string_lossy();
                    anchor = s.trim().parse::<u32>().unwrap_or(1).max(1);
                }
            }
            unsafe { sqlite3_finalize(st) };
        }
        let info_sql = CString::new("SELECT db_pid, COALESCE(primary_container_pid, 0) FROM db_info LIMIT 1")?;
        let mut st2: *mut sqlite3_stmt = ptr::null_mut();
        let rc2 = unsafe { sqlite3_prepare_v2(db, info_sql.as_ptr(), -1, &mut st2, ptr::null_mut()) };
        ensure!(rc2 == 0 && !st2.is_null(), "MediaLibrary db_info query failed ({rc2})");
        let mut db_pid = 0i64; let mut primary = 0i64;
        if unsafe { sqlite3_step(st2) } == 100 {
            db_pid = unsafe { sqlite3_column_int64(st2, 0) };
            primary = unsafe { sqlite3_column_int64(st2, 1) };
        }
        unsafe { sqlite3_finalize(st2) };
        ensure!(db_pid != 0, "MediaLibrary db_info is empty");
        Ok((anchor, db_pid, primary))
    })();
    unsafe { sqlite3_close(db) };
    result
}

async fn read_catalog_state(afc: &mut AfcClient) -> Result<CatalogState> {
    let prefs = match afc_read_all(afc, "iTunes_Control/iTunes/iTunesPrefs").await {
        Ok(b) => b,
        Err(_) => afc_read_all(afc, "iTunes_Control/iTunes/iTunesPrefs.plist").await?,
    };
    let library_id = parse_library_id(&prefs)?;
    let dir = std::env::temp_dir().join(format!("purplish-atc-{}-{}", std::process::id(),
        SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_nanos()).unwrap_or(0)));
    std::fs::create_dir_all(&dir)?;
    struct Guard(PathBuf);
    impl Drop for Guard { fn drop(&mut self) { let _ = std::fs::remove_dir_all(&self.0); } }
    let _guard = Guard(dir.clone());
    let db_path = dir.join("MediaLibrary.sqlitedb");
    let db_bytes = afc_read_all(afc, "iTunes_Control/iTunes/MediaLibrary.sqlitedb").await?;
    std::fs::write(&db_path, db_bytes)?;
    for suffix in ["-wal", "-shm"] {
        if let Ok(b) = afc_read_all(afc, &format!("iTunes_Control/iTunes/MediaLibrary.sqlitedb{suffix}")).await {
            let _ = std::fs::write(dir.join(format!("MediaLibrary.sqlitedb{suffix}")), b);
        }
    }
    let (media_anchor, db_pid, primary_container_pid) = sqlite_state(&db_path)?;
    Ok(CatalogState { library_id, media_anchor, db_pid, primary_container_pid })
}

fn dict<const N: usize>(entries: [(&str, Value); N]) -> Value {
    Value::Dictionary(entries.into_iter().map(|(k, v)| (k.to_string(), v)).collect())
}
fn strings(items: &[&str]) -> Value { Value::Array(items.iter().map(|s| (*s).into()).collect()) }
fn cmd_of(v: &Value) -> &str { v.as_dictionary().and_then(|d| d.get("Command")).and_then(Value::as_string).unwrap_or("") }

struct Rng(u64);
impl Rng {
    fn new() -> Self {
        let t = SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_nanos() as u64).unwrap_or(1);
        Self(t ^ ((std::process::id() as u64) << 32) | 1)
    }
    fn next(&mut self) -> u64 {
        let mut x = self.0; x ^= x >> 12; x ^= x << 25; x ^= x >> 27; self.0 = x;
        x.wrapping_mul(0x2545F4914F6CDD1D)
    }
    fn pid(&mut self) -> i64 { ((self.next() >> 1) as i64) | 1 }
    fn random_code4(&mut self) -> String { (0..4).map(|_| (b'A' + (self.next() % 26) as u8) as char).collect() }
}

struct PreparedTrack {
    idx: usize, pid: i64, path: PathBuf, ext: String, title: String, artist: String, album: String,
    album_artist: String, genre: String, year: u32, track_number: u32, track_count: u32,
    disc_number: u32, disc_count: u32, duration_ms: u64, bit_rate: u32, sample_rate: u32,
    cover: Option<Vec<u8>>, artwork_cache_id: u32,
}
fn prepare_tracks(local: &[LocalTrack], rng: &mut Rng) -> Vec<PreparedTrack> {
    let mut out = Vec::with_capacity(local.len());
    for (idx, lt) in local.iter().enumerate() {
        let ext = lt.path.extension().map(|e| e.to_string_lossy().to_lowercase()).unwrap_or_else(|| "mp3".into());
        let (mut bit_rate, mut sample_rate) = (128u32, 44100u32);
        if let Ok(tagged) = Probe::open(&lt.path).ok().and_then(|p| p.guess_file_type().ok()).ok_or(()).and_then(|p| p.read().map_err(|_| ())) {
            let props = tagged.properties();
            if let Some(br) = props.audio_bitrate() { bit_rate = br; }
            if let Some(sr) = props.sample_rate() { sample_rate = sr; }
        }
        let cover = lt.cover.clone();
        let artwork_cache_id = if cover.is_some() { (rng.next() % 900_000 + 10_000) as u32 } else { 0 };
        let title = if lt.title.is_empty() { lt.path.file_stem().map(|s| s.to_string_lossy().into_owned()).unwrap_or_default() } else { lt.title.clone() };
        let artist = if lt.artist.is_empty() { "Unknown Artist".into() } else { lt.artist.clone() };
        let album = if lt.album.is_empty() { "Unknown Album".into() } else { lt.album.clone() };
        let album_artist = if lt.album_artist.is_empty() { artist.clone() } else { lt.album_artist.clone() };
        out.push(PreparedTrack {
            idx, pid: rng.pid(), path: lt.path.clone(), ext, title, artist, album, album_artist,
            genre: lt.genre.clone(), year: lt.year, track_number: lt.track, track_count: 0,
            disc_number: lt.disc, disc_count: 0, duration_ms: lt.duration_ms.max(1000), bit_rate,
            sample_rate, cover, artwork_cache_id,
        });
    }
    out
}

fn build_sync_plist(cat: &CatalogState, next_anchor: u32, tracks: &[PreparedTrack]) -> Result<Vec<u8>> {
    let now = plist::Date::from(SystemTime::now());
    let mut ops = Vec::with_capacity(tracks.len() + 1);
    ops.push(dict([
        ("operation", "update_db_info".into()),
        ("pid", cat.db_pid.into()),
        ("db_info", dict([("audio_language", 0i64.into()), ("primary_container_pid", cat.primary_container_pid.into()), ("subtitle_language", 0i64.into())])),
    ]));
    for t in tracks {
        let is_mp3 = t.ext.eq_ignore_ascii_case("mp3");
        let audio_format: u64 = if is_mp3 { 301 } else { 502 };
        let kind = if is_mp3 { "MPEG Audio" } else { "AAC Audio" };
        let mut item = Dictionary::new();
        item.insert("title".into(), t.title.clone().into());
        item.insert("sort_name".into(), t.title.clone().into());
        item.insert("artist".into(), t.artist.clone().into());
        item.insert("sort_artist".into(), t.artist.clone().into());
        item.insert("album".into(), t.album.clone().into());
        item.insert("sort_album".into(), t.album.clone().into());
        item.insert("album_artist".into(), t.album_artist.clone().into());
        item.insert("sort_album_artist".into(), t.album_artist.clone().into());
        item.insert("album_pid".into(), 0i64.into());
        item.insert("artist_pid".into(), 0i64.into());
        item.insert("genre".into(), t.genre.clone().into());
        item.insert("composer".into(), "".into());
        item.insert("sort_composer".into(), "".into());
        item.insert("comment".into(), "".into());
        item.insert("description".into(), "".into());
        item.insert("grouping".into(), "".into());
        item.insert("is_song".into(), true.into());
        item.insert("total_time_ms".into(), t.duration_ms.into());
        item.insert("year".into(), u64::from(t.year).into());
        item.insert("track_number".into(), u64::from(t.track_number).into());
        item.insert("track_count".into(), u64::from(t.track_count).into());
        item.insert("disc_number".into(), u64::from(t.disc_number).into());
        item.insert("disc_count".into(), u64::from(t.disc_count).into());
        item.insert("date_created".into(), Value::Date(now));
        if t.artwork_cache_id != 0 { item.insert("artwork_cache_id".into(), u64::from(t.artwork_cache_id).into()); }
        ops.push(dict([
            ("operation", "insert_track".into()),
            ("pid", t.pid.into()),
            ("item", Value::Dictionary(item)),
            ("avformat_info", dict([("audio_format", audio_format.into()), ("bit_rate", u64::from(t.bit_rate).into()), ("sample_rate", u64::from(t.sample_rate).into())])),
            ("location", dict([("kind", kind.into())])),
            ("item_stats", dict([("has_been_played", false.into()), ("play_count_recent", 0u64.into()), ("play_count_user", 0u64.into()), ("skip_count_recent", 0u64.into()), ("skip_count_user", 0u64.into())])),
        ]));
    }
    let root = dict([("operations", Value::Array(ops)), ("revision", next_anchor.to_string().into()), ("timestamp", Value::Date(now))]);
    let mut bytes = Vec::new();
    root.to_writer_binary(&mut bytes)?;
    Ok(bytes)
}

fn sha256_file(path: &Path) -> Result<String> {
    let mut f = std::fs::File::open(path)?;
    let mut h = Sha256::new(); let mut buf = vec![0u8; AFC_CHUNK];
    loop { let n = f.read(&mut buf)?; if n == 0 { break; } h.update(&buf[..n]); }
    Ok(h.finalize().iter().map(|b| format!("{b:02x}")).collect())
}

async fn pick_free_music_path(afc: &mut AfcClient, rng: &mut Rng, ext: &str) -> Result<String> {
    for _ in 0..64 {
        let folder = format!("F{:02}", rng.next() % 50);
        let code = rng.random_code4();
        let path = format!("iTunes_Control/Music/{folder}/{code}.{ext}");
        if afc.get_file_info(&path).await.is_err() { return Ok(path); }
    }
    bail!("no free path in iTunes_Control/Music")
}

async fn upload_and_verify(afc: &mut AfcClient, local: &Path, remote_tmp: &str) -> Result<()> {
    let expected_len = std::fs::metadata(local)?.len();
    let expected_hash = sha256_file(local)?;
    let mut reader = std::fs::File::open(local)?;
    let mut remote = afc.open(remote_tmp, AfcFopenMode::WrOnly).await?;
    let mut buf = vec![0u8; AFC_CHUNK];
    loop { let n = reader.read(&mut buf)?; if n == 0 { break; } remote.write_entire(&buf[..n]).await?; }
    remote.close().await?;
    let mut check = afc.open(remote_tmp, AfcFopenMode::RdOnly).await?;
    let mut h = Sha256::new(); let mut read_len = 0u64;
    loop { let n = check.read(&mut buf).await?; if n == 0 { break; } read_len += n as u64; h.update(&buf[..n]); }
    check.close().await?;
    ensure!(read_len == expected_len, "size mismatch after upload ({read_len} != {expected_len})");
    let remote_hash: String = h.finalize().iter().map(|b| format!("{b:02x}")).collect();
    ensure!(remote_hash == expected_hash, "SHA-256 mismatch after upload");
    Ok(())
}

/// Imports the tracks through ATC/AFC. Returns (imported, failed).
pub async fn sync_tracks(provider: &dyn IdeviceProvider, local_tracks: &[LocalTrack]) -> Result<(usize, usize)> {
    ensure!(!local_tracks.is_empty(), "no songs selected");
    ensure!(local_tracks.len() < 500, "maximum 499 songs per sync");
    let mut afc = AfcClient::connect(provider).await.context("open AFC")?;
    let cat = read_catalog_state(&mut afc).await?;
    let mut rng = Rng::new();
    let prepared = prepare_tracks(local_tracks, &mut rng);
    let by_pid: HashMap<String, &PreparedTrack> = prepared.iter().map(|t| (t.pid.to_string(), t)).collect();
    let mut atc = AtcClient::connect(provider).await.context("open com.apple.atc")?;

    atc.send(&dict([("Session", 1u64.into()), ("Command", "Ping".into())])).await?;
    let host_info = dict([
        ("Grappa", Value::Data(HOST_REQUEST.to_vec())),
        ("Version", "13.2.4.123".into()),
        ("LibraryID", cat.library_id.clone().into()),
        ("SyncHostName", "Purplish".into()),
        ("SyncedDataclasses", strings(&["Media"])),
        ("WindowsOSVersion", "10.0".into()),
        ("Type", "iTunes".into()),
        ("Wakeable", 0u64.into()),
        ("SyncedAssetTypes", strings(&["Music"])),
    ]);
    atc.send(&dict([
        ("Session", 2u64.into()),
        ("Command", "RequestingSync".into()),
        ("Params", dict([
            ("HostInfo", host_info),
            ("DataclassAnchors", dict([("Media", cat.media_anchor.to_string().into()), ("VoiceMemo", "1".into())])),
            ("Dataclasses", strings(&["Media", "Book", "Keybag"])),
        ])),
    ])).await?;

    let (grappa_session, active_anchor) = loop {
        let msg = atc.recv(Duration::from_secs(30)).await?;
        match cmd_of(&msg) {
            "Ping" => atc.send(&dict([("Session", 2u64.into()), ("Command", "Pong".into())])).await?,
            "ReadyForSync" => {
                let params = msg.as_dictionary().and_then(|d| d.get("Params")).and_then(Value::as_dictionary);
                let reply = params.and_then(|p| p.get("DeviceInfo")).and_then(Value::as_dictionary)
                    .and_then(|di| di.get("Grappa")).and_then(Value::as_data).context("ReadyForSync has no Grappa reply")?;
                let session = GrappaSession::from_reply(reply)?;
                let dev_anchor = params.and_then(|p| p.get("DataclassAnchors")).and_then(Value::as_dictionary)
                    .and_then(|a| a.get("Media")).and_then(Value::as_string).and_then(|s| s.parse::<u32>().ok())
                    .unwrap_or(cat.media_anchor);
                break (session, dev_anchor);
            }
            "SyncFailed" => bail!("device rejected RequestingSync: {msg:?}"),
            _ => {}
        }
    };
    let next_anchor = active_anchor.checked_add(1).context("Media anchor overflow")?;
    let plist_bytes = build_sync_plist(&cat, next_anchor, &prepared)?;
    let cig_bytes = grappa_session.sign(&plist_bytes)?;
    let _ = afc.mk_dir("iTunes_Control/Sync").await;
    let _ = afc.mk_dir("iTunes_Control/Sync/Media").await;
    afc_write_bytes(&mut afc, SYNC_PLIST_PATH, &plist_bytes).await.context("write Sync_00000000.plist")?;
    afc_write_bytes(&mut afc, SYNC_CIG_PATH, &cig_bytes).await.context("write Sync_00000000.plist.cig")?;
    atc.send(&dict([
        ("Session", 2u64.into()),
        ("Command", "FinishedSyncingMetadata".into()),
        ("Params", dict([
            ("DataclassAnchors", dict([("Media", next_anchor.to_string().into()), ("VoiceMemo", "1".into())])),
            ("SyncTypes", dict([("Media", 1u64.into()), ("Book", 0u64.into()), ("Keybag", 1u64.into())])),
        ])),
    ])).await?;

    let mut ok = 0usize; let mut failed = 0usize;
    let mut completed = vec![false; prepared.len()];
    loop {
        let msg = atc.recv(Duration::from_secs(60)).await?;
        match cmd_of(&msg) {
            "Ping" => atc.send(&dict([("Session", 2u64.into()), ("Command", "Pong".into())])).await?,
            "Progress" | "SyncAllowed" | "AssetMetrics" | "InstalledAssets" => {}
            "AssetManifest" => {
                let entries = msg.as_dictionary().and_then(|d| d.get("Params")).and_then(Value::as_dictionary)
                    .and_then(|p| p.get("AssetManifest")).and_then(Value::as_dictionary)
                    .and_then(|m| m.get("Media")).and_then(Value::as_array).cloned().unwrap_or_default();
                let mut declinations = Vec::new();
                for entry in entries {
                    let Some(ed) = entry.as_dictionary() else { continue };
                    let is_download = ed.get("IsDownload").and_then(Value::as_boolean).unwrap_or(true);
                    if !is_download { continue; }
                    let Some(asset_id) = ed.get("AssetID").and_then(Value::as_string) else { continue };
                    let parts = ed.get("Variant").and_then(Value::as_dictionary).and_then(|v| v.get("AssetParts")).and_then(Value::as_unsigned_integer).unwrap_or(1);
                    if let Some(tr) = by_pid.get(asset_id) {
                        let _ = afc.mk_dir("Airlock").await;
                        let _ = afc.mk_dir("Airlock/Media").await;
                        let airlock_tmp = format!("Airlock/Media/{asset_id}.{}", tr.ext);
                        let airlock_final = format!("Airlock/Media/{asset_id}");
                        match upload_and_verify(&mut afc, &tr.path, &airlock_tmp).await {
                            Ok(()) => {
                                afc.rename(&airlock_tmp, &airlock_final).await.context("rename Airlock file")?;
                                if (parts & 2) != 0 {
                                    if let Some(cover) = &tr.cover {
                                        let _ = afc.mk_dir("Airlock/Media/Artwork").await;
                                        let _ = afc_write_bytes(&mut afc, &format!("Airlock/Media/Artwork/{asset_id}"), cover).await;
                                    }
                                }
                                let perm = pick_free_music_path(&mut afc, &mut rng, &tr.ext).await?;
                                atc.send(&dict([
                                    ("Session", 2u64.into()),
                                    ("Command", "FileComplete".into()),
                                    ("Params", dict([("AssetID", asset_id.into()), ("Dataclass", "Media".into()), ("AssetPath", perm.clone().into())])),
                                ])).await?;
                                ok += 1; completed[tr.idx] = true;
                            }
                            Err(e) => {
                                failed += 1; completed[tr.idx] = true;
                                let _ = e;
                                declinations.push(asset_id.to_string());
                            }
                        }
                    } else {
                        declinations.push(asset_id.to_string());
                    }
                }
                for asset_id in declinations {
                    atc.send(&dict([
                        ("Session", 2u64.into()),
                        ("Command", "FileError".into()),
                        ("Params", dict([("AssetID", asset_id.into()), ("Dataclass", "Media".into()), ("ErrorCode", 16i64.into()), ("ErrorIsVisible", false.into())])),
                    ])).await?;
                }
            }
            "SyncFinished" => {
                for (idx, done) in completed.iter().enumerate() { if !done { failed += 1; let _ = idx; } }
                return Ok((ok, failed));
            }
            "SyncFailed" => bail!("device reported SyncFailed: {msg:?}"),
            _ => {}
        }
    }
}
