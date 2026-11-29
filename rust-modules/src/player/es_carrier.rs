//! Lossless audio to a receiver: DTS-HD and TrueHD bitstreams over LG's own Dolby Digital Plus
//! pass-through route (`docs/playback-settings.md`).
//!
//! The C1 has no DTS path, but it does pass DD+ through to an eARC receiver: libpf, LG's audio
//! library (liblxa) and libkadaptor all run inside this process, and liblxa packs each E-AC-3
//! frame into an IEC 61937 burst (24576 bytes at the 192 kHz stereo carrier, 16-bit big-endian)
//! that it writes into LG's ES renderer with `ioctl(fd, 0x40285207, arg)` (word 0 = buffer,
//! word 2 = size, word 8 = 1 for the ES renderer). `src/es_swap.c` exports `ioctl` from the
//! executable, so libkadaptor's call lands there first and hands such a write to [`nj_es_swap`].
//!
//! The engine declares the title `AC3 PLUS`; the demuxer feeds one silent E-AC-3 frame per 32 ms on
//! contiguous timestamps and queues the real track for the same 32 ms: three DTS-HD frames
//! (3 x 512 samples) as IEC 61937 type IV bursts ([`Packer`]), or TrueHD as MAT bursts cut into
//! carrier chunks ([`Mat`]). [`nj_es_swap`] points each LG write at the next queued chunk, so the
//! receiver gets the bitstream while LG keeps timing, A/V sync, pause and seek exactly as for a DD+
//! title. With the HBR lease ([`set_on`]) LG runs the link at 8 channels x 192 kHz and every chunk is
//! four times larger. Tested on an LG C1 (webOS 6) with a Sony STR-DN1080.
//!
//! **webOS 25 has no such renderer write.** Its audio path is the GStreamer `audiosink`
//! (`libgstlgaudiosink.so`), which takes `audio/x-raw` caps and calls `lgao_feed` with
//! `LGAO_DATA_PCM` unless the caps carry their extra bitstream fields; `ioctl(0x40285207)` exists in
//! none of that firmware's libraries (`docs/agent-reports/es-carrier-webos25.md`). The diagnostic
//! answer here is a **PCM carrier**, dev-trigger only (`<runtime>/nativejelly-pcmhd`, webOS 25 only;
//! `/tmp/com.sostk.nativejelly.debug/nativejelly-pcmhd` for the debug app):
//! the Load declares `PCM` S16LE 192 kHz 8 ch, the demuxer FEEDS the same three-burst 98304-byte
//! chunks every 32 ms as raw PCM, and `src/pcmhd_sink.c` rewrites the caps event on the `audiosink`
//! so the sink treats those bytes as an IEC 61937 bitstream. Only a known 48 kHz source whose core
//! header proves 512-sample frames is admitted, and no chunk is fed until the C probe reports
//! accepted carrier CAPS. Nothing here is enabled by default and nothing claims the end-to-end path
//! is proven: `docs/agent-reports/pcmhd-carrier.md` records the evidence and unproven steps.
//!
//! A second, app-scoped diagnostic trigger (`<runtime>/nativejelly-pcmhd-force`) lets a build with
//! `devtriggers` run that same carrier on a webOS 10 report where the app reads major 10 rather
//! than 25. It bypasses ONLY the firmware-major gate: the `pcmhd` trigger, a DTS receiver, the
//! known 48000 Hz source and the accepted-CAPS handshake are all still required before a single
//! carrier byte is fed. It is a dev switch in this process, not a system patch, and it changes
//! nothing when absent.

use std::collections::VecDeque;
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering};
use std::sync::Mutex;

/// LG's DD+ burst on the 192 kHz stereo carrier: 1536 samples x 4 (rate) x 4 bytes.
pub(crate) const CHUNK: usize = 24576;
/// The webOS 25 PCM carrier's chunk: 192000 Hz x 8 ch x 2 B x 32 ms = 98304 B, exactly the HBR
/// chunk the C1 path queues ([`Stream::SIZE`]) and what dts_restore_plus's PCM carrier feeds.
pub(crate) const PCMHD_CHUNK: usize = 98304;
/// One DTS-HD frame's burst at the same carrier: 512 samples x 4 x 4 bytes (IEC 61937 type IV,
/// repetition period 2048, subtype 2).
const BURST: usize = 8192;
/// HBR (8 ch x 192 kHz, 4x the stereo carrier): a 32768-byte burst per DTS-HD frame (repetition
/// period 8192, subtype 4) and 98304 bytes per LG write. Needs the earc_route kernel module
/// (`vendor/earc_route`), whose hooks widen LG's eARC link to 8 channels while this process holds
/// its lease.
const HBR: usize = 4;
/// A silent 48 kHz stereo E-AC-3 frame (1536 samples, 96 kb/s), made with
/// `ffmpeg -f lavfi -i anullsrc=r=48000:cl=stereo -c:a eac3 -b:a 96k -f eac3`; every frame of
/// that encode is identical, so one frame repeats for the whole title.
pub(crate) static SILENT_EAC3: &[u8] = include_bytes!("silent-eac3.bin");

static ON: AtomicBool = AtomicBool::new(false);
/// What `src/es_swap.c` reads before it touches an ioctl argument at all: non-zero only while
/// [`ON`], so with the carrier off the exported `ioctl` is a plain forward of every call.
#[no_mangle]
#[allow(non_upper_case_globals)]
pub static nj_es_armed: std::sync::atomic::AtomicI32 = std::sync::atomic::AtomicI32::new(0);
/// The webOS 25 PCM carrier (dev trigger, `src/pcmhd_sink.c`): true for the playback whose Load
/// declares PCM 192 kHz 8 ch and whose demuxer feeds the carrier chunks as raw PCM.
static PCMHD: AtomicBool = AtomicBool::new(false);
/// The C probe has accepted carrier CAPS for this exact arming generation. The demuxer waits for
/// this before its first carrier write; an export/callsite that never interposes cannot feed noise.
static PCMHD_SINK_READY: AtomicBool = AtomicBool::new(false);
/// The C probe refused setup, saw an unexpected shape, or had its replacement CAPS rejected.
static PCMHD_SINK_REFUSED: AtomicBool = AtomicBool::new(false);
/// Invalidates callbacks from a previous playback when a new start arms or disarms the mode.
static PCMHD_GENERATION: AtomicU64 = AtomicU64::new(0);
#[cfg(test)]
pub(crate) static PCMHD_TEST_LOCK: Mutex<()> = Mutex::new(());

#[cfg(all(
    feature = "devtriggers",
    not(any(test, feature = "hostsim")),
    target_arch = "arm",
    target_os = "linux"
))]
extern "C" {
    fn nj_pcmhd_disarm();
    fn nj_pcmhd_make_calls() -> u64;
    fn nj_pcmhd_create_calls() -> u64;
    fn nj_pcmhd_event_counts(
        events: *mut u64,
        caps: *mut u64,
        start: *mut u64,
        flush: *mut u64,
    );
}

/// C -> Rust diagnostic sink. `src/pcmhd_sink.c` writes here FIRST: the event log is the channel
/// the television is already known to write, while its old hardcoded `/tmp` file may fail to open
/// without a trace. Keeping the secondary file is harmless; losing the diagnosis was not.
///
/// # Safety
/// `message` must be a valid NUL-terminated C string for the duration of this call.
#[no_mangle]
pub unsafe extern "C" fn nj_pcmhd_hooks_log(message: *const std::os::raw::c_char) {
    if message.is_null() {
        return;
    }
    let line = std::ffi::CStr::from_ptr(message).to_string_lossy();
    crate::player::log(&format!("pcmhd-sink: {line}"));
}

/// Entries into the two intercepted factories in this process, for the diagnostic refusal line.
/// Zero for both says libpf never reached either wrapper, whatever the log files contain. Default
/// and host builds do not link the C hook, so they report zero rather than an unresolved symbol.
pub(crate) fn pcmhd_factory_call_counts() -> (u64, u64) {
    #[cfg(all(
        feature = "devtriggers",
        not(any(test, feature = "hostsim")),
        target_arch = "arm",
        target_os = "linux"
    ))]
    {
        unsafe { (nj_pcmhd_make_calls(), nj_pcmhd_create_calls()) }
    }
    #[cfg(not(all(
        feature = "devtriggers",
        not(any(test, feature = "hostsim")),
        target_arch = "arm",
        target_os = "linux"
    )))]
    {
        (0, 0)
    }
}

/// Events that reached the C probe in this process: total, caps, stream-start, flush. Zero on host
/// builds, where the C hook is not linked. Read for the diagnostic refusal line, never for a gate.
pub(crate) fn pcmhd_event_counts() -> (u64, u64, u64, u64) {
    #[cfg(all(
        feature = "devtriggers",
        not(any(test, feature = "hostsim")),
        target_arch = "arm",
        target_os = "linux"
    ))]
    {
        let (mut events, mut caps, mut start, mut flush) = (0u64, 0u64, 0u64, 0u64);
        unsafe {
            nj_pcmhd_event_counts(&mut events, &mut caps, &mut start, &mut flush);
        }
        (events, caps, start, flush)
    }
    #[cfg(not(all(
        feature = "devtriggers",
        not(any(test, feature = "hostsim")),
        target_arch = "arm",
        target_os = "linux"
    )))]
    {
        (0, 0, 0, 0)
    }
}

/// C reads the arm flag through a Rust atomic rather than sharing a Rust static's C type.
#[no_mangle]
pub extern "C" fn nj_pcmhd_armed_load() -> i32 {
    i32::from(PCMHD.load(Ordering::Acquire))
}

#[no_mangle]
pub extern "C" fn nj_pcmhd_armed_store(value: i32) {
    PCMHD.store(value != 0, Ordering::Release);
}

#[no_mangle]
pub extern "C" fn nj_pcmhd_session_load() -> u64 {
    PCMHD_GENERATION.load(Ordering::Acquire)
}

#[no_mangle]
pub extern "C" fn nj_pcmhd_sink_ready(session: u64) {
    if session == PCMHD_GENERATION.load(Ordering::Acquire) && PCMHD.load(Ordering::Acquire) {
        PCMHD_SINK_READY.store(true, Ordering::Release);
    }
}

#[no_mangle]
pub extern "C" fn nj_pcmhd_sink_refused(session: u64) {
    if session == PCMHD_GENERATION.load(Ordering::Acquire) && PCMHD.load(Ordering::Acquire) {
        PCMHD_SINK_REFUSED.store(true, Ordering::Release);
        // Do not call back into C's remove_probe from inside its own callback. The next start or
        // teardown removes the probe; the demuxer sees this flag before writing any carrier bytes.
        PCMHD.store(false, Ordering::Release);
        nj_pcmhd_armed_store(0);
    }
}
/// Bursts and writes are HBR-sized (x [`HBR`]).
static WIDE: AtomicBool = AtomicBool::new(false);
/// `/dev/earc_route`, open while HBR is on: writing "2" leases eARC to renderer index 1 (LG's main
/// decoder for this app); closing the file releases it.
static LEASE: Mutex<Option<std::fs::File>> = Mutex::new(None);
/// One queued chunk: `(offset, bytes)` segments, every other byte of the chunk is zero. Stored
/// without the zero padding (a DTS-HD MA chunk carries about 7.7 KB, a TrueHD one at 5 Mb/s about
/// 20 KB), so two minutes of read-ahead stay in the tens of MB.
type Chunk = Vec<(u32, Vec<u8>)>;
static QUEUE: Mutex<VecDeque<Chunk>> = Mutex::new(VecDeque::new());
/// The title is TrueHD (MAT bursts on HBR) rather than DTS-HD.
static TRUEHD: AtomicBool = AtomicBool::new(false);
/// The chunk LG's current write points at: kept alive until the next write replaces it.
static CURRENT: Mutex<Option<Box<[u8]>>> = Mutex::new(None);
static DROPPED: AtomicU32 = AtomicU32::new(0);
static SWAPPED: AtomicU32 = AtomicU32::new(0);
static MISSED: AtomicU32 = AtomicU32::new(0);
static OTHER: AtomicU32 = AtomicU32::new(0);
/// The renderer refused the last ES write (`-1`, buffer full); liblxa retries the same write, which
/// must carry the same chunk again rather than the next one.
static LAST_FAILED: AtomicBool = AtomicBool::new(false);
static RETRIED: AtomicU32 = AtomicU32::new(0);
/// liblxa's own words 0 (buffer) and 2 (size) of the write [`nj_es_swap`] repointed, put back by
/// [`nj_es_swap_done`] after the syscall: the swap lasts for the kernel's copy only, and liblxa
/// reads back exactly the block it passed. Writes come from one liblxa thread.
static ORIGINAL: Mutex<Option<(u32, u32)>> = Mutex::new(None);
static CORE_ONLY: AtomicU32 = AtomicU32::new(0);

/// The DD+ route never reached LG's ES renderer in this app run (see [`silent_route`]): the
/// carrier stays off until the app restarts, and DTS/TrueHD use the PCM core and the AC-3 converter.
static UNAVAILABLE: AtomicBool = AtomicBool::new(false);

/// The webOS major the ES-renderer write (`ioctl` request `0x40285207`, its 40-byte argument and
/// the 24576-byte DD+ burst) was measured on: an LG C1, webOS 6. Elsewhere the carrier stays off
/// and `src/es_swap.c` never reads an argument.
const MEASURED_MAJOR: u32 = 6;

/// May this playback use the carrier at all? Only on the measured firmware, and not after
/// [`silent_route`] found LG's DD+ route not in pass-through this app run.
pub(crate) fn available() -> bool {
    firmware_measured(nj_platform::tv::device::info().major) && !UNAVAILABLE.load(Ordering::Acquire)
}

/// Is this the firmware the carrier (and the HBR module, built for its kernel) was measured on?
pub(crate) fn carrier_firmware() -> bool {
    firmware_measured(nj_platform::tv::device::info().major)
}

fn firmware_measured(major: u32) -> bool {
    major == MEASURED_MAJOR
}

/// The webOS major the PCM carrier's caps hook was written against: webOS 25, whose ES path is the
/// GStreamer `audiosink` and not the C1's renderer ioctl. Anywhere else the hook is never armed
/// (`docs/agent-reports/es-carrier-webos25.md` §2, §4.3), unless the explicit diagnostic force
/// trigger below is armed. `pub(crate)` so the engine can log the required major beside the one it
/// actually read.
pub(crate) const PCMHD_MEASURED_MAJOR: u32 = 25;

/// Pure form of the firmware gate, so every branch can be tested without a TV: the measured webOS
/// major is admitted normally; `forced` admits a diagnostic major (the app reads major 10 on a
/// webOS 10.3.1 G5) **only** when the developer has armed the app-scoped force trigger. This says
/// nothing about the CAPS handshake, which remains fail-closed in the caller and in the demuxer.
pub(crate) fn pcmhd_firmware_allowed(major: u32, forced: bool) -> bool {
    pcmhd_measured(major) || forced
}

fn pcmhd_measured(major: u32) -> bool {
    major == PCMHD_MEASURED_MAJOR
}

/// Diagnostic, app-scoped override of the firmware-major gate only (`<runtime>/nativejelly-pcmhd-force`
/// via the normal `devtrig` path). It never feeds audio by itself: the `pcmhd` trigger, receiver,
/// 48000 Hz source and accepted CAPS are still checked by the caller and the demuxer. Absent in a
/// release build, and inert without any other trigger even in a dev build.
pub(crate) fn pcmhd_force() -> bool {
    nj_base::devtrig::flag("pcmhd-force")
}

/// Has the dev trigger asked for the PCM carrier? The trigger only opens the door: the caller also
/// requires the firmware gate (or its force override) and a receiver, and nothing here is a
/// shipping default.
pub(crate) fn pcmhd_requested() -> bool {
    nj_base::devtrig::flag("pcmhd")
}

/// Pure parse of the `nativejelly-pcmhd-timeout` payload: seconds, clamped to 1..=60, default 10.
/// A missing, empty or malformed trigger keeps the shipping timeout — the trigger can only extend
/// or shorten the diagnostic wait, never disable the fail-closed refusal.
#[cfg(any(feature = "devtriggers", test))]
fn pcmhd_timeout_from(raw: Option<String>) -> u64 {
    raw.and_then(|s| s.parse::<u64>().ok())
        .map(|secs| secs.clamp(1, 60))
        .unwrap_or(10)
}

/// Handshake timeout in seconds. Read once per process so a mid-flight trigger edit cannot change
/// a wait already in progress. The literal is confined to the devtriggers branch.
pub(crate) fn pcmhd_timeout_secs() -> u64 {
    static TIMEOUT: std::sync::OnceLock<u64> = std::sync::OnceLock::new();
    *TIMEOUT.get_or_init(|| {
        #[cfg(feature = "devtriggers")]
        {
            pcmhd_timeout_from(nj_base::devtrig::read("pcmhd-timeout"))
        }
        #[cfg(not(feature = "devtriggers"))]
        {
            10
        }
    })
}

/// Is the webOS 25 PCM carrier on for the playback being started?
pub(crate) fn pcmhd() -> bool {
    PCMHD.load(Ordering::Acquire)
}

/// Arm or disarm the PCM carrier. Both the Rust demuxer ([`pcmhd`]) and `src/pcmhd_sink.c` read
/// it through C accessors, and it is set BEFORE the Load that creates the `audiosink`, on the main
/// thread. Independent of [`ON`]: this mode never touches the C1 ES-renderer path.
pub(crate) fn set_pcmhd(on: bool) {
    // The target link includes the C hook only with devtriggers. Host tests/simulator builds do
    // not link that object; their C behaviour is covered by ci/pcmhd-sink-test.c instead.
    #[cfg(all(
        feature = "devtriggers",
        not(any(test, feature = "hostsim")),
        target_arch = "arm",
        target_os = "linux"
    ))]
    unsafe {
        nj_pcmhd_disarm();
    }
    PCMHD_GENERATION.fetch_add(1, Ordering::AcqRel);
    PCMHD_SINK_READY.store(false, Ordering::Release);
    PCMHD_SINK_REFUSED.store(false, Ordering::Release);
    nj_pcmhd_armed_store(i32::from(on));
    if on {
        crate::player::log("es_carrier: PCM carrier armed (PCM S16LE 48 kHz 8 ch, one primer chunk queued before waiting for accepted sink CAPS)");
    }
}

/// Wait for the C probe to accept carrier CAPS AFTER the demuxer has queued exactly one primer
/// chunk: the upstream audio branch emits CAPS only after its first buffer, so waiting before
/// feeding anything deadlocks. A missing interposition, a rejected CAPS event, or a sink that
/// never negotiates all still fail closed (with one 32 ms primer already in the queue).
pub(crate) fn pcmhd_wait_ready() -> bool {
    let secs = pcmhd_timeout_secs();
    crate::player::log(&format!("waiting for sink CAPS timeout={secs}s"));
    let started = std::time::Instant::now();
    let ready = pcmhd_wait_ready_for(std::time::Duration::from_secs(secs));
    if !ready && started.elapsed() >= std::time::Duration::from_secs(secs) {
        crate::player::log(&format!("sink CAPS wait timed out after {secs}s"));
    }
    ready
}

fn pcmhd_wait_ready_for(timeout: std::time::Duration) -> bool {
    let started = std::time::Instant::now();
    loop {
        if !PCMHD.load(Ordering::Acquire) || PCMHD_SINK_REFUSED.load(Ordering::Acquire) {
            return false;
        }
        if PCMHD_SINK_READY.load(Ordering::Acquire) {
            return true;
        }
        let elapsed = started.elapsed();
        if elapsed >= timeout {
            return false;
        }
        std::thread::sleep((timeout - elapsed).min(std::time::Duration::from_millis(10)));
    }
}

/// Is the carrier on for the playback being started?
pub(crate) fn on() -> bool {
    ON.load(Ordering::Acquire)
}

/// HBR is possible when the HBR support (`hbr_support`, or the companion app in `companion/hbr`)
/// has put a valid `earc_route` lease node in this app's sandbox.
pub(crate) fn hbr_available() -> bool {
    lease_node_matches().is_ok()
}

/// Pictures to wait for before deciding LG's DD+ route is not in pass-through (about 3 s at 24 fps;
/// the first ES write comes with the first audio, well before that).
const SILENT_ROUTE_FRAMES: i32 = 75;

/// Called every pump tick with the pictures shown so far: `true` once when the carrier is on, the
/// title has shown [`SILENT_ROUTE_FRAMES`] pictures, and LG has made no ES write at all. LG then
/// plays our silent E-AC-3 itself (TV speakers, or a receiver without DD+ on its eARC/ARC), so the
/// caller reloads at the same position and the carrier stays off for this app run.
pub(crate) fn silent_route(frames: i32) -> bool {
    if !ON.load(Ordering::Acquire) || frames < SILENT_ROUTE_FRAMES {
        return false;
    }
    let writes = SWAPPED.load(Ordering::Relaxed) + MISSED.load(Ordering::Relaxed) + RETRIED.load(Ordering::Relaxed);
    if writes > 0 || UNAVAILABLE.swap(true, Ordering::AcqRel) {
        return false;
    }
    set_on(false);
    true
}

/// The app sandbox has its own `/dev`; root-lg adds an `earc_route` node there, but the module's
/// misc minor changes with every load, so a stale node could name another device. Only a node
/// whose number the kernel names `earc_route` (`/sys/dev/char/<major>:<minor>/uevent`, which the
/// sandbox can read) is opened.
fn lease_node_matches() -> std::io::Result<()> {
    use std::os::unix::fs::MetadataExt as _;
    let rdev = std::fs::metadata("/dev/earc_route")?.rdev();
    let (major, minor) = ((rdev >> 8) & 0xfff, (rdev & 0xff) | ((rdev >> 12) & 0xfff00));
    let uevent = std::fs::read_to_string(format!("/sys/dev/char/{major}:{minor}/uevent"))?;
    if uevent.lines().any(|l| l == "DEVNAME=earc_route") {
        Ok(())
    } else {
        Err(std::io::Error::other(format!("/dev/earc_route ({major}:{minor}) is not the earc_route device")))
    }
}

/// Start or stop swapping LG's ES writes; both clear the queue and the counters. With HBR
/// requested, takes the earc_route lease BEFORE the Load (LG configures eARC when it connects);
/// if the lease cannot be taken, stays on the 192 kHz stereo carrier. Returns whether HBR is on.
pub(crate) fn set_on(on: bool) -> bool {
    use std::io::Write as _;
    clear();
    for c in [&SWAPPED, &MISSED, &OTHER, &CORE_ONLY, &DROPPED, &RETRIED] {
        LAST_FAILED.store(false, Ordering::Relaxed);
        c.store(0, Ordering::Relaxed);
    }
    let mut lease = LEASE.lock().unwrap_or_else(|e| e.into_inner());
    *lease = None;
    let mut wide = false;
    if on && hbr_available() {
        match lease_node_matches().and_then(|()| std::fs::OpenOptions::new().write(true).open("/dev/earc_route")).and_then(|mut f| {
            f.write_all(b"2")?;
            Ok(f)
        }) {
            Ok(f) => {
                *lease = Some(f);
                wide = true;
                crate::player::log("es_carrier: HBR on (earc_route lease for index 1)");
            }
            Err(e) => crate::player::log(&format!("es_carrier: HBR lease failed ({e}); 192 kHz stereo carrier")),
        }
    }
    WIDE.store(wide, Ordering::Release);
    TRUEHD.store(false, Ordering::Release);
    ON.store(on, Ordering::Release);
    nj_es_armed.store(i32::from(on), Ordering::Release);
    wide
}

/// This playback's carrier carries TrueHD (only ever with HBR on).
pub(crate) fn set_truehd() {
    TRUEHD.store(true, Ordering::Release);
}

/// Does the demuxer skip the AC-3 converter and pack TrueHD for the carrier?
pub(crate) fn truehd_on() -> bool {
    ON.load(Ordering::Acquire) && TRUEHD.load(Ordering::Acquire)
}

/// Drop everything queued (a seek: the bursts belong to a position that no longer exists).
pub(crate) fn clear() {
    if let Ok(mut q) = QUEUE.lock() {
        q.clear();
    }
}

fn push(chunk: Chunk) {
    if let Ok(mut q) = QUEUE.lock() {
        // ponytail: a fixed cap instead of PTS matching. The demuxer reads 10-20 s ahead of the
        // playhead, so the cap must cover that (4096 chunks = 131 s); a drop skips audio LG has not
        // played and the receiver loses lock. Upgrade path: key chunks by the write's timestamp
        // (words 4-5, ns) and bound the queue by the demuxer's own audio lane.
        if q.len() >= 4096 {
            q.pop_front();
            DROPPED.fetch_add(1, Ordering::Relaxed);
        }
        q.push_back(chunk);
    }
}

/// Called from `src/es_swap.c` for every write to LG's ES renderer (`w` is the ioctl argument).
#[no_mangle]
pub extern "C" fn nj_es_swap(w: *mut u32) {
    if w.is_null() || !ON.load(Ordering::Acquire) {
        return;
    }
    let scale = if WIDE.load(Ordering::Acquire) { HBR } else { 1 };
    if LAST_FAILED.swap(false, Ordering::AcqRel) {
        // A retry of a refused write: send the chunk it carried, not the next one.
        if let Ok(current) = CURRENT.lock() {
            if let Some(buf) = current.as_deref() {
                // SAFETY: as below; CURRENT still owns the buffer.
                unsafe {
                    keep_original(w);
                    *w = buf.as_ptr() as usize as u32;
                    *w.add(2) = buf.len() as u32;
                }
                RETRIED.fetch_add(1, Ordering::Relaxed);
                return;
            }
        }
    }
    // SAFETY: the C side passes libkadaptor's 40-byte renderer-write argument, words 0..9.
    let size = unsafe { *w.add(2) } as usize;
    if size != CHUNK {
        OTHER.fetch_add(1, Ordering::Relaxed);
        return;
    }
    let next = QUEUE.lock().ok().and_then(|mut q| q.pop_front());
    let Some(chunk) = next else {
        MISSED.fetch_add(1, Ordering::Relaxed);
        return;
    };
    let Ok(mut current) = CURRENT.lock() else { return };
    if current.as_ref().is_some_and(|b| b.len() != CHUNK * scale) {
        *current = None;
    }
    let buf = current.get_or_insert_with(|| vec![0u8; CHUNK * scale].into_boxed_slice());
    buf.fill(0);
    for (at, part) in &chunk {
        let at = *at as usize;
        if at + part.len() <= buf.len() {
            buf[at..at + part.len()].copy_from_slice(part);
        }
    }
    // SAFETY: 32-bit ARM, so the buffer address fits word 0; CURRENT keeps the buffer until the
    // next write, i.e. past the real ioctl that copies it (writes come from one liblxa thread).
    // On HBR the write grows 4x; LG's ES renderer takes it (measured with the shim on the C1).
    unsafe {
        keep_original(w);
        *w = buf.as_ptr() as usize as u32;
        *w.add(2) = (CHUNK * scale) as u32;
    }
    let n = SWAPPED.fetch_add(1, Ordering::Relaxed) + 1;
    if n == 1 || n % 250 == 0 {
        crate::player::log(&format!(
            "es_carrier: {n} DD+ bursts replaced (queued {}, dropped {}, missed {}, retried {}, other sizes {}, core-only frames {})",
            QUEUE.lock().map_or(0, |q| q.len()),
            DROPPED.load(Ordering::Relaxed),
            MISSED.load(Ordering::Relaxed),
            RETRIED.load(Ordering::Relaxed),
            OTHER.load(Ordering::Relaxed),
            CORE_ONLY.load(Ordering::Relaxed)
        ));
    }
}

/// Remember liblxa's words 0 and 2 before [`nj_es_swap`] overwrites them.
///
/// # Safety
/// `w` is the 40-byte renderer-write argument the C side passed.
unsafe fn keep_original(w: *mut u32) {
    let words = (*w, *w.add(2));
    if let Ok(mut o) = ORIGINAL.lock() {
        *o = Some(words);
    }
}

/// Called after the real ioctl of every ES-renderer write. A refused write (`-1`: the renderer's
/// buffer is full) is retried by liblxa with the same argument block; [`nj_es_swap`] then resends
/// the same chunk. Measured on HBR, where about 0.6 retries follow each replaced write.
#[no_mangle]
pub extern "C" fn nj_es_swap_done(w: *mut u32, ret: i32) {
    if w.is_null() {
        return;
    }
    let original = ORIGINAL.lock().ok().and_then(|mut o| o.take());
    if ON.load(Ordering::Acquire) {
        done_counts(w, ret);
    }
    if let Some((buffer, size)) = original {
        // SAFETY: the same argument block; liblxa gets back the words it wrote.
        unsafe {
            *w = buffer;
            *w.add(2) = size;
        }
    }
}

fn done_counts(w: *const u32, ret: i32) {
    static SEEN: AtomicU32 = AtomicU32::new(0);
    if ret < 0 {
        LAST_FAILED.store(true, Ordering::Release);
    }
    // SAFETY: the same 40-byte argument the C side passed to `nj_es_swap`.
    let size = unsafe { *w.add(2) } as usize;
    if size != CHUNK && size != CHUNK * HBR && SEEN.fetch_add(1, Ordering::Relaxed) < 10 {
        crate::player::log(&format!("es_carrier: unexpected ES write size {size} ret {ret}"));
    }
}

/// One DTS-HD frame as an IEC 61937 type IV burst for the 192 kHz stereo carrier, big-endian, as
/// FFmpeg's spdif muxer writes it with `-dtshd_rate 192000 -spdif_flags be`. A frame too large for
/// the burst sends its core alone (`core_len`), for this frame only. `None` when not even the core
/// fits.
fn dtshd_burst(frame: &[u8], core_len: usize, wide: bool) -> Option<Vec<u8>> {
    const START: [u8; 10] = [0x01, 0, 0, 0, 0, 0, 0, 0, 0xfe, 0xfe];
    let period = if wide { BURST * HBR } else { BURST };
    let fits = |n: usize| START.len() + 2 + n <= period - 8;
    let payload = if fits(frame.len()) {
        frame
    } else if core_len > 0 && core_len <= frame.len() && fits(core_len) {
        CORE_ONLY.fetch_add(1, Ordering::Relaxed);
        &frame[..core_len]
    } else {
        return None;
    };
    let out_bytes = START.len() + 2 + payload.len();
    let length_code = (out_bytes + 8 + 15) / 16 * 16 - 8;
    let mut out = vec![0u8; period];
    out[..4].copy_from_slice(&[0xf8, 0x72, 0x4e, 0x1f]);
    out[4..6].copy_from_slice(&(if wide { 0x0411u16 } else { 0x0211 }).to_be_bytes());
    out[6..8].copy_from_slice(&(length_code as u16).to_be_bytes());
    out[8..18].copy_from_slice(&START);
    out[18..20].copy_from_slice(&(payload.len() as u16).to_be_bytes());
    out[20..20 + payload.len()].copy_from_slice(payload);
    Some(out)
}

/// Timing read from a normalized DTS core header. The PCM carrier supports exactly 512 samples
/// at 48 kHz: three packets are 1536 samples = 32 ms. Every other shape is refused, not retimed.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct DtsTiming {
    pub(crate) sample_rate: u32,
    pub(crate) blocks: u16,
}

impl DtsTiming {
    pub(crate) const SUPPORTED: Self = Self { sample_rate: 48_000, blocks: 16 };

    pub(crate) fn supported(self) -> bool {
        self == Self::SUPPORTED
    }
}

/// Groups DTS-HD frames three at a time into one queued chunk; the demuxer feeds a silent E-AC-3
/// frame with the first frame's timestamp whenever [`Packer::frame`] answers `Some`.
/// One carrier frame: 1536 samples at 48 kHz.
pub(crate) const FRAME_NS: i64 = 32_000_000;
/// Only sub-millisecond container rounding is smoothed. A real gap re-anchors immediately so it
/// cannot accumulate into a permanent A/V offset.
const REANCHOR_NS: i64 = 1_000_000;

fn carrier_pts(first_pts: i64, next_pts: Option<i64>) -> i64 {
    match next_pts {
        Some(next) if first_pts.checked_sub(next).is_some_and(|delta| delta.unsigned_abs() <= REANCHOR_NS as u64) => next,
        _ => first_pts,
    }
}

#[derive(Default)]
pub(crate) struct Packer {
    acc: Vec<Vec<u8>>,
    first_pts: i64,
    /// The timestamp the next carrier frame gets when the source agrees within [`REANCHOR_NS`].
    /// Contiguous carrier timestamps matter: LG schedules each 32 ms E-AC-3 frame at its PTS, and a
    /// gap between frames (container rounding, or a file whose timestamps are stretched) becomes a
    /// gap in the IEC 61937 stream, where the receiver drops the DTS-HD lock.
    next_pts: Option<i64>,
}

impl Packer {
    /// Add one 512-sample DTS-HD frame. `Err` when it cannot be packed at all.
    pub(crate) fn frame(&mut self, frame: &[u8], core_len: usize, pts: i64) -> Result<Option<i64>, ()> {
        let mut burst = dtshd_burst(frame, core_len, WIDE.load(Ordering::Acquire)).ok_or(())?;
        let used = 20 + usize::from(u16::from_be_bytes([burst[18], burst[19]]));
        burst.truncate(used);
        if self.acc.is_empty() {
            self.first_pts = pts;
        }
        self.acc.push(burst);
        if self.acc.len() < 3 {
            return Ok(None);
        }
        let period = BURST * if WIDE.load(Ordering::Acquire) { HBR } else { 1 };
        push(std::mem::take(&mut self.acc).into_iter().enumerate().map(|(i, b)| ((i * period) as u32, b)).collect());
        let pts = carrier_pts(self.first_pts, self.next_pts);
        self.next_pts = Some(pts + FRAME_NS);
        Ok(Some(pts))
    }

    pub(crate) fn reset(&mut self) {
        self.acc.clear();
        self.next_pts = None;
    }
}

/// The webOS 25 PCM carrier's packer: the same three-burst chunk [`Packer`] queues for the C1's ES
/// swap, but returned DENSE for the demuxer to Feed, because there the sink's PCM input *is* the
/// IEC 61937 stream (`docs/agent-reports/es-carrier-webos25.md` §4.3, §5.2).
///
/// It deliberately does NOT touch [`QUEUE`] or [`nj_es_armed`]: on webOS 25 there is no renderer
/// write to intercept, and leaving the C1 path's state alone is what keeps a trigger left in
/// `/tmp` from arming two mechanisms at once.
#[derive(Default)]
pub(crate) struct Pcmhd {
    acc: Vec<Vec<u8>>,
    first_pts: i64,
    /// See [`Packer::next_pts`]: the carrier timestamps must be contiguous for the receiver, which
    /// schedules on them and re-locks a burst stream only while the 32 ms lattice holds.
    next_pts: Option<i64>,
    frames: u32,
    /// Frames whose packet carried bytes beyond the DTS core, i.e. a DTS-HD/X extension substream.
    /// Diagnostic only: the trigger does not gate on it (a core-only DTS file exercises the same
    /// carrier), but the log names what was actually carried.
    extensions: u32,
}

impl Pcmhd {
    /// Add one DTS-HD frame. `Ok(None)` until three are gathered, then the dense [`PCMHD_CHUNK`]
    /// and the timestamp it plays at. `Err` unless its header proves the supported 48 kHz/512
    /// sample shape, or when even the core fits no type IV burst.
    pub(crate) fn frame(&mut self, frame: &[u8], core_len: usize, timing: DtsTiming, pts: i64) -> Result<Option<(i64, Vec<u8>)>, ()> {
        if !timing.supported() || core_len == 0 || core_len > frame.len() {
            return Err(());
        }
        let mut burst = dtshd_burst(frame, core_len, true).ok_or(())?;
        let used = 20 + usize::from(u16::from_be_bytes([burst[18], burst[19]]));
        burst.truncate(used);
        if self.acc.is_empty() {
            self.first_pts = pts;
        }
        self.frames += 1;
        if core_len > 0 && core_len < frame.len() {
            self.extensions += 1;
        }
        self.acc.push(burst);
        if self.acc.len() < 3 {
            return Ok(None);
        }
        Ok(self.emit())
    }

    /// Emit the final one or two frames at natural EOF. The AU stays a fixed 32 ms PCM chunk;
    /// unused burst slots are zero padding, so no DTS bytes are silently discarded.
    pub(crate) fn finish(&mut self) -> Option<(i64, Vec<u8>)> {
        self.emit()
    }

    fn emit(&mut self) -> Option<(i64, Vec<u8>)> {
        if self.acc.is_empty() {
            return None;
        }
        let period = BURST * HBR;
        let mut out = vec![0u8; PCMHD_CHUNK];
        for (i, b) in std::mem::take(&mut self.acc).into_iter().enumerate() {
            out[i * period..i * period + b.len()].copy_from_slice(&b);
        }
        let pts = carrier_pts(self.first_pts, self.next_pts);
        self.next_pts = Some(pts + FRAME_NS);
        Some((pts, out))
    }

    pub(crate) fn reset(&mut self) {
        *self = Self::default();
    }

    /// `(frames packed, frames that carried an extension substream)` for the demuxer's log line.
    pub(crate) fn summary(&self) -> (u32, u32) {
        (self.frames, self.extensions)
    }
}

/// A continuous IEC 61937 byte stream cut into carrier chunks (HBR size) as it is written: TrueHD's
/// 61440-byte MAT bursts last 20 ms and do not line up with the 32 ms carrier frames, and the
/// receiver only sees the concatenation (the command-line test fed exactly that and showed TrueHD).
#[derive(Default)]
struct Stream {
    chunk: Chunk,
    filled: usize,
    done: usize,
}

impl Stream {
    const SIZE: usize = CHUNK * HBR;

    fn bytes(&mut self, mut b: &[u8]) {
        while !b.is_empty() {
            let n = (Self::SIZE - self.filled).min(b.len());
            match self.chunk.last_mut() {
                Some((at, v)) if *at as usize + v.len() == self.filled => v.extend_from_slice(&b[..n]),
                _ => self.chunk.push((self.filled as u32, b[..n].to_vec())),
            }
            self.filled += n;
            b = &b[n..];
            self.roll();
        }
    }

    fn zeros(&mut self, mut n: usize) {
        while n > 0 {
            let k = (Self::SIZE - self.filled).min(n);
            self.filled += k;
            n -= k;
            self.roll();
        }
    }

    /// Bytes with long zero runs left out of the stored segments.
    fn sparse(&mut self, b: &[u8]) {
        let mut i = 0;
        while i < b.len() {
            let z = b[i..].iter().take_while(|x| **x == 0).count();
            if z >= 64 || i + z == b.len() {
                self.zeros(z);
                i += z;
                continue;
            }
            let start = i;
            i += z;
            while i < b.len() && !b[i..].iter().take(64).all(|x| *x == 0) {
                i += 1;
            }
            self.bytes(&b[start..i]);
        }
    }

    fn roll(&mut self) {
        if self.filled == Self::SIZE {
            push(std::mem::take(&mut self.chunk));
            self.filled = 0;
            self.done += 1;
        }
    }
}

const MAT_FRAME: usize = 61424;
const MAT_PKT: usize = 61440;
const MAT_START: [u8; 20] = [
    0x07, 0x9E, 0x00, 0x03, 0x84, 0x01, 0x01, 0x01, 0x80, 0x00, 0x56, 0xA5, 0x3B, 0xF4, 0x81, 0x83, 0x49, 0x80,
    0x77, 0xE0,
];
const MAT_MIDDLE: [u8; 12] = [0xC3, 0xC1, 0x42, 0x49, 0x3B, 0xFA, 0x82, 0x83, 0x49, 0x80, 0x77, 0xE0];
const MAT_END: [u8; 16] = [0xC3, 0xC2, 0xC0, 0xC4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x97, 0x11];
const MAT_CODES: [(usize, &[u8]); 3] =
    [(0, &MAT_START), (30708, &MAT_MIDDLE), (MAT_FRAME - MAT_END.len(), &MAT_END)];

/// TrueHD access units into MAT frames and IEC 61937 type 22 bursts (big-endian, HBR), a port of
/// FFmpeg 9.0's `spdif_header_truehd`: each unit is padded to its nominal 2560-byte slot from its
/// `input_timing`, with the MAT start/middle/end codes at fixed offsets. The bursts go into a
/// [`Stream`]; [`Mat::au`] answers the carrier timestamps of the chunks it completed.
#[derive(Default)]
pub(crate) struct Mat {
    buf: Vec<u8>,
    filled: usize,
    prev_time: u16,
    prev_size: usize,
    spf: usize,
    stream: Stream,
    anchor: Option<i64>,
}

impl Mat {
    pub(crate) fn au(&mut self, pkt: &[u8], pts: i64) -> Result<Vec<i64>, ()> {
        if pkt.len() < 10 {
            return Err(());
        }
        if self.buf.is_empty() {
            self.buf = vec![0; MAT_FRAME];
        }
        if pkt[4..7] == [0xf8, 0x72, 0x6f] {
            let ratebits = match pkt[7] {
                0xba => pkt[8] >> 4,
                0xbb => pkt[9] >> 4,
                _ => return Err(()),
            };
            self.spf = 40 << (ratebits & 3);
        }
        if self.spf == 0 {
            return Err(());
        }
        let anchor = *self.anchor.get_or_insert(pts);
        let input_timing = u16::from_be_bytes([pkt[2], pkt[3]]);
        let mut padding = 0usize;
        if self.prev_size > 0 {
            let delta_bytes = usize::from(input_timing.wrapping_sub(self.prev_time)) * 2560 / self.spf;
            padding = match delta_bytes.checked_sub(self.prev_size) {
                Some(p) if p < MAT_FRAME / 2 => p,
                _ => 0,
            };
        }
        let mut total = pkt.len();
        let mut next = MAT_CODES.iter().position(|c| self.filled <= c.0).ok_or(())?;
        let mut data = pkt;
        let before = self.stream.done;
        while padding > 0 || !data.is_empty() || MAT_CODES[next].0 == self.filled {
            if MAT_CODES[next].0 == self.filled {
                let code = MAT_CODES[next].1;
                self.buf[self.filled..self.filled + code.len()].copy_from_slice(code);
                self.filled += code.len();
                let mut code_left = code.len();
                next += 1;
                if next == MAT_CODES.len() {
                    next = 0;
                    self.stream.bytes(&[0xf8, 0x72, 0x4e, 0x1f, 0x00, 0x16, 0xef, 0xf0]);
                    let frame = std::mem::take(&mut self.buf);
                    self.stream.sparse(&frame);
                    self.buf = frame;
                    self.stream.zeros(MAT_PKT - 8 - MAT_FRAME);
                    self.filled = 0;
                    code_left += MAT_PKT - MAT_FRAME;
                }
                if padding > 0 {
                    let c = padding.min(code_left);
                    padding -= c;
                    code_left -= c;
                }
                total += code_left;
            }
            if padding > 0 {
                let n = (MAT_CODES[next].0 - self.filled).min(padding);
                self.buf[self.filled..self.filled + n].fill(0);
                self.filled += n;
                padding -= n;
                if padding > 0 {
                    continue;
                }
            }
            if !data.is_empty() {
                let n = (MAT_CODES[next].0 - self.filled).min(data.len());
                self.buf[self.filled..self.filled + n].copy_from_slice(&data[..n]);
                self.filled += n;
                data = &data[n..];
            }
        }
        self.prev_size = total;
        self.prev_time = input_timing;
        Ok((before..self.stream.done).map(|k| anchor + k as i64 * FRAME_NS).collect())
    }

    pub(crate) fn reset(&mut self) {
        *self = Self::default();
    }
}

#[cfg(test)]
mod tests {
    #[test]
    fn the_carrier_runs_only_on_the_firmware_its_write_was_measured_on() {
        assert!(super::firmware_measured(6), "LG C1, webOS 6: the measured ES-renderer write");
        for major in [0, 3, 4, 5, 7, 10, 25] {
            assert!(!super::firmware_measured(major), "webOS {major}: never arm the ioctl hook");
        }
    }

    /// The carrier is process-global state (one LG ES renderer per process); tests that touch it
    /// take this lock so cargo's parallel runner cannot interleave them.
    fn globals() -> std::sync::MutexGuard<'static, ()> {
        super::PCMHD_TEST_LOCK.lock().unwrap_or_else(|e| e.into_inner())
    }

    #[test]
    fn burst_matches_ffmpeg_spdif_dtshd_192k_be() {
        // First burst of `ffmpeg -i dtshd.mkv -c copy -f spdif -spdif_flags be -dtshd_rate 192000`
        // on a 2568-byte DTS-HD MA frame: header, start code, size, then the frame verbatim.
        let mut frame = vec![0x5a; 2568];
        frame[..4].copy_from_slice(&[0x7f, 0xfe, 0x80, 0x01]);
        let out = super::dtshd_burst(&frame, 1000, false).unwrap();
        assert_eq!(out.len(), 8192);
        assert_eq!(
            out[..20],
            [0xf8, 0x72, 0x4e, 0x1f, 0x02, 0x11, 0x0a, 0x18, 1, 0, 0, 0, 0, 0, 0, 0, 0xfe, 0xfe, 0x0a, 0x08]
        );
        assert_eq!(out[20..20 + 2568], frame[..]);
        assert!(out[20 + 2568..].iter().all(|b| *b == 0));
        // 2560 bytes: the same length code (rounded so the low nibble is 8), size 0x0a00.
        let out = super::dtshd_burst(&frame[..2560], 1000, false).unwrap();
        assert_eq!(out[6..8], [0x0a, 0x18]);
        assert_eq!(out[18..20], [0x0a, 0x00]);
    }

    #[test]
    fn oversized_frame_sends_core_and_unfit_core_fails() {
        let _g = globals();
        let frame = vec![0u8; 9000];
        let out = super::dtshd_burst(&frame, 2000, false).unwrap();
        assert_eq!(out[18..20], 2000u16.to_be_bytes());
        assert!(super::dtshd_burst(&frame, 8180, false).is_none());
        // HBR: the whole 9000-byte frame fits a 32768-byte type IV burst, subtype 4.
        let out = super::dtshd_burst(&frame, 2000, true).unwrap();
        assert_eq!((out.len(), out[4..6].to_vec(), out[18..20].to_vec()), (32768, vec![0x04, 0x11], 9000u16.to_be_bytes().to_vec()));
    }

    #[test]
    fn swap_rebuilds_the_padded_chunk_and_points_the_write_at_it() {
        let _g = globals();
        super::set_on(true);
        let mut p = super::Packer::default();
        let frame = vec![7u8; 300];
        for t in 0..3 {
            p.frame(&frame, 0, t).unwrap();
        }
        let mut w = [0u32; 10];
        w[2] = super::CHUNK as u32;
        w[8] = 1;
        super::nj_es_swap(w.as_mut_ptr());
        // SAFETY: the test reads the buffer CURRENT keeps alive (32-bit address in word 0 on the
        // TV; on a 64-bit host the low half is not a pointer, so compare through CURRENT instead).
        let cur = super::CURRENT.lock().unwrap();
        let buf = cur.as_deref().unwrap();
        for i in 0..3 {
            let b = &buf[i * super::BURST..(i + 1) * super::BURST];
            assert_eq!(b[..4], [0xf8, 0x72, 0x4e, 0x1f]);
            assert_eq!(b[20..320], frame[..]);
            assert!(b[320..].iter().all(|x| *x == 0));
        }
        assert_eq!(super::SWAPPED.load(std::sync::atomic::Ordering::Relaxed), 1);
        drop(cur);
        super::set_on(false);
    }

    #[test]
    fn liblxa_reads_back_the_argument_it_passed_after_the_write() {
        // Words 0 (buffer) and 2 (size) point at our chunk only for the syscall; liblxa may read
        // the block afterwards (to advance its ring or count bytes), so it must find its own words.
        let _g = globals();
        super::set_on(true);
        let mut p = super::Packer::default();
        for t in 0..3 {
            p.frame(&[9u8; 80], 0, t).unwrap();
        }
        let mut w = [0u32; 10];
        w[0] = 0x1234_5678;
        w[2] = super::CHUNK as u32;
        w[8] = 1;
        super::nj_es_swap(w.as_mut_ptr());
        assert_eq!(super::SWAPPED.load(std::sync::atomic::Ordering::Relaxed), 1, "the write was swapped");
        super::nj_es_swap_done(w.as_mut_ptr(), 0);
        assert_eq!((w[0], w[2]), (0x1234_5678, super::CHUNK as u32));
        // A write left alone (nothing queued) is left alone after the call too.
        super::nj_es_swap(w.as_mut_ptr());
        super::nj_es_swap_done(w.as_mut_ptr(), 0);
        assert_eq!((w[0], w[2]), (0x1234_5678, super::CHUNK as u32));
        super::set_on(false);
    }

    #[test]
    fn a_refused_write_is_retried_with_the_same_chunk() {
        let _g = globals();
        super::set_on(true);
        let mut p = super::Packer::default();
        for t in 0..6 {
            p.frame(&[t as u8; 50], 0, t).unwrap();
        }
        let mut w = [0u32; 10];
        w[2] = super::CHUNK as u32;
        w[8] = 1;
        super::nj_es_swap(w.as_mut_ptr());
        let first = super::CURRENT.lock().unwrap().as_deref().unwrap()[20];
        super::nj_es_swap_done(w.as_mut_ptr(), -1);
        // liblxa retries with the size it was given; the queue must not advance.
        super::nj_es_swap(w.as_mut_ptr());
        assert_eq!(super::CURRENT.lock().unwrap().as_deref().unwrap()[20], first);
        super::nj_es_swap_done(w.as_mut_ptr(), 0);
        w[2] = super::CHUNK as u32;
        super::nj_es_swap(w.as_mut_ptr());
        assert_ne!(super::CURRENT.lock().unwrap().as_deref().unwrap()[20], first);
        super::set_on(false);
    }

    #[test]
    fn a_route_lg_never_writes_to_turns_the_carrier_off_once() {
        let _g = globals();
        super::UNAVAILABLE.store(false, std::sync::atomic::Ordering::Relaxed);
        super::set_on(true);
        assert!(!super::silent_route(10), "too early to judge");
        assert!(super::silent_route(super::SILENT_ROUTE_FRAMES));
        assert!(!super::on() && !super::available());
        assert!(!super::silent_route(500), "fires once");
        // A route that does write is never judged silent.
        super::UNAVAILABLE.store(false, std::sync::atomic::Ordering::Relaxed);
        super::set_on(true);
        super::SWAPPED.store(1, std::sync::atomic::Ordering::Relaxed);
        assert!(!super::silent_route(500));
        super::set_on(false);
    }

    #[test]
    fn packer_emits_one_chunk_per_three_frames() {
        let _g = globals();
        super::clear();
        let mut p = super::Packer::default();
        let frame = vec![1u8; 100];
        assert_eq!(p.frame(&frame, 0, 10), Ok(None));
        assert_eq!(p.frame(&frame, 0, 20), Ok(None));
        assert_eq!(p.frame(&frame, 0, 30), Ok(Some(10)));
        let next = 10 + super::FRAME_NS;
        let jittered = next + 500_000;
        // Half a millisecond of rounding is smoothed...
        assert_eq!(p.frame(&frame, 0, jittered), Ok(None));
        assert_eq!(p.frame(&frame, 0, jittered + 10_000_000), Ok(None));
        assert_eq!(p.frame(&frame, 0, jittered + 20_000_000), Ok(Some(next)));
        // ...while a real 50 ms gap re-anchors immediately.
        let gap = next + super::FRAME_NS + 50_000_000;
        assert_eq!(p.frame(&frame, 0, gap), Ok(None));
        assert_eq!(p.frame(&frame, 0, gap + 10_000_000), Ok(None));
        assert_eq!(p.frame(&frame, 0, gap + 20_000_000), Ok(Some(gap)));
        let q = super::QUEUE.lock().unwrap();
        assert_eq!(q.back().map(|c| c.iter().map(|(_, v)| v.len()).sum::<usize>()), Some(3 * (20 + 100)));
    }

    #[test]
    fn only_rounding_is_smoothed_and_real_gaps_never_accumulate() {
        let next = 1_000_000_000;
        for jitter in [0, 500_000, 1_000_000, -500_000, -1_000_000] {
            assert_eq!(super::carrier_pts(next + jitter, Some(next)), next);
        }
        for gap in [1_000_001, 5_000_000, 50_000_000, 100_000_000, 101_000_000, -5_000_000] {
            assert_eq!(super::carrier_pts(next + gap, Some(next)), next + gap, "gap {gap}");
        }
        // Two sub-threshold offsets relative to separate anchors are not added together: each
        // group compares its own source timestamp with the immediately preceding lattice point.
        assert_eq!(super::carrier_pts(next + 500_000, Some(next)), next);
        assert_eq!(super::carrier_pts(next + 32_000_000 + 500_000, Some(next + 32_000_000)), next + 32_000_000);
    }

    fn render(chunk: &super::Chunk, size: usize) -> Vec<u8> {
        let mut out = vec![0u8; size];
        for (at, v) in chunk {
            out[*at as usize..*at as usize + v.len()].copy_from_slice(v);
        }
        out
    }

    /// Byte-for-byte against FFmpeg 9.0.2: `ffmpeg -i x.mkv -map 0:a -c copy -f truehd x.thd` and
    /// `ffmpeg -i x.thd -c copy -f spdif -spdif_flags be x.spdif` (root-lg dts-hd-research).
    #[test]
    #[ignore = "needs /tmp/thd-ref.thd and /tmp/thd-ref.spdif"]
    fn mat_matches_ffmpeg_spdif() {
        let _g = globals();
        let thd = std::fs::read("/tmp/thd-ref.thd").unwrap();
        let want = std::fs::read("/tmp/thd-ref.spdif").unwrap();
        super::clear();
        let mut mat = super::Mat::default();
        let (mut i, mut t) = (0, 0i64);
        while i + 4 <= thd.len() && super::QUEUE.lock().unwrap().len() < 40 {
            let n = usize::from(u16::from_be_bytes([thd[i], thd[i + 1]]) & 0xfff) * 2;
            mat.au(&thd[i..i + n], t).unwrap();
            i += n;
            t += 833_333;
        }
        let q = super::QUEUE.lock().unwrap();
        let got: Vec<u8> = q.iter().flat_map(|c| render(c, super::Stream::SIZE)).collect();
        assert_eq!(got.len(), 40 * super::Stream::SIZE);
        let first_diff = got.iter().zip(&want).position(|(a, b)| a != b);
        assert_eq!(first_diff, None, "differs from ffmpeg at byte {first_diff:?}");
    }

    #[test]
    fn mat_chunks_get_contiguous_carrier_timestamps() {
        let _g = globals();
        super::clear();
        let mut mat = super::Mat::default();
        // A major-sync unit (48 kHz: ratebits 0 -> 40 samples per unit) then minor units, each in
        // its 2560-byte slot: 98304 / 2560 = 38.4 units per carrier chunk.
        let mut major = vec![0u8; 64];
        major[4..8].copy_from_slice(&[0xf8, 0x72, 0x6f, 0xba]);
        let mut pts = Vec::new();
        // 130 units: 5 complete MAT frames (24 units each) = 307200 bytes = 3 carrier chunks.
        for k in 0..130u16 {
            let mut au = if k == 0 { major.clone() } else { vec![0x11u8; 64] };
            au[2..4].copy_from_slice(&(k * 40).to_be_bytes());
            pts.extend(mat.au(&au, 5_000 + i64::from(k) * 833_333).unwrap());
        }
        assert_eq!(pts, vec![5_000, 5_000 + 32_000_000, 5_000 + 64_000_000]);
    }

    /// The webOS 25 carrier exists only where its caps hook was written: webOS 25. Another major
    /// must never arm it normally (the ioctl carrier's own rule, for the same reason). The pure
    /// gate below admits a different major only with the explicit diagnostic force trigger; the
    /// normal measurement stays unchanged.
    #[test]
    fn the_pcm_carrier_is_wired_to_webos_25_only() {
        assert!(super::pcmhd_measured(25));
        for major in [0, 3, 4, 5, 6, 7, 10, 22, 24, 26] {
            assert!(!super::pcmhd_measured(major), "webOS {major}: never arm the PCM carrier");
        }
    }

    /// The G5's app reads webOS major 10. Without the diagnostic force trigger that major stays
    /// excluded: this is the gate that made the 9607c2e3 test inert before it could arm.
    #[test]
    fn webos_10_stays_excluded_without_force() {
        assert!(!super::pcmhd_firmware_allowed(10, false));
    }

    /// With the app-scoped force trigger the firmware major gate is explicitly bypassed. Nothing
    /// else is bypassed here: receiver, source rate and the CAPS handshake are separate gates.
    #[test]
    fn webos_10_is_admitted_only_with_force() {
        assert!(super::pcmhd_firmware_allowed(10, true));
    }

    /// The measured major remains admitted regardless of the diagnostic trigger.
    #[test]
    fn webos_25_is_always_admitted() {
        assert!(super::pcmhd_firmware_allowed(25, false));
        assert!(super::pcmhd_firmware_allowed(25, true));
    }

    /// The diagnostic timeout can only move inside 1..=60 s; absent, empty or malformed content
    /// keeps the shipping 10 s. It never disables the fail-closed refusal.
    #[test]
    fn pcmhd_timeout_trigger_is_clamped_and_defaults_safely() {
        assert_eq!(super::pcmhd_timeout_from(None), 10);
        assert_eq!(super::pcmhd_timeout_from(Some(String::new())), 10);
        assert_eq!(super::pcmhd_timeout_from(Some("nonsense".into())), 10);
        assert_eq!(super::pcmhd_timeout_from(Some("0".into())), 1);
        assert_eq!(super::pcmhd_timeout_from(Some("3".into())), 3);
        assert_eq!(super::pcmhd_timeout_from(Some("10".into())), 10);
        assert_eq!(super::pcmhd_timeout_from(Some("60".into())), 60);
        assert_eq!(super::pcmhd_timeout_from(Some("600".into())), 60);
        assert_eq!(super::pcmhd_event_counts(), (0, 0, 0, 0));
    }

    /// One chunk is exactly 32 ms of 192 kHz / 8 ch / 16-bit audio, which is what the Load
    /// declares: a chunk that disagrees with the declaration is a receiver that loses lock.
    #[test]
    fn a_pcmhd_chunk_is_32_ms_of_the_declared_pcm_shape() {
        assert_eq!(super::PCMHD_CHUNK, 192_000 * 8 * 2 * 32 / 1000);
        assert_eq!(super::PCMHD_CHUNK, super::CHUNK * super::HBR);
        // Three 32768-byte type IV bursts fill it with no slack.
        assert_eq!(super::PCMHD_CHUNK, 3 * super::BURST * super::HBR);
    }

    /// Three DTS frames become one dense 98304-byte chunk on a contiguous 32 ms lattice, with the
    /// HBR burst header (type IV, subtype 4) at each 32768-byte boundary and only zeros between.
    #[test]
    fn pcmhd_packs_three_bursts_into_one_fed_chunk_every_32_ms() {
        let _g = globals();
        let mut p = super::Pcmhd::default();
        let mut frame = vec![0x5au8; 2568];
        frame[..4].copy_from_slice(&[0x7f, 0xfe, 0x80, 0x01]);
        let timing = super::DtsTiming::SUPPORTED;
        assert_eq!(p.frame(&frame, frame.len(), timing, 1_000_000_000), Ok(None));
        assert_eq!(p.frame(&frame, frame.len(), timing, 1_010_666_666), Ok(None));
        let (pts, chunk) = p.frame(&frame, frame.len(), timing, 1_021_333_333).unwrap().unwrap();
        // The first frame's own timestamp anchors the chunk (stretched source timestamps stay on
        // the carrier's 32 ms lattice, as for the C1 path).
        assert_eq!(pts, 1_000_000_000);
        assert_eq!(chunk.len(), super::PCMHD_CHUNK);
        for i in 0..3 {
            let b = &chunk[i * 32768..(i + 1) * 32768];
            assert_eq!(b[..6], [0xf8, 0x72, 0x4e, 0x1f, 0x04, 0x11], "burst {i} header");
            assert_eq!(b[18..20], 2568u16.to_be_bytes(), "burst {i} payload size");
            assert_eq!(b[20..20 + 2568], frame[..]);
            assert!(b[20 + 2568..].iter().all(|x| *x == 0), "burst {i} padding");
        }
        // The next chunk keeps the lattice, not the source's timestamps.
        for _ in 0..3 {
            let _ = p.frame(&frame, frame.len(), timing, 5_000_000_000);
        }
        assert_eq!(p.summary(), (6, 0), "core-only frames are counted as such");
    }

    /// A frame that fits no type IV burst is a refusal (the demuxer fails the stream), never a
    /// silently truncated chunk: `dtshd_burst` falls back to the core, and a core that does not
    /// fit either is an error.
    #[test]
    fn pcmhd_refuses_a_frame_that_fits_no_burst() {
        let mut p = super::Pcmhd::default();
        let huge = vec![0u8; 40_000];
        let timing = super::DtsTiming::SUPPORTED;
        assert!(p.frame(&huge, 0, timing, 0).is_err(), "no core to fall back to and the frame is too big");
        assert!(
            p.frame(&huge, 32_750, timing, 0).is_err(),
            "a core larger than the 32748-byte payload slot (32768 - 8 - 12 header bytes)"
        );
        assert_eq!(p.summary(), (0, 0), "a refused frame is not counted");
    }

    #[test]
    fn pcmhd_refuses_every_timing_other_than_48k_512_samples() {
        let mut p = super::Pcmhd::default();
        let frame = vec![1u8; 100];
        for timing in [
            super::DtsTiming { sample_rate: 44_100, blocks: 16 },
            super::DtsTiming { sample_rate: 48_000, blocks: 15 },
            super::DtsTiming { sample_rate: 48_000, blocks: 17 },
            super::DtsTiming { sample_rate: 96_000, blocks: 32 },
            super::DtsTiming { sample_rate: 192_000, blocks: 64 },
        ] {
            assert!(p.frame(&frame, 0, timing, 0).is_err(), "unsupported {timing:?}");
        }
        assert_eq!(p.summary(), (0, 0));
        assert!(super::DtsTiming { sample_rate: 48_000, blocks: 16 }.supported());
    }

    #[test]
    fn pcmhd_finish_flushes_every_partial_group_with_zero_padding() {
        for count in 0..6usize {
            let mut p = super::Pcmhd::default();
            let frame = vec![7u8; 100];
            let mut emitted = Vec::new();
            for i in 0..count {
                if let Some(chunk) = p.frame(&frame, frame.len(), super::DtsTiming::SUPPORTED, i as i64 * 10_666_666).unwrap() {
                    emitted.push(chunk);
                }
            }
            if let Some(chunk) = p.finish() {
                emitted.push(chunk);
            }
            assert_eq!(emitted.len(), count.div_ceil(3), "EOF after {count} frames");
            for (n, (pts, chunk)) in emitted.iter().enumerate() {
                assert_eq!(*pts, n as i64 * super::FRAME_NS);
                assert_eq!(chunk.len(), super::PCMHD_CHUNK);
                let bursts = if count - n * 3 >= 3 { 3 } else { count - n * 3 };
                for i in 0..3 {
                    let b = &chunk[i * 32768..(i + 1) * 32768];
                    if i < bursts {
                        assert_eq!(&b[20..120], &frame[..]);
                    } else {
                        assert!(b.iter().all(|byte| *byte == 0), "unused burst {i} must be padding");
                    }
                }
            }
            assert!(p.finish().is_none(), "finish is idempotent");
        }
    }

    #[test]
    fn pcmhd_caps_handshake_is_generation_scoped_and_fails_closed() {
        let _g = globals();
        super::set_pcmhd(true);
        let session = super::nj_pcmhd_session_load();
        assert!(!super::pcmhd_wait_ready_for(std::time::Duration::ZERO), "no accepted CAPS means no feed");
        super::nj_pcmhd_sink_ready(session + 1);
        assert!(!super::PCMHD_SINK_READY.load(std::sync::atomic::Ordering::Acquire));
        super::nj_pcmhd_sink_ready(session);
        assert!(super::PCMHD_SINK_READY.load(std::sync::atomic::Ordering::Acquire));
        super::set_pcmhd(false);
        super::set_pcmhd(true);
        super::nj_pcmhd_sink_refused(session);
        assert!(super::pcmhd(), "stale callback must not disarm a later generation");
        assert!(!super::PCMHD_SINK_REFUSED.load(std::sync::atomic::Ordering::Acquire));
        super::set_pcmhd(false);
        super::set_pcmhd(true);
        let session = super::nj_pcmhd_session_load();
        super::nj_pcmhd_sink_refused(session);
        assert!(!super::pcmhd(), "current refusal disarms the feed");
        assert_eq!(super::nj_pcmhd_armed_load(), 0);
        super::set_pcmhd(false);
    }
}
