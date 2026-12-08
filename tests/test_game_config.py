"""tools/game_config.py loads a game directory; tools/gen_game_config.py renders it."""

import importlib.util
from pathlib import Path
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def load_module(name):
    spec = importlib.util.spec_from_file_location(name, ROOT / "tools" / (name + ".py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


game_config = load_module("game_config")
gen_game_config = load_module("gen_game_config")


class LoadTests(unittest.TestCase):
    def test_bink_record_layout(self):
        with tempfile.TemporaryDirectory() as tmp:
            game = Path(tmp)
            stub = (ROOT / "games/stub/game.toml").read_text(encoding="utf-8")
            (game / "globals.toml").write_text("", encoding="utf-8")
            for record, macro in (("legacy", 0), ("sdk", 1)):
                (game / "game.toml").write_text(stub+'\n[bink]\nrecord="'+record+'"\n', encoding="utf-8")
                cfg = game_config.load(game)
                self.assertIn("#define RECOMP_BINK_SDK_RECORD %d" % macro,gen_game_config.render_header(cfg))
            for value in ('true', '"other"', '[1]'):
                (game / "game.toml").write_text(stub+'\n[bink]\nrecord='+value+'\n', encoding="utf-8")
                with self.assertRaisesRegex(ValueError,"bink"):
                    game_config.load(game)
        self.assertEqual(game_config.load(ROOT / "games/stub")["bink"]["record"],"legacy")

    def test_expanded_guest_layout(self):
        self.assertEqual(game_config.validate_guest_size(0x80000000),0x80000000)
        self.assertEqual(game_config.validate_heap_base(0x40000000,0x80000000),0x40000000)
        for value in (True,0x10001000,0x100000000,0x0fff0000,"0x80000000"):
            with self.assertRaisesRegex(ValueError,"guest_size"):
                game_config.validate_guest_size(value)
        with self.assertRaisesRegex(ValueError,"heap_base"):
            game_config.validate_heap_base(0x7e000000,0x80000000)

    def test_untranslated_ranges(self):
        with tempfile.TemporaryDirectory() as tmp:
            game = Path(tmp)
            stub = (ROOT / "games/stub/game.toml").read_text(encoding="utf-8")
            (game / "globals.toml").write_text("", encoding="utf-8")
            valid = '[{start=0x401000,end=0x402000,on_branch="trap"}]'
            for value in (valid, '[]', '[{start=0x401000,end=0x402000}]'):
                (game / "game.toml").write_text(stub.replace('[translate]', '[translate]\nuntranslated_ranges = '+value), encoding="utf-8")
                cfg = game_config.load(game)
                self.assertIn("untranslated_ranges",cfg["translate"])
            for value in ('true', '[1]', '[{start=true,end=42}]', '[{start=3,end=3}]',
                          '[{start=-1,end=3}]','[{start=0,end=0x100000001}]',
                          '[{start=1,end=4},{start=3,end=5}]',
                          '[{start=1,end=4,on_branch="skip"}]', '[{start=1,end=4,typo=1}]'):
                (game / "game.toml").write_text(stub.replace('[translate]', '[translate]\nuntranslated_ranges = '+value), encoding="utf-8")
                with self.assertRaisesRegex(ValueError,"untranslated_ranges"):
                    game_config.load(game)

    def test_executable_subdirectory(self):
        with tempfile.TemporaryDirectory() as tmp:
            game = Path(tmp)
            stub = (ROOT / "games/stub/game.toml").read_text(encoding="utf-8")
            # The stub's EXE spelling can change without weakening this layout test.
            lines = stub.splitlines()
            lines = ['developer_exe = "original/Binaries/GAME.EXE"' if l.startswith('developer_exe =') else l for l in lines]
            base = "\n".join(lines).replace("[game]\n", '[game]\nexe_dir = "Binaries"\n')
            (game / "globals.toml").write_text("", encoding="utf-8")
            (game / "game.toml").write_text(base, encoding="utf-8")
            cfg = game_config.load(game)
            self.assertEqual(cfg["developer_game_dir_path"], (game / "original").resolve())
            self.assertIn('#define RECOMP_EXE_DIR "Binaries"', gen_game_config.render_header(cfg))
            self.assertIn((game / "original").resolve().as_posix(), gen_game_config.render_cmake(cfg))
            for bad in ('"../Binaries"', '"C:/Binaries"', '"/Binaries"', '"."', '"Bin//x"', 'true', '"Other"'):
                (game / "game.toml").write_text(base.replace('exe_dir = "Binaries"', 'exe_dir = ' + bad), encoding="utf-8")
                with self.assertRaisesRegex(ValueError, "exe_dir"):
                    game_config.load(game)

    def test_hardware_configuration(self):
        with tempfile.TemporaryDirectory() as tmp:
            game = Path(tmp)
            stub = (ROOT / "games/stub/game.toml").read_text(encoding="utf-8")
            (game / "globals.toml").write_text("", encoding="utf-8")
            settings = ('\n[system]\ndesktop = "1920x1080"\nmemory_mb = 8192\n'
                        '[d3d9.adapter]\nvendor_id = 4098\ndevice_id = 123\n'
                        'description = "Test \\"GPU\\""\nvideo_memory_mb = 1024\n')
            # TOML string quoting remains intentional, including the embedded quotes.
            (game / "game.toml").write_text(stub + settings, encoding="utf-8")
            cfg = game_config.load(game)
            header = gen_game_config.render_header(cfg)
            for macro, value in (("DESKTOP_WIDTH", 1920), ("DESKTOP_HEIGHT", 1080),
                                 ("MEMORY_MB", 8192), ("ADAPTER_VENDOR_ID", 4098),
                                 ("ADAPTER_DEVICE_ID", 123), ("ADAPTER_VIDEO_MEMORY_MB", 1024)):
                self.assertIn("#define RECOMP_%s %du" % (macro, value), header)
            self.assertIn('"Test \\"GPU\\""', header)
            defaults = game_config.load(ROOT / "games/stub")
            self.assertEqual(defaults["system"]["desktop"], "1024x768")
            self.assertEqual(defaults["system"]["memory_mb"], 512)
            self.assertEqual(defaults["d3d9"]["adapter"]["video_memory_mb"], 32)

    def test_hardware_configuration_rejects_invalid_values(self):
        cases = [("system", "desktop", v) for v in ('"0x768"', '"1024x20000"', '"1024X768"', 'true')]
        cases += [("system", "memory_mb", v) for v in ('0', '-1', 'true', '1.5', '1048577')]
        for key in ("vendor_id", "device_id", "video_memory_mb"):
            cases += [("d3d9.adapter", key, v) for v in ('-1', 'true', '65536', '"123"')]
        cases += [("d3d9.adapter", "description", v) for v in ('""', '42', '"bad\\nname"')]
        with tempfile.TemporaryDirectory() as tmp:
            game = Path(tmp)
            stub = (ROOT / "games/stub/game.toml").read_text(encoding="utf-8")
            (game / "globals.toml").write_text("", encoding="utf-8")
            for table, key, value in cases:
                with self.subTest(table=table, key=key, value=value):
                    (game / "game.toml").write_text(stub + '\n[%s]\n%s = %s\n' % (table, key, value), encoding="utf-8")
                    with self.assertRaisesRegex(ValueError, key):
                        game_config.load(game)

    def test_cd_tracks_preserve_disc_order_and_reject_non_strings(self):
        with tempfile.TemporaryDirectory() as tmp:
            game = Path(tmp)
            stub = (ROOT / "games/stub/game.toml").read_text()
            (game / "globals.toml").write_text("")
            (game / "game.toml").write_text(stub + '\n[media]\ncd_tracks = ["", "music/02.ogg"]\n')
            cfg = game_config.load(game)
            self.assertEqual(cfg["media"]["cd_tracks"], ["", "music/02.ogg"])
            self.assertIn('#define RECOMP_CD_AUDIO_TRACKS {"", "music/02.ogg", 0}',
                          gen_game_config.render_header(cfg))
            for bad in ('[2]', '"music"'):
                (game / "game.toml").write_text(stub + '\n[media]\ncd_tracks = ' + bad + '\n')
                with self.assertRaisesRegex(ValueError, "cd_tracks"):
                    game_config.load(game)

    def test_wide_view_default(self):
        with tempfile.TemporaryDirectory() as tmp:
            game = Path(tmp)
            stub = (ROOT / "games/stub/game.toml").read_text()
            (game / "globals.toml").write_text("")
            (game / "game.toml").write_text(stub)
            self.assertIn("#define RECOMP_WIDE_VIEW_DEFAULT 1", gen_game_config.render_header(game_config.load(game)))
            narrow = stub.replace("[settings]\n", "[settings]\nwide_view = false\n") if "[settings]\n" in stub \
                else stub + "\n[settings]\nwide_view = false\n"
            (game / "game.toml").write_text(narrow)
            self.assertIn("#define RECOMP_WIDE_VIEW_DEFAULT 0", gen_game_config.render_header(game_config.load(game)))
            (game / "game.toml").write_text(narrow.replace("wide_view = false", "wide_view = 0"))
            with self.assertRaisesRegex(ValueError, "wide_view"):
                game_config.load(game)

    def test_registry_defaults(self):
        with tempfile.TemporaryDirectory() as tmp:
            game = Path(tmp)
            stub = (ROOT / "games/stub/game.toml").read_text()
            (game / "globals.toml").write_text("")
            (game / "game.toml").write_text(stub + '\n[registry."HKEY_LOCAL_MACHINE\\\\SOFTWARE\\\\Co\\\\Game"]\n'
                                            'Path = \'C:\\Game\'\nInstall = 3\n')
            cfg = game_config.load(game)
            self.assertEqual(cfg["registry"], {"HKEY_LOCAL_MACHINE\\SOFTWARE\\Co\\Game":
                                               {"Path": "C:\\Game", "Install": 3}})
            self.assertIn('#define RECOMP_REGISTRY_DEFAULTS {'
                          '{"HKEY_LOCAL_MACHINE\\\\SOFTWARE\\\\Co\\\\Game", "Install", 4u, 0, 3u}, '
                          '{"HKEY_LOCAL_MACHINE\\\\SOFTWARE\\\\Co\\\\Game", "Path", 1u, "C:\\\\Game", 0u}, '
                          '{0, 0, 0u, 0, 0u}}', gen_game_config.render_header(cfg))
            (game / "game.toml").write_text(stub)
            self.assertIn("#define RECOMP_REGISTRY_DEFAULTS {{0, 0, 0u, 0, 0u}}",
                          gen_game_config.render_header(game_config.load(game)))
            for bad in ('[registry."SOFTWARE\\\\Co"]\nA = 1\n', '[registry."HKEY_USERS"]\nA = true\n',
                        '[registry."HKEY_USERS"]\nA = -1\n', '[registry]\nA = 1\n'):
                (game / "game.toml").write_text(stub + "\n" + bad)
                with self.assertRaisesRegex(ValueError, "registry"):
                    game_config.load(game)

    def test_windows_version_defaults_and_optional_build(self):
        with tempfile.TemporaryDirectory() as tmp:
            game = Path(tmp)
            stub = (ROOT / "games/stub/game.toml").read_text()
            base = "\n".join(line for line in stub.splitlines()
                             if not line.startswith("windows_version ="))
            (game / "globals.toml").write_text("")
            for version, expected in ((None, (4, 10, 2222, 1)),
                                      ("6.1", (6, 1, 7601, 2)),
                                      ("6.1.7600", (6, 1, 7600, 2)),
                                      ("5.0", (5, 0, 0, 2))):
                setting = "" if version is None else 'windows_version = "%s"\n' % version
                (game / "game.toml").write_text(base.replace("[game]\n", "[game]\n" + setting))
                cfg = game_config.load(game)
                self.assertEqual(cfg["game"]["windows_version"], version or "4.10")
                header = gen_game_config.render_header(cfg)
                for field, value in zip(("MAJOR", "MINOR", "BUILD", "PLATFORM"), expected):
                    self.assertIn("#define RECOMP_WINDOWS_%s %du" % (field, value), header)

    def test_windows_version_rejects_invalid_components(self):
        with tempfile.TemporaryDirectory() as tmp:
            game = Path(tmp)
            stub = (ROOT / "games/stub/game.toml").read_text()
            base = "\n".join(line for line in stub.splitlines()
                             if not line.startswith("windows_version ="))
            (game / "globals.toml").write_text("")
            for bad in ('"6"', '"6.1.2.3"', '"6.-1"', '"6.256"', '"6.1.32768"', '6.1', 'true'):
                (game / "game.toml").write_text(base.replace(
                    "[game]\n", "[game]\nwindows_version = %s\n" % bad))
                with self.assertRaisesRegex(ValueError, "windows_version"):
                    game_config.load(game)

    def test_function_alignment_defaults_to_16_and_can_be_overridden(self):
        with tempfile.TemporaryDirectory() as tmp:
            game = Path(tmp)
            stub = (ROOT / "games/stub/game.toml").read_text()
            base = "\n".join(line for line in stub.splitlines()
                             if not line.startswith("function_alignment ="))
            (game / "globals.toml").write_text("")
            for value, expected in ((None, 16), (4, 4)):
                setting = "" if value is None else "function_alignment = %d\n" % value
                (game / "game.toml").write_text(base.replace("[translate]\n", "[translate]\n" + setting))
                self.assertEqual(game_config.load(game)["translate"]["function_alignment"], expected)

    def test_function_alignment_must_be_a_positive_integer(self):
        with tempfile.TemporaryDirectory() as tmp:
            game = Path(tmp)
            stub = (ROOT / "games/stub/game.toml").read_text()
            base = "\n".join(line for line in stub.splitlines()
                             if not line.startswith("function_alignment ="))
            (game / "globals.toml").write_text("")
            for bad in ("0", "-4", '"four"', "4.0", "true"):
                (game / "game.toml").write_text(base.replace(
                    "[translate]\n", "[translate]\nfunction_alignment = %s\n" % bad))
                with self.assertRaisesRegex(ValueError, "function_alignment"):
                    game_config.load(game)

    def test_heap_base_defaults_to_the_kit_layout(self):
        cfg = game_config.load(ROOT / "games/stub")
        self.assertEqual(cfg["game"]["heap_base"], 0x01000000)
        self.assertIn("#define RECOMP_HEAP_BASE 0x01000000u", gen_game_config.render_header(cfg))
        self.assertIn("set(RECOMP_HEAP_BASE 0x01000000u)", gen_game_config.render_cmake(cfg))

    def test_heap_base_is_validated(self):
        cfg = game_config.load(ROOT / "games/stub")
        for bad in (0x01000010, 0x0e000000, 0x00400000):
            with self.assertRaises(ValueError):
                game_config.validate_heap_base(bad)
        self.assertEqual(game_config.validate_heap_base(0x01400000), 0x01400000)

    def test_the_stub_game_loads_with_every_required_key(self):
        cfg = game_config.load(ROOT / "games/stub")
        self.assertEqual(cfg["game"]["id"], "stub")
        self.assertEqual(cfg["game"]["executable"], "STUB.EXE")
        self.assertEqual(cfg["game"]["entry_point"], 0x00401000)
        self.assertEqual(cfg["game"]["image_base"], 0x00400000)
        self.assertIn("simulation_turn", cfg["globals"])
        self.assertEqual(cfg["globals"]["entity_base"]["stride"], 179)

    def test_developer_paths_resolve_relative_to_the_game_dir(self):
        with tempfile.TemporaryDirectory() as tmp:
            game = Path(tmp) / "g"
            game.mkdir()
            (game / "game.toml").write_text((ROOT / "games/stub/game.toml").read_text())
            (game / "globals.toml").write_text((ROOT / "games/stub/globals.toml").read_text())
            cfg = game_config.load(game)
            self.assertEqual(cfg["developer_exe_path"], (game / "original/STUB.EXE").resolve())
            self.assertEqual(cfg["listings_path"], (game / "analysis/STUB.EXE").resolve())
            cmake = gen_game_config.render_cmake(cfg)
            self.assertIn('set(RECOMP_DEVELOPER_EXE "%s")' % (game / "original/STUB.EXE").resolve().as_posix(),
                          cmake)
            self.assertIn('set(RECOMP_DEVELOPER_GAME_DIR "%s")' % (game / "original").resolve().as_posix(),
                          cmake)
            header = gen_game_config.render_header(cfg)
            self.assertIn('#define RECOMP_DEVELOPER_EXE "%s"' % (game / "original/STUB.EXE").resolve().as_posix(),
                          header)
            self.assertIn('#define RECOMP_GAME_DIR "%s"' % game.resolve().as_posix(), header)
            self.assertIn('#define RECOMP_KIT_DIR "%s"' % ROOT.resolve().as_posix(), header)

    def test_override_header_is_optional_and_must_exist(self):
        """[translate] overrides names the header the generated sources include
        before they define FN_<addr>, which is how a game replaces one
        translated function with a native one. Absent by default; named and
        missing is an error, because a path that quietly failed to resolve
        would leave a build looking replaced while running the original."""
        base = game_config.load(ROOT / "games/stub")
        self.assertIsNone(base["overrides_header"])
        self.assertIn('set(RECOMP_OVERRIDE_HEADER "")', gen_game_config.render_cmake(base))
        with tempfile.TemporaryDirectory() as tmp:
            game = Path(tmp) / "g"
            game.mkdir()
            text = (ROOT / "games/stub/game.toml").read_text()
            text = text.replace("[translate]", '[translate]\noverrides = "native/overrides.h"', 1)
            (game / "game.toml").write_text(text)
            (game / "globals.toml").write_text((ROOT / "games/stub/globals.toml").read_text())
            with self.assertRaises(ValueError):
                game_config.load(game)  # named but absent
            (game / "native").mkdir()
            (game / "native/overrides.h").write_text("/* none yet */\n")
            cfg = game_config.load(game)
            self.assertEqual(cfg["overrides_header"], (game / "native/overrides.h").resolve())
            self.assertIn('set(RECOMP_OVERRIDE_HEADER "%s")'
                          % (game / "native/overrides.h").resolve().as_posix(),
                          gen_game_config.render_cmake(cfg))

    def test_auxiliary_modules_and_guest_size(self):
        """[modules.aux.<key>] names a DLL the guest loads at run time that the kit
        translates below the heap or above all runtime regions. Defaults: no
        modules and a 0x10000000 arena."""
        base = game_config.load(ROOT / "games/stub")
        self.assertEqual(base["aux_modules"], [])
        self.assertEqual(base["game"]["guest_size"], 0x10000000)
        self.assertIn("#define RECOMP_GUEST_SIZE 0x10000000u", gen_game_config.render_header(base))
        self.assertIn("#define RECOMP_AUX_MODULE_COUNT 0", gen_game_config.render_header(base))
        with tempfile.TemporaryDirectory() as tmp:
            game = Path(tmp) / "g"
            game.mkdir()
            text = (ROOT / "games/stub/game.toml").read_text()
            text = text.replace('guest_root = ', 'guest_size = 0x10100000\nguest_root = ', 1)
            text += ('\n[modules.aux.blit]\nname = "Blit_p6.dll"\npath = "original/Blit_p6.dll"\n'
                     'sha256 = "%s"\nbase = 0x00020000\nsize = 0x28000\nlistings = "analysis/Blit_p6.dll"\nfunction_alignment = 1\n' % ("ab" * 32))
            (game / "game.toml").write_text(text)
            (game / "globals.toml").write_text((ROOT / "games/stub/globals.toml").read_text())
            cfg = game_config.load(game)
            self.assertEqual(cfg["game"]["guest_size"], 0x10100000)
            mod = cfg["aux_modules"][0]
            self.assertEqual(mod["key"], "blit")
            self.assertEqual(mod["name"], "Blit_p6.dll")
            self.assertEqual(mod["path"], (game / "original/Blit_p6.dll").resolve())
            self.assertEqual(mod["listings_path"], (game / "analysis/Blit_p6.dll").resolve())
            self.assertEqual(mod["function_alignment"], 1)
            self.assertEqual(mod["entry_points"], [])
            self.assertEqual((mod["base"], mod["size"]), (0x20000, 0x28000))
            header = gen_game_config.render_header(cfg)
            self.assertIn("#define RECOMP_GUEST_SIZE 0x10100000u", header)
            self.assertIn("#define RECOMP_AUX_MODULE_COUNT 1", header)
            self.assertIn('{"Blit_p6.dll", "%s", "%s", 0x00020000u, 0x00028000u}' % ((game / "original/Blit_p6.dll").resolve().as_posix(), "ab" * 32),
                          header)
            cmake = gen_game_config.render_cmake(cfg)
            self.assertIn("set(RECOMP_GUEST_SIZE 0x10100000u)", cmake)
            self.assertIn("set(RECOMP_AUX_MODULES blit)", cmake)
            (game / "game.toml").write_text(text + 'entry_points = [0x00021234]\n')
            self.assertEqual(game_config.load(game)["aux_modules"][0]["entry_points"],
                             [0x00021234])
            for entries in ('[0x1ffff]', '[0x48000]', '["0x21234"]', '7'):
                (game / "game.toml").write_text(text + 'entry_points = ' + entries + '\n')
                with self.assertRaises(ValueError):
                    game_config.load(game)
            for bad_base in ('0', '0x1000', '0x21000', '0x10100000', 'true'):
                (game / "game.toml").write_text(text.replace('base = 0x00020000', 'base = ' + bad_base), encoding="utf-8")
                with self.assertRaisesRegex(ValueError, "base/size"):
                    game_config.load(game)
            duplicate = text[text.index('[modules.aux.blit]'):].replace('[modules.aux.blit]', '[modules.aux.other]')
            (game / "game.toml").write_text(text + '\n' + duplicate, encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "overlaps"):
                game_config.load(game)

    def test_auxiliary_modules_above_runtime_regions(self):
        """High DLLs must leave heap, stacks, TEB and shims below their load base."""
        with tempfile.TemporaryDirectory() as tmp:
            game = Path(tmp)
            text = (ROOT / "games/stub/game.toml").read_text(encoding="utf-8")
            text = text.replace('guest_root = ', 'guest_size = 0x10100000\nguest_root = ', 1)
            text += ('\n[modules.aux.high]\nname = "high.dll"\npath = "original/high.dll"\n'
                     'sha256 = "%s"\nbase = 0x10000000\nsize = 0x28000\n' % ("ab" * 32))
            (game / "globals.toml").write_bytes((ROOT / "games/stub/globals.toml").read_bytes())
            config = game / "game.toml"
            config.write_text(text, encoding="utf-8")
            cfg = game_config.load(game)
            self.assertEqual(cfg["game"]["layout_end"], 0x10000000)
            self.assertIn("#define RECOMP_LAYOUT_END 0x10000000u", gen_game_config.render_header(cfg))
            self.assertIn("set(RECOMP_LAYOUT_END 0x10000000u)", gen_game_config.render_cmake(cfg))
            for bad in (text.replace('base = 0x10000000', 'base = 0x0fff0000'),
                        text.replace('base = 0x10000000', 'base = 0x00ff0000'),
                        text.replace('size = 0x28000', 'size = 0x110000')):
                config.write_text(bad, encoding="utf-8")
                with self.assertRaises(ValueError):
                    game_config.load(game)
            config.write_text(text.replace('guest_size = 0x10100000',
                                           'guest_size = 0x80000000').split('[modules.aux.high]')[0],
                              encoding="utf-8")
            self.assertEqual(game_config.load(game)["game"]["layout_end"], 0x80000000)
            config.write_text(text.replace('guest_size = 0x10100000',
                                           'guest_size = 0x80000000\nheap_base = 0x40000000').replace(
                                               'base = 0x10000000', 'base = 0x3fff0000'),
                              encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "base/size"):
                game_config.load(game)

    def test_mm_timer_mode(self):
        cfg = game_config.load(ROOT / "games/stub")
        self.assertEqual(cfg["system"]["mm_timers"], "message_loop")
        self.assertIn("#define RECOMP_MM_TIMER_THREAD 0", gen_game_config.render_header(cfg))
        with tempfile.TemporaryDirectory() as tmp:
            game = Path(tmp)
            base = (ROOT / "games/stub/game.toml").read_text()
            (game / "globals.toml").write_text((ROOT / "games/stub/globals.toml").read_text())
            (game / "game.toml").write_text(base + '\n[system]\nmm_timers = "thread"\n')
            cfg = game_config.load(game)
            self.assertIn("#define RECOMP_MM_TIMER_THREAD 1", gen_game_config.render_header(cfg))
            for invalid in ('"native"', 'true', '1'):
                (game / "game.toml").write_text(base + '\n[system]\nmm_timers = ' + invalid + '\n')
                with self.assertRaises(ValueError):
                    game_config.load(game)

    def test_controls_section(self):
        with tempfile.TemporaryDirectory() as tmp:
            game = Path(tmp)
            (game / "globals.toml").write_text((ROOT / "games/stub/globals.toml").read_text())
            stub = (ROOT / "games/stub/game.toml").read_text()
            base = stub[:stub.index("[controls]")] + stub[stub.index("[bundle]"):]  # without the stub's own [controls]
            (game / "game.toml").write_text(base)
            cfg = game_config.load(game)
            self.assertEqual(cfg["controls"]["default_layout"], "keys")
            self.assertEqual(cfg["controls"]["pad"], "mapped")
            self.assertFalse(cfg["controls"]["native"]["attached_only"])
            self.assertEqual(cfg["controls"]["mapped"], game_config.MAPPED_DEFAULTS)

            (game / "game.toml").write_text(
                base + '\n[controls]\npad = "native"\n[controls.native]\nattached_only = true\n')
            cfg = game_config.load(game)
            self.assertTrue(cfg["controls"]["native"]["attached_only"])
            self.assertIn("#define RECOMP_CONTROLS_NATIVE_ATTACHED_ONLY 1", gen_game_config.render_header(cfg))
            for invalid in ('"true"', '1', '[]'):
                (game / "game.toml").write_text(
                    base + '\n[controls.native]\nattached_only = ' + invalid + '\n')
                with self.assertRaises(ValueError):
                    game_config.load(game)

            # The old [touch] keypad knob maps onto default_layout when the
            # game names no default_layout of its own.
            (game / "game.toml").write_text(base + '\n[touch]\nkeypad = "hidden"\n')
            self.assertEqual(game_config.load(game)["controls"]["default_layout"], "hidden")

            # Validation.
            (game / "game.toml").write_text(base + '\n[controls]\npad = "sometimes"\n')
            with self.assertRaises(ValueError):
                game_config.load(game)
            (game / "game.toml").write_text(
                base + '\n[controls]\n[controls.mapped]\ncross = "key:Nope"\n')  # bad button target
            with self.assertRaises(ValueError):
                game_config.load(game)
            (game / "game.toml").write_text(
                base + '\n[controls]\n[controls.mapped]\nnot_a_button = "key:Space"\n')  # unknown key
            with self.assertRaises(ValueError):
                game_config.load(game)
            (game / "game.toml").write_text(
                base + '\n[controls]\n[controls.native]\naxes = ["x", "y", "z"]\n')  # wrong length
            with self.assertRaises(ValueError):
                game_config.load(game)
            (game / "game.toml").write_text(
                base + '\n[controls]\n[controls.native]\nsensitivity = 5\n')  # unknown key
            with self.assertRaises(ValueError):
                game_config.load(game)

            # The header.
            (game / "game.toml").write_text(
                base + '\n[controls.mapped]\nleft_stick = "horizontal_arrows"\n')
            self.assertIn("left_stick=horizontal_arrows",
                          gen_game_config.render_header(game_config.load(game)))
            (game / "game.toml").write_text(base)
            header = gen_game_config.render_header(game_config.load(game))
            self.assertIn("#define RECOMP_CONTROLS_PAD 1", header)
            self.assertIn("#define RECOMP_CONTROLS_NATIVE_ATTACHED_ONLY 0", header)
            self.assertIn("cross=mouse_left", header)

            # The old rows spelling still loads.
            (game / "game.toml").write_text(base + '\n[settings]\nrows = ["window", "keypad"]\n')
            game_config.load(game)

    def test_settings_rows_knob(self):
        with tempfile.TemporaryDirectory() as tmp:
            game = Path(tmp)
            (game / "globals.toml").write_text((ROOT / "games/stub/globals.toml").read_text())
            base = (ROOT / "games/stub/game.toml").read_text()
            (game / "game.toml").write_text(base)
            self.assertIn("#define RECOMP_SETTINGS_ROWS 0x3ffu", gen_game_config.render_header(game_config.load(game)))
            (game / "game.toml").write_text(base + '\n[settings]\nrows = ["window", "performance_overlay", "keypad"]\n')
            self.assertIn("#define RECOMP_SETTINGS_ROWS 0x248u", gen_game_config.render_header(game_config.load(game)))
            (game / "game.toml").write_text(base + '\n[settings]\nrows = []\n')
            self.assertIn("#define RECOMP_SETTINGS_ROWS 0x000u", gen_game_config.render_header(game_config.load(game)))
            (game / "game.toml").write_text(base + '\n[settings]\nrows = ["window", "sharpness"]\n')
            with self.assertRaises(ValueError) as caught:
                game_config.load(game)
            self.assertIn("sharpness", str(caught.exception))

    def test_mods_builtin_knob(self):
        with tempfile.TemporaryDirectory() as tmp:
            game = Path(tmp)
            (game / "globals.toml").write_text((ROOT / "games/stub/globals.toml").read_text())
            base = (ROOT / "games/stub/game.toml").read_text()
            (game / "game.toml").write_text(base)
            self.assertIn("#define RECOMP_MODS_BUILTIN_POPULOUS 1", gen_game_config.render_header(game_config.load(game)))
            (game / "game.toml").write_text(base + '\n[mods]\nbuiltin = "none"\n')
            self.assertIn("#define RECOMP_MODS_BUILTIN_POPULOUS 0", gen_game_config.render_header(game_config.load(game)))
            (game / "game.toml").write_text(base + '\n[mods]\nbuiltin = "majesty"\n')
            with self.assertRaises(ValueError):
                gen_game_config.render_header(game_config.load(game))

    def test_launcher_keys(self):
        with tempfile.TemporaryDirectory() as tmp:
            game = Path(tmp)
            (game / "globals.toml").write_text((ROOT / "games/stub/globals.toml").read_text())
            base = (ROOT / "games/stub/game.toml").read_text()
            (game / "game.toml").write_text(base)
            header = gen_game_config.render_header(game_config.load(game))
            self.assertIn('#define RECOMP_LAUNCHER_TITLE "Stub Game"', header)
            self.assertIn('#define RECOMP_LAUNCHER_STORE_URL ""', header)
            self.assertIn("#define RECOMP_LAUNCHER_INSTALL_NAMES {0}", header)
            self.assertIn("#define RECOMP_LAUNCHER_MIN_FREE_MB 0u", header)
            self.assertIn("#define RECOMP_REQUIRED_DIRS {0}", header)
            self.assertIn('#define RECOMP_GUEST_ARGS_DEFAULT ""', header)
            (game / "game.toml").write_text(
                base.replace("[bundle]\nexclude = []", '[bundle]\nexclude = ["*.dll", "app"]')
                + '\n[launcher]\ntitle = "Stub \\"Deluxe\\""\nstore = "https://example.test/stub"\n'
                  'install_names = ["Stub Game", "STUB"]\ngog_ids = ["123"]\nmin_free_mb = 50\n'
                  '\n[setup]\nrequired_dirs = ["data", "levels"]\nguest_args = "-window 2"\n')
            header = gen_game_config.render_header(game_config.load(game))
            self.assertIn('#define RECOMP_LAUNCHER_TITLE "Stub \\"Deluxe\\""', header)
            self.assertIn('#define RECOMP_LAUNCHER_INSTALL_NAMES {"Stub Game", "STUB", 0}', header)
            self.assertIn('#define RECOMP_LAUNCHER_GOG_IDS {"123", 0}', header)
            self.assertIn("#define RECOMP_LAUNCHER_STEAM_IDS {0}", header)
            self.assertIn("#define RECOMP_LAUNCHER_MIN_FREE_MB 50u", header)
            self.assertIn('#define RECOMP_REQUIRED_DIRS {"data", "levels", 0}', header)
            self.assertIn('#define RECOMP_GUEST_ARGS_DEFAULT "-window 2"', header)
            self.assertIn('#define RECOMP_BUNDLE_EXCLUDE {"*.dll", "app", 0}', header)
            for bad in ('min_free_mb = -1', 'gog_ids = "123"', 'title = 5'):
                (game / "game.toml").write_text(base + "\n[launcher]\n" + bad + "\n")
                with self.assertRaises(ValueError):
                    game_config.load(game)

    def test_free_run_functions(self):
        """[hooks] free_run lists the functions that run without the baton (runtime/win32.h)."""
        with tempfile.TemporaryDirectory() as tmp:
            game = Path(tmp)
            stub = (ROOT / "games/stub/game.toml").read_text(encoding="utf-8")
            (game / "globals.toml").write_text("", encoding="utf-8")

            def load(value):
                (game / "game.toml").write_text(stub.replace("[hooks]\n", "[hooks]\nfree_run = %s\n" % value),
                                                encoding="utf-8")
                return game_config.load(game)

            cfg = load("[0x00401100, 0x00401200]")
            self.assertEqual(cfg["hooks"]["free_run"], [0x00401100, 0x00401200])
            header = gen_game_config.render_header(cfg)
            self.assertIn("#define RECOMP_HOOK_FREE_RUN_COUNT 2", header)
            self.assertIn("#define RECOMP_HOOK_FREE_RUN {0x00401100u, 0x00401200u}", header)
            self.assertIn("#define RECOMP_HOOK_FREE_RUN_COUNT 0", gen_game_config.render_header(load("[]")))
            for bad in ("0x00401100", "[0]", "[0x100000000]", '["0x401100"]', "[0x00401100, 0x00401100]"):
                with self.assertRaises(ValueError, msg=bad) as caught:
                    load(bad)
                self.assertIn("free_run", str(caught.exception))
        # Absent, nothing is rendered: the kit's hooks.cpp then lists no function.
        self.assertNotIn("RECOMP_HOOK_FREE_RUN", gen_game_config.render_header(game_config.load(ROOT / "games/stub")))

    def test_missing_key_is_an_error_naming_the_file(self):
        with tempfile.TemporaryDirectory() as tmp:
            game = Path(tmp)
            (game / "game.toml").write_text('[game]\nid = "x"\n')
            (game / "globals.toml").write_text("")
            with self.assertRaises(ValueError) as caught:
                game_config.load(game)
            self.assertIn("game.toml", str(caught.exception))
            self.assertIn("sha256", str(caught.exception))


class RenderTests(unittest.TestCase):
    def setUp(self):
        self.cfg = game_config.load(ROOT / "games/stub")
        self.header = gen_game_config.render_header(self.cfg)
        self.cmake = gen_game_config.render_cmake(self.cfg)

    def test_identity_macros(self):
        self.assertIn('#define RECOMP_GAME_ID "stub"', self.header)
        self.assertIn('#define RECOMP_APP_NAME "StubRecomp"', self.header)
        self.assertIn('#define RECOMP_EXECUTABLE "STUB.EXE"', self.header)
        self.assertIn('#define RECOMP_EXE_SHA256 "%s"' % ("0" * 64), self.header)
        self.assertIn('#define RECOMP_GUEST_ROOT "C:\\\\Stub"', self.header)
        self.assertIn("#define RECOMP_ENTRY_POINT 0x00401000u", self.header)
        self.assertIn("#define RECOMP_IMAGE_BASE 0x00400000u", self.header)

    def test_globals_macros(self):
        self.assertIn("#define RECOMP_GLOBAL_SIMULATION_TURN_ADDR 0x00700000u", self.header)
        self.assertIn("#define RECOMP_GLOBAL_ENTITY_BASE_STRIDE 179u", self.header)
        self.assertIn("#define RECOMP_GLOBAL_ENTITY_BASE_COUNT 2000u", self.header)

    def test_hook_lists_render_as_brace_lists_with_a_count(self):
        cfg = dict(self.cfg, hooks={"pair": [0x10, 0x20], "one": 0x30})
        header = gen_game_config.render_header(cfg)
        self.assertIn("#define RECOMP_HOOK_PAIR_COUNT 2", header)
        self.assertIn("#define RECOMP_HOOK_PAIR {0x00000010u, 0x00000020u}", header)
        self.assertIn("#define RECOMP_HOOK_ONE 0x00000030u", header)

    def test_stub_hooks_render(self):
        self.assertIn("#define RECOMP_HOOK_FRAME_CLOCK_BEGIN 0x00401100u", self.header)
        self.assertIn("#define RECOMP_HOOK_CURSOR_SURFACE_PTRS_COUNT 2", self.header)
        self.assertIn("#define RECOMP_HOOK_CURSOR_SURFACE_PTRS {0x00600100u, 0x00600104u}", self.header)
        self.assertIn("#define RECOMP_HOOK_MOUSE_VTABLE 0x00600200u", self.header)

    def test_cmake_fragment(self):
        self.assertIn('set(RECOMP_APP_NAME "StubRecomp")', self.cmake)
        self.assertIn('set(RECOMP_GAME_NAME "Stub Game")', self.cmake)
        self.assertIn("set(RECOMP_IMAGE_BASE 0x00400000u)", self.cmake)
        stub = (ROOT / "games/stub").resolve()
        self.assertIn('set(RECOMP_DEVELOPER_GAME_DIR "%s")' % (stub / "original").as_posix(), self.cmake)
        self.assertIn('set(RECOMP_DEVELOPER_EXE "%s")' % (stub / "original/STUB.EXE").as_posix(), self.cmake)


if __name__ == "__main__":
    unittest.main()
