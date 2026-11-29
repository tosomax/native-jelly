/* Host regression harness for src/pcmhd_sink.c. No GStreamer installation is needed: dlsym/dlopen
 * are link-wrapped and every public API used by the hook has a small fake. This exercises the real
 * interposer source, including its static probe/install/disarm paths. It does NOT prove libpf's
 * target callsite or LG sink semantics; the runtime CAPS handshake covers a missing callsite by
 * refusing to feed. Build/run command: ci/test-pcmhd-sink.sh (not run by the source-only lane).
 */
/* pcmhd_sink.c needs clock_gettime/CLOCK_MONOTONIC, which glibc only declares when
 * _GNU_SOURCE is set before the FIRST system header is included. This harness includes
 * system headers before it includes the interposer source, so define the guard here;
 * the identical guard in pcmhd_sink.c remains for standalone compilation. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../src/pcmhd_sink.c"

struct GstStructure {
  const char *name;
  const char *format;
  const char *layout;
  int rate;
  int channels;
  int es; /* -1 absent, -2 present but not boolean, 0 false, 1 true */
  int clock_x4;
  const char *codec;
  int data_rate;
  int data_channels;
  int data_bps;
  unsigned int acmod;
  uint64_t channel_mask;
};

struct GstCaps {
  GstStructure *structure;
};

/* gst_event_has_name() compares the EVENT STRUCTURE name; gst_event_get_structure() supplies the
 * same structure for st=. A NULL structure models flush-start/eos, which cannot be classified. */
struct GstEvent {
  GstStructure *structure;
  GstCaps *caps;
};

/* Structure names verified in libgstreamer 1.28.9. Note the uppercase QOS spelling. */
static const char *const event_structure_names[] = {
  "GstEventCaps", "GstEventStreamStart", "GstEventSegment", "GstEventFlushStop",
  "GstEventFlushStart", "GstEventEos", "GstEventTag", "GstEventLatency", "GstEventGap",
  "GstEventQOS", "GstEventSeek", "GstEventStep", "GstEventProtection",
  "GstEventStreamCollection", "GstEventBufferSize", "GstEventSegmentDone",
  "GstEventSelectStreams", "GstEventStreamGroupDone", "GstEventTocCurrent",
  "GstEventTocGlobal", "GstEventTocSelect", "GstEventInstantRateChange",
  "GstEventInstantRateSyncTime", "GstEventLgPrivateVendorSpecificEvent", "caps", "qos",
  "GstTagList-stream", "stream-collection", /* verified spellings on GStreamer 1.24 */
};

/* FakeNamedObject is the shared prefix of the objects whose names the hook reads through the
 * public gst_object_get_name(): pads (EVENT pad= lines) and factories (HOOK create lines). */
struct FakeNamedObject { int refs; const char *name; };

struct GstPad {
  struct FakeNamedObject named;
  /* Our probe: installed via the real-function fake, removed by fake_remove_probe. */
  int probes;
  unsigned long id;
  int (*callback)(GstPad *, void *, void *);
  void *user;
  /* libpf's probe: installed through the interposer, kept separate so it cannot clobber ours. */
  int ext_probes;
  unsigned long ext_id;
  int (*ext_callback)(GstPad *, void *, void *);
  void *ext_user;
  GstElement *parent;
};

struct GstElement {
  int refs;
  const char *name; /* FakeNamedObject prefix: gst_object_get_name() on the pad's parent */
  int property;
  int has_property;
  GstCaps *caps; /* the "caps" property set on audio-app-es */
  GstPad pad;
};

/* Deliberately only one pointer at offset zero. The old info+8 ABI guess would read garbage. */
typedef struct FakeProbeInfo {
  GstEvent *event;
} FakeProbeInfo;

static GstElement element;
static GstElement replacement_element;
static GstStructure carrier_structure;
static GstCaps carrier_caps;
static GstEvent replacement_event;
/* Fake event names mirror the public GStreamer names the hook asks about. */
static int armed;
static uint64_t session;
static int ready_calls;
static int refused_calls;
static int make_calls;
static int make_missing;
static int make_calls_create; /* fake real make calls the create wrapper internally */
static int probe_symbols_missing;
static int add_probe_fail;
static int add_probe_calls;
/* The LG renderer opens after creation: the property only round-trips while a CAPS event runs. */
static int property_ready_on_caps;
static int caps_in_progress;
static int pad_get_parent_missing; /* model a firmware that exports only the macro target */
static int send_result;
static int send_fail_after = -1; /* -1: never; otherwise fail this zero-based send and later */
static int send_calls;
static int nested_return;
static GstEvent *last_sent;
/* The carrier string built at runtime from the negotiated rate, captured by fake_caps_from_string. */
static char last_caps_string[512];
/* audioresample peer-injection fixtures. */
static GstPad audio_queue_pad; /* the peer sink pad (audio-queue:sink) */
static int peer_missing;
static int get_peer_calls;
static int copy_calls;
static int send_to_peer_calls;
static int send_to_probe_calls;
static GstPad *last_send_pad;
static GstElement resample_element;
static GstElement audio_appsrc;
static GstElement video_appsrc;
static GstStructure appsrc_caps_structure;
static GstCaps appsrc_caps = { &appsrc_caps_structure };
static void base_caps(GstStructure *st, int es);
/* Stub for the Rust export used by sink_log(); the device build writes the real event log. */
static char hook_log_blob[8192];
static int hook_log_calls;

/* probeclean seams: the harness emulates the trigger and the neutralizer WITHOUT touching the
 * filesystem or inventing a fake GstPad/GHook private layout. The trigger check is cached once per
 * session; the neutralizer is retried on every sink event until it reports success. */
static int probeclean_check_calls;
static int probeclean_present = 1;
static int neutralize_calls;
/* 1 = a foreign probe was removed, 0 = none yet (waiting, no refusal), -1 = invalid layout. */
static int neutralize_result = 1;
static int neutralize_first_result = -2; /* -2 = no per-test override */
static int fake_probeclean_trigger(void) {
  probeclean_check_calls++;
  return probeclean_present;
}
static int fake_neutralize_renderer_probes(GstPad *pad, uint64_t session) {
  (void)pad;
  int result = neutralize_result;
  if (neutralize_calls == 0 && neutralize_first_result != -2)
    result = neutralize_first_result;
  neutralize_calls++;
  if (result > 0)
    atomic_store_explicit(&renderer_probe_suppressed, 1, memory_order_relaxed);
  else if (result == 0) {
    atomic_store_explicit(&renderer_probe_absent_seen, 1, memory_order_relaxed);
    if (atomic_fetch_add_explicit(&told_no_candidates, 1, memory_order_relaxed) == 0)
      sink_log("session=%llu no external downstream renderer probe yet; retry on next event (num_probes=1)",
               (unsigned long long)session);
  } else
    refuse_carrier(session, "renderer probe layout invalid; no private offsets trusted");
  return result;
}

void nj_pcmhd_hooks_log(const char *message) {
  hook_log_calls++;
  size_t used = strlen(hook_log_blob);
  snprintf(hook_log_blob + used, sizeof(hook_log_blob) - used, "%s\n",
           message ? message : "(null)");
}

int nj_pcmhd_armed_load(void) { return armed; }
void nj_pcmhd_armed_store(int value) { armed = value != 0; }
uint64_t nj_pcmhd_session_load(void) { return session; }
void nj_pcmhd_sink_ready(uint64_t seen) { if (seen == session) ready_calls++; }
void nj_pcmhd_sink_refused(uint64_t seen) { if (seen == session) { refused_calls++; armed = 0; } }

struct GstElementFactory { struct FakeNamedObject named; };
static GstElementFactory resample_factory = { { 0, "audioresample" } };
static GstElementFactory audiosink_factory = { { 0, "audiosink" } };
static GstElementFactory identity_factory = { { 0, "identity" } };
static GstElementFactory appsrc_factory = { { 0, "appsrc" } };
static int fake_create_count;
static int create_missing;
static int appsrc_video_next; /* test fixture: return video-app-es from the next appsrc creation */

static GstElement *fake_make(const char *factory, const char *name) {
  make_calls++;
  /* Real GStreamer's make may be implemented through create; exercise that nested callsite. */
  if (make_calls_create)
    return gst_element_factory_create(&audiosink_factory, name);
  if (factory && !strcmp(factory, "audioresample"))
    return &resample_element;
  if (factory && !strcmp(factory, "appsrc"))
    return appsrc_video_next ? &video_appsrc : &audio_appsrc;
  if (!factory || strcmp(factory, "audiosink"))
    return &replacement_element;
  return make_calls % 2 ? &element : &replacement_element;
}

static GstElement *fake_create(GstElementFactory *factory, const char *name) {
  (void)name;
  fake_create_count++;
  if (factory && !strcmp(factory->named.name, "audioresample"))
    return &resample_element;
  if (factory && !strcmp(factory->named.name, "appsrc"))
    return appsrc_video_next ? &video_appsrc : &audio_appsrc;
  if (!factory || strcmp(factory->named.name, "audiosink"))
    return &replacement_element;
  return fake_create_count % 2 ? &element : &replacement_element;
}

/* Public gst_object_get_name() ABI: a g_free-able copy in production. The fake returns the
 * fixture's static string (fake_g_free is a no-op); both pads and factories share the prefix. */
static const char *fake_object_get_name(void *object) {
  return object ? ((struct FakeNamedObject *)object)->name : 0;
}
/* The fake name accessor returns static strings, so GLib's real allocator is not involved. */
static void fake_g_free(void *ptr) { (void)ptr; }

static GstPad *fake_get_static_pad(GstElement *sink, const char *name) {
  assert(name && (!strcmp(name, "sink") || !strcmp(name, "src")));
  sink->pad.named.name = name;
  sink->pad.named.refs++;
  sink->pad.parent = sink;
  return &sink->pad;
}

/* gst_pad_get_parent (macro) / gst_object_get_parent (exported) return a full reference. */
static GstElement *fake_pad_get_parent(GstPad *pad) {
  if (!pad || !pad->parent)
    return 0;
  pad->parent->refs++;
  return pad->parent;
}

static unsigned long fake_add_probe(GstPad *pad, unsigned int mask, int (*callback)(GstPad *, void *, void *), void *user, void (*destroy)(void *)) {
  (void)destroy;
  assert(mask == PCMHD_EVENT_PROBE_MASK || mask == PCMHD_SRC_PROBE_MASK);
  if (add_probe_fail)
    return 0;
  add_probe_calls++;
  pad->probes++;
  pad->id = 1000 + pad->probes;
  pad->callback = callback;
  pad->user = user;
  return pad->id;
}

/* The REAL gst_pad_add_probe the interposer forwards to, distinct from the fake our hook uses. */
static unsigned long real_add_probe_calls;
static GstPad *last_real_add_probe_pad;
static unsigned int last_real_add_probe_mask;
static int (*last_real_add_probe_callback)(GstPad *, void *, void *);
static unsigned long fake_real_add_probe(GstPad *pad, unsigned int mask,
                                         int (*callback)(GstPad *, void *, void *),
                                         void *user, void (*destroy)(void *)) {
  (void)destroy;
  real_add_probe_calls++;
  last_real_add_probe_pad = pad;
  last_real_add_probe_mask = mask;
  last_real_add_probe_callback = callback;
  pad->ext_probes++;
  pad->ext_id = 5000 + real_add_probe_calls;
  pad->ext_callback = callback;
  pad->ext_user = user;
  return pad->ext_id;
}

static void fake_remove_probe(GstPad *pad, unsigned long id) {
  assert(id == pad->id);
  if (pad->probes > 0)
    pad->probes--;
}

/* gst_pad_get_peer returns a full reference to the downstream sink pad. The hook releases it. */
static GstPad *fake_get_peer(GstPad *pad) {
  get_peer_calls++;
  if (!pad || peer_missing)
    return 0;
  audio_queue_pad.named.refs++;
  return &audio_queue_pad;
}

/* No pad has current caps in the harness unless a test asks for them. */
static GstCaps *fake_get_current_caps(GstPad *pad) { (void)pad; return 0; }

/* Fire our probe first, then libpf's (now a no-op) probe: both see the same event. */
static int fake_fire_pad_callbacks(GstPad *pad, GstEvent *event) {
  FakeProbeInfo info = { event };
  int ret = 0;
  if (pad->callback)
    ret = pad->callback(pad, &info, pad->user);
  if (pad->ext_callback) {
    int ext_ret = pad->ext_callback(pad, &info, pad->ext_user);
    if (ext_ret)
      ret = ext_ret;
  }
  return ret;
}

static int fake_send_event(GstPad *pad, GstEvent *event) {
  int call_index = send_calls++;
  int ok = send_result && (send_fail_after < 0 || call_index < send_fail_after);
  last_sent = event;
  last_send_pad = pad;
  if (pad == &audio_queue_pad)
    send_to_peer_calls++;
  else if (probe_pad && pad == probe_pad)
    send_to_probe_calls++;
  if (ok)
    nested_return = fake_fire_pad_callbacks(pad, event);
  return ok;
}

/* The nested replacement CAPS carries a GstEventCaps structure, like the real gst_event_new_caps. */
static GstStructure caps_event_structure = { .name = "GstEventCaps" };
/* Opaque GstSegment storage: only the public init function is allowed to touch it. */
static int segment_init_calls;
static void fake_segment_init(void *segment, unsigned int format) {
  segment_init_calls++;
  assert(format == 3); /* GST_FORMAT_TIME */
  memset(segment, 0, 128);
}
static GstStructure segment_structures[2] = {
  { .name = "GstEventSegment" }, { .name = "GstEventSegment" },
};
static GstEvent segment_events[2];
static int new_segment_calls;
static GstEvent *fake_event_new_segment(const void *segment) {
  (void)segment;
  int slot = new_segment_calls++ % 2;
  segment_events[slot].structure = &segment_structures[slot];
  segment_events[slot].caps = 0;
  return &segment_events[slot];
}

static GstEvent *fake_event_new_caps(GstCaps *caps) {
  replacement_event.structure = &caps_event_structure;
  replacement_event.caps = caps;
  return &replacement_event;
}

/* Public gst_event_copy ABI: a distinct event carrying the same structure, consumed by send_event. */
static GstStructure copied_event_structure;
static GstEvent copied_event;
static GstEvent *fake_event_copy(const GstEvent *event) {
  copy_calls++;
  if (!event)
    return 0;
  memset(&copied_event_structure, 0, sizeof(copied_event_structure));
  if (event->structure)
    copied_event_structure = *event->structure;
  copied_event.structure = event->structure ? &copied_event_structure : 0;
  copied_event.caps = event->caps;
  return &copied_event;
}

static void fake_event_parse_caps(GstEvent *event, GstCaps **caps) { *caps = event->caps; }
static GstEvent *fake_probe_info_get_event(GstPadProbeInfo *info) { return ((FakeProbeInfo *)info)->event; }
/* Public gst_event_has_name() ABI: compare the EVENT STRUCTURE name; no structure => FALSE. */
static int fake_event_has_name(const GstEvent *event, const char *name) {
  return event && event->structure && event->structure->name
    && !strcmp(event->structure->name, name);
}
/* Public gst_event_get_structure() ABI: borrowed structure, NULL for events with none. */
static const GstStructure *fake_event_get_structure(GstEvent *event) {
  return event ? event->structure : 0;
}
static GstCaps *fake_caps_from_string(const char *caps) {
  snprintf(last_caps_string, sizeof(last_caps_string), "%s", caps ? caps : "");
  if (strstr(caps, "data-rate=(int)192000")) {
    assert(strstr(caps, "channels=(int)8"));
    assert(strstr(caps, "clock-x4=(boolean)true"));
    assert(strstr(caps, "es=(boolean)true"));
    assert(strstr(caps, "codec-str=(string)mat"));
    return &carrier_caps;
  }
  /* The plain audio-app-es caps: no carrier fields, rate 48000, 8 channels. */
  if (strstr(caps, "rate=(int)48000") && strstr(caps, "channel-mask=(bitmask)0xc3f")) {
    base_caps(&appsrc_caps_structure, 0);
    appsrc_caps_structure.rate = 48000;
    return &appsrc_caps;
  }
  return 0;
}
static GstStructure *fake_caps_get_structure(const GstCaps *caps, unsigned int index) { return index == 0 ? caps->structure : 0; }
static const char *fake_structure_get_name(const GstStructure *st) { return st->name; }
static const char *fake_structure_get_string(const GstStructure *st, const char *field) {
  if (!strcmp(field, "format")) return st->format;
  if (!strcmp(field, "layout")) return st->layout;
  if (!strcmp(field, "codec-str")) return st->codec;
  return 0;
}
static int fake_structure_get_int(const GstStructure *st, const char *field, int *value) {
  if (!strcmp(field, "rate")) *value = st->rate;
  else if (!strcmp(field, "channels")) *value = st->channels;
  else if (!strcmp(field, "data-rate")) *value = st->data_rate;
  else if (!strcmp(field, "data-channels")) *value = st->data_channels;
  else if (!strcmp(field, "data-bps")) *value = st->data_bps;
  else return 0;
  return 1;
}
static int fake_structure_get_uint(const GstStructure *st, const char *field, unsigned int *value) {
  if (strcmp(field, "acmod")) return 0;
  *value = st->acmod;
  return 1;
}
static int fake_structure_get_uint64(const GstStructure *st, const char *field, uint64_t *value) {
  if (strcmp(field, "channel-mask")) return 0;
  *value = st->channel_mask;
  return 1;
}
static int fake_structure_get_boolean(const GstStructure *st, const char *field, int *value) {
  if (!strcmp(field, "es")) {
    if (st->es < 0) return 0;
    *value = st->es;
    return 1;
  }
  if (!strcmp(field, "clock-x4")) {
    *value = st->clock_x4;
    return 1;
  }
  return 0;
}
static void fake_mini_object_unref(void *object) {
  assert(object == &carrier_caps || object == &appsrc_caps
         || object == &segment_events[0] || object == &segment_events[1]);
}
/* Both GstPad and GstElement start with a reference count. */
struct FakeRefObject { int refs; };
static void fake_object_unref(void *object) {
  struct FakeRefObject *o = object;
  assert(o && o->refs > 0);
  o->refs--;
}
static void *fake_object_ref(void *object) {
  struct FakeRefObject *o = object;
  assert(o && o->refs >= 0);
  o->refs++;
  return object;
}
static void fake_g_object_set(void *object, const char *property, ...) {
  GstElement *element = object;
  va_list args;
  if (!strcmp(property, "pcm-multi-ch")) {
    va_start(args, property);
    int value = va_arg(args, int);
    (void)va_arg(args, int); /* documented varargs terminator */
    va_end(args);
    if (property_ready_on_caps && !caps_in_progress)
      return; /* renderer not open yet: the setter would silently fail */
    if (element->has_property)
      element->property = value;
  } else if (!strcmp(property, "caps")) {
    va_start(args, property);
    GstCaps *caps = va_arg(args, GstCaps *);
    (void)va_arg(args, int); /* documented varargs terminator */
    va_end(args);
    element->caps = caps;
  } else {
    assert(0 && "unexpected GObject property");
  }
}
static void fake_g_object_get(void *object, const char *property, ...) {
  GstElement *sink = object;
  va_list args;
  assert(!strcmp(property, "pcm-multi-ch"));
  va_start(args, property);
  int *value = va_arg(args, int *);
  (void)va_arg(args, int); /* documented varargs terminator */
  va_end(args);
  if (property_ready_on_caps && !caps_in_progress) {
    *value = 0; /* the cached flag is still false before CAPS */
    return;
  }
  if (sink->has_property)
    *value = sink->property;
}

void *__wrap_dlopen(const char *soname, int flags) {
  (void)flags;
  return !strcmp(soname, "libgstreamer-1.0.so.0") || !strcmp(soname, "libgobject-2.0.so.0")
    ? (void *)(uintptr_t)1 : 0;
}

void *__wrap_dlsym(void *handle, const char *name) {
  (void)handle;
  if (!strcmp(name, "gst_element_factory_make")) return make_missing ? 0 : (void *)fake_make;
  if (!strcmp(name, "gst_element_factory_create")) return create_missing ? 0 : (void *)fake_create;
#define SYM(symbol, function) if (!strcmp(name, symbol)) return (void *)function
  /* Not a probe symbol: the create wrapper needs the factory name even when probes are missing. */
  SYM("gst_object_get_name", fake_object_get_name);
  SYM("g_free", fake_g_free);
  /* GLib exposes G_TYPE_INSTANCE_GET_CLASS as a macro, not an exported function. */
  if (!strcmp(name, "g_type_instance_get_class")) return 0;
  if (probe_symbols_missing) return 0;
  SYM("gst_element_get_static_pad", fake_get_static_pad);
  if (!strcmp(name, "gst_pad_get_parent")) return pad_get_parent_missing ? 0 : (void *)fake_pad_get_parent;
  SYM("gst_object_get_parent", fake_pad_get_parent);
  /* RTLD_NEXT (glibc: (void *) -1) resolves the REAL function for our interposer; a dlsym on the
   * gstreamer handle resolves the fake used by our own probe installation. */
  if (!strcmp(name, "gst_pad_add_probe"))
    return handle == (void *)-1 ? (void *)fake_real_add_probe : (void *)fake_add_probe;
  SYM("gst_pad_remove_probe", fake_remove_probe);
  SYM("gst_pad_send_event", fake_send_event);
  SYM("gst_pad_get_current_caps", fake_get_current_caps);
  SYM("gst_pad_get_peer", fake_get_peer);
  SYM("gst_segment_init", fake_segment_init);
  SYM("gst_event_new_segment", fake_event_new_segment);
  SYM("gst_event_copy", fake_event_copy);
  SYM("gst_event_new_caps", fake_event_new_caps);
  SYM("gst_event_parse_caps", fake_event_parse_caps);
  SYM("gst_pad_probe_info_get_event", fake_probe_info_get_event);
  SYM("gst_event_has_name", fake_event_has_name);
  SYM("gst_event_get_structure", fake_event_get_structure);
  SYM("gst_caps_from_string", fake_caps_from_string);
  SYM("gst_caps_get_structure", fake_caps_get_structure);
  SYM("gst_structure_get_name", fake_structure_get_name);
  SYM("gst_structure_get_int", fake_structure_get_int);
  SYM("gst_structure_get_uint", fake_structure_get_uint);
  SYM("gst_structure_get_uint64", fake_structure_get_uint64);
  SYM("gst_structure_get_string", fake_structure_get_string);
  SYM("gst_structure_get_boolean", fake_structure_get_boolean);
  SYM("gst_mini_object_unref", fake_mini_object_unref);
  SYM("gst_object_unref", fake_object_unref);
  SYM("gst_object_ref", fake_object_ref);
  SYM("g_object_set", fake_g_object_set);
  SYM("g_object_get", fake_g_object_get);
#undef SYM
  return 0;
}

static void base_caps(GstStructure *st, int es) {
  memset(st, 0, sizeof(*st));
  st->name = "audio/x-raw";
  st->format = "S16LE";
  st->layout = "interleaved";
  st->rate = 192000;
  st->channels = 8;
  st->es = es;
  st->clock_x4 = 1;
  st->codec = "mat";
  st->data_rate = 192000;
  st->data_channels = 8;
  st->data_bps = 16;
  st->acmod = 0;
  st->channel_mask = 0xc3f;
}

static void reset(void) {
  nj_pcmhd_disarm();
  memset(&s, 0, sizeof(s));
  probe_pad = 0;
  probe_id = 0;
  memset(src_probes, 0, sizeof(src_probes));
  src_probes_count = 0;
  in_src_rewrite = 0;
  memset(&element, 0, sizeof(element));
  memset(&replacement_element, 0, sizeof(replacement_element));
  memset(&resample_element, 0, sizeof(resample_element));
  memset(&audio_appsrc, 0, sizeof(audio_appsrc));
  memset(&video_appsrc, 0, sizeof(video_appsrc));
  element.has_property = replacement_element.has_property = 1;
  element.name = "lgaudiorender0";
  replacement_element.name = "lgaudiorender1";
  resample_element.name = "audioresample0";
  audio_appsrc.name = "audio-app-es";
  video_appsrc.name = "video-app-es";
  base_caps(&carrier_structure, 1);
  carrier_caps.structure = &carrier_structure;
  memset(&appsrc_caps_structure, 0, sizeof(appsrc_caps_structure));
  memset(&replacement_event, 0, sizeof(replacement_event));
  armed = 0;
  session = 1;
  ready_calls = refused_calls = make_calls = 0;
  fake_create_count = 0;
  appsrc_video_next = 0;
  make_calls_create = 0;
  add_probe_calls = 0;
  real_add_probe_calls = 0;
  last_real_add_probe_pad = 0;
  last_real_add_probe_mask = 0;
  last_real_add_probe_callback = 0;
  hook_log_calls = 0;
  hook_log_blob[0] = 0;
  probeclean_check_calls = 0;
  probeclean_present = 1;
  neutralize_calls = 0;
  neutralize_result = 1;
  neutralize_first_result = -2;
  probeclean_trigger_check = fake_probeclean_trigger;
  renderer_probe_neutralize = fake_neutralize_renderer_probes;
  last_caps_string[0] = 0;
  make_missing = create_missing = probe_symbols_missing = add_probe_fail = 0;
  property_ready_on_caps = 0;
  deferred_enabled = 0; /* the real detached thread would race the fakes */
  caps_in_progress = 0;
  pad_get_parent_missing = 0;
  send_result = 1;
  send_fail_after = -1;
  send_calls = 0;
  nested_return = -1;
  last_sent = 0;
  last_send_pad = 0;
  memset(&audio_queue_pad, 0, sizeof(audio_queue_pad));
  audio_queue_pad.named.name = "audio-queue:sink";
  peer_missing = 0;
  get_peer_calls = 0;
  copy_calls = 0;
  segment_init_calls = 0;
  new_segment_calls = 0;
  memset(segment_events, 0, sizeof(segment_events));
  send_to_peer_calls = 0;
  send_to_probe_calls = 0;
  reset_counters_locked();
}

static int install_for_test(void) {
  armed = 1;
  GstElement *made = gst_element_factory_make("audiosink", 0);
  assert(made);
  assert(make_calls == 1);
  assert(probe_pad && probe_id && probe_pad->probes == 1 && probe_pad->named.refs == 1);
  /* Creation no longer touches pcm-multi-ch; it is set on CAPS. */
  assert(element.property == 0 && replacement_element.property == 0);
  return 0;
}

/* structure_name == NULL models an event with no structure (flush-start, eos). */
static int invoke_event(const char *structure_name, GstStructure *st) {
  GstStructure structure;
  memset(&structure, 0, sizeof(structure));
  structure.name = structure_name;
  GstCaps caps = { st };
  GstEvent event = { structure_name ? &structure : 0, &caps };
  FakeProbeInfo info = { &event };
  assert(probe_pad && probe_pad->callback);
  caps_in_progress = 1;
  int got = probe_pad->callback(probe_pad, &info, probe_pad->user);
  caps_in_progress = 0;
  return got;
}

static int invoke_caps(GstStructure *st) {
  return invoke_event("GstEventCaps", st);
}

static int install_resample_for_test(void) {
  armed = 1;
  GstElement *made = gst_element_factory_make("audioresample", 0);
  assert(made == &resample_element);
  assert(src_probes_count == 1 && src_probes[0].pad && src_probes[0].id);
  assert(src_probes[0].pad->probes == 1 && src_probes[0].pad->named.refs == 1);
  assert(!probe_pad); /* the audioresample path must not install a sink probe */
  return 0;
}

/* The sticky-event tests need both probes: the src probe to receive the event, the sink probe
 * (probe_pad) to receive the direct copy that bypasses the queue. */
static void install_sink_and_resample_for_test(void) {
  armed = 1;
  assert(gst_element_factory_make("audiosink", 0));
  assert(probe_pad && probe_id && probe_pad->probes == 1);
  assert(gst_element_factory_make("audioresample", 0));
  assert(src_probes_count == 1 && src_probes[0].pad && src_probes[0].id);
}

static int invoke_resample_event(const char *structure_name, GstStructure *st) {
  GstStructure structure;
  memset(&structure, 0, sizeof(structure));
  structure.name = structure_name;
  GstCaps caps = { st };
  GstEvent event = { structure_name ? &structure : 0, &caps };
  FakeProbeInfo info = { &event };
  assert(src_probes_count && src_probes[0].pad && src_probes[0].pad->callback);
  return src_probes[0].pad->callback(src_probes[0].pad, &info, src_probes[0].pad->user);
}

static int count_needles(const char *blob, const char *needle) {
  int n = 0;
  const char *p = blob;
  while ((p = strstr(p, needle)) != NULL) {
    n++;
    p += strlen(needle);
  }
  return n;
}

static void expect_caps(int expected, GstStructure *st, const char *what) {
  int got = invoke_caps(st);
  if (got != expected) {
    fprintf(stderr,
            "CAPS case '%s': got=%d expected=%d armed=%d ready=%d refused=%d sends=%d\n",
            what, got, expected, armed, ready_calls, refused_calls, send_calls);
  }
  assert(got == expected);
}

static void test_disarmed_and_non_audio_need_only_real_make(void) {
  uint64_t before = nj_pcmhd_make_calls();
  reset();
  probe_symbols_missing = 1;
  assert(gst_element_factory_make("identity", 0));
  assert(make_calls == 1 && s.make_ready && !s.probe_ready);
  assert(strstr(hook_log_blob, "HOOK make factory=identity armed=0 session=1"));
  assert(hook_log_calls == 1); /* one line per factory name per session */
  assert(gst_element_factory_make("identity", 0));
  assert(hook_log_calls == 1);
  assert(gst_element_factory_make("audiosink", 0));
  assert(make_calls == 3 && !probe_pad && refused_calls == 0);
  assert(strstr(hook_log_blob, "HOOK make factory=audiosink armed=0 session=1"));
  assert(nj_pcmhd_make_calls() == before + 3);

  reset();
  probe_symbols_missing = 1;
  armed = 1;
  assert(gst_element_factory_make("identity", 0));
  assert(make_calls == 1 && !s.probe_ready && refused_calls == 0);
  assert(strstr(hook_log_blob, "HOOK make factory=identity armed=1 session=1"));

  reset();
  probe_symbols_missing = 1;
  armed = 1;
  assert(gst_element_factory_make("audiosink", 0));
  assert(make_calls == 1 && refused_calls == 1 && armed == 0 && !probe_pad);
  assert(strstr(hook_log_blob, "HOOK make factory=audiosink armed=1 session=1"));
}

static void test_factory_create_forwards_diagnoses_and_installs(void) {
  uint64_t make_before = nj_pcmhd_make_calls();
  uint64_t create_before = nj_pcmhd_create_calls();

  reset();
  assert(gst_element_factory_create(&identity_factory, 0) == &replacement_element);
  assert(fake_create_count == 1 && !probe_pad && refused_calls == 0);
  assert(nj_pcmhd_create_calls() == create_before + 1);
  assert(nj_pcmhd_make_calls() == make_before);
  assert(strstr(hook_log_blob, "HOOK create factory=identity armed=0 session=1"));
  assert(hook_log_calls == 1); /* repeated factory in one session is logged once */
  gst_element_factory_create(&identity_factory, 0);
  assert(fake_create_count == 2 && hook_log_calls == 1);

  /* make and create are distinguishable even for the same factory name and session. */
  gst_element_factory_make("identity", 0);
  assert(strstr(hook_log_blob, "HOOK make factory=identity armed=0 session=1"));
  assert(hook_log_calls == 2);

  reset();
  armed = 1;
  assert(gst_element_factory_create(&audiosink_factory, 0));
  assert(fake_create_count == 1 && probe_pad && probe_id && refused_calls == 0);
  assert(strstr(hook_log_blob, "HOOK create factory=audiosink armed=1 session=1"));
  nj_pcmhd_disarm();

  reset();
  probe_symbols_missing = 1;
  armed = 1;
  assert(gst_element_factory_create(&audiosink_factory, 0));
  assert(refused_calls == 1 && armed == 0 && !probe_pad);

  reset();
  create_missing = 1;
  armed = 1;
  assert(gst_element_factory_create(&audiosink_factory, 0) == 0);
  assert(fake_create_count == 0 && refused_calls == 0);
  assert(strstr(hook_log_blob, "NOT ARMED: real gst_element_factory_create unavailable"));
}

static void test_nested_create_from_real_make_is_silent(void) {
  uint64_t make_before = nj_pcmhd_make_calls();
  uint64_t create_before = nj_pcmhd_create_calls();

  /* Real make is implemented through create in this fixture. The nested create must be a plain
   * forward: no create counter, no HOOK line, and only make's single probe installation. */
  reset();
  armed = 1;
  make_calls_create = 1;
  assert(gst_element_factory_make("audiosink", 0));
  assert(make_calls == 1 && fake_create_count == 1);
  assert(nj_pcmhd_make_calls() == make_before + 1);
  assert(nj_pcmhd_create_calls() == create_before);
  assert(strstr(hook_log_blob, "HOOK make factory=audiosink armed=1 session=1"));
  assert(!strstr(hook_log_blob, "HOOK create"));
  assert(add_probe_calls == 1 && probe_pad && probe_pad->probes == 1);
  nj_pcmhd_disarm();

  /* A direct create is still a real callsite: counted, logged and installed as before. */
  reset();
  armed = 1;
  assert(gst_element_factory_create(&audiosink_factory, 0));
  assert(nj_pcmhd_create_calls() == create_before + 1);
  assert(strstr(hook_log_blob, "HOOK create factory=audiosink armed=1 session=1"));
  assert(add_probe_calls == 1 && probe_pad && probe_pad->probes == 1);
  nj_pcmhd_disarm();
}

static void test_pad_refs_install_replace_failure_and_disarm(void) {
  reset();
  install_for_test();
  GstPad *first = probe_pad;
  assert(first->named.refs == 1);
  armed = 1;
  assert(gst_element_factory_make("audiosink", 0));
  assert(make_calls == 2 && first->named.refs == 0 && first->probes == 0);
  assert(probe_pad && probe_pad->named.refs == 1 && probe_pad->probes == 1);
  nj_pcmhd_disarm();
  assert(!probe_pad && probe_id == 0 && probe_pad == 0);
  assert(element.pad.named.refs == 0 && replacement_element.pad.named.refs == 0);

  reset();
  add_probe_fail = 1;
  armed = 1;
  assert(gst_element_factory_make("audiosink", 0));
  assert(refused_calls == 1 && !probe_pad && probe_id == 0);
  assert(element.pad.named.refs == 0 && replacement_element.pad.named.refs == 0);
}

static void test_caps_false_absent_nonboolean_incomplete_and_complete(void) {
  const int es_values[] = { -1, 0, -2 };
  for (unsigned i = 0; i < sizeof(es_values) / sizeof(es_values[0]); i++) {
    reset();
    install_for_test();
    GstStructure st;
    base_caps(&st, es_values[i]);
    char what[64];
    snprintf(what, sizeof(what), "es fixture %d", es_values[i]);
    expect_caps(PCMHD_PROBE_OK, &st, what);
    /* The sink never sends from its own probe: the non-carrier CAPS schedules the deferred thread
     * (disabled here) and nothing else happens; no refusal, no feed. */
    assert(send_calls == 0 && ready_calls == 0 && refused_calls == 0 && armed == 1);
    nj_pcmhd_disarm();
  }

  reset();
  install_for_test();
  GstStructure incomplete;
  base_caps(&incomplete, 1);
  incomplete.data_bps = 8; /* es=true but incomplete: the upstream rewrite must supply the fields */
  expect_caps(PCMHD_PROBE_OK, &incomplete, "es=true but incomplete carrier fields");
  assert(send_calls == 0 && ready_calls == 0 && refused_calls == 0 && armed == 1);
  nj_pcmhd_disarm();

  reset();
  install_for_test();
  GstStructure complete;
  base_caps(&complete, 1);
  expect_caps(PCMHD_PROBE_OK, &complete, "complete carrier bypass");
  assert(send_calls == 0 && ready_calls == 0 && refused_calls == 0); /* full ready gate is not satisfied */
  /* libpf/queue strips channel-mask on this firmware: mask=0 is still a complete carrier because
   * channels=8 is authoritative. It still does not satisfy the stream-start/segment/probe gate. */
  complete.channel_mask = 0;
  expect_caps(PCMHD_PROBE_OK, &complete, "complete carrier with mask=0");
  assert(ready_calls == 0 && refused_calls == 0);
  nj_pcmhd_disarm();
}

static void test_sink_refuses_non_carrier_without_sending_an_event(void) {
  reset();
  install_for_test();
  send_result = 0; /* irrelevant: the sink must not call send_event at all */
  GstStructure st;
  base_caps(&st, 0);
  expect_caps(PCMHD_PROBE_OK, &st, "non-carrier CAPS schedules the deferred send, never a re-entrant one");
  assert(send_calls == 0 && refused_calls == 0 && ready_calls == 0 && armed == 1);
  nj_pcmhd_disarm();
}

static void test_missing_property_and_unexpected_caps_refuse_feed(void) {
  /* A missing property no longer refuses at creation; it refuses on CAPS and preserves the event. */
  reset();
  element.has_property = 0;
  armed = 1;
  assert(gst_element_factory_make("audiosink", 0));
  assert(refused_calls == 0 && probe_pad && probe_pad->probes == 1);
  GstStructure missing;
  base_caps(&missing, 0);
  expect_caps(PCMHD_PROBE_OK, &missing, "pcm-multi-ch missing on CAPS preserves original");
  assert(refused_calls == 1 && ready_calls == 0 && send_calls == 0 && armed == 0);
  nj_pcmhd_disarm();

  reset();
  install_for_test();
  GstStructure st;
  base_caps(&st, 0);
  st.rate = 48000;
  st.channels = 2;
  expect_caps(PCMHD_PROBE_OK, &st, "unexpected negotiated shape refuses feed");
  assert(refused_calls == 1 && ready_calls == 0 && armed == 0 && send_calls == 0);
  nj_pcmhd_disarm();

  /* 96 kHz is a known rate but not one of the three accepted shapes. */
  reset();
  install_for_test();
  base_caps(&st, 0);
  st.rate = 96000;
  expect_caps(PCMHD_PROBE_OK, &st, "96000 is still refused");
  assert(refused_calls == 1 && ready_calls == 0 && armed == 0 && send_calls == 0);
  nj_pcmhd_disarm();
}

static void test_event_log_counts_and_probe_timing(void) {
  uint64_t e0, c0, s0, f0;
  reset();
  property_ready_on_caps = 1;
  armed = 1;
  assert(gst_element_factory_make("audiosink", 0));
  assert(strstr(hook_log_blob, "probe installed at"));
  nj_pcmhd_event_counts(&e0, &c0, &s0, &f0);

  invoke_event("GstEventStreamStart", &carrier_structure);
  invoke_event(NULL, &carrier_structure); /* flush-start: no structure -> other, st=? */
  invoke_event("GstEventFlushStop", &carrier_structure);
  GstStructure complete;
  base_caps(&complete, 1);
  expect_caps(PCMHD_PROBE_OK, &complete, "complete carrier bypass");
  invoke_event("GstEventSegment", &carrier_structure);
  invoke_event(NULL, &carrier_structure); /* eos: no structure -> other, st=? */
  invoke_event("GstEventLgPrivateVendorSpecificEvent", &carrier_structure);

  uint64_t e1, c1, s1, f1;
  nj_pcmhd_event_counts(&e1, &c1, &s1, &f1);
  assert(e1 == e0 + 7 && c1 == c0 + 1 && s1 == s0 + 1 && f1 == f0 + 1);
  assert(strstr(hook_log_blob, "EVENT session=1 pad=sink type=caps st=GstEventCaps"));
  assert(strstr(hook_log_blob, "EVENT session=1 pad=sink type=stream-start st=GstEventStreamStart"));
  assert(strstr(hook_log_blob, "EVENT session=1 pad=sink type=other st=?"));
  assert(strstr(hook_log_blob, "EVENT session=1 pad=sink type=flush-stop st=GstEventFlushStop"));
  assert(strstr(hook_log_blob, "EVENT session=1 pad=sink type=segment st=GstEventSegment"));
  assert(strstr(hook_log_blob,
                "EVENT session=1 pad=sink type=other st=GstEventLgPrivateVendorSpecificEvent"));
  assert(!strstr(hook_log_blob, "type=unknown")); /* the old GType-function bug */

  /* Bounded sequence: 64 type lines, then exactly one suppression line. */
  for (int i = 0; i < 70; i++)
    invoke_event("GstEventStreamStart", &carrier_structure);
  assert(count_needles(hook_log_blob, "EVENT session=1 pad=sink type=") == PCMHD_EVENT_LOG_CAP);
  assert(count_needles(hook_log_blob, "suppressed after 64 events") == 1);
  nj_pcmhd_event_counts(&e1, &c1, &s1, &f1);
  assert(e1 == e0 + 77);

  nj_pcmhd_disarm();
  assert(strstr(hook_log_blob, "probe removed after"));
  hook_log_blob[0] = 0;
  hook_log_calls = 0;
  nj_pcmhd_disarm();
  assert(!strstr(hook_log_blob, "probe removed after"));
}

static void test_multi_ch_is_set_on_caps_not_at_creation(void) {
  /* fallback=1 models GStreamer 1.x: only gst_object_get_parent is exported, the public
   * gst_pad_get_parent is a macro. Both paths must reach the same CAPS-time handshake. */
  for (int fallback = 0; fallback <= 1; fallback++) {
    reset();
    pad_get_parent_missing = fallback;
    property_ready_on_caps = 1;
    armed = 1;
    assert(gst_element_factory_make("audiosink", 0));
    assert(refused_calls == 0 && probe_pad && probe_pad->probes == 1);
    assert(strstr(hook_log_blob, "audiosink found: probe"));
    assert(!strstr(hook_log_blob, "pcm-multi-ch verified on CAPS"));
    assert(element.property == 0); /* creation must not touch the property */

    GstStructure st;
    base_caps(&st, 1); /* complete carrier: the upstream probe already did the rewrite */
    expect_caps(PCMHD_PROBE_OK, &st, "pcm-multi-ch becomes true on CAPS");
    assert(strstr(hook_log_blob, "pcm-multi-ch on CAPS = 1"));
    assert(strstr(hook_log_blob, "pcm-multi-ch verified on CAPS"));
    /* The pre-set read distinguishes "already true" from a successful set; the parent name is
     * logged once per installation and confirms the sink pad belongs to the LG renderer. */
    assert(strstr(hook_log_blob, "session=1 pcm-multi-ch before=0"));
    assert(strstr(hook_log_blob, "session=1 caps parent=lgaudiorender0"));
    assert(count_needles(hook_log_blob, "caps parent=") == 1);
    assert(element.property == 1 && ready_calls == 0 && refused_calls == 0 && send_calls == 0);
    assert(element.refs == 0); /* the parent reference from get_parent was released */

    /* A second CAPS in the same session sees before=1 and must NOT repeat the parent line. */
    expect_caps(PCMHD_PROBE_OK, &st, "second CAPS: property already true");
    assert(strstr(hook_log_blob, "session=1 pcm-multi-ch before=1"));
    assert(count_needles(hook_log_blob, "caps parent=") == 1);
    nj_pcmhd_disarm();
  }
}

static void test_structure_name_classification_and_log(void) {
  /* Each known STRUCTURE name (class-style, lowercase fallbacks, GstTagList-stream and lowercase
   * stream-collection from GStreamer 1.24) must produce its label and appear verbatim in st=. */
  struct FakeEventClass { const char *structure; const char *label; };
  static const struct FakeEventClass classes[] = {
    { "GstEventCaps", "caps" }, { "GstEventStreamStart", "stream-start" },
    { "GstEventSegment", "segment" }, { "GstEventFlushStop", "flush-stop" },
    { "GstEventFlushStart", "flush-start" }, { "GstEventEos", "eos" },
    { "GstEventTag", "tag" }, { "GstTagList-stream", "tag" },
    { "GstEventLatency", "latency" }, { "GstEventGap", "gap" },
    { "GstEventStreamCollection", "stream-collection" },
    { "stream-collection", "stream-collection" },
    { "GstEventQOS", "qos" }, { "GstEventSeek", "seek" }, { "GstEventStep", "step" },
    { "GstEventProtection", "protection" },
    { "GstEventBufferSize", "buffersize" }, { "GstEventSegmentDone", "segment-done" },
    { "GstEventSelectStreams", "select-streams" },
    { "GstEventStreamGroupDone", "stream-group-done" },
    { "GstEventTocCurrent", "toc" }, { "GstEventTocGlobal", "toc" },
    { "GstEventTocSelect", "toc" },
    { "GstEventInstantRateChange", "instant-rate-change" },
    { "GstEventInstantRateSyncTime", "instant-rate-sync-time" },
    { "caps", "caps" }, { "qos", "qos" }, /* lowercase compatibility */
  };
  /* Every spelling measured in libgstreamer must be covered by the table or the vendor case. */
  for (unsigned i = 0; i < sizeof(event_structure_names) / sizeof(event_structure_names[0]); i++) {
    int covered = !strcmp(event_structure_names[i], "GstEventLgPrivateVendorSpecificEvent");
    for (unsigned j = 0; !covered && j < sizeof(classes) / sizeof(classes[0]); j++)
      if (!strcmp(event_structure_names[i], classes[j].structure))
        covered = 1;
    assert(covered);
  }
  reset();
  install_for_test();
  uint64_t e0, c0, s0, f0;
  nj_pcmhd_event_counts(&e0, &c0, &s0, &f0);

  for (unsigned i = 0; i < sizeof(classes) / sizeof(classes[0]); i++) {
    hook_log_blob[0] = 0;
    assert(invoke_event(classes[i].structure, &carrier_structure) == PCMHD_PROBE_OK);
    char expected[192];
    snprintf(expected, sizeof(expected), "EVENT session=1 pad=sink type=%s st=%s t=",
             classes[i].label, classes[i].structure);
    if (!strstr(hook_log_blob, expected))
      fprintf(stderr, "missing structure label: %s\nlog: %s\n", expected, hook_log_blob);
    assert(strstr(hook_log_blob, expected));
  }

  /* Vendor-private structure: stable label "other", raw structure name still visible in st=. */
  hook_log_blob[0] = 0;
  assert(invoke_event("GstEventLgPrivateVendorSpecificEvent", &carrier_structure) == PCMHD_PROBE_OK);
  assert(strstr(hook_log_blob,
                "pad=sink type=other st=GstEventLgPrivateVendorSpecificEvent t="));

  /* No structure (stock flush-start/eos): "other" and st=?, with no guessed classification. */
  hook_log_blob[0] = 0;
  assert(invoke_event(NULL, &carrier_structure) == PCMHD_PROBE_OK);
  assert(strstr(hook_log_blob, "pad=sink type=other st=? t="));

  uint64_t e1, c1, s1, f1;
  nj_pcmhd_event_counts(&e1, &c1, &s1, &f1);
  assert(e1 == e0 + sizeof(classes) / sizeof(classes[0]) + 2);
  assert(c1 == c0 + 2 && s1 == s0 + 1 && f1 == f0 + 2);
  nj_pcmhd_disarm();
}

static void test_audioresample_caps_via_peer(void) {
  const int rates[] = { 44100, 48000, 192000 };
  GstStructure st;

  for (unsigned i = 0; i < sizeof(rates) / sizeof(rates[0]); i++) {
    reset();
    install_sink_and_resample_for_test();
    base_caps(&st, 0);
    st.rate = rates[i];
    /* The original CAPS always passes through: never DROP from this probe. The synthetic segment
     * is delivered to renderer+peer before the carrier CAPS goes to the peer. */
    assert(invoke_resample_event("GstEventCaps", &st) == PCMHD_PROBE_OK);
    assert(send_calls == 3 && last_send_pad == &audio_queue_pad && last_sent);
    assert(get_peer_calls == 2 && audio_queue_pad.named.refs == 0);
    assert(refused_calls == 0);

    char expected_rate[64];
    snprintf(expected_rate, sizeof(expected_rate), "rate=(int)%d", rates[i]);
    assert(strstr(last_caps_string, expected_rate));
    assert(strstr(last_caps_string, "data-rate=(int)192000"));
    assert(strstr(last_caps_string, "clock-x4=(boolean)true"));
    assert(strstr(last_caps_string, "es=(boolean)true"));
    assert(strstr(last_caps_string, "codec-str=(string)mat"));

    char expected_log[96];
    snprintf(expected_log, sizeof(expected_log),
             "audioresample caps via peer rate=%d ok=1", rates[i]);
    assert(strstr(hook_log_blob, expected_log));

    if (i == 0) {
      assert(invoke_resample_event("GstEventCaps", &st) == PCMHD_PROBE_OK);
      assert(send_calls == 4 && get_peer_calls == 3 && audio_queue_pad.named.refs == 0);
      assert(count_needles(hook_log_blob, "audioresample caps via peer") == 1);
    }
    nj_pcmhd_disarm();
    assert(src_probes_count == 0 && resample_element.pad.probes == 0);
  }

  /* No peer: the renderer gets the synthetic segment, the peer delivery fails closed, and no
   * carrier CAPS is sent. The original CAPS still passes through. */
  reset();
  install_sink_and_resample_for_test();
  peer_missing = 1;
  base_caps(&st, 0);
  st.rate = 48000;
  assert(invoke_resample_event("GstEventCaps", &st) == PCMHD_PROBE_OK);
  assert(send_calls == 1 && send_to_probe_calls == 1 && get_peer_calls == 1);
  assert(refused_calls == 1);
  assert(strstr(hook_log_blob, "synthetic segment sent to peer/renderer ok=0/1"));
  assert(strstr(hook_log_blob, "synthetic segment not delivered; carrier CAPS not sent"));
  nj_pcmhd_disarm();

  /* Refused carrier CAPS peer send: the two segment deliveries succeed, then the third send
   * (carrier CAPS) fails. The original still passes through and the peer reference is released. */
  reset();
  install_sink_and_resample_for_test();
  send_fail_after = 2;
  base_caps(&st, 0);
  st.rate = 48000;
  assert(invoke_resample_event("GstEventCaps", &st) == PCMHD_PROBE_OK);
  assert(send_calls == 3 && get_peer_calls == 2 && audio_queue_pad.named.refs == 0);
  assert(strstr(hook_log_blob, "audioresample caps via peer rate=48000 ok=0"));
  nj_pcmhd_disarm();

  /* Sticky events dropped by libpf's probe are forwarded to the peer AND directly to the sink pad:
   * two distinct copies, two sends. The queue stopped these before the renderer. */
  reset();
  install_sink_and_resample_for_test();
  base_caps(&st, 0);
  assert(invoke_resample_event("GstEventStreamStart", &st) == PCMHD_PROBE_OK);
  assert(copy_calls == 2 && send_calls == 2);
  assert(send_to_peer_calls == 1 && send_to_probe_calls == 1 && last_send_pad == probe_pad);
  assert(get_peer_calls == 1 && audio_queue_pad.named.refs == 0);
  assert(strstr(hook_log_blob, "forwarded stream-start to audioresample peer ok=1"));
  assert(strstr(hook_log_blob, "forwarded stream-start to renderer ok=1"));
  assert(invoke_resample_event("GstEventStreamStart", &st) == PCMHD_PROBE_OK);
  assert(send_calls == 4 && copy_calls == 4 && get_peer_calls == 2);
  assert(count_needles(hook_log_blob, "forwarded stream-start to audioresample peer") == 1);
  assert(count_needles(hook_log_blob, "forwarded stream-start to renderer") == 1);
  nj_pcmhd_disarm();

  reset();
  install_sink_and_resample_for_test();
  base_caps(&st, 0);
  assert(invoke_resample_event("GstEventSegment", &st) == PCMHD_PROBE_OK);
  assert(copy_calls == 2 && send_to_peer_calls == 1 && send_to_probe_calls == 1);
  assert(strstr(hook_log_blob, "forwarded segment to audioresample peer ok=1"));
  assert(strstr(hook_log_blob, "forwarded segment to renderer ok=1"));
  nj_pcmhd_disarm();

  /* A refused send is logged for both paths; the original still passes through. */
  reset();
  install_sink_and_resample_for_test();
  send_result = 0;
  base_caps(&st, 0);
  assert(invoke_resample_event("GstEventSegment", &st) == PCMHD_PROBE_OK);
  assert(send_calls == 2 && send_to_probe_calls == 1 && audio_queue_pad.named.refs == 0);
  assert(strstr(hook_log_blob, "forwarded segment to audioresample peer ok=0"));
  assert(strstr(hook_log_blob, "forwarded segment to renderer ok=0"));
  nj_pcmhd_disarm();

  /* Without a sink probe, only the peer receives the copy: no renderer send or log. */
  reset();
  install_resample_for_test();
  base_caps(&st, 0);
  assert(invoke_resample_event("GstEventStreamStart", &st) == PCMHD_PROBE_OK);
  assert(send_to_peer_calls == 1 && send_to_probe_calls == 0 && copy_calls == 1);
  assert(!strstr(hook_log_blob, "forwarded stream-start to renderer"));
  nj_pcmhd_disarm();

  /* Already-carrier, non-audio and unsupported rate are untouched. */
  reset();
  install_resample_for_test();
  base_caps(&st, 1);
  st.rate = 48000;
  assert(invoke_resample_event("GstEventCaps", &st) == PCMHD_PROBE_OK);
  assert(send_calls == 0 && get_peer_calls == 0);

  reset();
  install_resample_for_test();
  base_caps(&st, 0);
  st.rate = 48000;
  st.name = "video/x-raw";
  assert(invoke_resample_event("GstEventCaps", &st) == PCMHD_PROBE_OK);
  assert(send_calls == 0 && get_peer_calls == 0);

  reset();
  install_resample_for_test();
  base_caps(&st, 0);
  st.rate = 96000;
  assert(invoke_resample_event("GstEventCaps", &st) == PCMHD_PROBE_OK);
  assert(send_calls == 0 && get_peer_calls == 0);
  nj_pcmhd_disarm();

  reset();
  armed = 1;
  assert(gst_element_factory_create(&resample_factory, 0) == &resample_element);
  assert(src_probes_count == 1 && src_probes[0].pad == &resample_element.pad);
  nj_pcmhd_disarm();
  assert(src_probes_count == 0 && resample_element.pad.probes == 0);
}

static void test_audio_appsrc_caps_property(void) {
  /* make: only audio-app-es gets the 48 kHz/8ch caps, once per session. */
  reset();
  armed = 1;
  assert(gst_element_factory_make("appsrc", 0) == &audio_appsrc);
  assert(audio_appsrc.caps == &appsrc_caps);
  assert(appsrc_caps_structure.rate == 48000 && appsrc_caps_structure.channels == 8);
  assert(!strcmp(appsrc_caps_structure.name, "audio/x-raw"));
  assert(!strcmp(appsrc_caps_structure.format, "S16LE"));
  assert(!strcmp(appsrc_caps_structure.layout, "interleaved"));
  assert(strstr(last_caps_string, "rate=(int)48000"));
  assert(strstr(last_caps_string, "channel-mask=(bitmask)0xc3f"));
  assert(strstr(hook_log_blob, "session=1 audio-app-es caps set: S16LE 48000 8ch"));
  assert(count_needles(hook_log_blob, "audio-app-es caps set:") == 1);
  /* A second creation does not repeat the diagnostic. */
  assert(gst_element_factory_make("appsrc", 0) == &audio_appsrc);
  assert(count_needles(hook_log_blob, "audio-app-es caps set:") == 1);
  nj_pcmhd_disarm();

  /* video-app-es is left untouched. */
  reset();
  armed = 1;
  appsrc_video_next = 1;
  assert(gst_element_factory_make("appsrc", 0) == &video_appsrc);
  assert(video_appsrc.caps == 0 && audio_appsrc.caps == 0);
  assert(!strstr(hook_log_blob, "audio-app-es caps set"));
  nj_pcmhd_disarm();

  /* create: same behaviour for audio-app-es. */
  reset();
  armed = 1;
  assert(gst_element_factory_create(&appsrc_factory, 0) == &audio_appsrc);
  assert(audio_appsrc.caps == &appsrc_caps);
  assert(strstr(hook_log_blob, "audio-app-es caps set: S16LE 48000 8ch"));
  nj_pcmhd_disarm();

  /* Disarmed creation never sets the property. */
  reset();
  assert(gst_element_factory_make("appsrc", 0) == &audio_appsrc);
  assert(audio_appsrc.caps == 0);
}

static int libpf_probe_cb(GstPad *pad, void *info, void *user) {
  (void)pad; (void)info; (void)user;
  return 0;
}

static void test_libpf_renderer_probe_suppression(void) {
  int user_marker = 7;
  reset();
  install_for_test();
  GstPad *sink_pad = probe_pad; /* probe_pad becomes NULL on disarm */
  assert(real_add_probe_calls == 0); /* our own probe used the real-function fake, not the export */

  /* libpf's EVENT_DOWNSTREAM probe on the renderer gets a no-op callback but a VALID id, and its
   * user_data/destroy arguments are passed to the real add_probe unchanged. */
  unsigned long id = gst_pad_add_probe(sink_pad, 0x40, libpf_probe_cb, &user_marker, 0);
  assert(id != 0);
  assert(real_add_probe_calls == 1 && last_real_add_probe_pad == sink_pad);
  assert(last_real_add_probe_callback != libpf_probe_cb);
  assert(sink_pad->ext_id == id && sink_pad->ext_user == &user_marker);
  assert(sink_pad->id != 0 && sink_pad->callback != 0); /* our own probe untouched */
  /* The interposer is dvbin-safe but diagnostic only: it cannot satisfy the ready gate. That now
   * requires probeclean, which no add_probe call can trigger. */
  assert(atomic_load_explicit(&renderer_probe_suppressed, memory_order_relaxed) == 0);
  assert(neutralize_calls == 0);
  assert(strstr(hook_log_blob, "suppressed libpf renderer event probe mask=0x40 callback="));
  assert(strstr(hook_log_blob, "replacement id="));
  assert(strstr(hook_log_blob, "ready requires probeclean"));
  assert(gst_pad_add_probe(sink_pad, 0x40, libpf_probe_cb, &user_marker, 0) != 0);
  assert(count_needles(hook_log_blob, "suppressed libpf renderer event probe") == 1);

  /* Another pad or another mask is forwarded verbatim (use a different pad for the other mask so
   * the sink's own/external probe IDs are not disturbed). */
  assert(gst_pad_add_probe(&audio_queue_pad, 0x40, libpf_probe_cb, 0, 0) != 0);
  assert(real_add_probe_calls == 3 && last_real_add_probe_pad == &audio_queue_pad);
  assert(last_real_add_probe_callback == libpf_probe_cb);
  assert(gst_pad_add_probe(&resample_element.pad, 0x200, libpf_probe_cb, 0, 0) != 0);
  assert(real_add_probe_calls == 4 && last_real_add_probe_mask == 0x200);

  /* Once disarmed, even the same pad/mask is forwarded (no suppression outside the session). */
  nj_pcmhd_disarm();
  assert(gst_pad_add_probe(sink_pad, 0x40, libpf_probe_cb, 0, 0) != 0);
  assert(real_add_probe_calls == 5 && last_real_add_probe_callback == libpf_probe_cb);
  nj_pcmhd_disarm(); /* must not assert on the external probe id */
}

static void test_synthetic_segment_gates_ready(void) {
  GstStructure st;
  reset();
  property_ready_on_caps = 1;
  install_sink_and_resample_for_test();
  /* Five ready facts: probe neutralized by probeclean, stream-start and segment seen at the sink,
   * carrier CAPS seen at the sink, synthetic segment delivered. Order is segment -> CAPS. The first
   * sink event performs the trigger-checked neutralization through the no-I/O harness seam. */
  assert(invoke_event("GstEventStreamStart", &carrier_structure) == PCMHD_PROBE_OK);
  assert(neutralize_calls == 1 && probeclean_check_calls == 1);
  assert(atomic_load_explicit(&renderer_probe_suppressed, memory_order_relaxed) == 1);
  assert(atomic_load_explicit(&sink_stream_start_seen, memory_order_relaxed) == 1);
  assert(ready_calls == 0); /* segment and CAPS still missing */

  base_caps(&st, 0);
  st.rate = 48000;
  assert(invoke_resample_event("GstEventCaps", &st) == PCMHD_PROBE_OK);
  assert(segment_init_calls == 1 && new_segment_calls == 2);
  assert(send_to_probe_calls >= 1 && send_to_peer_calls >= 2);
  assert(strstr(hook_log_blob, "synthetic segment sent to peer/renderer ok=1/1"));
  /* The synthetic segment reached the renderer first, but CAPS have not: no feed yet. */
  assert(ready_calls == 0);

  /* Now the renderer sees carrier CAPS: every fact is present, ready fires once. */
  assert(invoke_event("GstEventCaps", &carrier_structure) == PCMHD_PROBE_OK);
  assert(ready_calls == 1);
  assert(strstr(hook_log_blob, "stream-start/segment/carrier CAPS ready; feed may start"));

  /* The later upstream segment is not forwarded again and does not duplicate ready/log. */
  base_caps(&st, 0);
  assert(invoke_resample_event("GstEventSegment", &st) == PCMHD_PROBE_OK);
  assert(segment_init_calls == 1 && new_segment_calls == 2 && ready_calls == 1);
  assert(count_needles(hook_log_blob, "synthetic segment sent") == 1);
  assert(count_needles(hook_log_blob, "stream-start/segment/carrier CAPS ready") == 1);
  nj_pcmhd_disarm();
}

static void test_ready_requires_stream_start(void) {
  GstStructure st;
  reset();
  property_ready_on_caps = 1;
  install_sink_and_resample_for_test();
  /* The first CAPS event neutralizes the probe; the interposer alone would not set the flag. */

  base_caps(&st, 0);
  st.rate = 48000;
  assert(invoke_resample_event("GstEventCaps", &st) == PCMHD_PROBE_OK);
  assert(invoke_event("GstEventCaps", &carrier_structure) == PCMHD_PROBE_OK);
  /* Segment and CAPS are present, but no stream-start: no feed. */
  assert(atomic_load_explicit(&sink_segment_seen, memory_order_relaxed) == 1);
  assert(atomic_load_explicit(&carrier_caps_seen, memory_order_relaxed) == 1);
  assert(ready_calls == 0);

  assert(invoke_event("GstEventStreamStart", &carrier_structure) == PCMHD_PROBE_OK);
  assert(ready_calls == 1);
  nj_pcmhd_disarm();
}

static void test_deferred_caps_path_synthesizes_segment(void) {
  reset();
  property_ready_on_caps = 1;
  install_sink_and_resample_for_test();
  assert(invoke_event("GstEventStreamStart", &carrier_structure) == PCMHD_PROBE_OK);
  assert(neutralize_calls == 1);

  /* The deferred thread bypasses on_resample_event: it must synthesize the segment itself. */
  struct deferred_caps *d = calloc(1, sizeof(*d));
  assert(d);
  d->pad = fake_object_ref(&element.pad); /* deferred_caps_thread releases this extra reference */
  d->rate = 48000;
  d->mask = 0xc3f;
  d->session = session;
  caps_in_progress = 1; /* the renderer is open when the deferred CAPS are delivered */
  deferred_caps_thread(d);
  caps_in_progress = 0;

  assert(atomic_load_explicit(&renderer_probe_suppressed, memory_order_relaxed) == 1);
  assert(atomic_load_explicit(&sink_stream_start_seen, memory_order_relaxed) == 1);
  assert(atomic_load_explicit(&sink_segment_seen, memory_order_relaxed) == 1);
  assert(atomic_load_explicit(&carrier_caps_seen, memory_order_relaxed) == 1);
  assert(atomic_load_explicit(&synthetic_segment_ok, memory_order_relaxed) == 1);
  assert(segment_init_calls == 1 && new_segment_calls == 2);
  assert(send_calls == 3 && send_to_probe_calls == 2 && send_to_peer_calls == 1);
  assert(get_peer_calls == 1 && audio_queue_pad.named.refs == 0);
  assert(strstr(hook_log_blob, "synthetic segment sent to peer/renderer ok=1/1"));
  assert(strstr(hook_log_blob, "deferred carrier caps sent rate=48000 ok=1"));
  assert(strstr(hook_log_blob, "stream-start/segment/carrier CAPS ready; feed may start"));
  assert(ready_calls == 1 && refused_calls == 0);
  assert(element.pad.named.refs == 1); /* only the hook's probe reference remains */
  nj_pcmhd_disarm();
}

/* The trigger is the ONLY path to private-offset reads. With no trigger, the first sink event must
 * check once, never call the neutralizer, refuse the carrier, and never signal ready. The harness
 * fake counts calls and deliberately reads nothing, so no invented GHook layout is involved. */
static void test_probeclean_trigger_absent_never_neutralizes(void) {
  reset();
  install_for_test();
  probeclean_present = 0;

  assert(invoke_event("GstEventStreamStart", &carrier_structure) == PCMHD_PROBE_OK);
  assert(probeclean_check_calls == 1 && neutralize_calls == 0);
  assert(atomic_load_explicit(&renderer_probe_suppressed, memory_order_relaxed) == 0);
  assert(refused_calls == 1 && ready_calls == 0 && armed == 0);
  assert(strstr(hook_log_blob, "probeclean trigger absent; no private offsets read"));
  assert(strstr(hook_log_blob, "REFUSED session=1: renderer probe not neutralized"));
  assert(!strstr(hook_log_blob, "renderer probe id="));

  /* A later event in the same generation neither retries the trigger nor walks a probe list. */
  assert(invoke_event("GstEventSegment", &carrier_structure) == PCMHD_PROBE_OK);
  assert(probeclean_check_calls == 1 && neutralize_calls == 0);
  nj_pcmhd_disarm();
}

/* TV 13b3d861: the first stream-start saw num_probes=1 (only our on_event); the foreign probe
 * appeared later. A "no candidates" result is a WAIT, not a refusal, and the early stream-start
 * must still count because it really reached the renderer. The next sink event retries. */
static void test_probeclean_retries_until_foreign_probe_appears(void) {
  GstStructure st;
  reset();
  property_ready_on_caps = 1;
  install_sink_and_resample_for_test();
  neutralize_first_result = 0; /* first event: no foreign probe yet */
  neutralize_result = 1;       /* next event: it appeared and was removed */

  assert(invoke_event("GstEventStreamStart", &carrier_structure) == PCMHD_PROBE_OK);
  assert(probeclean_check_calls == 1 && neutralize_calls == 1);
  assert(atomic_load_explicit(&renderer_probe_absent_seen, memory_order_relaxed) == 1);
  assert(atomic_load_explicit(&renderer_probe_suppressed, memory_order_relaxed) == 0);
  assert(atomic_load_explicit(&sink_stream_start_seen, memory_order_relaxed) == 1);
  assert(refused_calls == 0 && armed == 1 && ready_calls == 0);
  assert(strstr(hook_log_blob, "no external downstream renderer probe yet; retry on next event"));
  assert(!strstr(hook_log_blob, "REFUSED"));
  assert(count_needles(hook_log_blob, "no external downstream renderer probe yet;") == 1);

  /* The external probe is now present: the NEXT sink event retries and succeeds. */
  assert(invoke_event("GstEventSegment", &carrier_structure) == PCMHD_PROBE_OK);
  assert(neutralize_calls == 2 && probeclean_check_calls == 1);
  assert(atomic_load_explicit(&renderer_probe_suppressed, memory_order_relaxed) == 1);
  assert(atomic_load_explicit(&sink_segment_seen, memory_order_relaxed) == 1);
  assert(refused_calls == 0 && ready_calls == 0); /* segment/caps/synthetic segment still missing */

  /* Remaining ready facts; already suppressed, so no third neutralization. */
  base_caps(&st, 0);
  st.rate = 48000;
  assert(invoke_resample_event("GstEventCaps", &st) == PCMHD_PROBE_OK);
  assert(invoke_event("GstEventCaps", &carrier_structure) == PCMHD_PROBE_OK);
  assert(neutralize_calls == 2 && refused_calls == 0 && ready_calls == 1);
  assert(strstr(hook_log_blob, "stream-start/segment/carrier CAPS ready; feed may start"));
  nj_pcmhd_disarm();
}

/* An invalid private layout is the only immediate fail-closed path; the event is still preserved. */
static void test_probeclean_layout_failure_fails_closed(void) {
  reset();
  install_for_test();
  neutralize_result = -1;
  assert(invoke_event("GstEventStreamStart", &carrier_structure) == PCMHD_PROBE_OK);
  assert(probeclean_check_calls == 1 && neutralize_calls == 1);
  assert(atomic_load_explicit(&renderer_probe_suppressed, memory_order_relaxed) == 0);
  assert(atomic_load_explicit(&renderer_probe_absent_seen, memory_order_relaxed) == 0);
  assert(refused_calls == 1 && ready_calls == 0 && armed == 0);
  assert(strstr(hook_log_blob, "REFUSED session=1: renderer probe layout invalid"));
  nj_pcmhd_disarm();
}

int main(void) {
  test_disarmed_and_non_audio_need_only_real_make();
  test_factory_create_forwards_diagnoses_and_installs();
  test_nested_create_from_real_make_is_silent();
  test_pad_refs_install_replace_failure_and_disarm();
  test_caps_false_absent_nonboolean_incomplete_and_complete();
  test_sink_refuses_non_carrier_without_sending_an_event();
  test_missing_property_and_unexpected_caps_refuse_feed();
  test_multi_ch_is_set_on_caps_not_at_creation();
  test_event_log_counts_and_probe_timing();
  test_structure_name_classification_and_log();
  test_audioresample_caps_via_peer();
  test_audio_appsrc_caps_property();
  test_synthetic_segment_gates_ready();
  test_libpf_renderer_probe_suppression();
  test_ready_requires_stream_start();
  test_deferred_caps_path_synthesizes_segment();
  test_probeclean_trigger_absent_never_neutralizes();
  test_probeclean_retries_until_foreign_probe_appears();
  test_probeclean_layout_failure_fails_closed();
  puts("pcmhd_sink host tests: OK");
  return 0;
}
