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
  int probes;
  unsigned long id;
  int (*callback)(GstPad *, void *, void *);
  void *user;
  GstElement *parent;
};

struct GstElement {
  int refs;
  const char *name; /* FakeNamedObject prefix: gst_object_get_name() on the pad's parent */
  int property;
  int has_property;
  GstCaps *caps_prop;   /* appsrc "caps" property: the last boxed caps set by the hook */
  int caps_sets;
  GstPad pad;
};

/* Deliberately only one pointer at offset zero. The old info+8 ABI guess would read garbage. */
typedef struct FakeProbeInfo {
  GstEvent *event;
} FakeProbeInfo;

static GstElement element;
static GstElement replacement_element;
/* libpf creates two appsrc elements; the array also lets the harness fill/overflow the probe table.
 * The first two names are the ones seen in the TV GStreamer log. */
#define FAKE_APPSRC_COUNT 8
static GstElement appsrc_elements[FAKE_APPSRC_COUNT];
#define appsrc_element appsrc_elements[0]
#define appsrc_video_element appsrc_elements[1]
static const char *const appsrc_names[FAKE_APPSRC_COUNT] = {
  "audio-app-es", "video-app-es", "appsrc2", "appsrc3",
  "appsrc4", "appsrc5", "appsrc6", "appsrc7",
};
static int appsrc_make_count;
static int appsrc_create_count;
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
static unsigned long next_probe_id = 1000;
/* The LG renderer opens after creation: the property only round-trips while a CAPS event runs. */
static int property_ready_on_caps;
static int caps_in_progress;
static int pad_get_parent_missing; /* model a firmware that exports only the macro target */
static int send_result;
static int send_calls;
static int nested_return;
static GstEvent *last_sent;
/* appsrc peer-injection fixtures. libpf's own probe would drop CAPS on the src pad, so the hook
 * sends the replacement to the downstream peer instead. */
static GstPad audio_queue_pad;
static int peer_missing;
static int get_peer_calls;
static GstPad *last_send_pad;
static char last_caps_string[512];
static GstStructure appsrc_replacement_structure;
static GstCaps appsrc_replacement_caps = { &appsrc_replacement_structure };
/* Stub for the Rust export used by sink_log(); the device build writes the real event log. */
static char hook_log_blob[8192];
static int hook_log_calls;

static void base_caps(GstStructure *st, int es);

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
static GstElementFactory audiosink_factory = { { 0, "audiosink" } };
static GstElementFactory identity_factory = { { 0, "identity" } };
static GstElementFactory appsrc_factory = { { 0, "appsrc" } };
static int fake_create_count;
static int create_missing;

static GstElement *fake_make(const char *factory, const char *name) {
  make_calls++;
  /* Real GStreamer's make may be implemented through create; exercise that nested callsite. */
  if (make_calls_create)
    return gst_element_factory_create(&audiosink_factory, name);
  if (factory && !strcmp(factory, "appsrc"))
    return &appsrc_elements[appsrc_make_count++ % FAKE_APPSRC_COUNT];
  if (!factory || strcmp(factory, "audiosink"))
    return &replacement_element;
  return make_calls % 2 ? &element : &replacement_element;
}

static GstElement *fake_create(GstElementFactory *factory, const char *name) {
  (void)name;
  fake_create_count++;
  if (factory && !strcmp(factory->named.name, "appsrc"))
    return &appsrc_elements[appsrc_create_count++ % FAKE_APPSRC_COUNT];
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
  pad->id = next_probe_id++;
  pad->callback = callback;
  pad->user = user;
  return pad->id;
}

static void fake_remove_probe(GstPad *pad, unsigned long id) {
  assert(id == pad->id);
  if (pad->probes > 0)
    pad->probes--;
}

static int fake_send_event(GstPad *pad, GstEvent *event) {
  send_calls++;
  last_sent = event;
  last_send_pad = pad;
  if (send_result && pad->callback) {
    FakeProbeInfo info = { event };
    nested_return = pad->callback(pad, &info, pad->user);
  }
  return send_result;
}

/* gst_pad_get_peer returns a full reference, which the hook must release. The peer is the sink pad
 * of the next element (audio-queue:sink) and has no probe of ours attached. */
static GstPad *fake_get_peer(GstPad *pad) {
  get_peer_calls++;
  if (!pad || peer_missing)
    return 0;
  audio_queue_pad.named.refs++;
  return &audio_queue_pad;
}

/* The nested replacement CAPS carries a GstEventCaps structure, like the real gst_event_new_caps. */
static GstStructure caps_event_structure = { .name = "GstEventCaps" };
static GstEvent *fake_event_new_caps(GstCaps *caps) {
  replacement_event.structure = &caps_event_structure;
  replacement_event.caps = caps;
  return &replacement_event;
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
  if (!strcmp(caps, PCMHD_CAPS))
    return &carrier_caps;
  /* The appsrc peer-injection replacement: parse the fields the hook is required to write. */
  if (strstr(caps, "rate=(int)192000") && strstr(caps, "channels=(int)8")
      && strstr(caps, "format=(string)S16LE") && strstr(caps, "layout=(string)interleaved")) {
    base_caps(&appsrc_replacement_structure, 1);
    return &appsrc_replacement_caps;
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
/* Two fake caps objects exist: the sink carrier caps and the appsrc 192 kHz replacement. Both are
 * handed to gst_mini_object_unref by the hook, so both are legitimate release targets. */
static void fake_mini_object_unref(void *object) {
  assert(object == &carrier_caps || object == &appsrc_replacement_caps);
}
/* Both GstPad and GstElement start with a reference count. */
struct FakeRefObject { int refs; };
static void fake_object_unref(void *object) {
  struct FakeRefObject *o = object;
  assert(o && o->refs > 0);
  o->refs--;
}
static void fake_g_object_set(void *object, const char *property, ...) {
  GstElement *element = object;
  va_list args;
  va_start(args, property);
  if (!strcmp(property, "caps")) {
    GstCaps *caps = va_arg(args, GstCaps *);
    (void)va_arg(args, int); /* documented varargs terminator */
    va_end(args);
    assert(element && caps);
    element->caps_prop = caps;
    element->caps_sets++;
    return;
  }
  assert(!strcmp(property, "pcm-multi-ch"));
  int value = va_arg(args, int);
  (void)va_arg(args, int); /* documented varargs terminator */
  va_end(args);
  if (property_ready_on_caps && !caps_in_progress)
    return; /* renderer not open yet: the setter would silently fail */
  if (element->has_property)
    element->property = value;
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
  SYM("gst_pad_add_probe", fake_add_probe);
  SYM("gst_pad_remove_probe", fake_remove_probe);
  SYM("gst_pad_send_event", fake_send_event);
  SYM("gst_pad_get_peer", fake_get_peer);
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
  in_carrier = 0;
  in_src_rewrite = 0;
  memset(&element, 0, sizeof(element));
  memset(&replacement_element, 0, sizeof(replacement_element));
  memset(appsrc_elements, 0, sizeof(appsrc_elements));
  element.has_property = replacement_element.has_property = 1;
  element.name = "lgaudiorender0";
  replacement_element.name = "lgaudiorender1";
  for (unsigned i = 0; i < FAKE_APPSRC_COUNT; i++)
    appsrc_elements[i].name = appsrc_names[i];
  base_caps(&carrier_structure, 1);
  carrier_caps.structure = &carrier_structure;
  memset(&replacement_event, 0, sizeof(replacement_event));
  armed = 0;
  session = 1;
  ready_calls = refused_calls = make_calls = 0;
  fake_create_count = 0;
  appsrc_make_count = 0;
  appsrc_create_count = 0;
  make_calls_create = 0;
  add_probe_calls = 0;
  next_probe_id = 1000;
  hook_log_calls = 0;
  hook_log_blob[0] = 0;
  make_missing = create_missing = probe_symbols_missing = add_probe_fail = 0;
  property_ready_on_caps = 0;
  caps_in_progress = 0;
  pad_get_parent_missing = 0;
  send_result = 1;
  send_calls = 0;
  nested_return = -1;
  last_sent = 0;
  last_send_pad = 0;
  memset(&audio_queue_pad, 0, sizeof(audio_queue_pad));
  audio_queue_pad.named.name = "audio-queue:sink";
  peer_missing = 0;
  get_peer_calls = 0;
  last_caps_string[0] = 0;
  memset(&appsrc_replacement_structure, 0, sizeof(appsrc_replacement_structure));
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

static int install_appsrc_for_test(void) {
  armed = 1;
  GstElement *made = gst_element_factory_make("appsrc", 0);
  assert(made == &appsrc_element);
  assert(make_calls == 1);
  assert(src_probes_count == 1 && src_probes[0].pad && src_probes[0].id);
  assert(src_probes[0].pad->probes == 1 && src_probes[0].pad->named.refs == 1);
  assert(!probe_pad); /* the appsrc path must not install a sink probe */
  return 0;
}

static int invoke_src_event(GstPad *pad, const char *structure_name, GstStructure *st) {
  GstStructure structure;
  memset(&structure, 0, sizeof(structure));
  structure.name = structure_name;
  GstCaps caps = { st };
  GstEvent event = { structure_name ? &structure : 0, &caps };
  FakeProbeInfo info = { &event };
  assert(pad && pad->callback);
  int got = pad->callback(pad, &info, pad->user);
  return got;
}

static int find_src_probe(GstPad *pad) {
  for (unsigned i = 0; i < src_probes_count; i++)
    if (src_probes[i].pad == pad)
      return (int)i;
  return -1;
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
    expect_caps(PCMHD_PROBE_DROP, &st, what);
    assert(send_calls == 1 && ready_calls == 1 && refused_calls == 0);
    assert(last_sent == &replacement_event && last_sent->caps == &carrier_caps);
    assert(nested_return == PCMHD_PROBE_OK); /* nested carrier CAPS must pass through */
    nj_pcmhd_disarm();
  }

  reset();
  install_for_test();
  GstStructure incomplete;
  base_caps(&incomplete, 1);
  incomplete.data_bps = 8; /* es=true but incomplete: still rewrite */
  expect_caps(PCMHD_PROBE_DROP, &incomplete, "es=true but incomplete carrier fields");
  assert(send_calls == 1 && ready_calls == 1 && refused_calls == 0);
  nj_pcmhd_disarm();

  reset();
  install_for_test();
  GstStructure complete;
  base_caps(&complete, 1);
  expect_caps(PCMHD_PROBE_OK, &complete, "complete carrier bypass");
  assert(send_calls == 0 && ready_calls == 1 && refused_calls == 0);
  nj_pcmhd_disarm();
}

static void test_rejected_replacement_preserves_original_and_refuses_feed(void) {
  reset();
  install_for_test();
  send_result = 0;
  GstStructure st;
  base_caps(&st, 0);
  expect_caps(PCMHD_PROBE_OK, &st, "rejected replacement preserves original");
  assert(send_calls == 1 && refused_calls == 1 && ready_calls == 0 && armed == 0);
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
    base_caps(&st, 0);
    expect_caps(PCMHD_PROBE_DROP, &st, "pcm-multi-ch becomes true on CAPS");
    assert(strstr(hook_log_blob, "pcm-multi-ch on CAPS = 1"));
    assert(strstr(hook_log_blob, "pcm-multi-ch verified on CAPS"));
    /* The pre-set read distinguishes "already true" from a successful set; the parent name is
     * logged once per installation and confirms the sink pad belongs to the LG renderer. */
    assert(strstr(hook_log_blob, "session=1 pcm-multi-ch before=0"));
    assert(strstr(hook_log_blob, "session=1 caps parent=lgaudiorender0"));
    assert(count_needles(hook_log_blob, "caps parent=") == 1);
    assert(element.property == 1 && ready_calls == 1 && refused_calls == 0 && send_calls == 1);
    assert(element.refs == 0); /* the parent reference from get_parent was released */

    /* A second CAPS in the same session sees before=1 and must NOT repeat the parent line. */
    expect_caps(PCMHD_PROBE_DROP, &st, "second CAPS: property already true");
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

static void test_appsrc_caps_rewrite(void) {
  GstStructure st;

  /* 44100/8ch S16LE interleaved: the replacement is set as the appsrc "caps" property AND sent to
   * the downstream PEER; the original is never dropped (libpf's own probe must still see it). */
  reset();
  install_appsrc_for_test();
  base_caps(&st, 1);
  st.rate = 44100;
  assert(invoke_src_event(src_probes[0].pad, "GstEventCaps", &st) == PCMHD_PROBE_OK);
  assert(send_calls == 1 && last_send_pad == &audio_queue_pad && last_sent);
  assert(last_sent->caps == &appsrc_replacement_caps);
  assert(last_sent->caps->structure->rate == 192000);
  /* The appsrc "caps" property is set too: that is the push that reaches the sink today. */
  assert(appsrc_element.caps_sets == 1 && appsrc_element.caps_prop == &appsrc_replacement_caps);
  assert(get_peer_calls == 1 && audio_queue_pad.named.refs == 0);
  assert(strstr(last_caps_string, "rate=(int)192000"));
  assert(strstr(last_caps_string, "channels=(int)8"));
  assert(strstr(last_caps_string, "channel-mask=(bitmask)0xc3f"));
  assert(strstr(hook_log_blob, "appsrc caps via peer rate=44100->192000 channels=8 ok=1"));
  assert(ready_calls == 0 && refused_calls == 0); /* no sink handshake/feed change */

  /* A second CAPS still injects to the peer but the diagnostic line is once per session. */
  assert(invoke_src_event(src_probes[0].pad, "GstEventCaps", &st) == PCMHD_PROBE_OK);
  assert(send_calls == 2 && get_peer_calls == 2 && audio_queue_pad.named.refs == 0);
  assert(count_needles(hook_log_blob, "appsrc caps via peer") == 1);
  nj_pcmhd_disarm();
  assert(src_probes_count == 0 && appsrc_element.pad.probes == 0);

  /* No peer: preserve the original, log the reason, send nothing. */
  reset();
  install_appsrc_for_test();
  peer_missing = 1;
  base_caps(&st, 1);
  st.rate = 44100;
  assert(invoke_src_event(src_probes[0].pad, "GstEventCaps", &st) == PCMHD_PROBE_OK);
  assert(send_calls == 0 && get_peer_calls == 1);
  assert(strstr(hook_log_blob, "appsrc peer unavailable; original preserved"));
  nj_pcmhd_disarm();

  /* A refused peer send is logged with ok=0 but still returns OK. */
  reset();
  install_appsrc_for_test();
  send_result = 0;
  base_caps(&st, 1);
  st.rate = 44100;
  assert(invoke_src_event(src_probes[0].pad, "GstEventCaps", &st) == PCMHD_PROBE_OK);
  assert(send_calls == 1 && audio_queue_pad.named.refs == 0);
  assert(strstr(hook_log_blob, "appsrc caps via peer rate=44100->192000 channels=8 ok=0"));
  nj_pcmhd_disarm();

  /* Non-audio, wrong channels and an already-192000 caps are untouched. */
  reset();
  install_appsrc_for_test();
  base_caps(&st, 1);
  st.rate = 44100;
  st.name = "video/x-raw";
  assert(invoke_src_event(src_probes[0].pad, "GstEventCaps", &st) == PCMHD_PROBE_OK);
  assert(send_calls == 0 && get_peer_calls == 0);

  reset();
  install_appsrc_for_test();
  base_caps(&st, 1);
  st.rate = 44100;
  st.channels = 6;
  assert(invoke_src_event(src_probes[0].pad, "GstEventCaps", &st) == PCMHD_PROBE_OK);
  assert(send_calls == 0 && get_peer_calls == 0);

  reset();
  install_appsrc_for_test();
  base_caps(&st, 1);
  st.rate = 192000;
  assert(invoke_src_event(src_probes[0].pad, "GstEventCaps", &st) == PCMHD_PROBE_OK);
  assert(send_calls == 0 && get_peer_calls == 0);
  nj_pcmhd_disarm();

  /* No channel-mask field: the replacement omits it rather than inventing one. */
  reset();
  install_appsrc_for_test();
  base_caps(&st, 1);
  st.rate = 44100;
  st.channel_mask = 0;
  assert(invoke_src_event(src_probes[0].pad, "GstEventCaps", &st) == PCMHD_PROBE_OK);
  assert(send_calls == 1 && !strstr(last_caps_string, "channel-mask"));
  nj_pcmhd_disarm();

  /* The appsrc probe is installed through factory_create too, then removed by disarm. */
  reset();
  armed = 1;
  assert(gst_element_factory_create(&appsrc_factory, 0) == &appsrc_element);
  assert(src_probes_count == 1 && src_probes[0].pad == &appsrc_element.pad
         && appsrc_element.pad.probes == 1);
  nj_pcmhd_disarm();
  assert(src_probes_count == 0 && appsrc_element.pad.probes == 0);
}

static void test_two_appsrc_probes_are_kept(void) {
  GstStructure st;
  reset();
  armed = 1;

  /* The two appsrc elements libpf creates must both keep a probe. */
  assert(gst_element_factory_make("appsrc", 0) == &appsrc_element);
  assert(gst_element_factory_make("appsrc", 0) == &appsrc_video_element);
  assert(src_probes_count == 2);
  assert(find_src_probe(&appsrc_element.pad) == 0);
  assert(find_src_probe(&appsrc_video_element.pad) == 1);
  assert(appsrc_element.pad.probes == 1 && appsrc_video_element.pad.probes == 1);
  assert(strstr(hook_log_blob, "appsrc audio-app-es found: probe"));
  assert(strstr(hook_log_blob, "appsrc video-app-es found: probe"));

  /* Reinstalling the same pad replaces its entry, never duplicates it. */
  unsigned long audio_id = src_probes[0].id;
  pthread_mutex_lock(&pcmhd_lock);
  install_src_probe_locked(&appsrc_element, session);
  pthread_mutex_unlock(&pcmhd_lock);
  assert(src_probes_count == 2);
  int audio_slot = find_src_probe(&appsrc_element.pad);
  assert(audio_slot >= 0 && src_probes[audio_slot].id != audio_id);
  assert(appsrc_element.pad.probes == 1);
  assert(find_src_probe(&appsrc_video_element.pad) >= 0);

  /* Both probes still inject a 192k CAPS to the downstream peer, never to their own pad. */
  base_caps(&st, 1);
  st.rate = 44100;
  assert(invoke_src_event(src_probes[audio_slot].pad, "GstEventCaps", &st) == PCMHD_PROBE_OK);
  assert(last_send_pad == &audio_queue_pad && last_sent->caps->structure->rate == 192000);
  assert(invoke_src_event(src_probes[find_src_probe(&appsrc_video_element.pad)].pad,
                          "GstEventCaps", &st) == PCMHD_PROBE_OK);
  assert(last_send_pad == &audio_queue_pad && audio_queue_pad.named.refs == 0);

  /* A fifth distinct appsrc cannot displace the four installed probes. */
  assert(gst_element_factory_make("appsrc", 0) == &appsrc_elements[2]);
  assert(gst_element_factory_make("appsrc", 0) == &appsrc_elements[3]);
  assert(src_probes_count == PCMHD_SRC_PROBES_MAX);
  assert(gst_element_factory_make("appsrc", 0) == &appsrc_elements[4]);
  assert(src_probes_count == PCMHD_SRC_PROBES_MAX);
  assert(strstr(hook_log_blob, "appsrc source probe table full"));
  assert(appsrc_elements[4].pad.probes == 0 && appsrc_elements[4].pad.named.refs == 0);

  nj_pcmhd_disarm();
  assert(src_probes_count == 0);
  for (unsigned i = 0; i < 5; i++)
    assert(appsrc_elements[i].pad.probes == 0 && appsrc_elements[i].pad.named.refs == 0);
}

int main(void) {
  test_disarmed_and_non_audio_need_only_real_make();
  test_factory_create_forwards_diagnoses_and_installs();
  test_nested_create_from_real_make_is_silent();
  test_pad_refs_install_replace_failure_and_disarm();
  test_caps_false_absent_nonboolean_incomplete_and_complete();
  test_rejected_replacement_preserves_original_and_refuses_feed();
  test_missing_property_and_unexpected_caps_refuse_feed();
  test_multi_ch_is_set_on_caps_not_at_creation();
  test_event_log_counts_and_probe_timing();
  test_structure_name_classification_and_log();
  test_appsrc_caps_rewrite();
  test_two_appsrc_probes_are_kept();
  puts("pcmhd_sink host tests: OK");
  return 0;
}
