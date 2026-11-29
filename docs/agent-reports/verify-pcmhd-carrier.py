#!/usr/bin/env python3
"""Verify, without a television and without a rust/c toolchain, the facts the PCM-carrier
prototype in this tree rests on. Read-only. Prints PASS/FAIL per claim; exit 1 on any FAIL.

Two halves, both needed:
  * the SHIPPING/DONOR binaries still say what the design assumed
    (the report docs/agent-reports/es-carrier-webos25.md is the analysis);
  * THIS tree actually wires those facts together (the Rust decision, the feed, the C hook, the
    link export), so a later edit cannot leave, say, a 24576-byte chunk under an 8-channel Load.

Run: python3 docs/agent-reports/verify-pcmhd-carrier.py
Tree-only (when the local firmware corpus is absent):
     python3 docs/agent-reports/verify-pcmhd-carrier.py --tree-only
"""
import os
import re
import subprocess
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
LG = '/tmp/opencode/lg'

fails = []


def check(name, ok, detail=''):
    print(('PASS' if ok else 'FAIL'), name, detail)
    if not ok:
        fails.append(name)


def read(*parts):
    with open(os.path.join(ROOT, *parts), encoding='utf-8') as f:
        return f.read()


def imported(path):
    out = subprocess.check_output(['readelf', '--dyn-syms', '-W', path], text=True, errors='replace')
    return {line.split()[-1] for line in out.splitlines() if ' UND ' in line}


# ---------------------------------------------------------------- the arithmetic itself
CHUNK = 192000 * 8 * 2 * 32 // 1000
check('192k/8ch/16-bit 32 ms == 98304 B', CHUNK == 98304, f'{CHUNK}')
check('98304 == 3 x 32768-byte type IV bursts', 3 * 32768 == CHUNK)
check('the C1 chunk x HBR is the same size', 24576 * 4 == CHUNK)

# ---------------------------------------------------------------- firmware facts
def firmware_facts():
    libpf = os.path.join(LG, 'libpf.so')
    needed = ('libgstreamer-1.0.so.0', 'libgobject-2.0.so.0', 'libglib-2.0.so.0')
    d = subprocess.check_output(['readelf', '-d', '-W', libpf], text=True, errors='replace')
    for soname in needed:
        check(f'libpf NEEDED {soname}', soname in d)
    sym = imported(libpf)
    for name in (
        'gst_element_factory_make', 'gst_element_get_static_pad', 'gst_pad_add_probe',
        'gst_pad_remove_probe', 'gst_pad_send_event', 'gst_event_new_caps', 'gst_event_parse_caps',
        'gst_caps_from_string', 'gst_caps_get_structure', 'gst_structure_get_name',
        'gst_structure_get_int', 'gst_structure_get_string', 'gst_mini_object_unref',
        'gst_object_unref', 'g_object_set',
    ):
        check(f'libpf imports {name}', name in sym)


if '--tree-only' in sys.argv:
    print('SKIP firmware corpus checks (--tree-only)')
else:
    try:
        firmware_facts()
    except Exception as exc:
        check('firmware corpus available', False, str(exc))

# ---------------------------------------------------------------- this tree's wiring
carrier = read('rust-modules/src', 'player', 'es_carrier.rs')
engine = read('rust-modules/src', 'player', 'engine.rs')
feed = read('rust-modules/src', 'ff.rs')
hook = read('src', 'pcmhd_sink.c')
harness = read('ci', 'pcmhd-sink-test.c')
makefile = read('Makefile')
elfcheck = read('ci', 'check-elf.sh')

check('es_carrier declares PCMHD_CHUNK = 98304', 'pub(crate) const PCMHD_CHUNK: usize = 98304;' in carrier)
check('es_carrier gates the mode to webOS 25', 'const PCMHD_MEASURED_MAJOR: u32 = 25;' in carrier and 'major == PCMHD_MEASURED_MAJOR' in carrier)
check('es_carrier reads the dev trigger', 'nj_base::devtrig::flag("pcmhd")' in carrier)
# Diagnostic build: the force trigger bypasses ONLY the pure firmware-major gate; the caller's
# receiver, sample-rate and CAPS checks are unchanged. Checked as text because this is a tree-only
# verifier (no Rust toolchain or device in the static lane).
check('es_carrier has the app-scoped diagnostic force gate',
      'nj_base::devtrig::flag("pcmhd-force")' in carrier
      and 'fn pcmhd_firmware_allowed(major: u32, forced: bool)' in carrier
      and 'pcmhd_measured(major) || forced' in carrier)
check('es_carrier arms the C hook through atomic accessors', 'nj_pcmhd_armed_store(i32::from(on))' in carrier)
check('the mode starts OFF', 'static PCMHD: AtomicBool = AtomicBool::new(false);' in carrier)
check('the demuxer waits for accepted sink CAPS', 'fn pcmhd_wait_ready()' in carrier and 'PCMHD_SINK_READY' in carrier)
check('Pcmhd reuses the HBR burst (wide=true)', 'dtshd_burst(frame, core_len, true)' in carrier)
check('Pcmhd chunks three bursts at 32768', 'let period = BURST * HBR;' in carrier and 'i * period' in carrier)
check('Pcmhd timestamps on FRAME_NS', 'self.next_pts = Some(pts + FRAME_NS);' in carrier)
check('Pcmhd rejects unsupported timing', 'if !timing.supported()' in carrier)
check('Pcmhd flushes a partial EOF group', 'pub(crate) fn finish' in carrier)

# The gate values are now hoisted into locals (one read each) and reused by the diagnostic log,
# so this check follows the locals rather than the old inline call expressions.
check('engine requires dts + firmware + trigger + known 48k source',
      'let pcmhd = dts_iec' in engine
      and 'let pcmhd_firmware_ok =' in engine
      and 'crate::player::es_carrier::pcmhd_firmware_allowed(webos_major, pcmhd_force)' in engine
      and 'let pcmhd_requested = crate::player::es_carrier::pcmhd_requested();' in engine
      and 'let pcmhd_force = crate::player::es_carrier::pcmhd_force();' in engine
      and 'let sample_rate = crate::route::stream_asample_rate(ps);' in engine
      and 'sample_rate == 48_000' in engine)
check('engine logs every PCM carrier gate, armed or not',
      'PCM carrier gates:' in engine
      and 'PCM carrier NOT armed' in engine
      and 'caps.dts_passthrough' in engine
      and 'receiver_ready {dts_receiver_ready}' in engine
      and 'dts_iec {dts_iec}' in engine
      and 'sample rate {sample_rate}' in engine)
check('engine rolls arming back on every failed start', 'struct PcmhdStartGuard' in engine and 'if !self.committed' in engine)
check('engine disarms at teardown', 'crate::player::es_carrier::set_pcmhd(false);' in engine)
check('the 3 MB/s audio lane gets 4x its byte cap in this mode',
      'let audio_bytes = if crate::player::es_carrier::pcmhd() { AQ_AUDIO_BYTES * 4 } else { AQ_AUDIO_BYTES };' in engine)
check('engine widens the payload only under the mode and fails closed',
      'fn with_pcmhd_info(p: &str) -> Result<String' in engine
      and 'match with_pcmhd_info(&av)' in engine)
check('the widened declaration is 8-channel 48 kHz (libpf ceiling; clock-x4 => 192 kHz data)',
      '"channelMode":"8-channel"' in engine
      and '"sampleRate":48' in engine
      and '"sampleRate":192' not in engine
      and '"sampleRate": 48' in engine)

check('demuxer has its own PCMHD packer', 'crate::player::es_carrier::Pcmhd::default()' in feed)
check('demuxer validates container and core timing', 'rate != 48_000' in feed and 'dts_core_timing(&core)' in feed)
check('demuxer queues one primer chunk before waiting for accepted CAPS',
      'let mut pcmhd_primer_pending = pcmhd;' in feed
      and 'pcmhd_wait_ready()' in feed
      and 'primer queued (98304 B)' in feed
      and 'one primer chunk (98304 B) was already queued' in feed
      and 'no carrier bytes fed' not in feed)
opening = feed[feed.index('let pcmhd_requested'):feed.index('let mut pcmhd_packer')]
push_at = feed.index('aq_push_gated(', feed.index('pcmhd_au.iter()'))
wait_at = feed.index('pcmhd_wait_ready()', push_at)
check('the wait is after a successful primer push, not in the opening validation block',
      'pcmhd_wait_ready()' not in opening
      and '!dts_iec || rate != 48_000' in opening
      and push_at < wait_at
      and 'if pushed != 0' in feed[push_at:wait_at]
      and 'if pcmhd && pcmhd_primer_pending' in feed[push_at:wait_at + 400]
      and 'pcmhd_primer_pending = false;' in feed[push_at:wait_at + 400])
check('demuxer feeds the chunk, not a silent E-AC3', 'pcmhd_au = Some(au);' in feed)
check('demuxer flushes partial EOF audio', 'pcmhd_packer.finish()' in feed)
check('demuxer resets the packer on seek', 'pcmhd_packer.reset();' in feed)
check('demuxer keeps the core extraction off in PCMHD', '&& !pcmhd {' in feed)

cap_keys = [
    'format=(string)S16LE', 'layout=(string)interleaved', 'rate=(int)192000',
    'channels=(int)8', 'channel-mask=(bitmask)0xc3f', 'acmod=(uint)0',
    'es=(boolean)true', 'codec-str=(string)mat', 'clock-x4=(boolean)true',
    'data-rate=(int)192000', 'data-channels=(int)8', 'data-bps=(int)16',
]
for key in cap_keys:
    check(f'hook caps carry {key}', key in hook)
check('hook never invents a DTS codec label', 'codec-str=(string)dts' not in hook)
check('sink accepts 44100/48000/192000 PCM but refuses other rates',
      'rate == 44100 || rate == 48000 || rate == 192000' in hook
      and '44100/48000/192000' in hook)
check('harness covers peer injection, no DROP and the sink states',
      'test_audioresample_caps_via_peer' in harness
      and 'static GstPad *fake_get_peer(GstPad *pad)' in harness
      and 'audio_queue_pad' in harness
      and 'resample_factory' in harness
      and 'test_sink_refuses_non_carrier_without_sending_an_event' in harness
      and 'assert(invoke_resample_event("GstEventCaps", &st) == PCMHD_PROBE_OK)' in harness)
check('audioresample CAPS goes to the peer; the sink CAPS is delivered by a deferred thread',
      'static void *deferred_caps_thread(void *arg)' in hook
      and 'pthread_create(&th, 0, deferred_caps_thread, d)' in hook
      and 'int ok = s.send_event(d->pad, event);' in hook
      and 's.object_ref(pad);' in hook
      and 'deferred carrier caps sent rate=%d ok=%d' in hook
      and 'SYM(get_peer, "gst_pad_get_peer")' in hook
      and 'SYM(copy_event, "gst_event_copy")' in hook
      and 'gst_pad_push_event' not in hook
      and 'GstPad *peer = s.get_peer(pad);' in hook
      and 'int ok = s.send_event(peer, sent);' in hook
      and 's.object_unref(peer)' in hook
      and 'audioresample caps via peer rate=%d ok=%d' in hook)
check('stream-start and segment copies are forwarded to the peer before data flow',
      'static void forward_sticky_to_peer(GstPad *pad, GstEvent *event, uint64_t session,' in hook
      and 'GstEvent *copy = s.copy_event(event);' in hook
      and 's.event_has_name(event, "GstEventStreamStart")' in hook
      and 's.event_has_name(event, "GstEventSegment")' in hook
      and 'forwarded %s to audioresample peer ok=%d' in hook
      and 'GstEvent *direct = s.copy_event(event);' in hook
      and 'int direct_ok = s.send_event(renderer, direct);' in hook
      and 'renderer_pad_ref(session)' in hook
      and 'forwarded %s to renderer ok=%d' in hook
      and 'static GstEvent *fake_event_copy(const GstEvent *event)' in harness
      and 'install_sink_and_resample_for_test' in harness
      and 'send_to_peer_calls' in harness
      and 'send_to_probe_calls' in harness
      and 'forwarded stream-start to audioresample peer ok=1' in harness
      and 'forwarded stream-start to renderer ok=1' in harness
      and 'forwarded segment to audioresample peer ok=0' in harness
      and 'forwarded segment to renderer ok=0' in harness)
check('carrier rewrite keeps the negotiated rate and sets the data clock separately',
      'static void carrier_caps_text(int rate, uint64_t mask, char *out, size_t size)' in hook
      and 'rate=(int)%d' in hook
      and 'data-rate=(int)192000' in hook
      and 'clock-x4=(boolean)true' in hook
      and 'es=(boolean)true' in hook
      and 'codec-str=(string)mat' in hook
      and 'carrier_caps_override(text, sizeof(text))' in hook)
for const, value in (('PCMHD_EVENT_PROBE_MASK', '0x140u'),
                     ('PCMHD_PROBE_OK', '0'), ('PCMHD_PROBE_DROP', '1')):
    check(f'hook constant {const} = {value}', re.search(rf'#define {const} {re.escape(value)}\b', hook) is not None)
check('hook uses public event/probe accessors, no GType ABI',
      'gst_pad_probe_info_get_event' in hook
      and 'SYM(event_has_name, "gst_event_has_name")' in hook
      and 'SYM(event_get_structure, "gst_event_get_structure")' in hook
      and 'dlsym(gobj, "g_type_name")' not in hook
      and 'typedef unsigned long GType;' not in hook
      and '*(GType *)event' not in hook
      and 'dlsym(gst, "gst_event_get_type")' not in hook
      and 'dlsym(gst, "gst_event_type_get_name")' not in hook)
check('hook has no donor event/probe offsets', 'PCMHD_EVENT_TYPE_OFFSET' not in hook and 'PCMHD_PROBE_INFO_DATA_OFFSET' not in hook)
check('hook validates es=false and incomplete carrier caps', 'structure_get_boolean' in hook and 'carrier_fields_match' in hook)
check('hook preserves original CAPS on send refusal', 'if (!ok)' in hook and 'return PCMHD_PROBE_OK' in hook)
check('hook balances pad refs and disarms', 's.object_ref(pad)' in hook and 'void nj_pcmhd_disarm(void)' in hook)
check('remove_probe has the public void ABI', 'typedef void (*remove_probe_fn)' in hook)
check('hook sets and verifies pcm-multi-ch through exported GObject functions',
      'dlsym(gobj, "g_object_set")' in hook and 'dlsym(gobj, "g_object_get")' in hook
      and 'return value == 1;' in hook)
check('hook resolves gst_pad_get_parent with a gst_object_get_parent fallback',
      'get_parent_fn get_parent;' in hook
      and 'dlsym(gst, "gst_pad_get_parent")' in hook
      and 'dlsym(gst, "gst_object_get_parent")' in hook)
check('pcm-multi-ch is set/verified on CAPS, never at element creation',
      'verify_multi_ch_on_caps_locked(pad, session)' in hook
      and hook.index('verify_multi_ch_on_caps_locked(pad, session)') < hook.index('state = is_our_pcm(caps);')
      and 'audiosink found: probe %lu on sink pad=%p"' in hook
      and 'pcm-multi-ch set/get verified' not in hook
      and 'pcm-multi-ch verified on CAPS' in hook
      and 'pcm-multi-ch not true on CAPS' in hook)
check('hook does not resolve non-exported GLib class macros',
      'g_type_instance_get_class' not in hook and 'g_object_class_find_property' not in hook)
check('hook is inert without the armed flag', '!nj_pcmhd_armed_load()' in hook)

# Diagnostic build (2026-11-28 callsite analysis): both factory callsites, a log channel that
# cannot disappear with a failed fopen(), and process-lifetime counters in the Rust refusal line.
check('hook interposes both factory callsites',
      'gst_element_factory_create' in hook
      and 'dlsym(gst, "gst_element_factory_create")' in hook
      and 'gst_object_get_name' in hook
      and 'dlsym(glib, "g_free")' in hook
      and hook.count('install_locked(element, session);') >= 2)
check('hook logs every factory call armed or not, once per factory/session',
      'HOOK %s factory=%s armed=%d session=%llu' in hook
      and 'PCMHD_HOOK_LOG_SLOTS' in hook and 'log_factory_call_locked' in hook)
check('nested create from the real make is forwarded without diagnostics',
      'static __thread int in_real_make;' in hook
      and 'if (in_real_make)' in hook
      and 'int previous = in_real_make;' in hook)
check('hook diagnostics use the Rust event-log export, not only /tmp',
      'extern void nj_pcmhd_hooks_log(const char *message);' in hook
      and 'nj_pcmhd_hooks_log(line);' in hook)
check('Rust exports the event-log sink and counts factory entries',
      'pub unsafe extern "C" fn nj_pcmhd_hooks_log' in carrier
      and 'crate::player::log(&format!("pcmhd-sink: {line}"));' in carrier
      and 'pub(crate) fn pcmhd_factory_call_counts' in carrier
      and 'nj_pcmhd_make_calls()' in carrier and 'nj_pcmhd_create_calls()' in carrier)
check('C publishes atomic make/create entry counters',
      '_Atomic uint64_t make_calls_total' in hook
      and '_Atomic uint64_t create_calls_total' in hook
      and 'uint64_t nj_pcmhd_make_calls(void)' in hook
      and 'uint64_t nj_pcmhd_create_calls(void)' in hook)
check('refusal line reports hook_calls and create_calls',
      'hook_calls={hook_calls} create_calls={create_calls}' in feed
      and 'pcmhd_factory_call_counts()' in feed)

# CAPS-diagnostic follow-up: every probe event is logged (bounded) and counted, and the handshake
# timeout is a clamped dev trigger. None of this relaxes the fail-closed handshake.
check('probe logs event type, structure name and pad with a bounded per-session cap',
      '#define PCMHD_EVENT_LOG_CAP 64' in hook
      and 'EVENT session=%llu pad=%s type=%s st=%s t=%llums' in hook
      and 'EVENT session=%llu suppressed after %u events' in hook
      and 'log_probe_event_locked(session, pad, label, st)' in hook
      and 's.event_get_structure(event)' in hook
      and 's.structure_get_name(structure)' in hook
      and 's.object_get_name(pad)' in hook
      and 'free_name_locked(pad_name)' in hook
      and 'SYM(object_get_name, "gst_object_get_name")' in hook)
check('pad names are released through optional public g_free, never a guessed allocator',
      'dlsym(glib, "g_free")' in hook
      and 'static void free_name_locked(char *name)' in hook
      and 'static void free_name_locked(char *name);' in hook)
expected_structure_names = {
    'GstEventCaps': 'caps', 'GstEventStreamStart': 'stream-start',
    'GstEventSegment': 'segment', 'GstEventFlushStop': 'flush-stop',
    'GstEventFlushStart': 'flush-start', 'GstEventEos': 'eos', 'GstEventTag': 'tag',
    'GstEventLatency': 'latency', 'GstEventGap': 'gap', 'GstEventQOS': 'qos',
    'GstEventSeek': 'seek', 'GstEventStep': 'step', 'GstEventProtection': 'protection',
    'GstEventStreamCollection': 'stream-collection', 'GstEventBufferSize': 'buffersize',
    'GstEventSegmentDone': 'segment-done', 'GstEventSelectStreams': 'select-streams',
    'GstEventStreamGroupDone': 'stream-group-done', 'GstEventTocCurrent': 'toc',
    'GstEventTocGlobal': 'toc', 'GstEventTocSelect': 'toc',
    'GstEventInstantRateChange': 'instant-rate-change',
    'GstEventInstantRateSyncTime': 'instant-rate-sync-time',
}
missing = [name for name in expected_structure_names
           if f's.event_has_name(event, "{name}")' not in hook]
check('known event structure names are classified by gst_event_has_name; "other" is the fallback',
      not missing and 'return "other";' in hook and 'UPPERCASE "GstEventQOS"' in hook,
      f'{len(expected_structure_names)} names, missing: {missing}')
check('lowercase type names remain a compatibility fallback',
      all(f's.event_has_name(event, "{low}")' in hook
          for low in ('caps', 'stream-start', 'segment', 'flush-stop', 'flush-start', 'eos', 'tag', 'qos')))
check('GStreamer 1.24 tag and stream-collection structure spellings are accepted',
      's.event_has_name(event, "GstTagList-stream")' in hook
      and 's.event_has_name(event, "stream-collection")' in hook
      and '"GstTagList-stream", "tag"' in harness
      and '"stream-collection", "stream-collection"' in harness)
check('no GType ABI and no struct offsets are used for classification',
      all(banned not in hook for banned in (
          'g_type_name', 'typedef unsigned long GType', '*(GType *)event',
          'gst_pad_probe_info_type', 'G_TYPE_INSTANCE', 'GstEventImpl', '->type', '->data'))
      and 'class-style spelling' in hook and 'NO structure' in hook)
check('CAPS logs the pre-set property value and the renderer parent name once per session',
      'session=%llu pcm-multi-ch before=%d' in hook
      and 'session=%llu caps parent=%s' in hook
      and 'static _Atomic unsigned told_parent' in hook
      and 'atomic_store_explicit(&told_parent, 0, memory_order_relaxed)' in hook
      and 'free_name_locked(parent_name)' in hook
      and 'session=1 pcm-multi-ch before=0' in harness
      and 'session=1 pcm-multi-ch before=1' in harness
      and 'count_needles(hook_log_blob, "caps parent=") == 1' in harness)
check('harness exercises structure names, st= lines, vendor names and no-structure events',
      'test_structure_name_classification_and_log' in harness
      and 'EVENT session=1 pad=sink type=caps st=GstEventCaps' in harness
      and 'GstEventLgPrivateVendorSpecificEvent' in harness
      and '"pad=sink type=other st=? t="' in harness
      and 'struct GstEvent {\n  GstStructure *structure;' in harness)
check('audio appsrc gets 48 kHz/8ch caps at creation from both factories, video untouched',
      '#define PCMHD_APPSRC_CAPS' in hook
      and 'static void set_audio_appsrc_caps_locked(GstElement *element, uint64_t session)' in hook
      and 'strcmp(name, "audio-app-es")' in hook
      and 's.g_object_set(element, "caps", caps, 0)' in hook
      and 'audio-app-es caps set: S16LE 48000 8ch' in hook
      and 'static _Atomic unsigned told_appsrc_caps;' in hook
      and hook.count('set_audio_appsrc_caps_locked(element, session);') == 2
      and 'test_audio_appsrc_caps_property' in harness
      and 'video_appsrc.caps == 0' in harness)
check('synthetic segment precedes carrier CAPS on both the streaming and deferred paths',
      'SYM(segment_init, "gst_segment_init")' in hook
      and 'SYM(new_segment, "gst_event_new_segment")' in hook
      and 'static int send_synthetic_segment(GstPad *pad, uint64_t session, int rate)' in hook
      and '_Alignas(8) unsigned char storage[PCMHD_SEGMENT_STORAGE_BYTES]' in hook
      and 'static pthread_mutex_t synthetic_lock' in hook
      and 'static GstPad *src_probe_pad_ref(uint64_t session)' in hook
      and 'static GstPad *renderer_pad_ref(uint64_t session)' in hook
      and 'renderer_pad_ref(session)' in hook
      and 's.mini_object_unref(to_peer)' in hook
      and 'src_probe_pad_ref(d->session)' in hook
      and 'send_synthetic_segment(src, d->session, d->rate)' in hook
      and 'deferred carrier: synthetic segment not delivered' in hook
      and 'synthetic segment not delivered; carrier CAPS not sent' in hook
      and hook.index('send_synthetic_segment(pad, session, rate)')
          < hook.index('s.caps_from_string(text)', hook.index('if (!send_synthetic_segment'))
      and 'synthetic segment sent to peer/renderer ok=%d/%d' in hook
      and 'test_deferred_caps_path_synthesizes_segment' in harness
      and 'test_ready_requires_stream_start' in harness)
check('ready requires five facts including stream-start after probe neutralization',
      'atomic_store_explicit(&sink_stream_start_seen, 1, memory_order_relaxed)' in hook
      and 'atomic_load_explicit(&sink_stream_start_seen, memory_order_relaxed)' in hook
      and 'maybe_signal_ready(session);' in hook[
          hook.index('if (label && !strcmp(label, "stream-start"))'):
          hook.index('/* A segment at the renderer')]
      and 'atomic_store_explicit(&sink_segment_seen, 1, memory_order_relaxed)' in hook
      and 'atomic_store_explicit(&carrier_caps_seen, 1, memory_order_relaxed)' in hook
      and 'stream-start/segment/carrier CAPS ready; feed may start' in hook
      and 'told_ready_on_segment' not in hook
      and 'test_ready_requires_stream_start' in harness)
check('libpf renderer probe is replaced by a valid no-op probe, never a zero id',
      'unsigned long gst_pad_add_probe(GstPad *pad, unsigned int type,' in hook
      and 'static int libpf_noop_probe_cb(GstPad *pad, void *info, void *user)' in hook
      and 'static add_probe_fn resolve_hook_add_probe_locked(void)' in hook
      and 's.add_probe = resolve_hook_add_probe_locked();' in hook
      and 'static add_probe_fn resolve_real_add_probe_locked(void)' in hook
      and 'add_probe_fn forward_add_probe;' in hook
      and 's.forward_add_probe = resolve_real_add_probe_locked();' in hook
      and '(void *)fn == (void *)&gst_pad_add_probe' in hook
      and 'static pthread_mutex_t sym_lock' in hook
      and 'real(pad, type, libpf_noop_probe_cb, user_data, destroy_data)' in hook
      and 'callback=%p replacement id=%lu' in hook
      and 'ready requires probeclean' in hook
      and 'return real(pad, type, callback, user_data, destroy_data);' in hook
      and 'pad == current_pad && type == 0x40' in hook
      and '-Wl,--export-dynamic-symbol=gst_pad_add_probe' in makefile
      and 'sink_pad->ext_user == &user_marker' in harness
      and 'ext_callback' in harness)
check('probeclean trigger gates every private GstPad/GHook offset read',
      '"/tmp/com.sostk.nativejelly.debug/nativejelly-pcmhd-probeclean"' in hook
      and '"/tmp/nativejelly-pcmhd-probeclean"' in hook
      and 'static int (*probeclean_trigger_check)(void) = probeclean_trigger_file;' in hook
      and 'static int neutralize_renderer_probes(GstPad *pad, uint64_t session)' in hook
      and 'int outcome = renderer_probe_neutralize(pad, session);' in hook
      and 'if (outcome < 0)' in hook
      and 'static pthread_mutex_t probeclean_trigger_lock' in hook
      and 'atomic_store_explicit(&probeclean_trigger_checked_session, session' in hook
      and 'test_probeclean_trigger_absent_never_neutralizes' in harness
      and 'test_probeclean_retries_until_foreign_probe_appears' in harness
      and 'test_probeclean_layout_failure_fails_closed' in harness
      and 'fake_probeclean_trigger' in harness)
check('probeclean uses the TV 1.24.0.0 DWARF layout with runtime validation',
      re.search(r'#define PCMHD_PAD_OFF_PROBES 104u\b', hook) is not None
      and 'const unsigned char *list = pad_bytes + PCMHD_PAD_OFF_PROBES' in hook
      and 'probeclean_ptr(pad_bytes + PCMHD_PAD_OFF_PROBES)' not in hook
      and re.search(r'#define PCMHD_PAD_OFF_NUM_PROBES 272u\b', hook) is not None
      and re.search(r'#define PCMHD_HOOK_OFF_HOOK_ID 16u\b', hook) is not None
      and re.search(r'#define PCMHD_HOOK_OFF_FLAGS 20u\b', hook) is not None
      and re.search(r'#define PCMHD_HOOK_OFF_FUNC 24u\b', hook) is not None
      and 'num_probes < 1u' in hook
      and 'hook_size < PCMHD_HOOK_SIZE_MIN' in hook
      and 'probe list cycle' in hook
      and '(flags & PCMHD_HOOK_FLAG_ACTIVE)' in hook
      and 'dladdr((void *)func, &info)' in hook)
check('a missing foreign probe is a retry, not a refusal; invalid layout still fails closed',
      hook.index('s.remove_probe(pad, candidates[i].id);')
      > hook.index('while (hook) {')
      and 'removed renderer event probe id=%lu module=%s' in hook
      and 'probeclean layout invalid: %s' in hook
      and 'no external downstream renderer probe yet; retry on next event' in hook
      and 'atomic_store_explicit(&renderer_probe_absent_seen, 1, memory_order_relaxed)' in hook
      and 'refuse_carrier(session, "no external downstream renderer probe' not in hook
      and 'atomic_load_explicit(&renderer_probe_absent_seen, memory_order_relaxed)' in hook)
check('an early stream-start counts when no foreign probe existed at that event',
      '|| atomic_load_explicit(&renderer_probe_absent_seen, memory_order_relaxed)' in hook
      and 'neutralize_calls == 2' in harness
      and 'sink_stream_start_seen, memory_order_relaxed) == 1' in harness)
check('probe counts total/caps/stream-start/flush events',
      'static _Atomic uint64_t events_total' in hook
      and 'static _Atomic uint64_t events_caps' in hook
      and 'static _Atomic uint64_t events_stream_start' in hook
      and 'static _Atomic uint64_t events_flush' in hook
      and 'void nj_pcmhd_event_counts(' in hook)
check('Rust reads event counts and reports them on refusal',
      'pub(crate) fn pcmhd_event_counts' in carrier
      and 'pcmhd_event_counts()' in feed
      and 'events={events} caps={caps} start={start} flush={flush}' in feed)
check('probe install/removal timing is logged',
      'probe installed at %llums' in hook and 'probe removed after %llu ms' in hook)
check('pcmhd-timeout trigger is clamped 1..60 with a 10 s default',
      'nj_base::devtrig::read("pcmhd-timeout")' in carrier
      and 'fn pcmhd_timeout_from(raw: Option<String>) -> u64' in carrier
      and 'secs.clamp(1, 60)' in carrier
      and 'waiting for sink CAPS timeout={secs}s' in carrier
      and 'sink CAPS wait timed out after {secs}s' in carrier)

check('Makefile exports both factory hooks only with devtriggers',
      'PCMHD_HOOK ?=' in makefile
      and '$(if $(filter 1,$(PCMHD_HOOK)),-Wl,--export-dynamic-symbol=gst_element_factory_make)' not in makefile
      and 'ifneq ($(filter 1,$(PCMHD_HOOK)),)' in makefile
      and 'SMP_INTERPOSER_LDFLAG += -Wl,--export-dynamic-symbol=gst_element_factory_make' in makefile
      and 'SMP_INTERPOSER_LDFLAG += -Wl,--export-dynamic-symbol=gst_element_factory_create' in makefile)
check('check-elf is feature-aware for both hooks',
      'PCMHD_HOOK="${PCMHD_HOOK:-0}"' in elfcheck
      and 'non-devtriggers build must not define/import' in elfcheck
      and 'check_pcmhd_export gst_element_factory_create' in elfcheck)

print()
print('FAILURES:', len(fails))
for f in fails:
    print(' -', f)
sys.exit(1 if fails else 0)
