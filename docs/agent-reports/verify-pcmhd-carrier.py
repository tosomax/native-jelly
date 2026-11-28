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
check('the widened declaration is 8-channel 192 kHz',
      '"channelMode":"8-channel"' in engine and '"sampleRate":192' in engine)

check('demuxer has its own PCMHD packer', 'crate::player::es_carrier::Pcmhd::default()' in feed)
check('demuxer validates container and core timing', 'rate != 48_000' in feed and 'dts_core_timing(&core)' in feed)
check('demuxer waits for accepted CAPS before feed', 'pcmhd_wait_ready()' in feed)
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
check('hook balances pad refs and disarms', 's.object_ref(pad)' not in hook and 'void nj_pcmhd_disarm(void)' in hook)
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
      and 'audiosink found: probe %lu on sink pad"' in hook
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
check('appsrc src probe injects through the peer with mask 0x40 and a recursion guard',
      'SYM(get_peer, "gst_pad_get_peer")' in hook
      and 'SYM(send_event, "gst_pad_send_event")' in hook
      and 'push_event' not in hook
      and 'gst_pad_push_event' not in hook
      and '#define PCMHD_SRC_PROBE_MASK 0x40u' in hook
      and 'static __thread int in_src_rewrite;' in hook
      and 's.add_probe(pad, PCMHD_SRC_PROBE_MASK, on_src_event,' in hook
      and 'static int on_src_event(GstPad *pad, void *info, void *user)' in hook
      and hook.count('install_src_probe_locked(element, session);') >= 2)
check('multiple appsrc pads keep separate probes, named in the log, and disarm clears all',
      '#define PCMHD_SRC_PROBES_MAX 4' in hook
      and 'static struct src_probe src_probes[PCMHD_SRC_PROBES_MAX];' in hook
      and 'if (src_probes[i].pad == pad)' in hook
      and 'src_probes_count >= PCMHD_SRC_PROBES_MAX' in hook
      and 'appsrc source probe table full' in hook
      and 'appsrc %s found: probe %lu on src pad' in hook
      and 's.object_get_name ? s.object_get_name(element) : 0' in hook
      and 'unsigned removed = src_probes_count;' in hook
      and 'test_two_appsrc_probes_are_kept' in harness
      and '"audio-app-es", "video-app-es"' in harness
      and 'assert(src_probes_count == PCMHD_SRC_PROBES_MAX)' in harness)
check('appsrc injects 192000/8ch into the peer, sets the appsrc caps property and releases the peer',
      all(needle in hook for needle in (
          'if (in_src_rewrite)', 'in_src_rewrite = 1;', 'in_src_rewrite = 0;',
          'GstPad *peer = s.get_peer(pad);', 'int ok = s.send_event(peer, sent);',
          's.object_unref(peer)', 's.g_object_set(src_element, "caps", replacement, 0);',
          'return PCMHD_PROBE_OK;',
          's.event_has_name(event, "GstEventCaps")', 'strcmp(st_name, "audio/x-raw")',
          'strcmp(format, "S16LE")', 'strcmp(layout, "interleaved")',
          'channels != 8', 'rate == 192000', 'channel-mask=(bitmask)0x%llx',
          's.caps_from_string(text)', 's.mini_object_unref(replacement)',
          'appsrc peer unavailable; original preserved',
          'appsrc caps via peer rate=%d->192000 channels=8 ok=%d'))
      and 'appsrc caps rewrite refused' not in hook)
check('harness covers peer injection, peer NULL, untouched caps, both factories and disarm',
      'test_appsrc_caps_rewrite' in harness
      and 'static GstPad *fake_get_peer(GstPad *pad)' in harness
      and 'assert(invoke_src_event(src_probes[0].pad, "GstEventCaps", &st) == PCMHD_PROBE_OK)' in harness
      and 'assert(send_calls == 0 && get_peer_calls == 0)' in harness
      and 'audio_queue_pad.named.refs == 0' in harness
      and 'gst_element_factory_create(&appsrc_factory, 0)' in harness
      and 'assert(src_probes_count == 0 && appsrc_element.pad.probes == 0)' in harness)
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
