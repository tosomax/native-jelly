/* The webOS 25 PCM-carrier hook for rust-modules/src/player/es_carrier.rs -- DIAGNOSTIC ONLY.
 *
 * The Load declares PCM S16LE 192 kHz 8 ch while the demuxer feeds IEC 61937 carrier bytes. This
 * hook replaces the audiosink's CAPS event with the bitstream fields recovered from the donor sink:
 *
 *   es=true, clock-x4=true, codec-str="mat", data-rate=192000, data-channels=8, data-bps=16,
 *   acmod=0, channel-mask=0xc3f, plus the sink property `pcm-multi-ch=true`.
 *
 * SAFETY CONTRACT
 *   - Built/exported only with the Rust `devtriggers` feature (see Makefile).
 *   - Disarmed calls resolve only the real factory function and forward it. No probe symbol is
 *     required, so an unrelated GStreamer pipeline cannot be broken by this diagnostic.
 *   - Event/probe access uses public GStreamer functions; `pcm-multi-ch` is set/verified on the
 *     CAPS event (after the renderer is open) through exported GObject set/get functions, not donor
 *     struct offsets or non-exported GLib macros.
 *   - Rust does not feed a carrier chunk until this probe reports accepted carrier CAPS. Missing
 *     interposition, unexpected caps, a missing property, or a rejected replacement all fail closed.
 *   - Both factory wrappers forward unconditionally; arming only adds the probe installation.
 *
 * The carrier CAPS replacement is sent from the audioresample src pad to its downstream PEER: a
 * libpf probe on that pad drops events pushed there, and sending into the sink pad from its own
 * probe re-enters that probe and aborts the app. The original CAPS always passes through (OK), so
 * libpf sees the state it expects. A successful peer send does NOT prove how LG's sink parsed it;
 * that final step remains device-only evidence.
 *
 * Log: the event log through `nj_pcmhd_hooks_log()` (Rust) is the primary channel — the file at
 * /tmp/nativejelly-pcmhd-sink.log is only a secondary copy. A failed fopen() can no longer hide
 * whether an interposer was reached.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

/* Rust owns the atomics and the arming generation; C never shares a Rust static's object type. */
extern int nj_pcmhd_armed_load(void);
extern void nj_pcmhd_armed_store(int value);
extern uint64_t nj_pcmhd_session_load(void);
extern void nj_pcmhd_sink_ready(uint64_t session);
extern void nj_pcmhd_sink_refused(uint64_t session);
/* Rust export in rust-modules/src/player/es_carrier.rs: nj_base::eventlog::log, the channel the
 * television is already known to write. The host harness provides an equivalent stub. */
extern void nj_pcmhd_hooks_log(const char *message);

#define PCMHD_LOG "/tmp/nativejelly-pcmhd-sink.log"
#define PCMHD_LOG_LINE_MAX 640
#define PCMHD_CAPS \
  "audio/x-raw, format=(string)S16LE, layout=(string)interleaved, rate=(int)192000, " \
  "channels=(int)8, channel-mask=(bitmask)0xc3f, acmod=(uint)0, es=(boolean)true, " \
  "codec-str=(string)mat, clock-x4=(boolean)true, data-rate=(int)192000, " \
  "data-channels=(int)8, data-bps=(int)16"
/* libpf declares PCM 48 kHz/8ch in the Load but never configures the appsrc caps: the caps query
 * on audio-app-es:src returns 0 and the primer buffer is discarded. Set the element property at
 * creation so appsrc emits a normal CAPS event. Never touch video-app-es or other appsrc elements. */
#define PCMHD_APPSRC_CAPS \
  "audio/x-raw, format=(string)S16LE, layout=(string)interleaved, rate=(int)48000, " \
  "channels=(int)8, channel-mask=(bitmask)0xc3f"
/* Public GstPadProbeType EVENT_DOWNSTREAM|EVENT_FLUSH and GstPadProbeReturn OK/DROP. */
#define PCMHD_EVENT_PROBE_MASK 0x140u
/* The audioresample src pad sees downstream events only; no FLUSH bit is needed. */
#define PCMHD_SRC_PROBE_MASK 0x40u
/* Several audioresample elements may exist; keep one probe per src pad. */
#define PCMHD_SRC_PROBES_MAX 4
#define PCMHD_PROBE_OK 0
#define PCMHD_PROBE_DROP 1

/* App-scoped renderer cleanup: the TRIGGER is checked once, the probe LIST is retried until a
 * foreign probe is removed. WITHOUT either trigger file NO private offset is read:
 * a TV run showed the add_probe wrapper called only once during dvbin (pad=NULL, type=0x72), so the
 * interposer cannot be the path that installs the probe dropping stream-start/segment/CAPS on
 * lgaudiorender0:sink. The probe list must therefore be enumerated on the pad itself. */
#define PCMHD_PROBECLEAN_PRIMARY \
  "/tmp/com.sostk.nativejelly.debug/nativejelly-pcmhd-probeclean"
#define PCMHD_PROBECLEAN_FALLBACK "/tmp/nativejelly-pcmhd-probeclean"

/* GHook/GstPad layout from the REAL DWARF of libgstreamer 1.24.0.0 on the television (32-bit ARM).
 * These offsets are NOT portable and are never used unless the trigger above is present. Every
 * read is gated by the runtime validation in neutralize_renderer_probes(). */
#define PCMHD_PAD_OFF_PROBES 104u         /* GstPad.probes: embedded GHookList */
#define PCMHD_PAD_OFF_NUM_PROBES 272u     /* GstPad.num_probes: guint */
#define PCMHD_HOOK_LIST_OFF_HOOK_SIZE 4u  /* GHookList.hook_size: guint16 */
#define PCMHD_HOOK_LIST_OFF_IS_SETUP 6u   /* GHookList.is_setup: guint8 */
#define PCMHD_HOOK_LIST_OFF_HOOKS 8u      /* GHookList.hooks: GHook* */
#define PCMHD_HOOK_OFF_NEXT 4u            /* GHook.next: GHook* */
#define PCMHD_HOOK_OFF_HOOK_ID 16u        /* GHook.hook_id: gulong (32-bit on target) */
#define PCMHD_HOOK_OFF_FLAGS 20u          /* GHook.flags: guint */
#define PCMHD_HOOK_OFF_FUNC 24u           /* GHook.func: GHookFunc */
#define PCMHD_HOOK_FLAG_ACTIVE 1u         /* G_HOOK_FLAG_ACTIVE */
#define PCMHD_HOOK_FLAG_USER_SHIFT 4u     /* G_HOOK_FLAG_USER_SHIFT; mask = flags >> 4 */
#define PCMHD_MAX_PROBES 64u
#define PCMHD_HOOK_SIZE_MIN 32u
#define PCMHD_HOOK_SIZE_MAX 512u
#define PCMHD_PROBECLEAN_MODULE_MAX 64u

typedef struct GstElement GstElement;
typedef struct GstElementFactory GstElementFactory;
typedef struct GstPad GstPad;
typedef struct GstEvent GstEvent;
typedef struct GstCaps GstCaps;
typedef struct GstStructure GstStructure;
typedef struct GstPadProbeInfo GstPadProbeInfo;

GstElement *gst_element_factory_make(const char *factory, const char *name);
GstElement *gst_element_factory_create(GstElementFactory *factory, const char *name);

typedef GstElement *(*make_fn)(const char *, const char *);
typedef GstElement *(*create_fn)(GstElementFactory *, const char *);
/* GstElementFactory is a GstObject. GST_OBJECT_NAME()/GST_PLUGIN_FEATURE_NAME() are macros; the
 * exported accessor below is the one that works through dlsym (verified in libgstreamer-1.0). */
typedef char *(*object_get_name_fn)(void *);
typedef void (*g_free_fn)(void *);
typedef GstPad *(*get_pad_fn)(GstElement *, const char *);
/* gst_pad_get_parent (a macro in GStreamer 1.x) and gst_object_get_parent share this ABI. */
typedef GstElement *(*get_parent_fn)(void *);
typedef unsigned long (*add_probe_fn)(GstPad *, unsigned int, int (*)(GstPad *, void *, void *), void *, void (*)(void *));
typedef void (*remove_probe_fn)(GstPad *, unsigned long);
typedef int (*send_event_fn)(GstPad *, GstEvent *);
/* libpf has a probe on audioresample0:src that drops CAPS. Sending to the PEER (a sink pad)
 * bypasses that probe and reaches the normal chain. */
typedef GstPad *(*pad_get_peer_fn)(GstPad *);
/* Sticky events must be COPIED: gst_pad_send_event consumes the event it is given. */
typedef GstEvent *(*event_copy_fn)(const GstEvent *);
/* gst_segment_init takes a GstFormat (GST_FORMAT_TIME == 3 in the public enum). The public ABI
 * initializes start/position and rate without ever touching a private GstSegment field by hand. */
typedef struct GstSegment GstSegment;
typedef void (*segment_init_fn)(GstSegment *, unsigned int);
typedef GstEvent *(*event_new_segment_fn)(const GstSegment *);
typedef GstEvent *(*event_new_caps_fn)(GstCaps *);
typedef void (*event_parse_caps_fn)(GstEvent *, GstCaps **);
typedef GstEvent *(*probe_info_get_event_fn)(GstPadProbeInfo *);
/* gst_event_get_type() is the GType class function in GStreamer 1.x, NOT the event type accessor.
 * gst_event_has_name() compares the EVENT STRUCTURE name: on GStreamer 1.28.9 that name is the
 * class-style spelling ("GstEventCaps"), not the lowercase type name ("caps"). */
typedef int (*event_has_name_fn)(const GstEvent *, const char *);
typedef const GstStructure *(*event_get_structure_fn)(GstEvent *);
typedef GstCaps *(*caps_from_string_fn)(const char *);
typedef GstStructure *(*caps_get_structure_fn)(const GstCaps *, unsigned int);
typedef const char *(*structure_get_name_fn)(const GstStructure *);
typedef int (*structure_get_int_fn)(const GstStructure *, const char *, int *);
typedef int (*structure_get_uint_fn)(const GstStructure *, const char *, unsigned int *);
typedef int (*structure_get_uint64_fn)(const GstStructure *, const char *, uint64_t *);
typedef const char *(*structure_get_string_fn)(const GstStructure *, const char *);
typedef int (*structure_get_boolean_fn)(const GstStructure *, const char *, int *);
typedef void (*mini_object_unref_fn)(void *);
typedef void (*object_unref_fn)(void *);
typedef void *(*object_ref_fn)(void *);
typedef GstCaps *(*get_current_caps_fn)(GstPad *);
typedef void (*g_object_set_fn)(void *, const char *, ...);
typedef void (*g_object_get_fn)(void *, const char *, ...);

/* The dev-only interposer is declared early so symbol resolution can reject resolving to itself. */
unsigned long gst_pad_add_probe(GstPad *pad, unsigned int type,
                                int (*callback)(GstPad *, void *, void *),
                                void *user_data, void (*destroy_data)(void *));

struct syms {
  int make_ready;
  int create_ready;
  int probe_ready;
  make_fn make;
  create_fn create;
  object_get_name_fn object_get_name;
  g_free_fn g_free_sym;
  get_pad_fn get_static_pad;
  get_parent_fn get_parent;
  add_probe_fn add_probe;          /* real function used to install our own probes */
  add_probe_fn forward_add_probe;  /* real function used by the exported interposer */
  remove_probe_fn remove_probe;
  send_event_fn send_event;
  pad_get_peer_fn get_peer;
  event_copy_fn copy_event;
  segment_init_fn segment_init;
  event_new_segment_fn new_segment;
  event_new_caps_fn event_new_caps;
  event_parse_caps_fn event_parse_caps;
  probe_info_get_event_fn probe_info_get_event;
  event_has_name_fn event_has_name;
  event_get_structure_fn event_get_structure;
  caps_from_string_fn caps_from_string;
  caps_get_structure_fn caps_get_structure;
  structure_get_name_fn structure_get_name;
  structure_get_int_fn structure_get_int;
  structure_get_uint_fn structure_get_uint;
  structure_get_uint64_fn structure_get_uint64;
  structure_get_string_fn structure_get_string;
  structure_get_boolean_fn structure_get_boolean;
  mini_object_unref_fn mini_object_unref;
  object_unref_fn object_unref;
  object_ref_fn object_ref;
  get_current_caps_fn get_current_caps;
  g_object_set_fn g_object_set;
  g_object_get_fn g_object_get;
};

static struct syms s;
static pthread_mutex_t pcmhd_lock = PTHREAD_MUTEX_INITIALIZER;
static GstPad *probe_pad;
static unsigned long probe_id;
/* One audioresample src-pad probe per element, alongside the sink probe. */
struct src_probe {
  GstPad *pad;
  unsigned long id;
};
static struct src_probe src_probes[PCMHD_SRC_PROBES_MAX];
static unsigned src_probes_count;
/* Installation timestamp/session for the disarm line: distinguishes "removed before CAPS". */
static uint64_t probe_installed_ms;
static uint64_t probe_session;
/* Defensive guard: the peer send must never be able to start a nested rewrite. */
static __thread int in_src_rewrite;
/* Real gst_element_factory_make may implement itself by calling gst_element_factory_create. Such a
 * nested create is an implementation detail of MAKE, not a libpf callsite: it must be forwarded
 * without counting, logging or installing a second probe. */
static __thread int in_real_make;
/* Diagnostics are per installation/playback, not process-global and not racy. */
static _Atomic unsigned told_caps;
static _Atomic unsigned told_rewrite;
static _Atomic unsigned told_refused;
/* The CAPS-time parent name is logged once per installation, not once per event. */
static _Atomic unsigned told_parent;
/* The peer-injection result is logged once per session, even when the trigger supplies the caps. */
static _Atomic unsigned told_carrier_caps;
static _Atomic unsigned told_peer_send;
/* stream-start / segment are forwarded to the peer and to the renderer once per session each. */
static _Atomic unsigned told_start_forward;
static _Atomic unsigned told_segment_forward;
static _Atomic unsigned told_start_renderer;
static _Atomic unsigned told_segment_renderer;
/* Ready waits for stream-start, a segment and carrier CAPS at the renderer. */
static _Atomic unsigned carrier_caps_seen;
static _Atomic unsigned synthetic_segment_sent;
/* Ready is allowed only when BOTH synthetic deliveries succeeded. */
static _Atomic unsigned synthetic_segment_ok;
/* libpf's own renderer probe must be neutralized; ready requires all five facts below. */
static _Atomic unsigned renderer_probe_suppressed;
/* The TRIGGER FILE is checked/cached once per session; the renderer probe LIST is retried on every
 * sink event until renderer_probe_suppressed is set. The TV showed num_probes=1 (only our on_event)
 * at the first stream-start, with the foreign probe appearing later. */
static _Atomic uint64_t probeclean_trigger_checked_session;
/* 0 = not checked yet, 1 = trigger present, 2 = trigger absent. */
static _Atomic int probeclean_trigger_state;
static _Atomic unsigned probeclean_absent_refused;
/* No foreign probe at a given event: that stream-start really reached the renderer, so it must not
 * be lost just because a probe appears later. Ready itself still waits for suppression. */
static _Atomic unsigned renderer_probe_absent_seen;
static _Atomic unsigned told_no_candidates;
/* Serializes the ONE file check per session so a concurrent event cannot skip its own handling
 * while the winner is still in fopen(): every event sees the cached result before continuing. */
static pthread_mutex_t probeclean_trigger_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic unsigned sink_stream_start_seen;
static _Atomic unsigned sink_segment_seen;
static _Atomic unsigned told_ready;
static _Atomic unsigned told_synthetic_segment;
/* Bounded diagnostic for the add_probe interposer: proves whether libpf reaches it and which pad. */
static _Atomic unsigned told_add_probe_observe;
/* The interposer's no-op is diagnostic only: it never satisfies the ready gate. */
static _Atomic unsigned told_probe_noop;
/* One synthetic segment per session, even when the deferred thread and the streaming callback
 * both notice the CAPS. */
static pthread_mutex_t synthetic_lock = PTHREAD_MUTEX_INITIALIZER;
/* Guards resolution of the real add_probe against the interposer's own symbol. */
static pthread_mutex_t sym_lock = PTHREAD_MUTEX_INITIALIZER;
/* The audio appsrc caps property is set/logged once per session. */
static _Atomic unsigned told_appsrc_caps;
/* One deferred carrier CAPS per installation. */
static _Atomic unsigned deferred_pending;
/* The host harness turns this off and drives deferred_caps_thread() synchronously: a real detached
 * thread would race its fake bookkeeping. The device build leaves it at 1. */
static int deferred_enabled = 1;
/* Entry counts are deliberately process-lifetime: the Rust refusal line must be able to say the
 * wrappers were NEVER entered even when every log file is missing. */
static _Atomic uint64_t make_calls_total;
static _Atomic uint64_t create_calls_total;

uint64_t nj_pcmhd_make_calls(void) {
  return atomic_load_explicit(&make_calls_total, memory_order_relaxed);
}

uint64_t nj_pcmhd_create_calls(void) {
  return atomic_load_explicit(&create_calls_total, memory_order_relaxed);
}

/* Process-lifetime probe-event counts. The Rust refusal line reads them through this one accessor
 * so it can say what actually reached the probe even when no log file survived. */
static _Atomic uint64_t events_total;
static _Atomic uint64_t events_caps;
static _Atomic uint64_t events_stream_start;
static _Atomic uint64_t events_flush;

void nj_pcmhd_event_counts(uint64_t *events, uint64_t *caps,
                           uint64_t *start, uint64_t *flush) {
  if (events) *events = atomic_load_explicit(&events_total, memory_order_relaxed);
  if (caps) *caps = atomic_load_explicit(&events_caps, memory_order_relaxed);
  if (start) *start = atomic_load_explicit(&events_stream_start, memory_order_relaxed);
  if (flush) *flush = atomic_load_explicit(&events_flush, memory_order_relaxed);
}

/* Full event sequence up to the cap, then ONE suppression line. Per session, under pcmhd_lock. */
#define PCMHD_EVENT_LOG_CAP 64
static uint64_t event_log_session;
static unsigned event_log_lines;
static int event_log_suppressed;

static uint64_t monotonic_ms(void) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u;
}

/* Defined below with the other log helpers; needed here for the EVENT lines. */
static void sink_log(const char *fmt, ...);
/* Defined below with the other dlsym helpers; needed here to release pad names. */
static void *lib(const char *soname);
static void free_name_locked(char *name);

/* Classify through the public exported gst_event_has_name(). It compares the EVENT STRUCTURE name:
 * on GStreamer 1.28.9 that is the class-style spelling ("GstEventCaps"), not the lowercase event
 * type name ("caps"). Each known type tries its class-style structure name first, then the lowercase
 * name for compatibility with versions that still use it. Note the UPPERCASE "GstEventQOS"
 * structure name. Events with NO structure (flush-start, eos on stock GStreamer) cannot be
 * classified this way and stay "other"; their structure name is logged as st=? so the missing
 * structure is visible. No GType, no enum and no struct offsets. */
static const char *event_label_locked(GstEvent *event) {
  if (!s.event_has_name || !event)
    return "other";
  if (s.event_has_name(event, "GstEventCaps") || s.event_has_name(event, "caps")) return "caps";
  if (s.event_has_name(event, "GstEventStreamStart") || s.event_has_name(event, "stream-start")) return "stream-start";
  if (s.event_has_name(event, "GstEventSegment") || s.event_has_name(event, "segment")) return "segment";
  if (s.event_has_name(event, "GstEventFlushStop") || s.event_has_name(event, "flush-stop")) return "flush-stop";
  if (s.event_has_name(event, "GstEventFlushStart") || s.event_has_name(event, "flush-start")) return "flush-start";
  if (s.event_has_name(event, "GstEventEos") || s.event_has_name(event, "eos")) return "eos";
  if (s.event_has_name(event, "GstEventTag") || s.event_has_name(event, "tag")
      || s.event_has_name(event, "GstTagList-stream")) return "tag";
  if (s.event_has_name(event, "GstEventLatency")) return "latency";
  if (s.event_has_name(event, "GstEventGap")) return "gap";
  if (s.event_has_name(event, "GstEventQOS") || s.event_has_name(event, "qos")) return "qos";
  if (s.event_has_name(event, "GstEventSeek")) return "seek";
  if (s.event_has_name(event, "GstEventStep")) return "step";
  if (s.event_has_name(event, "GstEventProtection")) return "protection";
  if (s.event_has_name(event, "GstEventStreamCollection")
      || s.event_has_name(event, "stream-collection")) return "stream-collection";
  if (s.event_has_name(event, "GstEventBufferSize")) return "buffersize";
  if (s.event_has_name(event, "GstEventSegmentDone")) return "segment-done";
  if (s.event_has_name(event, "GstEventSelectStreams")) return "select-streams";
  if (s.event_has_name(event, "GstEventStreamGroupDone")) return "stream-group-done";
  if (s.event_has_name(event, "GstEventTocCurrent") || s.event_has_name(event, "GstEventTocGlobal")
      || s.event_has_name(event, "GstEventTocSelect") || s.event_has_name(event, "toc")) return "toc";
  if (s.event_has_name(event, "GstEventInstantRateChange")) return "instant-rate-change";
  if (s.event_has_name(event, "GstEventInstantRateSyncTime")) return "instant-rate-sync-time";
  return "other";
}

/* pcmhd_lock must be held. `label` comes from event_label_locked() above. Every event reaching the
 * probe is counted first; only the log lines are bounded. The pad name uses the already resolved
 * public gst_object_get_name(); its copy is released with g_free when that optional symbol exists. */
static void log_probe_event_locked(uint64_t session, GstPad *pad, const char *label,
                                   const char *st) {
  atomic_fetch_add_explicit(&events_total, 1, memory_order_relaxed);
  if (!strcmp(label, "caps"))
    atomic_fetch_add_explicit(&events_caps, 1, memory_order_relaxed);
  else if (!strcmp(label, "stream-start"))
    atomic_fetch_add_explicit(&events_stream_start, 1, memory_order_relaxed);
  else if (!strcmp(label, "flush-start") || !strcmp(label, "flush-stop"))
    atomic_fetch_add_explicit(&events_flush, 1, memory_order_relaxed);

  if (event_log_session != session) {
    event_log_session = session;
    event_log_lines = 0;
    event_log_suppressed = 0;
  }
  if (event_log_lines >= PCMHD_EVENT_LOG_CAP) {
    if (!event_log_suppressed) {
      event_log_suppressed = 1;
      sink_log("EVENT session=%llu suppressed after %u events",
               (unsigned long long)session, PCMHD_EVENT_LOG_CAP);
    }
    return;
  }
  event_log_lines++;
  char *pad_name = pad && s.object_get_name ? s.object_get_name(pad) : 0;
  sink_log("EVENT session=%llu pad=%s type=%s st=%s t=%llums",
           (unsigned long long)session, pad_name ? pad_name : "?", label,
           st ? st : "?", (unsigned long long)monotonic_ms());
  /* gst_object_get_name() returns a g_free-able copy. g_free is resolved optionally in
   * resolve_probe_locked(); if it is absent, deliberately keep the bounded name (at most
   * PCMHD_EVENT_LOG_CAP lines per session) instead of freeing with a guessed allocator. */
  free_name_locked(pad_name);
}

/* One HOOK line per (wrapper, factory, session); bounded so a library that creates a different
 * factory every frame cannot fill the event log. `keys` are the caller's factory-name pointer for
 * make and the GstElementFactory pointer for create; `owned` holds the g_free-able name copy that
 * gst_object_get_name() returns, reused for every create with the same factory pointer. */
#define PCMHD_HOOK_LOG_SLOTS 16
struct hook_log_state {
  uint64_t session;
  const void *keys[PCMHD_HOOK_LOG_SLOTS];
  char *owned[PCMHD_HOOK_LOG_SLOTS];
  unsigned used;
};
static struct hook_log_state make_logged;
static struct hook_log_state create_logged;

/* lib() never loads a new library for a name that is not already present unless the call can
 * legitimately need it; g_free is the public GLib counterpart of gst_object_get_name(). */
static void free_name_locked(char *name) {
  if (!name)
    return;
  if (!s.g_free_sym) {
    void *glib = lib("libglib-2.0.so.0");
    if (glib)
      *(void **)(&s.g_free_sym) = dlsym(glib, "g_free");
  }
  if (s.g_free_sym)
    s.g_free_sym(name);
}

/* pcmhd_lock must be held. */
static void clear_hook_log_locked(struct hook_log_state *st) {
  for (unsigned i = 0; i < st->used; i++)
    free_name_locked(st->owned[i]);
  memset(st, 0, sizeof(*st));
}

/* Event log FIRST: the dedicated /tmp file may be unwritable on the device, and a silent fopen
 * failure there is exactly what made the previous run indistinguishable from "hook never called".
 * The file is kept as a secondary copy for the existing runbook. */
static void sink_log(const char *fmt, ...) {
  char line[PCMHD_LOG_LINE_MAX];
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  int prefix = snprintf(line, sizeof(line), "%ld.%03ld ",
                        (long)now.tv_sec, now.tv_nsec / 1000000L);
  if (prefix < 0 || (size_t)prefix >= sizeof(line))
    return;
  va_list args;
  va_start(args, fmt);
  int written = vsnprintf(line + prefix, sizeof(line) - prefix, fmt, args);
  va_end(args);
  if (written < 0)
    return;
  nj_pcmhd_hooks_log(line);
  FILE *f = fopen(PCMHD_LOG, "a");
  if (f) {
    fputs(line, f);
    fputc('\n', f);
    fclose(f);
  }
}

/* pcmhd_lock must be held. Callers that first borrow a cached name MUST sync the session before
 * that lookup, so a stale cached pointer cannot survive into a new generation. */
static void sync_hook_log_session_locked(struct hook_log_state *st, uint64_t session) {
  if (st->session != session) {
    clear_hook_log_locked(st);
    st->session = session;
  }
}

/* pcmhd_lock must be held. Returns 1 when `owned` was adopted into the table; the caller must
 * free it otherwise. The name is the library's own string (make) or a cached copy (create). */
static int log_factory_call_locked(const char *kind, const char *factory,
                                   const void *key, char *owned,
                                   int armed, uint64_t session,
                                   struct hook_log_state *st) {
  sync_hook_log_session_locked(st, session);
  for (unsigned i = 0; i < st->used; i++)
    if (st->keys[i] == key)
      return 0;
  if (st->used >= PCMHD_HOOK_LOG_SLOTS)
    return 0;
  st->keys[st->used] = key;
  st->owned[st->used] = owned;
  st->used++;
  sink_log("HOOK %s factory=%s armed=%d session=%llu",
           kind, factory ? factory : "(null)", armed, (unsigned long long)session);
  return 1;
}

static void reset_counters_locked(void) {
  atomic_store_explicit(&told_caps, 0, memory_order_relaxed);
  atomic_store_explicit(&told_rewrite, 0, memory_order_relaxed);
  atomic_store_explicit(&told_refused, 0, memory_order_relaxed);
  atomic_store_explicit(&told_parent, 0, memory_order_relaxed);
  atomic_store_explicit(&told_carrier_caps, 0, memory_order_relaxed);
  atomic_store_explicit(&told_peer_send, 0, memory_order_relaxed);
  atomic_store_explicit(&told_start_forward, 0, memory_order_relaxed);
  atomic_store_explicit(&told_segment_forward, 0, memory_order_relaxed);
  atomic_store_explicit(&told_start_renderer, 0, memory_order_relaxed);
  atomic_store_explicit(&told_segment_renderer, 0, memory_order_relaxed);
  atomic_store_explicit(&carrier_caps_seen, 0, memory_order_relaxed);
  atomic_store_explicit(&synthetic_segment_sent, 0, memory_order_relaxed);
  atomic_store_explicit(&synthetic_segment_ok, 0, memory_order_relaxed);
  atomic_store_explicit(&renderer_probe_suppressed, 0, memory_order_relaxed);
  atomic_store_explicit(&probeclean_trigger_checked_session, 0, memory_order_relaxed);
  atomic_store_explicit(&probeclean_trigger_state, 0, memory_order_relaxed);
  atomic_store_explicit(&probeclean_absent_refused, 0, memory_order_relaxed);
  atomic_store_explicit(&renderer_probe_absent_seen, 0, memory_order_relaxed);
  atomic_store_explicit(&told_no_candidates, 0, memory_order_relaxed);
  atomic_store_explicit(&sink_stream_start_seen, 0, memory_order_relaxed);
  atomic_store_explicit(&sink_segment_seen, 0, memory_order_relaxed);
  atomic_store_explicit(&told_ready, 0, memory_order_relaxed);
  atomic_store_explicit(&told_synthetic_segment, 0, memory_order_relaxed);
  atomic_store_explicit(&told_add_probe_observe, 0, memory_order_relaxed);
  atomic_store_explicit(&told_probe_noop, 0, memory_order_relaxed);
  atomic_store_explicit(&told_appsrc_caps, 0, memory_order_relaxed);
  atomic_store_explicit(&deferred_pending, 0, memory_order_relaxed);
  event_log_session = 0;
  event_log_lines = 0;
  event_log_suppressed = 0;
}

static void refuse_carrier(uint64_t session, const char *why) {
  if (atomic_fetch_add_explicit(&told_refused, 1, memory_order_relaxed) == 0)
    sink_log("REFUSED session=%llu: %s", (unsigned long long)session, why);
  nj_pcmhd_sink_refused(session);
}

/* Forward declaration: our sink probe is recognized by its callback and is NEVER removed. */
static int on_event(GstPad *pad, void *info, void *user);

/* Private-layout readers. memcpy keeps the reads aligned-safe and aliasing-safe; every field is
 * validated before these helpers run, and the whole block is reachable only through the trigger. */
static uint16_t probeclean_u16(const unsigned char *p) {
  uint16_t v;
  memcpy(&v, p, sizeof(v));
  return v;
}
static uint32_t probeclean_u32(const unsigned char *p) {
  uint32_t v;
  memcpy(&v, p, sizeof(v));
  return v;
}
static void *probeclean_ptr(const unsigned char *p) {
  uint32_t v;
  memcpy(&v, p, sizeof(v));
  return (void *)(uintptr_t)v;
}
static int probeclean_aligned(const void *p) {
  return (((uintptr_t)p) & 3u) == 0;
}

/* Real app-scoped trigger check, mirroring the other dev triggers' two paths. The host harness
 * replaces the function pointer below, so it performs NO filesystem I/O and never touches a fake
 * GstPad layout. */
static int probeclean_trigger_file(void) {
  FILE *f = fopen(PCMHD_PROBECLEAN_PRIMARY, "r");
  if (!f)
    f = fopen(PCMHD_PROBECLEAN_FALLBACK, "r");
  if (!f)
    return 0;
  fclose(f);
  return 1;
}
static int (*probeclean_trigger_check)(void) = probeclean_trigger_file;

struct probeclean_candidate {
  unsigned long id;
  char module[PCMHD_PROBECLEAN_MODULE_MAX];
};

/* Enumerate the sink pad's GHookList and remove ONLY foreign, active, EVENT_DOWNSTREAM probes.
 * Returns 1 when at least one was removed (ready may fire), 0 when there is no foreign probe YET
 * (a waiting state: log once, DO NOT refuse, retry on the next sink event), or -1 for an invalid
 * layout (already logged and refused fail-closed). No private offset is read without the trigger. */
static int neutralize_renderer_probes(GstPad *pad, uint64_t session) {
  struct probeclean_candidate candidates[PCMHD_MAX_PROBES];
  const void *visited[PCMHD_MAX_PROBES];
  unsigned candidate_count = 0, walked = 0;
  const char *bad = 0;

  if (sizeof(void *) != 4u) {
    bad = "private layout is 32-bit ARM only";
    goto invalid;
  }
  if (!pad || !probeclean_aligned(pad) || !s.remove_probe) {
    bad = "no sink pad or no public gst_pad_remove_probe";
    goto invalid;
  }
  const unsigned char *pad_bytes = (const unsigned char *)pad;
  uint32_t num_probes = probeclean_u32(pad_bytes + PCMHD_PAD_OFF_NUM_PROBES);
  const unsigned char *list = pad_bytes + PCMHD_PAD_OFF_PROBES; /* embedded, not a pointer */
  if (num_probes < 1u || num_probes > PCMHD_MAX_PROBES)
    { bad = "num_probes out of range"; goto invalid; }
  if (!probeclean_aligned(list))
    { bad = "embedded probes list misaligned"; goto invalid; }

  uint16_t hook_size = probeclean_u16(list + PCMHD_HOOK_LIST_OFF_HOOK_SIZE);
  uint8_t is_setup = list[PCMHD_HOOK_LIST_OFF_IS_SETUP];
  void *hook = probeclean_ptr(list + PCMHD_HOOK_LIST_OFF_HOOKS);
  if ((unsigned)hook_size < PCMHD_HOOK_SIZE_MIN || (unsigned)hook_size > PCMHD_HOOK_SIZE_MAX)
    { bad = "hook_size out of range"; goto invalid; }
  if ((unsigned)is_setup != 1u)
    { bad = "is_setup not plausible"; goto invalid; }
  if (!hook || !probeclean_aligned(hook))
    { bad = "hooks pointer null/misaligned"; goto invalid; }

  while (hook) {
    if (walked >= num_probes || walked >= PCMHD_MAX_PROBES)
      { bad = "probe list longer than num_probes"; goto invalid; }
    for (unsigned i = 0; i < walked; i++)
      if (visited[i] == hook)
        { bad = "probe list cycle"; goto invalid; }
    visited[walked] = hook;

    const unsigned char *h = (const unsigned char *)hook;
    void *func_raw = probeclean_ptr(h + PCMHD_HOOK_OFF_FUNC);
    /* ARM Thumb callback pointers carry bit 0; mask it for dladdr and callback comparison. */
    uintptr_t func = (uintptr_t)func_raw & ~(uintptr_t)1u;
    uint32_t flags = probeclean_u32(h + PCMHD_HOOK_OFF_FLAGS);
    uint32_t mask = flags >> PCMHD_HOOK_FLAG_USER_SHIFT;
    unsigned long id = (unsigned long)probeclean_u32(h + PCMHD_HOOK_OFF_HOOK_ID);
    void *next = probeclean_ptr(h + PCMHD_HOOK_OFF_NEXT);
    if (!func || !id || (next && !probeclean_aligned(next)))
      { bad = "hook func/id/next invalid"; goto invalid; }

    Dl_info info;
    memset(&info, 0, sizeof(info));
    int have_info = dladdr((void *)func, &info);
    const char *module = have_info && info.dli_fname ? info.dli_fname : "?";
    const char *symbol = have_info && info.dli_sname ? info.dli_sname : "?";
    sink_log("session=%llu renderer probe id=%lu mask=0x%x callback=%p module=%s symbol=%s flags=0x%x",
             (unsigned long long)session, id, mask, (void *)func, module, symbol, flags);

    /* Inactive hooks are logged but never removed. Our own sink probe carries mask 0x140 and is
     * recognized by its callback; probes with other masks are downstream/ours and stay untouched. */
    if ((flags & PCMHD_HOOK_FLAG_ACTIVE) && (mask & 0x40u) != 0
        && func != ((uintptr_t)(void *)&on_event & ~(uintptr_t)1u)
        && candidate_count < PCMHD_MAX_PROBES) {
      candidates[candidate_count].id = id;
      snprintf(candidates[candidate_count].module, sizeof(candidates[candidate_count].module),
               "%s", module);
      candidate_count++;
    }
    walked++;
    hook = next;
  }
  if (walked != num_probes)
    { bad = "probe list changed while reading"; goto invalid; }

  /* The list is CLOSED: only now may a public removal mutate it. */
  if (!candidate_count) {
    /* Not an error: on the TV the foreign probe appeared only AFTER the first stream-start.
     * Record that this event really reached the renderer, log once, and let the next event retry. */
    atomic_store_explicit(&renderer_probe_absent_seen, 1, memory_order_relaxed);
    if (atomic_fetch_add_explicit(&told_no_candidates, 1, memory_order_relaxed) == 0)
      sink_log("session=%llu no external downstream renderer probe yet; retry on next event (num_probes=%u)",
               (unsigned long long)session, num_probes);
    return 0;
  }
  for (unsigned i = 0; i < candidate_count; i++) {
    s.remove_probe(pad, candidates[i].id);
    sink_log("session=%llu removed renderer event probe id=%lu module=%s",
             (unsigned long long)session, candidates[i].id, candidates[i].module);
  }
  atomic_store_explicit(&renderer_probe_suppressed, 1, memory_order_relaxed);
  sink_log("session=%llu renderer probes neutralized count=%u",
           (unsigned long long)session, candidate_count);
  return 1;

invalid:
  sink_log("session=%llu probeclean layout invalid: %s",
           (unsigned long long)session, bad ? bad : "unknown");
  refuse_carrier(session, "renderer probe layout invalid; no private offsets trusted");
  return -1;
}

/* Harness seam: it supplies a fake that succeeds without reading a fake GstPad layout. */
static int (*renderer_probe_neutralize)(GstPad *, uint64_t) = neutralize_renderer_probes;

/* RTLD_NOLOAD never loads anything new; the plain retry covers a soname promoted before first use. */
static void *lib(const char *soname) {
  void *h = dlopen(soname, RTLD_NOW | RTLD_NOLOAD);
  if (!h)
    h = dlopen(soname, RTLD_NOW);
  return h;
}

/* Independent from every probe symbol: this is the only resolution a disarmed call may need. */
static int resolve_make_locked(void) {
  if (s.make_ready)
    return 1;
  void *gst = lib("libgstreamer-1.0.so.0");
  if (!gst)
    return 0;
  *(void **)(&s.make) = dlsym(gst, "gst_element_factory_make");
  if ((void *)s.make == (void *)&gst_element_factory_make) {
    *(void **)(&s.make) = dlsym(RTLD_NEXT, "gst_element_factory_make");
    if ((void *)s.make == (void *)&gst_element_factory_make)
      s.make = 0;
  }
  if (!s.make)
    return 0;
  s.make_ready = 1;
  return 1;
}

/* Same resolution scheme as make; the real create is needed even when disarmed, so forwarding is
 * unconditional. The export itself lives only in the PCMHD_HOOK branch of the Makefile. */
static int resolve_create_locked(void) {
  if (s.create_ready)
    return 1;
  void *gst = lib("libgstreamer-1.0.so.0");
  if (!gst)
    return 0;
  *(void **)(&s.create) = dlsym(gst, "gst_element_factory_create");
  if ((void *)s.create == (void *)&gst_element_factory_create) {
    *(void **)(&s.create) = dlsym(RTLD_NEXT, "gst_element_factory_create");
    if ((void *)s.create == (void *)&gst_element_factory_create)
      s.create = 0;
  }
  if (!s.create)
    return 0;
  s.create_ready = 1;
  return 1;
}

/* Borrowed name from this session's cache, if the factory was already seen. */
static const char *cached_factory_name_locked(GstElementFactory *factory) {
  for (unsigned i = 0; i < create_logged.used; i++)
    if (create_logged.keys[i] == (const void *)factory && create_logged.owned[i])
      return create_logged.owned[i];
  return 0;
}

/* gst_object_get_name() returns a g_free-able copy; the create wrapper caches one per factory
 * pointer and releases it on a session change or disarm. */
static char *new_factory_name_locked(GstElementFactory *factory) {
  if (!factory)
    return 0;
  if (!s.object_get_name) {
    void *gst = lib("libgstreamer-1.0.so.0");
    if (!gst)
      return 0;
    *(void **)(&s.object_get_name) = dlsym(gst, "gst_object_get_name");
  }
  return s.object_get_name ? s.object_get_name(factory) : 0;
}

/* sym_lock must be held. Resolve the function used to install OUR probes from the library handle
 * first. This is the same real function on-device, while the host harness can distinguish it from
 * the RTLD_NEXT path used by the exported interposer. Never accept our own wrapper. */
static add_probe_fn resolve_hook_add_probe_locked(void) {
  void *gst = lib("libgstreamer-1.0.so.0");
  add_probe_fn fn = 0;
  if (gst)
    *(void **)(&fn) = dlsym(gst, "gst_pad_add_probe");
  if (!fn || (void *)fn == (void *)&gst_pad_add_probe)
    *(void **)(&fn) = dlsym(RTLD_NEXT, "gst_pad_add_probe");
  if ((void *)fn == (void *)&gst_pad_add_probe)
    fn = 0;
  return fn;
}

/* sym_lock must be held. The interposer's forwarding path starts at RTLD_NEXT, which skips our
 * dev-only export; a fallback dlsym on the library must still reject our own symbol. */
static add_probe_fn resolve_real_add_probe_locked(void) {
  void *gst = lib("libgstreamer-1.0.so.0");
  add_probe_fn fn = 0;
  if (gst)
    *(void **)(&fn) = dlsym(RTLD_NEXT, "gst_pad_add_probe");
  if (!fn || (void *)fn == (void *)&gst_pad_add_probe) {
    fn = 0;
    if (gst)
      *(void **)(&fn) = dlsym(gst, "gst_pad_add_probe");
  }
  if ((void *)fn == (void *)&gst_pad_add_probe)
    fn = 0;
  return fn;
}

static int resolve_probe_locked(void) {
  if (s.probe_ready)
    return 1;
  void *gst = lib("libgstreamer-1.0.so.0");
  void *gobj = lib("libgobject-2.0.so.0");
  if (!gst || !gobj) {
    sink_log("NOT ARMED: libgstreamer/libgobject not loaded (gst=%p gobj=%p)", gst, gobj);
    return 0;
  }
#define SYM(fn, name) \
  do { \
    *(void **)(&s.fn) = dlsym(gst, name); \
    if (!s.fn) { \
      sink_log("NOT ARMED: libgstreamer has no %s", name); \
      return 0; \
    } \
  } while (0)
  SYM(get_static_pad, "gst_element_get_static_pad");
  /* Same accessor already used for factory names; here it supplies pad= in EVENT lines. */
  SYM(object_get_name, "gst_object_get_name");
  /* Our own probes must use the REAL add_probe, never the interposer. */
  pthread_mutex_lock(&sym_lock);
  s.add_probe = resolve_hook_add_probe_locked();
  pthread_mutex_unlock(&sym_lock);
  if (!s.add_probe) {
    sink_log("NOT ARMED: libgstreamer has no gst_pad_add_probe");
    return 0;
  }
  SYM(remove_probe, "gst_pad_remove_probe");
  SYM(send_event, "gst_pad_send_event");
  /* Peer injection bypasses the libpf probe that drops CAPS on our own src pad. */
  SYM(get_peer, "gst_pad_get_peer");
  SYM(copy_event, "gst_event_copy");
  SYM(segment_init, "gst_segment_init");
  SYM(new_segment, "gst_event_new_segment");
  SYM(event_new_caps, "gst_event_new_caps");
  SYM(event_parse_caps, "gst_event_parse_caps");
  SYM(probe_info_get_event, "gst_pad_probe_info_get_event");
  SYM(event_has_name, "gst_event_has_name");
  SYM(event_get_structure, "gst_event_get_structure");
  SYM(caps_from_string, "gst_caps_from_string");
  SYM(caps_get_structure, "gst_caps_get_structure");
  SYM(structure_get_name, "gst_structure_get_name");
  SYM(structure_get_int, "gst_structure_get_int");
  SYM(structure_get_uint, "gst_structure_get_uint");
  SYM(structure_get_uint64, "gst_structure_get_uint64");
  SYM(structure_get_string, "gst_structure_get_string");
  SYM(structure_get_boolean, "gst_structure_get_boolean");
  SYM(mini_object_unref, "gst_mini_object_unref");
  SYM(object_unref, "gst_object_unref");
  SYM(object_ref, "gst_object_ref");
  SYM(get_current_caps, "gst_pad_get_current_caps");
#undef SYM
  /* gst_pad_get_parent is PUBLIC API but a macro in GStreamer 1.x:
   *   #define gst_pad_get_parent(pad) gst_object_get_parent (GST_OBJECT_CAST (pad))
   * so only gst_object_get_parent is in .dynsym. Try the requested name first, then the macro
   * target; neither is optional for the CAPS-time property handshake. */
  *(void **)(&s.get_parent) = dlsym(gst, "gst_pad_get_parent");
  if (!s.get_parent)
    *(void **)(&s.get_parent) = dlsym(gst, "gst_object_get_parent");
  if (!s.get_parent) {
    sink_log("NOT ARMED: libgstreamer has no gst_pad_get_parent/gst_object_get_parent");
    return 0;
  }
  *(void **)(&s.g_object_set) = dlsym(gobj, "g_object_set");
  *(void **)(&s.g_object_get) = dlsym(gobj, "g_object_get");
  if (!s.g_object_set || !s.g_object_get) {
    sink_log("NOT ARMED: libgobject lacks public property set/get functions");
    return 0;
  }
  /* Optional, never a disarming condition: release the g_free-able pad-name copies used by the
   * EVENT lines. free_name_locked() already has the same lazy lookup as a fallback. */
  void *glib = lib("libglib-2.0.so.0");
  if (glib)
    *(void **)(&s.g_free_sym) = dlsym(glib, "g_free");
  s.probe_ready = 1;
  sink_log("symbols resolved through public GStreamer/GObject APIs");
  return 1;
}

/* libpf can only declare up to 48 kHz, and the renderer may negotiate 44.1 or 48 kHz. Keep that
 * rate in the CAPS we rewrite: the sink reads data-rate/clock-x4 separately, so the data clock can
 * be 192 kHz without resampling the pipeline. 96 kHz and other rates are still refused. */
static int pcm_rate_ok(int rate) {
  return rate == 44100 || rate == 48000 || rate == 192000;
}

static int base_pcm_matches(GstStructure *st) {
  const char *name = s.structure_get_name(st);
  const char *format = s.structure_get_string(st, "format");
  const char *layout = s.structure_get_string(st, "layout");
  int rate = 0, channels = 0;
  return name && !strcmp(name, "audio/x-raw")
    && format && !strcmp(format, "S16LE")
    && layout && !strcmp(layout, "interleaved")
    && s.structure_get_int(st, "rate", &rate) && pcm_rate_ok(rate)
    && s.structure_get_int(st, "channels", &channels) && channels == 8;
}

/* Build the carrier CAPS from the RATE WE NEGOTIATED, adding the carrier fields. The data clock is
 * declared by data-rate=192000 + clock-x4, not by raising the PCM rate (which would resample). */
#define PCMHD_CARRIER_TEXT_MAX 512
static void carrier_caps_text(int rate, uint64_t mask, char *out, size_t size) {
  /* libpf's raw PCM caps often carry mask=0. The donor's carrier shape uses 0xc3f (7.1), and the
   * LG renderer needs that field to classify the complete carrier; default it instead of omitting
   * it, which made is_our_pcm() stay at state=1 even though es/codec/data were already present. */
  if (!mask)
    mask = 0xc3f;
  snprintf(out, size,
           "audio/x-raw, format=(string)S16LE, layout=(string)interleaved, "
           "rate=(int)%d, channels=(int)8, channel-mask=(bitmask)0x%llx, "
           "es=(boolean)true, codec-str=(string)mat, clock-x4=(boolean)true, "
           "data-rate=(int)192000, data-channels=(int)8, data-bps=(int)16, acmod=(uint)0",
           rate, (unsigned long long)mask);
}

/* Forward declaration: the deferred thread may be the first to notice the CAPS. */
static int send_synthetic_segment(GstPad *pad, uint64_t session, int rate);

/* Take a full reference under pcmhd_lock to the first audioresample src pad of this generation.
 * Both the streaming callback and the deferred thread can then use it safely. */
static GstPad *src_probe_pad_ref(uint64_t session) {
  GstPad *pad = 0;
  pthread_mutex_lock(&pcmhd_lock);
  if (src_probes_count && probe_session == session && nj_pcmhd_session_load() == session
      && nj_pcmhd_armed_load() && src_probes[0].pad) {
    pad = src_probes[0].pad;
    if (s.object_ref)
      pad = s.object_ref(pad);
    else
      pad = 0;
  }
  pthread_mutex_unlock(&pcmhd_lock);
  return pad;
}

/* Same for the renderer sink pad. The probe holds it alive, but the ref keeps it valid while we
 * send from another thread. */
static GstPad *renderer_pad_ref(uint64_t session) {
  GstPad *pad = 0;
  pthread_mutex_lock(&pcmhd_lock);
  if (probe_pad && probe_session == session && nj_pcmhd_session_load() == session
      && nj_pcmhd_armed_load()) {
    pad = probe_pad;
    if (s.object_ref)
      pad = s.object_ref(pad);
    else
      pad = 0;
  }
  pthread_mutex_unlock(&pcmhd_lock);
  return pad;
}

/* Deferred carrier CAPS delivery. Sending a CAPS event into the sink FROM ITS OWN PROBE aborts the
 * TV (re-entrancy: even a byte-identical CAPS kills it). The probe therefore lets the original CAPS
 * through (the sink configures PCM at the negotiated rate) and a detached thread sends the carrier
 * CAPS a moment later, from outside the streaming callback. The synthetic segment must precede it
 * on this path too, otherwise ready would never be signalled. */
struct deferred_caps {
  GstPad *pad;
  int rate;
  uint64_t mask;
  uint64_t session;
};
static _Atomic unsigned deferred_sent;

static int carrier_caps_override(char *out, size_t size);

static void *deferred_caps_thread(void *arg) {
  struct deferred_caps *d = arg;
  struct timespec ts = { 0, 30 * 1000 * 1000 }; /* 30 ms: the PCM CAPS has been handled by then */
  nanosleep(&ts, 0);
  /* This path bypasses on_resample_event, so it must synthesize the segment itself. */
  GstPad *src = src_probe_pad_ref(d->session);
  if (!src) {
    sink_log("session=%llu deferred carrier has no audioresample src pad; refusing",
             (unsigned long long)d->session);
    refuse_carrier(d->session, "deferred carrier: audioresample src pad unavailable");
    goto done;
  }
  int segment_ok = send_synthetic_segment(src, d->session, d->rate);
  s.object_unref(src);
  if (!segment_ok) {
    refuse_carrier(d->session, "deferred carrier: synthetic segment not delivered");
    goto done;
  }
  char text[PCMHD_CARRIER_TEXT_MAX];
  if (!carrier_caps_override(text, sizeof(text)))
    carrier_caps_text(d->rate, d->mask, text, sizeof(text));
  GstCaps *caps = s.caps_from_string(text);
  if (!caps) {
    sink_log("session=%llu deferred carrier caps_from_string refused", (unsigned long long)d->session);
    goto done;
  }
  GstEvent *event = s.event_new_caps(caps);
  s.mini_object_unref(caps);
  if (!event) {
    sink_log("session=%llu deferred carrier event_new_caps failed", (unsigned long long)d->session);
    goto done;
  }
  int ok = s.send_event(d->pad, event);
  if (atomic_fetch_add_explicit(&deferred_sent, 1, memory_order_relaxed) == 0)
    sink_log("session=%llu deferred carrier caps sent rate=%d ok=%d",
             (unsigned long long)d->session, d->rate, ok);
  if (!ok)
    refuse_carrier(d->session, "sink rejected the deferred carrier CAPS");
done:
  if (d->pad)
    s.object_unref(d->pad);
  free(d);
  return 0;
}

/* Dev-only override used to bisect the carrier CAPS on the TV without rebuilding. The app's /tmp
 * is where the other nativejelly-* triggers live, so the same path works in-process. */
static int carrier_caps_override(char *out, size_t size) {
  /* The triggers live in the per-app runtime root (/tmp/<app-id>/nativejelly-*), exactly where the
   * Rust devtrig reads them; the bare /tmp path is kept as a fallback for a shared /tmp build. */
  FILE *f = fopen("/tmp/com.sostk.nativejelly.debug/nativejelly-pcmhd-caps", "r");
  if (!f)
    f = fopen("/tmp/nativejelly-pcmhd-caps", "r");
  if (!f)
    return 0;
  size_t got = fread(out, 1, size - 1, f);
  fclose(f);
  if (!got)
    return 0;
  out[got] = 0;
  char *nl = strchr(out, '\n');
  if (nl)
    *nl = 0;
  while (got && (out[got - 1] == '\r' || out[got - 1] == ' '))
    out[--got] = 0;
  return got != 0;
}

static int carrier_fields_match(GstStructure *st) {
  int clock_x4 = 0, data_rate = 0, data_channels = 0, data_bps = 0;
  unsigned int acmod = 1;
  uint64_t channel_mask = 0;
  const char *codec = s.structure_get_string(st, "codec-str");
  return s.structure_get_boolean(st, "clock-x4", &clock_x4) && clock_x4
    && codec && !strcmp(codec, "mat")
    && s.structure_get_int(st, "data-rate", &data_rate) && data_rate == 192000
    && s.structure_get_int(st, "data-channels", &data_channels) && data_channels == 8
    && s.structure_get_int(st, "data-bps", &data_bps) && data_bps == 16
    && s.structure_get_uint(st, "acmod", &acmod) && acmod == 0;
  /* libpf/queue may strip channel-mask from the carrier CAPS on this firmware (measured: the
   * renderer sees mask=0/absent). channels=8 is authoritative; accept 0xc3f when present, and
   * accept 0/absent rather than refusing an otherwise complete carrier. */
  s.structure_get_uint64(st, "channel-mask", &channel_mask);
  return channel_mask == 0 || channel_mask == 0xc3f;
}

/* 0 = not our declared PCM shape, 1 = rewrite required, 2 = already a complete carrier. */
static int is_our_pcm(GstCaps *caps) {
  GstStructure *st = s.caps_get_structure(caps, 0);
  int es = 0;
  if (!st || !base_pcm_matches(st))
    return 0;
  /* Absent, false, or non-boolean `es` all need the carrier fields. Only an explicit true plus
   * every expected carrier value is allowed to bypass the rewrite. */
  if (!s.structure_get_boolean(st, "es", &es) || !es)
    return 1;
  return carrier_fields_match(st) ? 2 : 1;
}

static void log_caps(uint64_t session, GstCaps *caps, int state) {
  GstStructure *st = s.caps_get_structure(caps, 0);
  const char *name = st ? s.structure_get_name(st) : 0;
  const char *format = st ? s.structure_get_string(st, "format") : 0;
  const char *layout = st ? s.structure_get_string(st, "layout") : 0;
  const char *codec = st ? s.structure_get_string(st, "codec-str") : 0;
  int rate = -1, channels = -1, es = -1, clock_x4 = -1, data_rate = -1, data_channels = -1, data_bps = -1;
  unsigned int acmod = 1;
  uint64_t mask = 0;
  if (st) {
    s.structure_get_int(st, "rate", &rate);
    s.structure_get_int(st, "channels", &channels);
    s.structure_get_boolean(st, "es", &es);
    s.structure_get_boolean(st, "clock-x4", &clock_x4);
    s.structure_get_int(st, "data-rate", &data_rate);
    s.structure_get_int(st, "data-channels", &data_channels);
    s.structure_get_int(st, "data-bps", &data_bps);
    s.structure_get_uint(st, "acmod", &acmod);
    s.structure_get_uint64(st, "channel-mask", &mask);
  }
  sink_log("session=%llu sink CAPS name=%s format=%s layout=%s rate=%d channels=%d es=%d clock-x4=%d codec-str=%s data=%d/%d/%d acmod=%u mask=%llx state=%d",
           (unsigned long long)session, name ? name : "?", format ? format : "?", layout ? layout : "?",
           rate, channels, es, clock_x4, codec ? codec : "?", data_rate, data_channels, data_bps,
           acmod, (unsigned long long)mask, state);
}

/* CAPS-only timing, as in the donor: LG's renderer is not open at element creation, so
 * pcm-multi-ch must be set when CAPS reaches the pad. Called with pcmhd_lock held, so a concurrent
 * disarm cannot remove or unref the pad while its parent is used. Returns 0 on any failure. */
static int verify_multi_ch_on_caps_locked(GstPad *pad, uint64_t session) {
  if (!s.get_parent || !s.g_object_set || !s.g_object_get)
    return 0;
  GstElement *sink = s.get_parent(pad);
  if (!sink)
    return 0;
  /* Read BEFORE the setter so "already true" cannot be confused with a successful set. */
  int before = -1;
  s.g_object_get(sink, "pcm-multi-ch", &before, 0);
  sink_log("session=%llu pcm-multi-ch before=%d", (unsigned long long)session, before);
  if (atomic_fetch_add_explicit(&told_parent, 1, memory_order_relaxed) == 0) {
    /* gst-inspect: audiosink is GstLgAudioRender (a GstBaseSink leaf), so the pad's parent IS the
     * element holding pcm-multi-ch. One line per installation confirms the probe is on the renderer. */
    char *parent_name = s.object_get_name ? s.object_get_name(sink) : 0; /* optional symbol: never call it blind */
    sink_log("session=%llu caps parent=%s", (unsigned long long)session,
             parent_name ? parent_name : "?");
    free_name_locked(parent_name);
  }
  s.g_object_set(sink, "pcm-multi-ch", 1, 0);
  int value = -1;
  s.g_object_get(sink, "pcm-multi-ch", &value, 0);
  sink_log("session=%llu pcm-multi-ch on CAPS = %d", (unsigned long long)session, value);
  s.object_unref(sink); /* transfer-full from gst_pad_get_parent/gst_object_get_parent */
  return value == 1;
}

/* One deferred carrier CAPS per installation. Called from the CAPS probe and, to cover the race
 * where the CAPS were pushed before the probe was installed, from install_locked() when the pad's
 * current caps are already our PCM shape. */
static void schedule_deferred_caps(GstPad *pad, GstCaps *caps, uint64_t session) {
  if (!deferred_enabled || !caps)
    return;
  GstStructure *st = s.caps_get_structure(caps, 0);
  int rate = 0;
  uint64_t mask = 0;
  if (!st || !s.structure_get_int(st, "rate", &rate))
    return;
  s.structure_get_uint64(st, "channel-mask", &mask);
  if (atomic_exchange_explicit(&deferred_pending, 1, memory_order_relaxed) != 0)
    return;
  struct deferred_caps *d = calloc(1, sizeof(*d));
  if (!d)
    return;
  d->pad = pad;
  s.object_ref(pad);
  d->rate = rate;
  d->mask = mask;
  d->session = session;
  pthread_t th;
  if (pthread_create(&th, 0, deferred_caps_thread, d) == 0)
    pthread_detach(th);
  else {
    s.object_unref(pad);
    free(d);
    atomic_store_explicit(&deferred_pending, 0, memory_order_relaxed);
  }
}

/* The feed may start only when the renderer is observable (libpf probe neutralized), stream-start,
 * a segment and carrier CAPS were seen at the sink, and our synthetic segment was delivered to both
 * paths. Evaluated on stream-start, segment and carrier CAPS so the gate is order-independent. */
static void maybe_signal_ready(uint64_t session) {
  if (!atomic_load_explicit(&renderer_probe_suppressed, memory_order_relaxed)
      || !atomic_load_explicit(&sink_stream_start_seen, memory_order_relaxed)
      || !atomic_load_explicit(&sink_segment_seen, memory_order_relaxed)
      || !atomic_load_explicit(&carrier_caps_seen, memory_order_relaxed)
      || !atomic_load_explicit(&synthetic_segment_ok, memory_order_relaxed))
    return;
  if (atomic_fetch_add_explicit(&told_ready, 1, memory_order_relaxed) == 0) {
    sink_log("session=%llu stream-start/segment/carrier CAPS ready; feed may start",
             (unsigned long long)session);
    nj_pcmhd_sink_ready(session);
  }
}

static int on_event(GstPad *pad, void *info, void *user) {
  uint64_t session = (uint64_t)(uintptr_t)user;
  GstEvent *event = 0;
  GstCaps *caps = 0;
  int state;
  const char *label = 0;
  /* Log EVERY event reaching the probe — including while disarmed and the nested carrier CAPS —
   * before any arming check. Both the label and st= use public GStreamer accessors only. */
  if (info && s.probe_info_get_event) {
    event = s.probe_info_get_event((GstPadProbeInfo *)info);
    if (event) {
      const char *st = "?";
      const GstStructure *structure = s.event_get_structure(event);
      if (structure) {
        const char *name = s.structure_get_name(structure);
        if (name)
          st = name;
      }
      pthread_mutex_lock(&pcmhd_lock);
      label = event_label_locked(event);
      log_probe_event_locked(session, pad, label, st);
      pthread_mutex_unlock(&pcmhd_lock);
    }
  }
  if (!session || session != nj_pcmhd_session_load() || !nj_pcmhd_armed_load() || !event)
    return PCMHD_PROBE_OK;

  /* The TRIGGER FILE is checked/cached exactly once per session (its own atomic). Without it no
   * private offset is read. The probe LIST is different: on the TV the first stream-start saw
   * num_probes=1 (only our on_event), and the foreign probe appeared later. So retry the
   * neutralization on EVERY sink event until renderer_probe_suppressed is set. */
  int trigger_state;
  pthread_mutex_lock(&probeclean_trigger_lock);
  uint64_t checked = atomic_load_explicit(&probeclean_trigger_checked_session, memory_order_relaxed);
  if (checked != session) {
    trigger_state = probeclean_trigger_check() ? 1 : 2;
    atomic_store_explicit(&probeclean_trigger_state, trigger_state, memory_order_relaxed);
    atomic_store_explicit(&probeclean_trigger_checked_session, session, memory_order_relaxed);
  } else {
    trigger_state = atomic_load_explicit(&probeclean_trigger_state, memory_order_relaxed);
  }
  pthread_mutex_unlock(&probeclean_trigger_lock);
  if (trigger_state == 0)
    return PCMHD_PROBE_OK; /* defensive: generation reset raced the check; event is preserved */
  if (trigger_state == 2) {
    /* Same session, trigger already found absent and refused once: preserve the event, no feed. */
    if (atomic_fetch_add_explicit(&probeclean_absent_refused, 1, memory_order_relaxed) == 0) {
      sink_log("session=%llu probeclean trigger absent; no private offsets read",
               (unsigned long long)session);
      refuse_carrier(session, "renderer probe not neutralized: probeclean trigger absent");
    }
    return PCMHD_PROBE_OK;
  }
  if (!atomic_load_explicit(&renderer_probe_suppressed, memory_order_relaxed)) {
    int outcome = renderer_probe_neutralize(pad, session);
    if (outcome < 0)
      return PCMHD_PROBE_OK; /* invalid layout: already refused fail-closed */
    /* outcome == 0 means NO foreign probe YET, not an error: the event is still handled below and
     * ready stays blocked until a later retry sets renderer_probe_suppressed. */
  }

  /* A stream-start counts when the renderer probe was removed OR when the traversal proved no
   * foreign probe existed at that instant: in the TV run that early stream-start really reached
   * the renderer, and must not be lost just because a probe appears afterwards. */
  if (label && !strcmp(label, "stream-start")) {
    if (atomic_load_explicit(&renderer_probe_suppressed, memory_order_relaxed)
        || atomic_load_explicit(&renderer_probe_absent_seen, memory_order_relaxed))
      atomic_store_explicit(&sink_stream_start_seen, 1, memory_order_relaxed);
    maybe_signal_ready(session);
    return PCMHD_PROBE_OK;
  }
  /* A segment at the renderer is one of the five ready facts. Order no longer matters: the
   * synthetic segment is sent BEFORE the carrier CAPS. */
  if (label && !strcmp(label, "segment")) {
    atomic_store_explicit(&sink_segment_seen, 1, memory_order_relaxed);
    maybe_signal_ready(session);
    return PCMHD_PROBE_OK;
  }
  if (!label || strcmp(label, "caps"))
    return PCMHD_PROBE_OK;
  s.event_parse_caps(event, &caps);
  if (!caps)
    return PCMHD_PROBE_OK;

  /* The renderer is open by the time CAPS arrive. Set/verify the property HERE, never at creation,
   * and preserve the original event on any failure (fail-closed, no feed). */
  pthread_mutex_lock(&pcmhd_lock);
  int still_armed = nj_pcmhd_armed_load() && session == nj_pcmhd_session_load();
  int prop_ok = still_armed ? verify_multi_ch_on_caps_locked(pad, session) : 0;
  pthread_mutex_unlock(&pcmhd_lock);
  if (!still_armed)
    return PCMHD_PROBE_OK;
  if (!prop_ok) {
    refuse_carrier(session, "pcm-multi-ch not true on CAPS");
    return PCMHD_PROBE_OK;
  }
  sink_log("session=%llu pcm-multi-ch verified on CAPS", (unsigned long long)session);

  state = is_our_pcm(caps);
  if (atomic_fetch_add_explicit(&told_caps, 1, memory_order_relaxed) == 0)
    log_caps(session, caps, state);
  if (!state) {
    refuse_carrier(session, "sink negotiated something other than PCM S16LE interleaved 8 ch at 44100/48000/192000");
    return PCMHD_PROBE_OK;
  }
  if (state == 2) {
    if (atomic_fetch_add_explicit(&told_rewrite, 1, memory_order_relaxed) == 0)
      sink_log("session=%llu carrier CAPS already complete; segment precedes CAPS",
               (unsigned long long)session);
    atomic_store_explicit(&carrier_caps_seen, 1, memory_order_relaxed);
    maybe_signal_ready(session);
    return PCMHD_PROBE_OK;
  }

  /* Let the original PCM CAPS through and send the carrier CAPS from a separate thread: the
   * in-probe send_event re-enters this pad and the TV aborts with SIGABRT. */
  schedule_deferred_caps(pad, caps, session);
  return PCMHD_PROBE_OK;
}

/* libpf's probe on audioresample0:src also drops sticky stream-start and segment events. Without
 * them the renderer logs "Got data flow before stream-start/segment event" and crashes in libaa.
 * Forward a COPY to the peer (send_event consumes it), and a SECOND copy directly to the saved sink
 * pad: the queue stopped these events before the renderer. The original keeps flowing so the libpf
 * probe still sees its expected state. */
static void forward_sticky_to_peer(GstPad *pad, GstEvent *event, uint64_t session,
                                   const char *kind, _Atomic unsigned *told,
                                   _Atomic unsigned *told_direct) {
  GstPad *peer = s.get_peer(pad);
  if (!peer) {
    sink_log("session=%llu %s peer unavailable; original preserved",
             (unsigned long long)session, kind);
    return;
  }
  GstEvent *copy = s.copy_event(event);
  if (!copy) {
    s.object_unref(peer);
    sink_log("session=%llu %s copy failed; original preserved",
             (unsigned long long)session, kind);
    return;
  }
  in_src_rewrite = 1;
  int ok = s.send_event(peer, copy);
  in_src_rewrite = 0;
  s.object_unref(peer);
  if (atomic_fetch_add_explicit(told, 1, memory_order_relaxed) == 0)
    sink_log("session=%llu forwarded %s to audioresample peer ok=%d",
             (unsigned long long)session, kind, ok);

  /* The peer path only reaches audio-sink-Queue:src. Deliver a separate copy to the renderer's
   * sink pad; take a reference under the lock so a concurrent disarm cannot invalidate it. */
  GstPad *renderer = renderer_pad_ref(session);
  if (!renderer)
    return;
  GstEvent *direct = s.copy_event(event);
  if (!direct) {
    s.object_unref(renderer);
    sink_log("session=%llu %s renderer copy failed; original preserved",
             (unsigned long long)session, kind);
    return;
  }
  in_src_rewrite = 1;
  int direct_ok = s.send_event(renderer, direct);
  in_src_rewrite = 0;
  s.object_unref(renderer);
  if (atomic_fetch_add_explicit(told_direct, 1, memory_order_relaxed) == 0)
    sink_log("session=%llu forwarded %s to renderer ok=%d",
             (unsigned long long)session, kind, direct_ok);
}

/* The renderer needs a SEGMENT BEFORE the carrier CAPS, otherwise the queued primer flows without
 * it. gst_segment_init() fills the public fields (rate=1, TIME format, start=position=0,
 * stop=duration=-1) without touching any GstSegment offset; gst_event_new_segment() copies it into
 * two separate events. The renderer copy is sent first, then the peer. The dedicated mutex makes
 * this a single operation when the deferred thread and the streaming callback race. */
#define PCMHD_SEGMENT_STORAGE_BYTES 128
static int send_synthetic_segment(GstPad *pad, uint64_t session, int rate) {
  (void)rate;
  int result = 0;
  pthread_mutex_lock(&synthetic_lock);
  /* A deferred thread from a retired generation must not touch the new generation's flags. */
  if (!nj_pcmhd_armed_load() || session != nj_pcmhd_session_load())
    goto out;
  if (atomic_load_explicit(&synthetic_segment_sent, memory_order_relaxed)) {
    result = atomic_load_explicit(&synthetic_segment_ok, memory_order_relaxed) != 0;
    goto out;
  }
  if (!s.segment_init || !s.new_segment || !s.get_peer || !s.send_event || !s.mini_object_unref)
    goto out;
  /* GstSegment contains guint64 fields: _Alignas(8) is required (C11, supported by the toolchain). */
  _Alignas(8) unsigned char storage[PCMHD_SEGMENT_STORAGE_BYTES];
  memset(storage, 0, sizeof(storage));
  s.segment_init((GstSegment *)storage, 3); /* GST_FORMAT_TIME == 3 */

  int peer_ok = 0, renderer_ok = 0;
  GstPad *renderer = renderer_pad_ref(session);
  if (renderer) {
    GstEvent *to_renderer = s.new_segment((GstSegment *)storage);
    if (to_renderer) {
      in_src_rewrite = 1;
      renderer_ok = s.send_event(renderer, to_renderer);
      in_src_rewrite = 0;
    }
    s.object_unref(renderer);
  }
  GstEvent *to_peer = s.new_segment((GstSegment *)storage);
  if (to_peer) {
    GstPad *peer = s.get_peer(pad);
    if (peer) {
      in_src_rewrite = 1;
      peer_ok = s.send_event(peer, to_peer);
      in_src_rewrite = 0;
      s.object_unref(peer);
    } else {
      /* send_event never saw the event: release it ourselves. */
      s.mini_object_unref(to_peer);
    }
  }
  result = peer_ok && renderer_ok;
  atomic_store_explicit(&synthetic_segment_ok, result ? 1 : 0, memory_order_relaxed);
  atomic_store_explicit(&synthetic_segment_sent, 1, memory_order_relaxed);
  if (atomic_fetch_add_explicit(&told_synthetic_segment, 1, memory_order_relaxed) == 0)
    sink_log("session=%llu synthetic segment sent to peer/renderer ok=%d/%d",
             (unsigned long long)session, peer_ok, renderer_ok);
out:
  pthread_mutex_unlock(&synthetic_lock);
  return result;
}

/* audioresample src pad: libpf installs a probe on this very pad that DROPS CAPS and sticky events
 * (probe_hook_marshal:<audioresample0:src> asked to drop item). Pushing our replacement here goes
 * through that probe and is discarded. Send copies to the PEER (the downstream sink pad) instead:
 * that path reaches the renderer. The original event is always passed through (OK) so libpf's probe
 * sees the state it expects. The data clock is carried by data-rate/clock-x4 while the negotiated
 * rate is preserved. */
static int on_resample_event(GstPad *pad, void *info, void *user) {
  uint64_t session = (uint64_t)(uintptr_t)user;
  if (in_src_rewrite)
    return PCMHD_PROBE_OK;
  if (!nj_pcmhd_armed_load() || session != nj_pcmhd_session_load())
    return PCMHD_PROBE_OK;
  if (!info || !s.probe_info_get_event || !s.event_has_name || !s.get_peer || !s.send_event
      || !s.copy_event)
    return PCMHD_PROBE_OK;
  GstEvent *event = s.probe_info_get_event((GstPadProbeInfo *)info);
  if (!event)
    return PCMHD_PROBE_OK;
  /* Sticky events first: the renderer needs them before any data flow. */
  if (s.event_has_name(event, "GstEventStreamStart") || s.event_has_name(event, "stream-start")) {
    forward_sticky_to_peer(pad, event, session, "stream-start",
                           &told_start_forward, &told_start_renderer);
    return PCMHD_PROBE_OK;
  }
  if (s.event_has_name(event, "GstEventSegment") || s.event_has_name(event, "segment")) {
    /* Once our synthetic segment exists, an upstream segment must not re-trigger the chain or
     * delay the feed. */
    if (!atomic_load_explicit(&synthetic_segment_sent, memory_order_relaxed))
      forward_sticky_to_peer(pad, event, session, "segment",
                             &told_segment_forward, &told_segment_renderer);
    return PCMHD_PROBE_OK;
  }
  if (!s.event_has_name(event, "GstEventCaps"))
    return PCMHD_PROBE_OK;
  GstCaps *caps = 0;
  s.event_parse_caps(event, &caps);
  if (!caps)
    return PCMHD_PROBE_OK;
  GstStructure *st = s.caps_get_structure(caps, 0);
  if (!st)
    return PCMHD_PROBE_OK;
  const char *name = s.structure_get_name(st);
  const char *format = s.structure_get_string(st, "format");
  const char *layout = s.structure_get_string(st, "layout");
  int rate = 0, channels = 0, es = 0;
  uint64_t mask = 0;
  if (!name || strcmp(name, "audio/x-raw"))
    return PCMHD_PROBE_OK;
  if (!format || strcmp(format, "S16LE") || !layout || strcmp(layout, "interleaved"))
    return PCMHD_PROBE_OK;
  if (!s.structure_get_int(st, "channels", &channels) || channels != 8)
    return PCMHD_PROBE_OK;
  if (!s.structure_get_int(st, "rate", &rate) || !pcm_rate_ok(rate))
    return PCMHD_PROBE_OK;
  if (s.structure_get_boolean(st, "es", &es) && es)
    return PCMHD_PROBE_OK; /* already a carrier */
  s.structure_get_uint64(st, "channel-mask", &mask);

  /* Segment BEFORE carrier CAPS: once the CAPS is accepted the queued primer can flow immediately.
   * A failed segment delivery fails closed: no carrier CAPS is sent and the original is preserved. */
  if (!send_synthetic_segment(pad, session, rate)) {
    refuse_carrier(session, "synthetic segment not delivered; carrier CAPS not sent");
    return PCMHD_PROBE_OK;
  }

  char text[PCMHD_CARRIER_TEXT_MAX];
  if (carrier_caps_override(text, sizeof(text))) {
    if (atomic_fetch_add_explicit(&told_carrier_caps, 1, memory_order_relaxed) == 0)
      sink_log("session=%llu carrier caps from trigger: %s",
               (unsigned long long)session, text);
  } else {
    carrier_caps_text(rate, mask, text, sizeof(text));
  }
  GstCaps *replacement = s.caps_from_string(text);
  if (!replacement) {
    sink_log("session=%llu audioresample caps_from_string refused; original preserved",
             (unsigned long long)session);
    return PCMHD_PROBE_OK;
  }
  GstPad *peer = s.get_peer(pad);
  if (!peer) {
    s.mini_object_unref(replacement);
    sink_log("session=%llu audioresample peer unavailable; original preserved",
             (unsigned long long)session);
    return PCMHD_PROBE_OK;
  }
  GstEvent *sent = s.event_new_caps(replacement);
  s.mini_object_unref(replacement);
  if (!sent) {
    s.object_unref(peer);
    sink_log("session=%llu audioresample event_new_caps failed; original preserved",
             (unsigned long long)session);
    return PCMHD_PROBE_OK;
  }
  in_src_rewrite = 1;
  int ok = s.send_event(peer, sent);
  in_src_rewrite = 0;
  s.object_unref(peer); /* gst_pad_get_peer returns a full reference */
  if (atomic_fetch_add_explicit(&told_peer_send, 1, memory_order_relaxed) == 0)
    sink_log("session=%llu audioresample caps via peer rate=%d ok=%d",
             (unsigned long long)session, rate, ok);
  return PCMHD_PROBE_OK;
}

/* pcmhd_lock must be held. One entry per audioresample src pad; reinstalling the same pad replaces
 * only that entry. A full table logs and installs nothing rather than dropping an existing probe. */
static void install_src_probe_locked(GstElement *element, uint64_t session) {
  if (!nj_pcmhd_armed_load() || session != nj_pcmhd_session_load())
    return;
  GstPad *pad = s.get_static_pad(element, "src");
  if (!pad) {
    sink_log("session=%llu audioresample has no src pad", (unsigned long long)session);
    return;
  }
  for (unsigned i = 0; i < src_probes_count; i++) {
    if (src_probes[i].pad == pad) {
      s.remove_probe(src_probes[i].pad, src_probes[i].id);
      s.object_unref(src_probes[i].pad);
      src_probes[i] = src_probes[--src_probes_count];
      src_probes[src_probes_count].pad = 0;
      src_probes[src_probes_count].id = 0;
      break;
    }
  }
  if (src_probes_count >= PCMHD_SRC_PROBES_MAX) {
    s.object_unref(pad);
    sink_log("session=%llu audioresample probe table full (%u); no probe installed",
             (unsigned long long)session, src_probes_count);
    return;
  }
  unsigned long id = s.add_probe(pad, PCMHD_SRC_PROBE_MASK, on_resample_event,
                                 (void *)(uintptr_t)session, 0);
  if (!id) {
    s.object_unref(pad);
    sink_log("session=%llu audioresample probe installation failed", (unsigned long long)session);
    return;
  }
  src_probes[src_probes_count].pad = pad;
  src_probes[src_probes_count].id = id;
  src_probes_count++;
  char *name = s.object_get_name ? s.object_get_name(element) : 0;
  sink_log("session=%llu audioresample %s found: probe %lu on src pad=%p",
           (unsigned long long)session, name ? name : "?", id, (void *)pad);
  free_name_locked(name);
}

/* pcmhd_lock must be held. get_static_pad returns one transfer-full reference; it is stored directly
 * and released exactly once on replacement, add_probe failure, or disarm. */
static void install_locked(GstElement *sink, uint64_t session) {
  if (!nj_pcmhd_armed_load() || session != nj_pcmhd_session_load())
    return;
  if (probe_pad) {
    s.remove_probe(probe_pad, probe_id);
    s.object_unref(probe_pad);
    probe_pad = 0;
    probe_id = 0;
  }
  GstPad *pad = s.get_static_pad(sink, "sink");
  if (!pad) {
    refuse_carrier(session, "audiosink has no sink pad");
    return;
  }
  reset_counters_locked();
  probe_pad = pad;
  probe_id = s.add_probe(pad, PCMHD_EVENT_PROBE_MASK, on_event, (void *)(uintptr_t)session, 0);
  if (!probe_id) {
    s.object_unref(pad);
    probe_pad = 0;
    refuse_carrier(session, "gst_pad_add_probe failed");
    return;
  }
  /* pcm-multi-ch is deliberately NOT touched here: on this firmware the LG renderer is not open
   * yet, so the set/get round trip would fail. It is verified on the CAPS event in on_event(). */
  probe_installed_ms = monotonic_ms();
  probe_session = session;
  sink_log("session=%llu audiosink found: probe %lu on sink pad=%p",
           (unsigned long long)session, probe_id, (void *)pad);
  sink_log("session=%llu probe installed at %llums",
           (unsigned long long)session, (unsigned long long)probe_installed_ms);
  /* The pipeline may have pushed its CAPS before this probe existed (measured on the TV). Read the
   * pad's current caps and start the deferred delivery now instead of waiting for an event that
   * will never come. */
  if (s.get_current_caps) {
    GstCaps *now = s.get_current_caps(pad);
    if (now) {
      if (is_our_pcm(now) == 1) {
        sink_log("session=%llu CAPS already current before the probe; scheduling carrier",
                 (unsigned long long)session);
        schedule_deferred_caps(pad, now, session);
      }
      s.mini_object_unref(now);
    }
  }
}

/* pcmhd_lock must be held. libpf's Load declares PCM 48 kHz/8ch but leaves the appsrc without caps,
 * so its caps query fails and the primer is dropped. Give ONLY audio-app-es the matching caps at
 * creation; video-app-es and any other appsrc are untouched. Missing name/symbol changes nothing. */
static void set_audio_appsrc_caps_locked(GstElement *element, uint64_t session) {
  if (!s.object_get_name || !s.caps_from_string || !s.g_object_set || !s.mini_object_unref)
    return;
  char *name = s.object_get_name(element);
  if (!name) {
    sink_log("session=%llu audio appsrc name unavailable; caps untouched",
             (unsigned long long)session);
    return;
  }
  if (!strcmp(name, "audio-app-es")) {
    GstCaps *caps = s.caps_from_string(PCMHD_APPSRC_CAPS);
    if (!caps) {
      sink_log("session=%llu audio-app-es caps_from_string refused", (unsigned long long)session);
    } else {
      s.g_object_set(element, "caps", caps, 0);
      s.mini_object_unref(caps);
      if (atomic_fetch_add_explicit(&told_appsrc_caps, 1, memory_order_relaxed) == 0)
        sink_log("session=%llu audio-app-es caps set: S16LE 48000 8ch",
                 (unsigned long long)session);
    }
  }
  free_name_locked(name);
}

/* Called by Rust whenever a playback starts or stops. Removes the hook and drops the pad reference
 * instead of leaving the last sink alive between playbacks. */
void nj_pcmhd_disarm(void) {
  pthread_mutex_lock(&pcmhd_lock);
  if (probe_pad) {
    uint64_t removed_ms = monotonic_ms();
    uint64_t held_ms = removed_ms > probe_installed_ms ? removed_ms - probe_installed_ms : 0;
    s.remove_probe(probe_pad, probe_id);
    s.object_unref(probe_pad);
    probe_pad = 0;
    probe_id = 0;
    sink_log("session=%llu probe removed after %llu ms",
             (unsigned long long)probe_session, (unsigned long long)held_ms);
  }
  if (src_probes_count) {
    unsigned removed = src_probes_count;
    for (unsigned i = 0; i < src_probes_count; i++) {
      s.remove_probe(src_probes[i].pad, src_probes[i].id);
      s.object_unref(src_probes[i].pad);
      src_probes[i].pad = 0;
      src_probes[i].id = 0;
    }
    src_probes_count = 0;
    sink_log("session=%llu %u audioresample probes removed",
             (unsigned long long)probe_session, removed);
  }
  reset_counters_locked();
  /* A new generation gets fresh HOOK lines and releases cached GStreamer names. */
  clear_hook_log_locked(&make_logged);
  clear_hook_log_locked(&create_logged);
  pthread_mutex_unlock(&pcmhd_lock);
}

/* Dev-only interposer (Makefile PCMHD_HOOK). libpf installs an EVENT_DOWNSTREAM probe on our
 * renderer sink pad that drops our stream-start/segment/CAPS. We replace that callback with a no-op
 * but still call the REAL add_probe, so libpf receives a valid probe ID and its user_data/destroy
 * bookkeeping stays intact. Everything else is forwarded verbatim. */
static int libpf_noop_probe_cb(GstPad *pad, void *info, void *user) {
  (void)pad; (void)info; (void)user;
  return PCMHD_PROBE_OK;
}

static add_probe_fn real_add_probe(void) {
  add_probe_fn real;
  pthread_mutex_lock(&sym_lock);
  if (!s.forward_add_probe)
    s.forward_add_probe = resolve_real_add_probe_locked();
  real = s.forward_add_probe;
  pthread_mutex_unlock(&sym_lock);
  return real;
}

unsigned long gst_pad_add_probe(GstPad *pad, unsigned int type,
                                int (*callback)(GstPad *, void *, void *),
                                void *user_data, void (*destroy_data)(void *)) {
  uint64_t session = nj_pcmhd_session_load();
  int suppress = 0, armed = 0;
  GstPad *current_pad = 0;
  uint64_t current_session = 0;
  pthread_mutex_lock(&pcmhd_lock);
  armed = nj_pcmhd_armed_load();
  current_pad = probe_pad;
  current_session = probe_session;
  if (armed && current_session == session && session == nj_pcmhd_session_load()
      && pad == current_pad && type == 0x40)
    suppress = 1;
  pthread_mutex_unlock(&pcmhd_lock);
  add_probe_fn real = real_add_probe();
  if (atomic_fetch_add_explicit(&told_add_probe_observe, 1, memory_order_relaxed) < 8)
    sink_log("session=%llu add_probe observed armed=%d pad=%p current=%p type=0x%x callback=%p probe_session=%llu suppress=%d real=%p",
             (unsigned long long)session, armed, (void *)pad, (void *)current_pad, type,
             (void *)callback, (unsigned long long)current_session, suppress, (void *)real);
  if (!real)
    return 0;
  if (suppress) {
    /* Keep libpf's data/destroy arguments; only the callback becomes harmless. This is a dvbin-safe
     * diagnostic: the READY gate now requires a successful probeclean enumeration instead. */
    unsigned long id = real(pad, type, libpf_noop_probe_cb, user_data, destroy_data);
    if (id && atomic_fetch_add_explicit(&told_probe_noop, 1, memory_order_relaxed) == 0)
      sink_log("session=%llu suppressed libpf renderer event probe mask=0x40 callback=%p replacement id=%lu (ready requires probeclean)",
               (unsigned long long)session, (void *)callback, id);
    return id;
  }
  return real(pad, type, callback, user_data, destroy_data);
}

GstElement *gst_element_factory_make(const char *factory_name, const char *name) {
  make_fn make;
  uint64_t session = nj_pcmhd_session_load();
  int probe_ready = 0;
  int armed = nj_pcmhd_armed_load();
  int audiosink = factory_name && !strcmp(factory_name, "audiosink");
  int audioresample = factory_name && !strcmp(factory_name, "audioresample");
  int appsrc = factory_name && !strcmp(factory_name, "appsrc");

  atomic_fetch_add_explicit(&make_calls_total, 1, memory_order_relaxed);
  pthread_mutex_lock(&pcmhd_lock);
  log_factory_call_locked("make", factory_name, factory_name, 0,
                          armed, session, &make_logged);
  int make_ready = resolve_make_locked();
  make = s.make;
  if (make_ready && armed && (audiosink || audioresample || appsrc))
    probe_ready = resolve_probe_locked();
  pthread_mutex_unlock(&pcmhd_lock);

  if (!make_ready) {
    /* This is the one unavoidable failure: without the real factory there is nothing to forward.
     * Probe symbols never cause it, and disarmed calls do not resolve them. */
    if (armed)
      sink_log("NOT ARMED: real gst_element_factory_make unavailable");
    return 0;
  }
  if (armed && (audiosink || audioresample || appsrc) && !probe_ready)
    refuse_carrier(session, "probe symbols unavailable; factory still forwarded");

  /* Guard ONLY the real call: a create it invokes internally must not masquerade as a libpf
   * callsite. Save/restore so a re-entrant make cannot clear an outer guard. */
  int previous = in_real_make;
  in_real_make = 1;
  GstElement *element = make(factory_name, name);
  in_real_make = previous;
  if (element && nj_pcmhd_armed_load() && (audiosink || audioresample || appsrc)
      && session == nj_pcmhd_session_load()) {
    pthread_mutex_lock(&pcmhd_lock);
    if (audiosink)
      install_locked(element, session);
    if (audioresample)
      install_src_probe_locked(element, session);
    if (appsrc)
      set_audio_appsrc_caps_locked(element, session);
    pthread_mutex_unlock(&pcmhd_lock);
  }
  return element;
}

/* The alternative callsite named in docs/agent-reports/pcmhd-sink-callsite-analysis-2026-11-28.md.
 * Forwarding is unconditional; installation happens only for an armed, current audiosink session,
 * through exactly the same install_locked() as make. No caps or feed logic is duplicated here. */
GstElement *gst_element_factory_create(GstElementFactory *factory, const char *name) {
  create_fn create;
  uint64_t session = nj_pcmhd_session_load();
  int probe_ready = 0;
  int armed = nj_pcmhd_armed_load();
  int audiosink = 0;
  int audioresample = 0;
  int appsrc = 0;

  /* The real make may call create internally. That nested call is an implementation detail of
   * make, not a libpf callsite: resolve and forward it, but do not count it, log it, or install
   * a probe. A direct libpf create takes the full path below. */
  if (in_real_make) {
    pthread_mutex_lock(&pcmhd_lock);
    int nested_ready = resolve_create_locked();
    create = s.create;
    pthread_mutex_unlock(&pcmhd_lock);
    return nested_ready ? create(factory, name) : 0;
  }

  atomic_fetch_add_explicit(&create_calls_total, 1, memory_order_relaxed);
  pthread_mutex_lock(&pcmhd_lock);
  sync_hook_log_session_locked(&create_logged, session);
  const char *factory_name = cached_factory_name_locked(factory);
  char *fresh_name = factory_name ? 0 : new_factory_name_locked(factory);
  if (!factory_name && fresh_name)
    factory_name = fresh_name;
  /* Key by the factory pointer: repeated creates neither spam the log nor re-read the name. */
  int adopted = log_factory_call_locked("create", factory_name, factory,
                                        fresh_name, armed, session, &create_logged);
  int create_ready = resolve_create_locked();
  create = s.create;
  audiosink = factory_name && !strcmp(factory_name, "audiosink");
  audioresample = factory_name && !strcmp(factory_name, "audioresample");
  appsrc = factory_name && !strcmp(factory_name, "appsrc");
  if (create_ready && armed && (audiosink || audioresample || appsrc))
    probe_ready = resolve_probe_locked();
  if (fresh_name && !adopted)
    free_name_locked(fresh_name);
  pthread_mutex_unlock(&pcmhd_lock);

  if (!create_ready) {
    if (armed)
      sink_log("NOT ARMED: real gst_element_factory_create unavailable");
    return 0;
  }
  if (armed && (audiosink || audioresample || appsrc) && !probe_ready)
    refuse_carrier(session, "probe symbols unavailable; factory_create still forwarded");

  GstElement *element = create(factory, name);
  if (element && nj_pcmhd_armed_load() && (audiosink || audioresample || appsrc)
      && session == nj_pcmhd_session_load()) {
    pthread_mutex_lock(&pcmhd_lock);
    if (audiosink)
      install_locked(element, session);
    if (audioresample)
      install_src_probe_locked(element, session);
    if (appsrc)
      set_audio_appsrc_caps_locked(element, session);
    pthread_mutex_unlock(&pcmhd_lock);
  }
  return element;
}
