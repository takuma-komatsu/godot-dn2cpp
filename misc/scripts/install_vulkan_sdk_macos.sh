#!/usr/bin/env sh

set -euo pipefail
IFS=$'\n\t'

case "$(uname -s)" in
	Darwin)
		;;
	*)
		printf "\e[1;31mERROR:\e[22;23;24;29m This script is intended to run on macOS only, aborting. For cross-compilation, install the Vulkan SDK manually:\n\n"
		printf "    https://github.com/KhronosGroup/MoltenVK/releases/latest\e[0m\n"
		exit 1
		;;
esac

# Pin the LunarG macOS installer (https://vulkan.lunarg.com/sdk/files.json).
version=1.4.370.0
sha256=9129b49478ec1712354b67b48bc862875cde6616eb8477a994c41b3d8aac8348
sdk="$HOME/VulkanSDK/$version"

# Match platform/macos/detect.py: prefer a universal archive, then per-arch slices.
has_moltenvk() {
	for arch in x86_64 arm64; do
		lib="$1/macOS/lib/MoltenVK.xcframework/macos-arm64_x86_64/libMoltenVK.a"
		if [ ! -f "$lib" ]; then
			lib="$1/macOS/lib/MoltenVK.xcframework/macos-$arch/libMoltenVK.a"
		fi
		[ -f "$lib" ] && lipo "$lib" -verify_arch "$arch" || return 1
	done
}

if ! has_moltenvk "$sdk"; then
	# Do not overwrite an existing installation that lacks the optional component.
	if [ -n "${RUNNER_TEMP:-}" ]; then
		sdk="$(mktemp -d "$RUNNER_TEMP/godot-vulkan.XXXXXX")/$version"
	elif [ -e "$sdk" ]; then
		echo "Missing universal MoltenVK in $sdk. Add it with the Vulkan SDK Maintenance Tool." >&2
		exit 1
	fi

	staging=$(mktemp -d "${TMPDIR:-.}/godot-vulkan.XXXXXX")
	trap 'rm -rf "$staging"' EXIT
	curl -fsSL --retry 3 "https://sdk.lunarg.com/sdk/download/$version/mac/vulkansdk-macos-$version.zip" -o "$staging/sdk.zip"
	printf '%s  %s\n' "$sha256" "$staging/sdk.zip" | shasum -a 256 -c -
	unzip -q "$staging/sdk.zip" -d "$staging"
	"$staging/vulkansdk-macOS-$version.app/Contents/MacOS/vulkansdk-macOS-$version" \
		--root "$sdk" --accept-licenses --default-answer --confirm-command install \
		com.lunarg.vulkan.core com.lunarg.vulkan.moltenvk copy_only=1

	if ! has_moltenvk "$sdk"; then
		echo "The Vulkan SDK in $sdk does not provide MoltenVK for x86_64 and arm64." >&2
		exit 1
	fi
fi

if [ -n "${GITHUB_ENV:-}" ]; then
	mvk="$sdk/macOS/lib/MoltenVK.xcframework"
	# SCons checks all universal locations before any split ones. Put the pinned
	# slices in its first lookup slot so an unrelated universal SDK can't win.
	if [ ! -f "$mvk/macos-arm64_x86_64/libMoltenVK.a" ]; then
		pinned=$(mktemp -d "$RUNNER_TEMP/godot-mvk.XXXXXX")
		mkdir "$pinned/macos-arm64_x86_64"
		lib="$pinned/macos-arm64_x86_64/libMoltenVK.a"
		lipo -create "$mvk/macos-x86_64/libMoltenVK.a" "$mvk/macos-arm64/libMoltenVK.a" -output "$lib"
		lipo "$lib" -verify_arch x86_64
		lipo "$lib" -verify_arch arm64
		mvk="$pinned"
	fi
	printf 'GODOT_MOLTENVK=%s\n' "$mvk" >> "$GITHUB_ENV"
fi
echo "Verified MoltenVK for x86_64 and arm64 in $sdk."
