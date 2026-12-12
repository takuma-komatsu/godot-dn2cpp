"""Exercise Web export publication: python3 test_export_compression.py /path/to/godot [--gzip-only]."""

import argparse
import gzip
import json
import subprocess
import tempfile
import zipfile
from pathlib import Path


def check_exports(editor: Path, root: Path, with_brotli: bool) -> None:
    project, output = root / "project", root / "www"
    project.mkdir()
    output.mkdir()
    (project / "project.godot").write_text(
        '[application]\nconfig/name="Web export test"\nrun/main_scene="res://main.tscn"\n'
        '[rendering]\nrenderer/rendering_method="gl_compatibility"\n'
        '[editor_plugins]\nenabled=PackedStringArray("res://addons/export_test/plugin.cfg")\n'
    )
    (project / "main.tscn").write_text('[gd_scene format=3]\n[node name="Main" type="Node"]\n')

    # The CLI's --export-pack only accepts .pck or .zip. Use the editor's public
    # export_pack method to test custom filenames as a plugin would.
    addon = project / "addons/export_test"
    addon.mkdir(parents=True)
    (addon / "plugin.cfg").write_text('[plugin]\nname="Export test"\nscript="plugin.gd"\n')
    (addon / "plugin.gd").write_text(
        """@tool
extends EditorPlugin

class PlatformFinder extends EditorExportPlugin:
	signal web_found(platform: EditorExportPlatform)

	func _get_name() -> String:
		return "Export test"

	func _get_export_options(platform: EditorExportPlatform) -> Array[Dictionary]:
		if platform is EditorExportPlatformWeb:
			web_found.emit(platform)
		return []

var finder: PlatformFinder

func _enter_tree() -> void:
	if OS.get_cmdline_user_args().is_empty():
		return
	finder = PlatformFinder.new()
	finder.web_found.connect(_test_pack, CONNECT_DEFERRED | CONNECT_ONE_SHOT)
	add_export_plugin(finder)

func _exit_tree() -> void:
	if finder:
		remove_export_plugin(finder)

func _test_pack(platform: EditorExportPlatform) -> void:
	var filesystem := EditorInterface.get_resource_filesystem()
	await get_tree().process_frame
	while filesystem.is_scanning():
		await get_tree().process_frame
	var path := OS.get_cmdline_user_args()[0]
	var result := platform.export_pack(platform.get_current_presets()[0], false, path)
	print("PACK_TEST_CONFLICT=", result == ERR_ALREADY_EXISTS, ";RESULT=", result)
	get_tree().quit()
"""
    )

    wasm = b"\0asm\x01\0\0\0"
    names = ("game.wasm", "game.side.wasm", "libdn2cpp.wasm", "extension.so", "standalone.gz", "standalone.br")
    template = root / "web.zip"
    with zipfile.ZipFile(template, "w") as archive:
        archive.writestr("probe.txt", b"checksum-probe")
        archive.writestr("godot.html", "<!doctype html><body>$GODOT_CONFIG</body>")
        for name in names:
            archive.writestr(name.replace("game", "godot"), wasm)
        archive.writestr("not-wasm.wasm", b"not a module")
        archive.writestr("godot.png", wasm)  # Replaced by the generated PNG before publication.
    corrupt = root / "corrupt.zip"
    corrupt.write_bytes(template.read_bytes().replace(b"checksum-probe", b"checksum-error", 1))
    (output / "unrelated.wasm").write_bytes(wasm)

    def run(*args: str, success: bool = True) -> str:
        result = subprocess.run(
            [editor, "--headless", "--path", project, *args],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            timeout=60,
        )
        log = result.stdout.decode(errors="replace")
        assert (result.returncode == 0) == success, log
        return log

    def set_preset(fmt: int, keep: bool = False, archive: Path = template) -> None:
        preset = (
            '[preset.0]\nname="Web"\nplatform="Web"\nexport_filter="all_resources"\n'
            'include_filter=""\nexclude_filter=""\n[preset.0.options]\n'
            f'custom_template/release="{archive.as_posix()}"\nvariant/compression_format={fmt}\n'
        )
        if keep:
            preset += "variant/keep_uncompressed_files=true\n"
        (project / "export_presets.cfg").write_text(preset)

    def export(fmt: int, keep: bool = False, archive: Path = template, success: bool = True) -> str:
        set_preset(fmt, keep, archive)
        return run("--export-release", "Web", str(output / "game.html"), success=success)

    def check_pack_conflict(fmt: int, sibling: str) -> None:
        record = output / ".godot-web-compression"
        previous = record.read_bytes()
        set_preset(0)
        target = output / ("game.wasm" + sibling)
        log = run("--editor", "--quit-after", "1000", "--", str(target))
        assert "PACK_TEST_CONFLICT=true" in log, log
        assert not target.exists()
        # A separate pack unrelated to any compressed asset is still allowed.
        side = output / "independent.pck"
        run("--export-pack", "Web", str(side))
        assert side.read_bytes().startswith(b"GDPC")
        assert record.read_bytes() == previous
        verify(fmt, False)
        set_preset(fmt)

    def check_module_conflicts(fmt: int) -> None:
        previous = output / ("extension.so.gz" if fmt == 1 else "extension.so.br")
        encoded = previous.read_bytes()
        for suffix in (".gz", ".br"):
            candidate = "extension.so" + suffix
            conflicting = root / "conflicting.zip"
            with zipfile.ZipFile(conflicting, "w") as archive, zipfile.ZipFile(template) as base:
                archive.writestr(candidate, wasm)
                for name in base.namelist():
                    if name != "extension.so":
                        archive.writestr(name, base.read(name))
            assert candidate in export(0, archive=conflicting, success=False)
            assert previous.read_bytes() == encoded
            if candidate != previous.name:
                assert not (output / candidate).exists()
        export(fmt)  # Retry with the legitimate template in the same folder.
        verify(fmt, False)

    def verify(fmt: int, keep: bool) -> None:
        for name in names:
            raw = output / name
            assert raw.exists() == (not fmt or keep), raw
            if raw.exists():
                assert raw.read_bytes() == wasm
            for number, suffix in ((1, ".gz"), (2, ".br")):
                encoded = output / (name + suffix)
                assert encoded.exists() == (number == fmt), encoded
                if number == fmt == 1:
                    assert gzip.decompress(encoded.read_bytes()) == wasm
        pack = output / "game.pck"
        assert pack.exists() == (not fmt or keep), pack
        if pack.exists():
            assert pack.read_bytes().startswith(b"GDPC")
        for number, suffix in ((1, ".gz"), (2, ".br")):
            encoded = output / ("game.pck" + suffix)
            assert encoded.exists() == (number == fmt), encoded
            if number == fmt == 1:
                assert gzip.decompress(encoded.read_bytes()).startswith(b"GDPC")
        # The page requests files by their encoded names only when the originals are omitted.
        html = (output / "game.html").read_text()
        config = json.loads(html[html.index("<body>") + 6 : html.index("</body>")])
        urls = {name: name + (".gz" if fmt == 1 else ".br") for name in ("game.pck", "game.wasm", "game.side.wasm")}
        assert config.get("compressedUrls") == (urls if fmt and not keep else None), config
        assert (output / "game.png").read_bytes().startswith(b"\x89PNG")
        assert (output / "not-wasm.wasm").read_bytes() == b"not a module"
        assert (output / "unrelated.wasm").read_bytes() == wasm

    run("--editor", "--import")
    export(1)
    verify(1, False)
    check_pack_conflict(1, ".br")
    check_module_conflicts(1)
    streams = {name: (output / (name + ".gz")).read_bytes() for name in names}
    run("--export-pack", "Web", str(output / "game.pck"))
    verify(1, False)
    # The page requests game.pck.gz, so a pack in another format would leave it stale.
    set_preset(0)
    assert "game.pck.gz" in run("--export-pack", "Web", str(output / "game.pck"), success=False)
    verify(1, False)
    export(1, archive=corrupt, success=False)  # Fail before any of the raw Wasm is created.
    for name, previous in streams.items():
        assert not (output / name).exists()
        assert (output / (name + ".gz")).read_bytes() == previous
    invalid = root / "mismatch.zip"
    with zipfile.ZipFile(invalid, "w") as archive, zipfile.ZipFile(template) as base:
        archive.writestr("godot.wasm.gz", gzip.compress(wasm))
        archive.writestr("probe.txt.gz", gzip.compress(b"wrong probe"))
        for name in base.namelist():
            archive.writestr(name, base.read(name))
    for _ in range(2):
        log = export(0, archive=invalid, success=False)
        assert "probe.txt.gz" in log, log
        # The failed run left a raw file. It must not invalidate the compressed-only receipt.
        assert (output / "game.wasm").read_bytes() == wasm
        for name, previous in streams.items():
            assert (output / (name + ".gz")).read_bytes() == previous

    export(1, keep=True)
    verify(1, True)
    if with_brotli:
        export(2)
        verify(2, False)
        check_pack_conflict(2, ".gz")
        check_module_conflicts(2)
        export(2, keep=True)
        verify(2, True)
    export(0)
    verify(0, False)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("editor", type=Path)
    parser.add_argument("--gzip-only", action="store_true", help="The editor was built without Brotli support.")
    options = parser.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        check_exports(options.editor.resolve(), Path(directory), not options.gzip_only)
