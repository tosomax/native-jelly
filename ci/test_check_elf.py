#!/usr/bin/env python3
"""Exercise the real ELF gate with synthetic tools; no compiler, NDK, ELF or device needed."""
import concurrent.futures
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parent.parent
HOOK = "_ZN17StarfishMediaAPIs20callbackFunctionHookEixPKc"
LOAD = "_ZN17StarfishMediaAPIs4LoadEPKcPFvixS1_PvES2_"
PCMHD_MAKE = "gst_element_factory_make"
PCMHD_CREATE = "gst_element_factory_create"
FILLER = "synthetic-padding-line\n" * 100000  # More than 2 MiB, far beyond a pipe buffer.

FAKE_TOOL = r'''#!/usr/bin/env python3
import json, os, signal, sys, time
from pathlib import Path
signal.signal(signal.SIGPIPE, signal.SIG_DFL)
tool = Path(sys.argv[0]).name
key = tool + (":" + sys.argv[1] if tool == "readelf" else "")
spec = json.loads(Path(os.environ["ELF_TEST_SPEC"]).read_text())
if key == "readelf:-h" and "ELF_TEST_BARRIER" in os.environ:
    barrier = Path(os.environ["ELF_TEST_BARRIER"])
    (barrier / ("ready-" + os.environ["ELF_TEST_RUN"])).touch()
    until = time.monotonic() + 5
    while len(list(barrier.glob("ready-*"))) < 2:
        if time.monotonic() > until: sys.exit(99)
        time.sleep(0.01)
    scratch = sorted(str(p) for p in Path(os.environ["TMPDIR"]).glob("check-elf.*"))
    (barrier / ("seen-" + os.environ["ELF_TEST_RUN"])).write_text(json.dumps(scratch))
record = spec[key]
data = record["output"].encode()
while data:
    count = os.write(1, data)
    data = data[count:]
sys.exit(record.get("exit", 0))
'''


def defaults():
    return {key: {"output": value} for key, value in {
        "readelf:-h": "Class: ELF32\nMachine: ARM\nFlags: soft-float\nType: EXEC\n",
        "readelf:-A": "Tag_CPU_arch: v7\n",
        "readelf:--dyn-syms": f"1: 00000000 16 FUNC GLOBAL DEFAULT 1 {HOOK}\n"
                              "2: 00000010 64 FUNC GLOBAL DEFAULT 1 ioctl\n",
        "readelf:-rW": "No relocations\n",
        "readelf:-l": "  LOAD 0x000000 0x00010000 0x00010000\n",
        "readelf:-n": "Build ID: " + "a" * 40 + "\n",
        "readelf:-d": "Shared library: [libalpha.so]\nShared library: [libbeta.so]\n",
        "objdump": "  00: dmb ish\n" * 101,
        "strings": "YOUR_PMS_HOST\n",
    }.items()}


class ElfGateTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="elf-gate-tests-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        (self.root / "ci").mkdir()
        (self.root / "tools").mkdir()
        (self.root / "scratch").mkdir()
        source = (ROOT / "ci/check-elf.sh").read_text()
        # Baseline isolation ONLY: its absolute legacy scratch path must not clobber another
        # checkout. The fixed script has no such literal, so its copy is byte-for-byte unchanged.
        source = source.replace("/tmp/dt-needed.actual", str(self.root / "legacy-needed.actual"))
        self.script = self.root / "ci/check-elf.sh"
        self.script.write_text(source)
        (self.root / "ci/expected-dt-needed.txt").write_text("libalpha.so\nlibbeta.so\n")
        for name in ("readelf", "objdump", "strings"):
            path = self.root / "tools" / name
            path.write_text(FAKE_TOOL)
            path.chmod(0o755)
        self.spec = self.root / "spec.json"

    def run_gate(self, spec=None, extra_env=None):
        if spec is not None:
            self.spec.write_text(json.dumps(spec))
        env = os.environ.copy()
        env.update({"READELF": str(self.root / "tools/readelf"),
                    "OBJDUMP": str(self.root / "tools/objdump"),
                    "PATH": str(self.root / "tools") + os.pathsep + env.get("PATH", ""),
                    "TMPDIR": str(self.root / "scratch"), "CI": "true", "PCMHD_HOOK": "0",
                    "ELF_TEST_SPEC": str(self.spec)})
        env.update(extra_env or {})
        return subprocess.run(["bash", str(self.script), "synthetic.elf"], cwd=self.root,
                              env=env, capture_output=True, text=True, timeout=20)

    def assert_pass(self, spec):
        result = self.run_gate(spec)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("all ELF assertions passed", result.stdout)

    def test_small_valid_artifact(self):
        self.assert_pass(defaults())

    def test_early_required_placeholder_with_large_tail(self):
        spec = defaults()
        spec["strings"]["output"] = "YOUR_PMS_HOST\n" + FILLER
        self.assert_pass(spec)

    def test_early_forbidden_strings_with_placeholder_at_eof(self):
        for forbidden, diagnostic in [("/home/synthetic_builder/work/file.rs", "build-host paths"),
                                      ("/Users/synthetic_builder/work/file.rs", "build-host paths"),
                                      ("10.23.45.67", "private IP address")]:
            with self.subTest(forbidden=forbidden):
                spec = defaults()
                spec["strings"]["output"] = forbidden + "\n" + FILLER + "YOUR_PMS_HOST\n"
                result = self.run_gate(spec)
                self.assertNotEqual(result.returncode, 0, "forbidden value was allowed: " + result.stdout)
                self.assertIn(diagnostic, result.stdout)

    def test_three_component_locale_or_version_data_is_not_an_ipv4_address(self):
        spec = defaults()
        spec["strings"]["output"] += "10.11.12\n172.16.12\n192.168.12\n"
        self.assert_pass(spec)

    def test_private_shaped_subsequence_inside_longer_dotted_data_is_not_an_address(self):
        spec = defaults()
        spec["strings"]["output"] += "1.2.3.4.5.6.7.8.9.10.11.12.13.14\n"
        self.assert_pass(spec)

    def test_complete_private_ipv4_ranges_remain_forbidden(self):
        for address in ("10.11.12.13", "10.0.0.1", "10.255.255.255",
                        "172.16.0.1", "172.31.255.255", "192.168.0.1", "192.168.255.255"):
            with self.subTest(address=address):
                spec = defaults()
                spec["strings"]["output"] += "http://" + address + ":32400/library\n"
                result = self.run_gate(spec)
                self.assertNotEqual(result.returncode, 0, "private address was allowed")
                self.assertIn("private IP address", result.stdout)
                self.assertIn(address, result.stdout, "the gate must identify the full four-octet address")

    def test_the_sign_in_screens_example_address_is_not_a_compiled_in_host(self):
        # `jellyfin.login.server_hint`: an example of what to type, a LAN address on purpose, and
        # its pseudo-locale rendering. It is catalogue text, not a configured server.
        spec = defaults()
        spec["strings"]["output"] += "192.168.1.20:8096\n[!! 192.168.1.20:8096 !!]\n"
        self.assert_pass(spec)

    def test_only_the_exact_example_address_is_allowed(self):
        for near in ("http://192.168.1.20:32400/library", "192.168.1.20\n", "192.168.1.21:8096"):
            with self.subTest(near=near):
                spec = defaults()
                spec["strings"]["output"] += near + "\n"
                result = self.run_gate(spec)
                self.assertNotEqual(result.returncode, 0, "a private address was allowed: " + near)
                self.assertIn("private IP address", result.stdout)

    def test_the_allowed_example_is_the_catalogues_own_hint(self):
        catalogue = json.loads((Path(__file__).resolve().parents[1] / "locales/en/jellyfin.json").read_text())

        def values(node):
            if isinstance(node, dict):
                for key, value in node.items():
                    if key == "jellyfin.login.server_hint":
                        yield value["value"] if isinstance(value, dict) else value
                    else:
                        yield from values(value)
            elif isinstance(node, list):
                for item in node:
                    yield from values(item)

        hints = set(values(catalogue))
        script = (Path(__file__).resolve().parent / "check-elf.sh").read_text()
        self.assertEqual(len(hints), 1, hints)
        line = f"SERVER_HINT_EXAMPLE='{hints.pop()}'"
        self.assertTrue(line in script, f"check-elf.sh must allow exactly the hint the sign-in screen shows: {line}")

    def test_neighbouring_public_ipv4_ranges_are_allowed(self):
        spec = defaults()
        spec["strings"]["output"] += "9.11.12.13\n11.11.12.13\n172.15.255.255\n172.32.0.1\n192.167.0.1\n192.169.0.1\n"
        self.assert_pass(spec)

    def test_the_es_renderer_ioctl_hook_must_be_exported_and_defined(self):
        for rows, why in [(f"1: 00000000 16 FUNC GLOBAL DEFAULT 1 {HOOK}\n", "missing"),
                          (f"1: 00000000 16 FUNC GLOBAL DEFAULT 1 {HOOK}\n2: 00000000 0 FUNC GLOBAL DEFAULT UND ioctl\n",
                           "only imported")]:
            with self.subTest(why):
                spec = defaults()
                spec["readelf:--dyn-syms"]["output"] = rows
                result = self.run_gate(spec)
                self.assertNotEqual(result.returncode, 0, result.stdout)
                self.assertIn("ioctl hook", result.stdout)

    def test_the_pcm_carrier_hook_is_feature_aware(self):
        make = f"3: 00000020 64 FUNC GLOBAL DEFAULT 1 {PCMHD_MAKE}\n"
        create = f"4: 00000030 64 FUNC GLOBAL DEFAULT 1 {PCMHD_CREATE}\n"
        add_probe = "5: 00000040 64 FUNC GLOBAL DEFAULT 1 gst_pad_add_probe\n"
        spec = defaults()
        spec["readelf:--dyn-syms"]["output"] += make + create + add_probe
        result = self.run_gate(spec, extra_env={"PCMHD_HOOK": "1"})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn(f"devtriggers: {PCMHD_MAKE} hook exported", result.stdout)
        self.assertIn(f"devtriggers: {PCMHD_CREATE} hook exported", result.stdout)
        self.assertIn("devtriggers: gst_pad_add_probe hook exported", result.stdout)

        result = self.run_gate(spec, extra_env={"PCMHD_HOOK": "0"})
        self.assertNotEqual(result.returncode, 0, "a release artifact must not carry the hooks")
        self.assertIn("non-devtriggers build must not define/import", result.stdout)

        spec = defaults()
        spec["readelf:--dyn-syms"]["output"] += add_probe
        result = self.run_gate(spec, extra_env={"PCMHD_HOOK": "1"})
        self.assertNotEqual(result.returncode, 0, "a devtriggers artifact must export both hooks")
        self.assertIn("not present exactly once", result.stdout)

        # One interposer alone is not enough: libpf may use either callsite.
        for missing, present in [("make", create), ("create", make)]:
            with self.subTest(missing=missing):
                spec = defaults()
                spec["readelf:--dyn-syms"]["output"] += present + add_probe
                result = self.run_gate(spec, extra_env={"PCMHD_HOOK": "1"})
                self.assertNotEqual(result.returncode, 0, "the other interposer was not required")
                self.assertIn("not present exactly once", result.stdout)

        spec = defaults()
        spec["readelf:--dyn-syms"]["output"] += (
            f"3: 00000020 64 FUNC GLOBAL DEFAULT UND {PCMHD_MAKE}\n" + create + add_probe
        )
        result = self.run_gate(spec, extra_env={"PCMHD_HOOK": "1"})
        self.assertNotEqual(result.returncode, 0, "an import is not an interposer")
        self.assertIn("defined GLOBAL/DEFAULT", result.stdout)

        spec = defaults()
        spec["readelf:--dyn-syms"]["output"] += (
            make + f"4: 00000030 64 FUNC GLOBAL DEFAULT UND {PCMHD_CREATE}\n" + add_probe
        )
        result = self.run_gate(spec, extra_env={"PCMHD_HOOK": "1"})
        self.assertNotEqual(result.returncode, 0, "an imported create is not an interposer")
        self.assertIn("defined GLOBAL/DEFAULT", result.stdout)

    def test_early_forbidden_relocation_with_large_tail(self):
        spec = defaults()
        spec["readelf:-rW"]["output"] = LOAD + "\n" + FILLER
        result = self.run_gate(spec)
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("dynamic relocation", result.stdout)

    def test_large_metadata_outputs_still_pass(self):
        for key in ["readelf:-h", "readelf:-A", "readelf:--dyn-syms", "readelf:-n", "readelf:-d", "readelf:-l"]:
            with self.subTest(key=key):
                spec = defaults()
                if key == "readelf:-l":
                    spec[key]["output"] *= 70000  # Force sort's early-head SIGPIPE too.
                else:
                    spec[key]["output"] += FILLER
                self.assert_pass(spec)

    def test_producer_failure_is_never_success_even_after_valid_output(self):
        for key in defaults():
            with self.subTest(key=key):
                spec = defaults()
                spec[key]["exit"] = 7
                spec[key]["output"] += FILLER
                result = self.run_gate(spec)
                self.assertNotEqual(result.returncode, 0, "producer failed but gate passed: " + key)
                self.assertEqual(list((self.root / "scratch").iterdir()), [])

    def test_predicates_still_reject_invalid_artifacts(self):
        for key, replacement in [("readelf:-A", "Tag_CPU_arch: v6\n"),
                                 ("readelf:-n", "Build ID: abc\n"),
                                 ("readelf:-d", "Shared library: [unexpected.so]\n"),
                                 ("readelf:--dyn-syms", ""), ("strings", "no placeholder\n"),
                                 ("objdump", "  00: dmb ish\n")]:
            with self.subTest(key=key):
                spec = defaults()
                spec[key]["output"] = replacement
                result = self.run_gate(spec)
                self.assertNotEqual(result.returncode, 0, key)

    def test_parallel_invocations_have_private_scratch_and_remove_it(self):
        self.spec.write_text(json.dumps(defaults()))
        barrier = self.root / "barrier"
        barrier.mkdir()
        with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
            runs = [pool.submit(self.run_gate, extra_env={"ELF_TEST_BARRIER": str(barrier),
                    "ELF_TEST_RUN": str(n)}) for n in range(2)]
            for run in runs:
                result = run.result()
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        for n in range(2):
            seen = json.loads((barrier / f"seen-{n}").read_text())
            self.assertEqual(len(seen), 2, "each invocation must reserve private scratch")
            self.assertEqual(len(set(seen)), 2)
        self.assertEqual(list((self.root / "scratch").iterdir()), [])


class PcmhdSourceContractTests(unittest.TestCase):
    def test_c_hook_uses_public_event_abi_and_balanced_pad_ownership(self):
        hook = (ROOT / "src/pcmhd_sink.c").read_text()
        self.assertIn("gst_pad_probe_info_get_event", hook)
        self.assertIn("s.event_has_name", hook)
        self.assertIn('SYM(event_has_name, "gst_event_has_name")', hook)
        self.assertIn('SYM(event_get_structure, "gst_event_get_structure")', hook)
        self.assertNotIn('dlsym(gst, "gst_event_get_type")', hook)
        self.assertNotIn('dlsym(gst, "gst_event_type_get_name")', hook)
        self.assertNotIn('dlsym(gobj, "g_type_name")', hook)
        self.assertNotIn("typedef unsigned long GType;", hook)
        self.assertNotIn("*(GType *)event", hook)
        self.assertIn('dlsym(gobj, "g_object_set")', hook)
        self.assertIn('dlsym(gobj, "g_object_get")', hook)
        self.assertIn('session=%llu pcm-multi-ch before=%d', hook)
        self.assertIn('session=%llu caps parent=%s', hook)
        self.assertIn("told_parent", hook)
        self.assertIn("free_name_locked(parent_name)", hook)
        self.assertIn("return value == 1;", hook)
        self.assertNotIn("g_type_instance_get_class", hook)
        self.assertNotIn("g_object_class_find_property", hook)
        self.assertNotIn("PCMHD_EVENT_TYPE_OFFSET", hook)
        self.assertNotIn("PCMHD_PROBE_INFO_DATA_OFFSET", hook)
        self.assertIn("typedef void (*remove_probe_fn)(GstPad *, unsigned long);", hook)
        self.assertIn("s.object_ref(pad);", hook)
        self.assertIn("s.object_unref(d->pad);", hook)
        self.assertIn("void nj_pcmhd_disarm(void)", hook)
        self.assertIn("#ifndef _GNU_SOURCE\n#define _GNU_SOURCE\n#endif", hook)

    def test_harness_matches_resolved_symbols_and_cannot_fake_glib_macros(self):
        hook = (ROOT / "src/pcmhd_sink.c").read_text()
        harness = (ROOT / "ci/pcmhd-sink-test.c").read_text()
        resolved = set(re.findall(r'(?:SYM\([^,]+,\s*|dlsym\([^,]+,\s*)"([^"]+)"', hook))
        fakes = set(re.findall(r'SYM\("([^"]+)"', harness))
        # Both factory symbols are resolved only by the interposers; the harness supplies its own
        # fake real functions for them, outside the SYM() probe-symbol table. gst_pad_get_parent is
        # likewise handled by a direct if() so the harness can make it absent (macro case).
        # gst_pad_add_probe is faked through a direct handle check in __wrap_dlsym (RTLD_NEXT).
        fakes.add("gst_pad_add_probe")
        self.assertEqual(resolved - {PCMHD_MAKE, PCMHD_CREATE, "gst_pad_get_parent"}, fakes)
        self.assertFalse(fakes - resolved)
        self.assertNotIn("g_type_instance_get_class", resolved)
        self.assertNotIn("g_type_instance_get_class", fakes)
        self.assertIn("g_object_get", resolved)
        self.assertIn("gst_event_has_name", resolved)
        self.assertIn("gst_event_get_structure", resolved)
        self.assertNotIn("g_type_name", resolved)
        self.assertIn('replacement_event.structure = &caps_event_structure', harness)
        self.assertIn('GstEvent event = { structure_name ? &structure : 0, &caps }', harness)
        self.assertIn("CAPS case '%s': got=%d expected=%d", harness)
        self.assertIn("static int fake_event_has_name(const GstEvent *event, const char *name)", harness)
        self.assertIn("static const GstStructure *fake_event_get_structure(GstEvent *event)", harness)
        self.assertIn('struct GstEvent {\n  GstStructure *structure;', harness)
        self.assertIn('GstTagList-stream', harness)
        self.assertIn('"stream-collection", "stream-collection"', harness)
        self.assertIn('session=1 pcm-multi-ch before=0', harness)
        self.assertIn('session=1 caps parent=lgaudiorender0', harness)
        self.assertIn('element.name = "lgaudiorender0"', harness)

    def test_hook_diagnostics_reach_the_event_log_and_are_bounded(self):
        hook = (ROOT / "src/pcmhd_sink.c").read_text()
        carrier = (ROOT / "rust-modules/src/player/es_carrier.rs").read_text()
        feed = (ROOT / "rust-modules/src/ff.rs").read_text()
        self.assertIn("extern void nj_pcmhd_hooks_log(const char *message);", hook)
        self.assertIn("nj_pcmhd_hooks_log(line);", hook)
        self.assertIn('HOOK %s factory=%s armed=%d session=%llu', hook)
        self.assertIn("PCMHD_HOOK_LOG_SLOTS", hook)
        self.assertIn("log_factory_call_locked", hook)
        self.assertIn('pub unsafe extern "C" fn nj_pcmhd_hooks_log', carrier)
        self.assertIn("crate::player::log(&format!(\"pcmhd-sink: {line}\"));", carrier)
        self.assertIn("pub(crate) fn pcmhd_factory_call_counts", carrier)
        self.assertIn("hook_calls={hook_calls} create_calls={create_calls}", feed)

    def test_pcm_multi_ch_is_verified_on_caps_not_at_creation(self):
        hook = (ROOT / "src/pcmhd_sink.c").read_text()
        harness = (ROOT / "ci/pcmhd-sink-test.c").read_text()
        self.assertIn("typedef GstElement *(*get_parent_fn)(void *);", hook)
        self.assertIn("get_parent_fn get_parent;", hook)
        self.assertIn('dlsym(gst, "gst_pad_get_parent")', hook)
        self.assertIn('dlsym(gst, "gst_object_get_parent")', hook)
        install = hook[hook.index("static void install_locked("):
                       hook.index("/* pcmhd_lock must be held. libpf's Load declares PCM")]
        self.assertNotIn("g_object_set", install)
        self.assertNotIn("g_object_get", install)
        on_event = hook[hook.index("static int on_event(GstPad *pad, void *info, void *user) {"):hook.index("/* pcmhd_lock must be held. get_static_pad")]
        self.assertIn("pthread_mutex_lock(&pcmhd_lock);", on_event)
        self.assertIn("verify_multi_ch_on_caps_locked(pad, session)", on_event)
        self.assertLess(on_event.index("verify_multi_ch_on_caps_locked(pad, session)"),
                        on_event.index("state = is_our_pcm(caps);"))
        self.assertIn("pcm-multi-ch verified on CAPS", on_event)
        self.assertIn("pcm-multi-ch not true on CAPS", on_event)
        self.assertIn("static GstElement *fake_pad_get_parent(GstPad *pad)", harness)
        self.assertIn("property_ready_on_caps", harness)

    def test_factory_create_interposer_forwards_and_installs_the_same_probe(self):
        hook = (ROOT / "src/pcmhd_sink.c").read_text()
        makefile = (ROOT / "Makefile").read_text()
        self.assertIn("GstElement *gst_element_factory_create(GstElementFactory *factory, const char *name)", hook)
        self.assertIn('dlsym(gst, "gst_element_factory_create")', hook)
        self.assertIn('dlsym(gst, "gst_object_get_name")', hook)
        self.assertIn('dlsym(glib, "g_free")', hook)
        self.assertLess(hook.index("static void *lib(const char *soname);"),
                        hook.index("static void free_name_locked(char *name)"),
                        "lib() must be declared before free_name_locked uses it (-Werror)")
        self.assertGreaterEqual(hook.count("install_locked(element, session);"), 2)
        self.assertIn("-Wl,--export-dynamic-symbol=gst_element_factory_create", makefile)
        self.assertIn("uint64_t nj_pcmhd_make_calls(void)", hook)
        self.assertIn("uint64_t nj_pcmhd_create_calls(void)", hook)
        self.assertIn("_Atomic uint64_t make_calls_total", hook)
        self.assertIn("_Atomic uint64_t create_calls_total", hook)

    def test_nested_create_from_real_make_is_forwarded_silently(self):
        hook = (ROOT / "src/pcmhd_sink.c").read_text()
        harness = (ROOT / "ci/pcmhd-sink-test.c").read_text()
        self.assertIn("static __thread int in_real_make;", hook)
        self.assertIn("if (in_real_make) {", hook)
        self.assertIn("int nested_ready = resolve_create_locked();", hook)
        self.assertIn("return nested_ready ? create(factory, name) : 0;", hook)
        self.assertIn("int previous = in_real_make;", hook)
        self.assertIn("in_real_make = 1;", hook)
        self.assertIn("in_real_make = previous;", hook)
        self.assertIn("make_calls_create", harness)
        self.assertIn("add_probe_calls", harness)
        self.assertIn('assert(!strstr(hook_log_blob, "HOOK create"));', harness)

    def test_probe_events_are_logged_bounded_and_counted(self):
        hook = (ROOT / "src/pcmhd_sink.c").read_text()
        harness = (ROOT / "ci/pcmhd-sink-test.c").read_text()
        carrier = (ROOT / "rust-modules/src/player/es_carrier.rs").read_text()
        feed = (ROOT / "rust-modules/src/ff.rs").read_text()
        self.assertIn("#define PCMHD_EVENT_LOG_CAP 64", hook)
        self.assertIn('EVENT session=%llu pad=%s type=%s st=%s t=%llums', hook)
        self.assertIn('EVENT session=%llu suppressed after %u events', hook)
        self.assertIn("log_probe_event_locked(session, pad, label, st)", hook)
        self.assertIn("event_label_locked(event)", hook)
        self.assertIn("s.event_get_structure(event)", hook)
        self.assertIn("s.structure_get_name(structure)", hook)
        self.assertIn("s.object_get_name(pad)", hook)
        self.assertIn("free_name_locked(pad_name)", hook)
        self.assertIn('SYM(object_get_name, "gst_object_get_name")', hook)
        self.assertIn('dlsym(glib, "g_free")', hook)
        self.assertIn('s.event_has_name(event, "GstEventCaps") || s.event_has_name(event, "caps")) return "caps";', hook)
        self.assertIn('s.event_has_name(event, "GstEventQOS") || s.event_has_name(event, "qos")) return "qos";', hook)
        self.assertLess(hook.index("static void sink_log(const char *fmt, ...);"),
                        hook.index("static void log_probe_event_locked(uint64_t session"),
                        "sink_log() must be declared before log_probe_event_locked uses it (-Werror)")
        self.assertLess(hook.index("static void free_name_locked(char *name);"),
                        hook.index("static void log_probe_event_locked(uint64_t session"),
                        "free_name_locked() must be declared before log_probe_event_locked uses it (-Werror)")
        self.assertIn("void nj_pcmhd_event_counts(uint64_t *events, uint64_t *caps,", hook)
        self.assertIn("probe installed at %llums", hook)
        self.assertIn("probe removed after %llu ms", hook)
        self.assertIn("pub(crate) fn pcmhd_event_counts", carrier)
        self.assertIn("events={events} caps={caps} start={start} flush={flush}", feed)
        self.assertIn('invoke_event("GstEventStreamStart", &carrier_structure)', harness)
        self.assertIn('invoke_event(NULL, &carrier_structure)', harness)
        self.assertIn('assert(!strstr(hook_log_blob, "type=unknown"));', harness)
        self.assertIn("EVENT session=1 pad=sink type=caps st=GstEventCaps", harness)
        self.assertIn("test_event_log_counts_and_probe_timing", harness)
        self.assertIn("test_structure_name_classification_and_log", harness)

    def test_classification_uses_structure_names_not_type_names_or_offsets(self):
        hook = (ROOT / "src/pcmhd_sink.c").read_text()
        expected_lines = [
            's.event_has_name(event, "GstEventCaps") || s.event_has_name(event, "caps")) return "caps";',
            's.event_has_name(event, "GstEventStreamStart") || s.event_has_name(event, "stream-start")) return "stream-start";',
            's.event_has_name(event, "GstEventSegment") || s.event_has_name(event, "segment")) return "segment";',
            's.event_has_name(event, "GstEventFlushStop") || s.event_has_name(event, "flush-stop")) return "flush-stop";',
            's.event_has_name(event, "GstEventFlushStart") || s.event_has_name(event, "flush-start")) return "flush-start";',
            's.event_has_name(event, "GstEventEos") || s.event_has_name(event, "eos")) return "eos";',
            's.event_has_name(event, "GstEventTag") || s.event_has_name(event, "tag")',
            's.event_has_name(event, "GstTagList-stream")) return "tag";',
            's.event_has_name(event, "GstEventLatency")) return "latency";',
            's.event_has_name(event, "GstEventGap")) return "gap";',
            's.event_has_name(event, "GstEventQOS") || s.event_has_name(event, "qos")) return "qos";',
            's.event_has_name(event, "GstEventSeek")) return "seek";',
            's.event_has_name(event, "GstEventStep")) return "step";',
            's.event_has_name(event, "GstEventProtection")) return "protection";',
            's.event_has_name(event, "GstEventStreamCollection")',
            's.event_has_name(event, "stream-collection")) return "stream-collection";',
            's.event_has_name(event, "GstEventBufferSize")) return "buffersize";',
            's.event_has_name(event, "GstEventSegmentDone")) return "segment-done";',
            's.event_has_name(event, "GstEventSelectStreams")) return "select-streams";',
            's.event_has_name(event, "GstEventStreamGroupDone")) return "stream-group-done";',
            's.event_has_name(event, "GstEventTocCurrent")',
            's.event_has_name(event, "GstEventTocGlobal")',
            's.event_has_name(event, "GstEventTocSelect")',
            's.event_has_name(event, "GstEventInstantRateChange")) return "instant-rate-change";',
            's.event_has_name(event, "GstEventInstantRateSyncTime")) return "instant-rate-sync-time";',
        ]
        for line in expected_lines:
            self.assertIn(line, hook, f"missing structure-name classification: {line}")
        start = hook.index("static const char *event_label_locked(")
        end = hook.index("/* pcmhd_lock must be held.", start)
        classifier = hook[start:end]
        self.assertIn('return "other";', classifier)
        for forbidden in ("g_type_name", "type_name", "GType", "gst_event_get_type",
                          "gst_event_type_get_name", "g_type_instance_get_class"):
            self.assertNotIn(forbidden, classifier, f"forbidden in classifier: {forbidden}")
        # The runtime measurements that drove this revision are recorded in the comment.
        self.assertIn("class-style spelling", hook)
        self.assertIn('UPPERCASE "GstEventQOS"', hook)
        # No struct offsets: public accessors only.
        for forbidden in ("gst_pad_probe_info_type", "G_TYPE_INSTANCE", "GstEventImpl",
                          "->type", "->data", "PCMHD_EVENT_TYPE_OFFSET", "*(GType *)event"):
            self.assertNotIn(forbidden, hook, f"forbidden struct/type accessor: {forbidden}")
        harness = (ROOT / "ci/pcmhd-sink-test.c").read_text()
        for name in ("GstEventCaps", "GstEventQOS", "GstEventTocCurrent",
                     "GstEventSegmentDone", "GstEventInstantRateSyncTime",
                     "GstEventLgPrivateVendorSpecificEvent", "GstTagList-stream",
                     '"stream-collection", "stream-collection"'):
            self.assertIn(name, harness, f"the harness must exercise {name}")
        self.assertIn("struct GstEvent {\n  GstStructure *structure;", harness)
        self.assertIn("static int fake_event_has_name(const GstEvent *event, const char *name)", harness)
        self.assertIn("static const GstStructure *fake_event_get_structure(GstEvent *event)", harness)
        self.assertIn('"pad=sink type=other st=? t="', harness)

    def test_carrier_rewrite_moves_to_audioresample_and_sink_refuses(self):
        hook = (ROOT / "src/pcmhd_sink.c").read_text()
        harness = (ROOT / "ci/pcmhd-sink-test.c").read_text()
        engine = (ROOT / "rust-modules/src/player/engine.rs").read_text()
        # The rewrite runs on the audioresample SRC pad but sends to its PEER: libpf's probe on
        # that same pad drops pushed CAPS, and sending into the sink pad from its own probe aborts.
        self.assertIn("#define PCMHD_SRC_PROBE_MASK 0x40u", hook)
        self.assertIn("#define PCMHD_SRC_PROBES_MAX 4", hook)
        self.assertIn('SYM(get_peer, "gst_pad_get_peer")', hook)
        self.assertIn('SYM(copy_event, "gst_event_copy")', hook)
        self.assertIn("typedef GstEvent *(*event_copy_fn)(const GstEvent *);", hook)
        self.assertNotIn("gst_pad_push_event", hook)
        self.assertIn("static int on_resample_event(GstPad *pad, void *info, void *user)", hook)
        self.assertIn("static void install_src_probe_locked(GstElement *element, uint64_t session)", hook)
        self.assertIn('strcmp(factory_name, "audioresample")', hook)
        self.assertGreaterEqual(hook.count("install_src_probe_locked(element, session);"), 2)
        start = hook.index("static int on_resample_event(")
        end = hook.index("/* pcmhd_lock must be held. One entry per audioresample", start)
        body = hook[start:end]
        self.assertIn("static void forward_sticky_to_peer(GstPad *pad, GstEvent *event, uint64_t session,", hook)
        self.assertIn("GstEvent *copy = s.copy_event(event);", hook)
        self.assertIn("GstEvent *direct = s.copy_event(event);", hook)
        self.assertIn("int direct_ok = s.send_event(renderer, direct);", hook)
        self.assertIn("renderer_pad_ref(session)", hook)
        self.assertIn('if (probe_pad && probe_session == session && nj_pcmhd_session_load() == session', hook)
        self.assertIn('forwarded %s to renderer ok=%d', hook)
        self.assertIn('s.event_has_name(event, "GstEventStreamStart")', body)
        self.assertIn('s.event_has_name(event, "GstEventSegment")', body)
        self.assertIn('forwarded %s to audioresample peer ok=%d', hook)
        self.assertIn("GstPad *peer = s.get_peer(pad);", body)
        self.assertIn("int ok = s.send_event(peer, sent);", body)
        self.assertIn("s.object_unref(peer)", body)
        self.assertIn("audioresample caps via peer rate=%d ok=%d", body)
        self.assertIn("audioresample peer unavailable; original preserved", body)
        # The original event is never dropped: the libpf probe must see the state it expects.
        self.assertNotIn("return PCMHD_PROBE_DROP;", body)
        self.assertGreaterEqual(body.count("return PCMHD_PROBE_OK;"), 6)
        # The carrier CAPS is delivered by a detached thread on the sink pad, outside the streaming
        # callback: an in-probe send_event re-enters the pad and aborts the app.
        self.assertIn("static void *deferred_caps_thread(void *arg)", hook)
        self.assertIn("pthread_create(&th, 0, deferred_caps_thread, d)", hook)
        self.assertIn("int ok = s.send_event(d->pad, event);", hook)
        self.assertIn("deferred carrier caps sent rate=%d ok=%d", hook)
        self.assertIn("s.object_ref(pad);", hook)
        sink_start = hook.index("static int on_event(GstPad *pad, void *info, void *user) {")
        self.assertNotIn("s.send_event", hook[sink_start:hook.index("/* libpf's probe on audioresample0:src")])
        self.assertIn("schedule_deferred_caps(pad, caps, session);", hook[sink_start:start])
        self.assertIn("nj_pcmhd_sink_ready(session);", hook)
        # Rewritten CAPS keeps the negotiated rate and adds the carrier fields.
        self.assertIn("rate == 44100 || rate == 48000 || rate == 192000", hook)
        self.assertIn("rate=(int)%d", hook)
        self.assertIn("data-rate=(int)192000", hook)
        self.assertIn("clock-x4=(boolean)true", hook)
        self.assertIn("es=(boolean)true", hook)
        self.assertIn("codec-str=(string)mat", hook)
        self.assertIn("PCMHD_CAPS", hook)  # kept as the 192 kHz reference constant
        # Harness covers peer injection, no DROP, peer NULL/refused send and the sink states.
        self.assertIn("test_audioresample_caps_via_peer", harness)
        self.assertIn("static GstPad *fake_get_peer(GstPad *pad)", harness)
        self.assertIn("static GstEvent *fake_event_copy(const GstEvent *event)", harness)
        self.assertIn("static void install_sink_and_resample_for_test(void)", harness)
        self.assertIn("send_to_peer_calls", harness)
        self.assertIn("send_to_probe_calls", harness)
        self.assertIn("copy_calls == 2", harness)
        self.assertIn('invoke_resample_event("GstEventStreamStart", &st)', harness)
        self.assertIn('invoke_resample_event("GstEventSegment", &st)', harness)
        self.assertIn('forwarded stream-start to renderer ok=1', harness)
        self.assertIn('forwarded segment to renderer ok=0', harness)
        self.assertIn('!strstr(hook_log_blob, "forwarded stream-start to renderer")', harness)
        self.assertIn("audio_queue_pad", harness)
        self.assertIn('assert(invoke_resample_event("GstEventCaps", &st) == PCMHD_PROBE_OK)', harness)
        self.assertIn("resample_factory", harness)
        self.assertIn("test_sink_refuses_non_carrier_without_sending_an_event", harness)
        self.assertIn("assert(send_calls == 0 && refused_calls == 0 && ready_calls == 0 && armed == 1)", harness)
        # The Load still declares 48 kHz (libpf's ceiling); the data clock stays 192 kHz.
        self.assertIn('"channelMode":"8-channel","layout":"interleaved","sampleRate":48', engine)
        self.assertIn('"sampleRate": 48, "bitsPerSample": 16', engine)
        self.assertIn("fn pcmhd_declares_eight_channels_at_48k_and_no_stereo_node()", engine)
        self.assertNotIn('"channelMode":"8-channel","layout":"interleaved","sampleRate":192', engine)
        self.assertIn("PCMHD_CHUNK", engine)
        self.assertIn("98304", engine)

    def test_pcmhd_primer_breaks_the_caps_deadlock(self):
        feed = (ROOT / "rust-modules/src/ff.rs").read_text()
        carrier = (ROOT / "rust-modules/src/player/es_carrier.rs").read_text()
        opening_start = feed.index("let pcmhd_requested")
        opening_end = feed.index("let mut pcmhd_packer")
        opening = feed[opening_start:opening_end]
        # All validation stays in the opening path, but the handshake wait does not: the upstream
        # audio branch needs a first buffer before it emits CAPS, so waiting there deadlocks.
        self.assertNotIn("pcmhd_wait_ready()", opening)
        self.assertIn("!dts_iec || rate != 48_000", opening)
        self.assertNotIn("no carrier bytes fed", opening)
        self.assertIn("let mut pcmhd_primer_pending = pcmhd;", feed[opening_end:opening_end + 240])
        # The wait happens after a successful aq_push_gated of the first carrier AU, exactly once.
        push_at = feed.index("aq_push_gated(", feed.index("pcmhd_au.iter()"))
        wait_at = feed.index("pcmhd_wait_ready()", push_at)
        self.assertLess(push_at, wait_at)
        around = feed[push_at - 200:wait_at + 1200]
        self.assertIn("if pushed != 0", around)
        self.assertIn("if pcmhd && pcmhd_primer_pending", around)
        self.assertIn("pcmhd_primer_pending = false;", around)
        self.assertIn("primer queued (98304 B)", around)
        self.assertIn("pcmhd_wait_ready()", around)
        self.assertIn("one primer chunk (98304 B) was already queued", around)
        self.assertIn("PCM carrier primer accepted; continuing feed", feed[push_at:wait_at + 2000])
        self.assertNotIn("no carrier bytes fed", feed)
        # The read-loop cleanup below closes fmt/frees avio exactly once; the primer failure
        # block must not close/free again (double-free).
        self.assertNotIn("avformat_close_input(&mut fmt)", around)
        self.assertNotIn("free_avio(avio)", around)
        self.assertIn("SHARED.demux_failed.store(true, Ordering::Release)", around)
        cleanup_at = feed.index("cleanup this stream", wait_at)
        self.assertIn("avformat_close_input(&mut fmt)", feed[cleanup_at:cleanup_at + 1200])
        self.assertIn("free_avio(avio)", feed[cleanup_at:cleanup_at + 1200])
        # Documentation of the helper no longer claims the wait precedes the first chunk.
        self.assertIn("one primer chunk", carrier)
        self.assertNotIn("before the demuxer writes its first chunk", carrier)

    def test_audio_appsrc_gets_caps_at_creation_only(self):
        hook = (ROOT / "src/pcmhd_sink.c").read_text()
        harness = (ROOT / "ci/pcmhd-sink-test.c").read_text()
        self.assertIn('#define PCMHD_APPSRC_CAPS', hook)
        self.assertIn('rate=(int)48000, " \\', hook)
        self.assertIn('static _Atomic unsigned told_appsrc_caps;', hook)
        self.assertIn("static void set_audio_appsrc_caps_locked(GstElement *element, uint64_t session)", hook)
        body_start = hook.index("static void set_audio_appsrc_caps_locked(")
        body_end = hook.index("/* Called by Rust whenever a playback starts or stops.", body_start)
        body = hook[body_start:body_end]
        self.assertIn('s.object_get_name(element)', body)
        self.assertIn('strcmp(name, "audio-app-es")', body)
        self.assertIn('s.caps_from_string(PCMHD_APPSRC_CAPS)', body)
        self.assertIn('s.g_object_set(element, "caps", caps, 0)', body)
        self.assertIn('s.mini_object_unref(caps)', body)
        self.assertIn('free_name_locked(name)', body)
        self.assertIn('audio-app-es caps set: S16LE 48000 8ch', body)
        self.assertIn('told_appsrc_caps', body)
        # Both factory callsites, only for appsrc, with the armed/session guard.
        self.assertEqual(hook.count('set_audio_appsrc_caps_locked(element, session);'), 2)
        self.assertIn('strcmp(factory_name, "appsrc")', hook)
        self.assertNotIn('strcmp(factory_name, "video-app-es")', hook)
        # Harness covers make/create, video untouched, disarmed and once-per-session.
        self.assertIn("test_audio_appsrc_caps_property", harness)
        self.assertIn('static GstElementFactory appsrc_factory', harness)
        self.assertIn('audio-app-es', harness)
        self.assertIn('video-app-es', harness)
        self.assertIn('appsrc_video_next', harness)
        self.assertIn('assert(video_appsrc.caps == 0 && audio_appsrc.caps == 0)', harness)
        self.assertIn('count_needles(hook_log_blob, "audio-app-es caps set:") == 1', harness)

    def test_synthetic_segment_gates_sink_ready(self):
        hook = (ROOT / "src/pcmhd_sink.c").read_text()
        harness = (ROOT / "ci/pcmhd-sink-test.c").read_text()
        self.assertIn("typedef struct GstSegment GstSegment;", hook)
        self.assertIn("typedef void (*segment_init_fn)(GstSegment *, unsigned int);", hook)
        self.assertIn("typedef GstEvent *(*event_new_segment_fn)(const GstSegment *);", hook)
        self.assertIn('SYM(segment_init, "gst_segment_init")', hook)
        self.assertIn('SYM(new_segment, "gst_event_new_segment")', hook)
        self.assertIn("static GstPad *src_probe_pad_ref(uint64_t session)", hook)
        self.assertIn("static GstPad *renderer_pad_ref(uint64_t session)", hook)
        self.assertIn("static pthread_mutex_t synthetic_lock", hook)
        self.assertIn("static int send_synthetic_segment(GstPad *pad, uint64_t session, int rate)", hook)
        body_start = hook.index("static int send_synthetic_segment(")
        body_end = hook.index("/* audioresample src pad:", body_start)
        body = hook[body_start:body_end]
        self.assertIn("pthread_mutex_lock(&synthetic_lock)", body)
        self.assertIn("pthread_mutex_unlock(&synthetic_lock)", body)
        self.assertIn("_Alignas(8) unsigned char storage[PCMHD_SEGMENT_STORAGE_BYTES];", body)
        self.assertIn("s.segment_init((GstSegment *)storage, 3)", body)  # GST_FORMAT_TIME
        self.assertIn("s.new_segment((GstSegment *)storage)", body)
        self.assertIn("renderer_pad_ref(session)", body)
        self.assertIn("s.object_unref(renderer)", body)
        self.assertIn("s.mini_object_unref(to_peer)", body)  # peer lookup failure leak fix
        self.assertIn("peer_ok = s.send_event(peer, to_peer);", body)
        self.assertLess(body.index("renderer_ok = s.send_event(renderer, to_renderer)"),
                        body.index("s.send_event(peer, to_peer)"))
        self.assertIn("synthetic segment sent to peer/renderer ok=%d/%d", body)
        self.assertIn("synthetic_segment_sent", body)
        deferred = hook[hook.index("static void *deferred_caps_thread(void *arg)"):
                        hook.index("/* Dev-only override used to bisect")]
        self.assertIn("src_probe_pad_ref(d->session)", deferred)
        self.assertIn("send_synthetic_segment(src, d->session, d->rate)", deferred)
        self.assertIn("deferred carrier: synthetic segment not delivered", deferred)
        sink_start = hook.index("static int on_event(GstPad *pad, void *info, void *user) {")
        sink_end = hook.index("/* libpf's probe on audioresample0:src", sink_start)
        sink = hook[sink_start:sink_end]
        self.assertIn("atomic_store_explicit(&carrier_caps_seen, 1, memory_order_relaxed)", sink)
        self.assertIn("atomic_store_explicit(&sink_segment_seen, 1, memory_order_relaxed)", sink)
        self.assertIn('!strcmp(label, "stream-start")', sink)
        self.assertIn("atomic_store_explicit(&sink_stream_start_seen, 1, memory_order_relaxed)", sink)
        stream_start = sink.index('if (label && !strcmp(label, "stream-start"))')
        stream_end = sink.index("/* A segment at the renderer", stream_start)
        self.assertIn("maybe_signal_ready(session);", sink[stream_start:stream_end])
        ready_helper = hook[hook.index("static void maybe_signal_ready("):sink_start]
        for flag in ("renderer_probe_suppressed", "sink_stream_start_seen", "sink_segment_seen",
                     "carrier_caps_seen", "synthetic_segment_ok"):
            self.assertIn(f"atomic_load_explicit(&{flag}, memory_order_relaxed)", ready_helper)
        self.assertIn("stream-start/segment/carrier CAPS ready; feed may start", ready_helper)
        self.assertNotIn("told_ready_on_segment", hook)
        resample = hook[hook.index("static int on_resample_event("):]
        self.assertIn("if (!send_synthetic_segment(pad, session, rate))", resample)
        self.assertLess(resample.index("send_synthetic_segment(pad, session, rate)"),
                        resample.index("s.caps_from_string(text)"))
        self.assertIn("synthetic segment not delivered; carrier CAPS not sent", resample)
        self.assertIn("if (!atomic_load_explicit(&synthetic_segment_sent, memory_order_relaxed))", resample)
        self.assertIn("test_synthetic_segment_gates_ready", harness)
        self.assertIn("test_ready_requires_stream_start", harness)
        self.assertIn("test_deferred_caps_path_synthesizes_segment", harness)
        self.assertIn("static void fake_segment_init(void *segment, unsigned int format)", harness)
        self.assertIn("static GstEvent *fake_event_new_segment(const void *segment)", harness)
        self.assertIn('stream-start/segment/carrier CAPS ready; feed may start', harness)

    def test_libpf_renderer_event_probe_is_suppressed(self):
        hook = (ROOT / "src/pcmhd_sink.c").read_text()
        harness = (ROOT / "ci/pcmhd-sink-test.c").read_text()
        makefile = (ROOT / "Makefile").read_text()
        self.assertIn("unsigned long gst_pad_add_probe(GstPad *pad, unsigned int type,", hook)
        self.assertIn("static int libpf_noop_probe_cb(GstPad *pad, void *info, void *user)", hook)
        self.assertIn("static add_probe_fn resolve_hook_add_probe_locked(void)", hook)
        self.assertIn("s.add_probe = resolve_hook_add_probe_locked();", hook)
        self.assertIn("static add_probe_fn resolve_real_add_probe_locked(void)", hook)
        self.assertIn("static pthread_mutex_t sym_lock", hook)
        self.assertIn('(void *)fn == (void *)&gst_pad_add_probe', hook)
        self.assertIn("static add_probe_fn real_add_probe(void)", hook)
        self.assertIn("add_probe_fn forward_add_probe;", hook)
        self.assertIn("s.forward_add_probe = resolve_real_add_probe_locked();", hook)
        self.assertIn("pthread_mutex_lock(&pcmhd_lock)",
                      hook[hook.rindex("unsigned long gst_pad_add_probe("):hook.rindex("GstElement *gst_element_factory_make(")])
        self.assertIn("pad == current_pad && type == 0x40", hook)
        self.assertIn("real(pad, type, libpf_noop_probe_cb, user_data, destroy_data)", hook)
        self.assertIn("callback=%p replacement id=%lu", hook)
        self.assertIn("ready requires probeclean", hook)
        self.assertIn("told_probe_noop", hook)
        self.assertNotIn("if (id && atomic_fetch_add_explicit(&renderer_probe_suppressed", hook)
        self.assertIn("return real(pad, type, callback, user_data, destroy_data);", hook)
        self.assertIn("-Wl,--export-dynamic-symbol=gst_pad_add_probe", makefile)
        self.assertIn("test_libpf_renderer_probe_suppression", harness)
        self.assertIn("static unsigned long fake_real_add_probe(", harness)
        self.assertIn("ext_callback", harness)
        self.assertIn("ext_id", harness)
        self.assertIn("handle == (void *)-1 ? (void *)fake_real_add_probe", harness)
        self.assertIn("GstPad *sink_pad = probe_pad;", harness)
        self.assertIn("sink_pad->ext_user == &user_marker", harness)
        self.assertIn("last_real_add_probe_callback != libpf_probe_cb", harness)
        self.assertIn("last_real_add_probe_mask == 0x200", harness)

    def test_probeclean_is_trigger_gated_and_validates_the_real_layout(self):
        hook = (ROOT / "src/pcmhd_sink.c").read_text()
        harness = (ROOT / "ci/pcmhd-sink-test.c").read_text()
        # Two app-scoped trigger paths; without either, no private offset is read.
        self.assertIn('"/tmp/com.sostk.nativejelly.debug/nativejelly-pcmhd-probeclean"', hook)
        self.assertIn('"/tmp/nativejelly-pcmhd-probeclean"', hook)
        self.assertIn("static int (*probeclean_trigger_check)(void) = probeclean_trigger_file;", hook)
        # Offsets from the TV's real libgstreamer 1.24.0.0 DWARF (30 GHook/GstPad facts).
        for define, value in (
            ("PCMHD_PAD_OFF_PROBES", "104u"), ("PCMHD_PAD_OFF_NUM_PROBES", "272u"),
            ("PCMHD_HOOK_LIST_OFF_HOOK_SIZE", "4u"), ("PCMHD_HOOK_LIST_OFF_IS_SETUP", "6u"),
            ("PCMHD_HOOK_LIST_OFF_HOOKS", "8u"), ("PCMHD_HOOK_OFF_NEXT", "4u"),
            ("PCMHD_HOOK_OFF_HOOK_ID", "16u"), ("PCMHD_HOOK_OFF_FLAGS", "20u"),
            ("PCMHD_HOOK_OFF_FUNC", "24u"), ("PCMHD_HOOK_FLAG_ACTIVE", "1u"),
            ("PCMHD_HOOK_FLAG_USER_SHIFT", "4u"),
        ):
            self.assertIn(f"#define {define} {value}", hook)
        self.assertIn("static int neutralize_renderer_probes(GstPad *pad, uint64_t session)", hook)
        self.assertIn("const unsigned char *list = pad_bytes + PCMHD_PAD_OFF_PROBES", hook)
        self.assertNotIn("probeclean_ptr(pad_bytes + PCMHD_PAD_OFF_PROBES)", hook)
        self.assertIn("static int (*renderer_probe_neutralize)(GstPad *, uint64_t)",
                      hook)
        # Runtime validation before any private read, and a bounded/cycle-checked walk.
        for needle in ("num_probes < 1u", "num_probes > PCMHD_MAX_PROBES",
                       "hook_size < PCMHD_HOOK_SIZE_MIN", "hook_size > PCMHD_HOOK_SIZE_MAX",
                       "is_setup != 1u", "probeclean_aligned(list)",
                       "probe list cycle", "walked >= num_probes", "walked != num_probes",
                       "hook func/id/next invalid", "sizeof(void *) != 4u"):
            self.assertIn(needle, hook, f"missing layout guard: {needle}")
        # Inactive hooks are logged but skipped; only foreign EVENT_DOWNSTREAM hooks are candidates.
        self.assertIn("(flags & PCMHD_HOOK_FLAG_ACTIVE) && (mask & 0x40u) != 0", hook)
        self.assertIn("func != ((uintptr_t)(void *)&on_event & ~(uintptr_t)1u)", hook)
        self.assertIn("dladdr((void *)func, &info)", hook)
        self.assertIn("renderer probe id=%lu mask=0x%x callback=%p module=%s symbol=%s", hook)
        # All removals happen AFTER the walk closes, never while mutating the traversed list.
        walk = hook.index("while (hook) {")
        remove = hook.index("s.remove_probe(pad, candidates[i].id);")
        self.assertGreater(remove, walk)
        self.assertIn("The list is CLOSED: only now may a public removal mutate it.", hook)
        self.assertIn("removed renderer event probe id=%lu module=%s", hook)
        # "No candidates" is a WAIT, not a refusal; an invalid layout still refuses immediately.
        self.assertIn("no external downstream renderer probe yet; retry on next event", hook)
        self.assertIn("atomic_store_explicit(&renderer_probe_absent_seen, 1, memory_order_relaxed)",
                      hook)
        self.assertNotIn('refuse_carrier(session, "no external downstream renderer probe',
                         hook)
        self.assertIn("probeclean layout invalid: %s", hook)
        self.assertIn('"renderer probe layout invalid; no private offsets trusted"', hook)
        self.assertIn("return -1;", hook)
        # The TRIGGER FILE is checked once per session; the NEUTRALIZER is retried each event.
        self.assertIn("static pthread_mutex_t probeclean_trigger_lock", hook)
        self.assertIn("atomic_store_explicit(&probeclean_trigger_checked_session, session", hook)
        on_event = hook[hook.index("static int on_event(GstPad *pad, void *info, void *user) {"):
                        hook.index("/* pcmhd_lock must be held. get_static_pad")]
        self.assertIn("pthread_mutex_lock(&probeclean_trigger_lock);", on_event)
        self.assertIn("pthread_mutex_unlock(&probeclean_trigger_lock);", on_event)
        self.assertIn("int outcome = renderer_probe_neutralize(pad, session);", on_event)
        self.assertIn("if (outcome < 0)", on_event)
        self.assertIn("!atomic_load_explicit(&renderer_probe_suppressed, memory_order_relaxed)",
                      on_event)
        neutralize_at = on_event.index("renderer_probe_neutralize(pad, session)")
        self.assertLess(neutralize_at, on_event.index('!strcmp(label, "stream-start")'))
        self.assertLess(neutralize_at, on_event.index("state = is_our_pcm(caps);"))
        # An early, genuine stream-start counts even when no foreign probe existed yet.
        stream_branch = on_event[on_event.index('if (label && !strcmp(label, "stream-start"))'):
                                 on_event.index("/* A segment at the renderer")]
        self.assertIn("atomic_load_explicit(&renderer_probe_absent_seen, memory_order_relaxed)",
                      stream_branch)
        self.assertIn("atomic_store_explicit(&sink_stream_start_seen, 1, memory_order_relaxed)",
                      stream_branch)
        # The harness emulates the trigger without filesystem I/O or a fake private layout.
        self.assertIn("static int probeclean_check_calls;", harness)
        self.assertIn("static int probeclean_present = 1;", harness)
        self.assertIn("probeclean_trigger_check = fake_probeclean_trigger;", harness)
        self.assertIn("renderer_probe_neutralize = fake_neutralize_renderer_probes;", harness)
        fake = harness[harness.index("static int fake_probeclean_trigger(void)"):
                       harness.index("void nj_pcmhd_hooks_log(")]
        self.assertNotIn("fopen", fake)
        self.assertIn("test_probeclean_trigger_absent_never_neutralizes", harness)
        self.assertIn("test_probeclean_retries_until_foreign_probe_appears", harness)
        self.assertIn("test_probeclean_layout_failure_fails_closed", harness)
        self.assertIn("neutralize_calls == 0", harness)
        self.assertIn("neutralize_first_result = 0;", harness)
        self.assertIn("neutralize_calls == 2", harness)
        self.assertIn("renderer_probe_absent_seen, memory_order_relaxed) == 1", harness)

    def test_timeout_trigger_is_clamped_and_logged(self):
        carrier = (ROOT / "rust-modules/src/player/es_carrier.rs").read_text()
        self.assertIn('nj_base::devtrig::read("pcmhd-timeout")', carrier)
        self.assertIn("fn pcmhd_timeout_from(raw: Option<String>) -> u64", carrier)
        self.assertIn("secs.clamp(1, 60)", carrier)
        self.assertIn('waiting for sink CAPS timeout={secs}s', carrier)
        self.assertIn('sink CAPS wait timed out after {secs}s', carrier)

    def test_c_sources_do_not_redefine_makefile_compiler_macros(self):
        make_lines = [line for line in (ROOT / "Makefile").read_text().splitlines()
                      if not line.lstrip().startswith("#")]
        passed = set(re.findall(r"(?<![A-Za-z0-9_])-D([A-Za-z_][A-Za-z0-9_]*)", "\n".join(make_lines)))
        sources = list((ROOT / "src").glob("*.c")) + list((ROOT / "ci").glob("*.c"))
        for path in sources:
            source = path.read_text()
            for macro in passed:
                local = re.search(rf"^#define {re.escape(macro)}\b", source, re.M)
                if local:
                    guarded = macro == "_GNU_SOURCE" and "#ifndef _GNU_SOURCE\n#define _GNU_SOURCE\n#endif" in source
                    self.assertTrue(guarded, f"{path.relative_to(ROOT)} redefines Makefile macro {macro}")

    def test_build_and_demux_fail_closed_without_accepted_caps_or_supported_timing(self):
        makefile = (ROOT / "Makefile").read_text()
        self.assertIn("PCMHD_HOOK ?=", makefile)
        self.assertIn("src/pcmhd_sink.c,$(wildcard src/*.c)", makefile)
        self.assertNotIn("$(if $(filter 1,$(PCMHD_HOOK)),-Wl,--export-dynamic-symbol=gst_element_factory_make)", makefile)
        self.assertIn("ifneq ($(filter 1,$(PCMHD_HOOK)),)", makefile)
        self.assertIn("SMP_INTERPOSER_LDFLAG += -Wl,--export-dynamic-symbol=gst_element_factory_make", makefile)
        self.assertIn("SMP_INTERPOSER_LDFLAG += -Wl,--export-dynamic-symbol=gst_element_factory_create", makefile)
        self.assertIn("SMP_INTERPOSER_LDFLAG += -Wl,--export-dynamic-symbol=gst_pad_add_probe", makefile)
        carrier = (ROOT / "rust-modules/src/player/es_carrier.rs").read_text()
        feed = (ROOT / "rust-modules/src/ff.rs").read_text()
        self.assertIn("timing.supported()", carrier)
        self.assertIn("pub(crate) fn finish", carrier)
        self.assertIn("pcmhd_wait_ready()", feed)
        self.assertIn("dts_core_timing(&core)", feed)
        self.assertIn("rate != 48_000", feed)


class PcmhdLdflagExpansionTests(unittest.TestCase):
    """Statically expand the Makefile's export guard — no `make`, no build, no toolchain.

    Regression for CI ARM run 46157912726: the old line was

        SMP_INTERPOSER_LDFLAG += $(if $(filter 1,$(PCMHD_HOOK)),-Wl,--export-dynamic-symbol=gst_element_factory_make)

    make splits an `if`'s arguments on every *top-level* comma, so the then-branch
    was only `-Wl` and `--export-dynamic-symbol=...` was parsed as the else-branch;
    the linker driver then rejected the bare `-Wl`. The flags now live in a real
    `ifneq` block, where their commas are literal. These tests parse that block out
    of the Makefile and evaluate its two outcomes exactly.
    """

    FLAGS = ["-Wl,--export-dynamic-symbol=gst_element_factory_make",
             "-Wl,--export-dynamic-symbol=gst_element_factory_create",
             "-Wl,--export-dynamic-symbol=gst_pad_add_probe"]

    @staticmethod
    def _split_args(text):
        """Split on commas outside $(...) — the nesting make's own parser honours."""
        parts, current, depth = [], [], 0
        for ch in text:
            if ch == ",":
                if depth == 0:
                    parts.append("".join(current))
                    current = []
                    continue
            elif ch == "(":
                depth += 1
            elif ch == ")":
                depth -= 1
            current.append(ch)
        parts.append("".join(current))
        return parts

    @classmethod
    def _expand(cls, text, variables):
        text = re.sub(r"\$\(([A-Za-z_][A-Za-z0-9_]*)\)",
                      lambda m: variables.get(m.group(1), ""), text)
        return re.sub(r"\$\(filter\s+([^,)]+),([^)]*)\)",
                      lambda m: " ".join(w for w in m.group(2).split() if w == m.group(1)), text)

    def _guard_and_flags(self):
        makefile = (ROOT / "Makefile").read_text()
        match = re.search(
            r"^(?P<guard>if(?:eq|neq)\s+\(.*\))\n"
            r"(?P<flags>(?:^SMP_INTERPOSER_LDFLAG\s*\+=\s*[^\n]*\n)+)"
            r"^endif\b",
            makefile, re.M,
        )
        self.assertIsNotNone(match, "gst factory exports must sit in an ifeq/ifneq block")
        directive, args = match.group("guard").split(None, 1)
        lhs, rhs = self._split_args(args.strip()[1:-1])
        flags = [line.split("+=", 1)[1].strip() for line in match.group("flags").splitlines()]
        return directive, lhs.strip(), rhs.strip(), flags

    def _expanded_flags(self, pcmhd_hook):
        directive, lhs, rhs, flags = self._guard_and_flags()
        self.assertEqual(flags, self.FLAGS, "the guarded block must append exactly the two linker flags")
        variables = {"PCMHD_HOOK": pcmhd_hook}
        left, right = self._expand(lhs, variables), self._expand(rhs, variables)
        taken = (left == right) if directive == "ifeq" else (left != right)
        return flags if taken else []

    def test_hook_one_expands_to_the_exact_flags(self):
        self.assertEqual(self._expanded_flags("1"), self.FLAGS)
        self.assertEqual(self._expanded_flags("1 "), self.FLAGS)

    def test_hook_zero_or_empty_expands_to_nothing(self):
        self.assertEqual(self._expanded_flags("0"), [])
        self.assertEqual(self._expanded_flags(""), [])

    def test_old_if_form_split_at_the_comma(self):
        # Show the bug this fixes: make would read `then` = `-Wl`, and treat the
        # rest as the else-branch, so gcc saw a bare `-Wl` and failed.
        old = "$(if $(filter 1,$(PCMHD_HOOK)),-Wl,--export-dynamic-symbol=gst_element_factory_make)"
        condition, then_branch, else_branch = self._split_args(old[len("$(if "):-1])
        self.assertEqual(condition.strip(), "$(filter 1,$(PCMHD_HOOK))")
        self.assertEqual(then_branch.strip(), "-Wl")
        self.assertEqual(else_branch.strip(), "--export-dynamic-symbol=gst_element_factory_make")
        self.assertNotIn(old, (ROOT / "Makefile").read_text())


class MakeCheckContractTests(unittest.TestCase):
    def test_host_check_runs_elf_gate_regressions(self):
        # `make check` itself is just `tools/check-lock.py`'s machine-wide queue wrapper
        # around `check-unlocked`, which fans out to the `check-python` recipe this asserts on;
        # `make check` still runs it, just serialized.
        lines = (ROOT / "Makefile").read_text().splitlines()

        def recipe_of(target):
            start = next(i for i, line in enumerate(lines) if line.startswith(target + ":"))
            recipe = []
            for line in lines[start + 1:]:
                if line and not line.startswith(("\t", "#")):
                    break
                recipe.append(line)
            return recipe

        # `check-unlocked` runs the `check-cargo` and `check-python` branches side by side; the
        # Python-only gates (this one) live in the second.
        unlocked = "\n".join(recipe_of("check-unlocked"))
        self.assertIn("check-cargo", unlocked)
        self.assertIn("check-python", unlocked)
        self.assertIn("\tpython3 ci/test_check_elf.py", recipe_of("check-python"))


if __name__ == "__main__":
    unittest.main()
