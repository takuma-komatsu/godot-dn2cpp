# Godot Engine

<p align="center">
  <a href="https://godotengine.org">
    <img src="misc/logo/logo_outlined.svg" width="400" alt="Godot Engine logo">
  </a>
</p>

## This fork: dn2cpp export backend

This is a fork of Godot 4.7.2-stable that adds the **dn2cpp** export backend: a
C# game is transpiled from .NET IL to native C++ and linked into the exported
binary, so the shipped game needs no .NET runtime.

It changes the editor-side export path and the Web platform only:
`modules/mono/editor/GodotTools/**` (new `Dn2CppExporter.cs` /
`Dn2CppToolchain.cs`, plus hooks in the export plugin and build manager),
`modules/mono/build_scripts/build_assemblies.py`, `platform/web/**`, and one
`WEB_ENABLED` guard in `modules/mono/mono_gd/gd_mono.cpp`. The mono module's
interop ABI (`unmanaged_callbacks[]`, `ManagedCallbacks.cs`, and
`NativeFuncs.cs`) is untouched, so this engine stays a drop-in host for stock
GodotSharp assemblies.

Upstream base commit: `ed1daf0bf001b61586d9930840f2f1394092c079` (4.7.2-stable).
Prebuilt binaries (macOS and Windows editors, macOS and Web export templates)
are on the [Releases](../../releases) page. The transpiler itself lives in
[takuma-komatsu/dn2cpp](https://github.com/takuma-komatsu/dn2cpp).

Enable **Runtime IL** in a dn2cpp preset to run trusted managed assemblies
with `Dn2Cpp.Runtime.HotUpdate.RunIL`. Reference the bundled
`GodotSharp/Dn2Cpp/bin/Dn2Cpp.Runtime.dll` from the game project. The checkbox
defaults to off. Explicit `--runtime-il` or `--retain-il` arguments also
enable the converter. Preserve imported members under the usual stripping
and reflection settings. See the [Runtime IL contract](https://github.com/takuma-komatsu/dn2cpp/blob/main/docs/BPI-FORMAT.md#in-memory-conversion).

With the dn2cpp export backend selected, **Extra Transpile Args** and
**Extra ILDiet Args** accept additional CLI arguments per export preset. Enter
one argument per array element, keeping a flag and its value separate; paths
with spaces need no extra quotes. Preset transpiler arguments follow the
project's `dotnet/dn2cpp/extra_transpile_args`. ILDiet runs in `--request` mode:
use its field for companion options such as `--work-budget`, and the transpiler
field for inputs and preservation rules. See the
[export settings design](https://github.com/takuma-komatsu/dn2cpp/blob/main/docs/EDITOR-EXPORT-DESIGN.md#3-export-ux-in-the-fork)
for the option contract and toolchain requirements.

Android dn2cpp exports use the same Android NDK as the stock 4.7.2 templates:
`29.0.14206865`. Install that side-by-side version in the Android SDK selected in
Editor Settings. An explicit `ANDROID_NDK_ROOT` or `ANDROID_NDK_HOME` must
point to the same revision; other installed NDKs are not selected automatically.

### Serving compressed Web exports

In a Web preset, **Variant → Compression Format** defaults to **Disabled**.
**Gzip** or **Brotli** adds a `.gz` or `.br` copy of the project pack, engine
WebAssembly and exported WebAssembly side modules. By default, a project export
omits the uncompressed pack and WebAssembly and the page requests the `.gz` or
`.br` files directly. **Variant → Keep Uncompressed Files** keeps both
representations, and the page then requests the original URLs. Budget disk
space accordingly. Deploy the files together and remove obsolete sidecars when
updating a hosted export. Disabled also copies any compressed files supplied by
a custom template. Brotli export requires an editor built with the bundled
Brotli encoder.

Use separate, non-overlapping output folders for compressed projects and pages.
Keep each export on one filesystem so the editor can publish completed files
by rename. A pack-only export or PCK patch can update the matching pack there,
using the same compression format when the page requests a compressed pack.
Keep `.godot-web-compression` in the local folder. It identifies the project
and target and records the hashes of generated and template-supplied files.
If an existing sidecar has unknown ownership or has been replaced, move it
aside or export to a fresh folder. The server only needs the game assets.

Exports to the same folder run one at a time. Retry a busy export after the
first finishes. If the editor was interrupted, move `.godot-web-export.lock`
aside once all exporters have stopped. Keep the output folder free of other
writers during export. Template files must use unlinked paths inside the
folder. A packaged sidecar with a corresponding original must decode to its
final exported bytes. Checking a packaged Brotli pair requires Brotli support
in the editor.

For example, this Caddyfile serves an export from `/srv/game`. Set the matchers
to include any side modules with other extensions. Here the C# assembly
is named `Game.so`.

```caddyfile
game.example.com {
    root * /srv/game
    @wasm path *.wasm /Game.so
    header @wasm Content-Type application/wasm
    @gzip path *.wasm.gz *.pck.gz /Game.so.gz
    header @gzip Content-Encoding gzip
    @brotli path *.wasm.br *.pck.br /Game.so.br
    header @brotli Content-Encoding br
    file_server {
        precompressed br gzip
    }
}
```

The browser decodes a directly requested `.gz` or `.br` file only when the
server sends `Content-Encoding: gzip` or `Content-Encoding: br` for it; its
media type does not matter. For an original URL, the server selects a sidecar
using `Accept-Encoding` and sends the matching `Content-Encoding` with the
original media type. Keep `Vary: Accept-Encoding` on both encoded and identity
responses so caches can distinguish them. Configure proxies and CDNs to pass
through already encoded responses without compressing them again. [Caddy file server reference](https://caddyserver.com/docs/caddyfile/directives/file_server)

This fork is not intended as a pull request to upstream Godot. Everything below
is the stock Godot README, unchanged.

## 2D and 3D cross-platform game engine

**[Godot Engine](https://godotengine.org) is a feature-packed, cross-platform
game engine to create 2D and 3D games from a unified interface.** It provides a
comprehensive set of [common tools](https://godotengine.org/features), so that
users can focus on making games without having to reinvent the wheel. Games can
be exported with one click to a number of platforms, including the major desktop
platforms (Linux, macOS, Windows), mobile platforms (Android, iOS), as well as
Web-based platforms and [consoles](https://godotengine.org/consoles).

## Free, open source and community-driven

Godot is completely free and open source under the very permissive [MIT license](https://godotengine.org/license).
No strings attached, no royalties, nothing. The users' games are theirs, down
to the last line of engine code. Godot's development is fully independent and
community-driven, empowering users to help shape their engine to match their
expectations. It is supported by the [Godot Foundation](https://godot.foundation/)
not-for-profit.

Before being open sourced in [February 2014](https://github.com/godotengine/godot/commit/0b806ee0fc9097fa7bda7ac0109191c9c5e0a1ac),
Godot had been developed by [Juan Linietsky](https://github.com/reduz) and
[Ariel Manzur](https://github.com/punto-) for several years as an in-house
engine, used to publish several work-for-hire titles.

![Screenshot of a 3D scene in the Godot Engine editor](https://raw.githubusercontent.com/godotengine/godot-design/master/screenshots/editor_tps_demo_1920x1080.jpg)

## Getting the engine

### Binary downloads

Official binaries for the Godot editor and the export templates can be found
[on the Godot website](https://godotengine.org/download).

### Compiling from source

[See the official docs](https://docs.godotengine.org/en/latest/engine_details/development/compiling)
for compilation instructions for every supported platform.

## Community and contributing

Godot is not only an engine but an ever-growing community of users and engine
developers. The main community channels are listed [on the homepage](https://godotengine.org/community).

The best way to get in touch with the core engine developers is to join the
[Godot Contributors Chat](https://chat.godotengine.org).

To get started contributing to the project, see the [contributing guide](CONTRIBUTING.md).
This document also includes guidelines for reporting bugs.

## Documentation and demos

The official documentation is hosted on [Read the Docs](https://docs.godotengine.org).
It is maintained by the Godot community in its own [GitHub repository](https://github.com/godotengine/godot-docs).

The [class reference](https://docs.godotengine.org/en/latest/classes/)
is also accessible from the Godot editor.

We also maintain official demos in their own [GitHub repository](https://github.com/godotengine/godot-demo-projects)
as well as a list of [awesome Godot community resources](https://github.com/godotengine/awesome-godot).

There are also a number of other
[learning resources](https://docs.godotengine.org/en/latest/community/tutorials.html)
provided by the community, such as text and video tutorials, demos, etc.
Consult the [community channels](https://godotengine.org/community)
for more information.

[![Code Triagers Badge](https://www.codetriage.com/godotengine/godot/badges/users.svg)](https://www.codetriage.com/godotengine/godot)
[![Translate on Weblate](https://hosted.weblate.org/widgets/godot-engine/-/godot/svg-badge.svg)](https://hosted.weblate.org/engage/godot-engine/?utm_source=widget)
