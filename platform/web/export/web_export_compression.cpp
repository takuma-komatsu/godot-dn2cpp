/**************************************************************************/
/*  web_export_compression.cpp                                            */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#include "export_plugin.h"

#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/file_access_pack.h"
#include "core/io/json.h"
#include "core/os/memory.h"
#include "core/templates/local_vector.h"
#include "editor/file_system/editor_paths.h"

#ifdef ANDROID_ENABLED
#include "drivers/unix/dir_access_unix.h"
#endif

#ifdef BROTLI_ENABLED
#include <brotli/decode.h>
#endif
#ifdef WEB_BROTLI_ENABLED
#include <brotli/encode.h>
#endif
#include <zlib.h>

#include <cstdio>

#ifdef WINDOWS_ENABLED
#include <windows.h>
#else
#include <cstdlib>
#endif
#ifdef MACOS_ENABLED
#include <sys/attr.h>
#include <unistd.h>
#endif

namespace {

constexpr uint32_t BUFFER_SIZE = 64 * 1024;

template <typename EncodeChunk>
Error encode_file(FileAccess &p_src, EncodeChunk p_encode) {
	LocalVector<uint8_t> input;
	LocalVector<uint8_t> output;
	input.resize(BUFFER_SIZE);
	output.resize(BUFFER_SIZE);

	uint64_t remaining = p_src.get_length();
	do {
		const size_t size = MIN(remaining, BUFFER_SIZE);
		if (p_src.get_buffer(input.ptr(), size) != size) {
			return ERR_FILE_CANT_READ;
		}
		remaining -= size;
		Error err = p_encode(input.ptr(), size, output.ptr(), remaining == 0);
		if (err != OK) {
			return err;
		}
	} while (remaining > 0);
	return OK;
}

Error write_gzip(FileAccess &p_src, FileAccess &p_dst, int64_t &r_size) {
	z_stream stream = {};
	if (deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, MAX_WBITS + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
		return FAILED;
	}
	Error err = encode_file(p_src, [&](uint8_t *p_input, size_t p_size, uint8_t *p_output, bool p_finish) {
		stream.next_in = p_input;
		stream.avail_in = p_size;
		do {
			stream.next_out = p_output;
			stream.avail_out = BUFFER_SIZE;
			int result = deflate(&stream, p_finish ? Z_FINISH : Z_NO_FLUSH);
			if (result != Z_OK && result != Z_STREAM_END) {
				return FAILED;
			}
			const size_t produced = BUFFER_SIZE - stream.avail_out;
			r_size += produced;
			if (!p_dst.store_buffer(p_output, produced)) {
				return ERR_FILE_CANT_WRITE;
			}
			if (result == Z_STREAM_END) {
				break;
			}
		} while (stream.avail_in > 0 || p_finish);
		return OK;
	});
	deflateEnd(&stream);
	return err;
}

Error write_brotli(FileAccess &p_src, FileAccess &p_dst, int64_t &r_size) {
#ifdef WEB_BROTLI_ENABLED
	// Some streaming paths consume the input even after an internal allocation fails.
	bool out_of_memory = false;
	auto alloc = [](void *p_opaque, size_t p_size) -> void * {
		void *mem = memalloc(p_size);
		if (!mem) {
			*static_cast<bool *>(p_opaque) = true;
		}
		return mem;
	};
	auto release = [](void *, void *p_mem) {
		if (p_mem) {
			memfree(p_mem);
		}
	};
	BrotliEncoderState *state = BrotliEncoderCreateInstance(alloc, release, &out_of_memory);
	if (!state) {
		return ERR_OUT_OF_MEMORY;
	}
	// Quality 5 keeps compression practical when repeatedly exporting large engine modules.
	Error err = FAILED;
	if (BrotliEncoderSetParameter(state, BROTLI_PARAM_QUALITY, 5)) {
		err = encode_file(p_src, [&](const uint8_t *p_input, size_t p_size, uint8_t *p_output, bool p_finish) {
			do {
				size_t available = BUFFER_SIZE;
				uint8_t *next_out = p_output;
				const bool encoded = BrotliEncoderCompressStream(state, p_finish ? BROTLI_OPERATION_FINISH : BROTLI_OPERATION_PROCESS, &p_size, &p_input, &available, &next_out, nullptr);
				if (out_of_memory) {
					return ERR_OUT_OF_MEMORY;
				}
				if (!encoded) {
					return FAILED;
				}
				const size_t produced = BUFFER_SIZE - available;
				r_size += produced;
				if (!p_dst.store_buffer(p_output, produced)) {
					return ERR_FILE_CANT_WRITE;
				}
			} while (p_size > 0 || (p_finish && !BrotliEncoderIsFinished(state)));
			return OK;
		});
	}
	BrotliEncoderDestroyInstance(state);
	return err;
#else
	return ERR_UNAVAILABLE;
#endif
}

Error encode_to_file(FileAccess &p_src, const String &p_path, bool p_brotli) {
	Error err;
	Ref<FileAccess> dst = FileAccess::open(p_path, FileAccess::WRITE, &err);
	if (err != OK) {
		return err;
	}
	int64_t produced = 0;
	err = p_brotli ? write_brotli(p_src, **dst, produced) : write_gzip(p_src, **dst, produced);
	dst.unref();
	if (err == OK && FileAccess::get_size(p_path) != produced) {
		return ERR_FILE_CANT_WRITE;
	}
	return err;
}

constexpr const char *RECORD = ".godot-web-compression";
constexpr const char *WORK_DIR = ".godot-web-export.lock";

bool is_representation(const String &p_name) {
	return p_name.has_extension("gz") || p_name.has_extension("br");
}

// A packaged representation can precede its original in the ZIP. Compare it to the
// final bytes, including generated packs and changes made by export-end hooks.
template <typename Decode>
Error compare_decoded(FileAccess &p_encoded, FileAccess &p_original, Decode p_decode) {
	LocalVector<uint8_t> input, output, expected;
	input.resize(BUFFER_SIZE);
	output.resize(BUFFER_SIZE);
	expected.resize(BUFFER_SIZE);
	uint64_t remaining = p_encoded.get_length();
	uint64_t raw_remaining = p_original.get_length();
	const uint8_t *next = nullptr;
	size_t available = 0;
	bool done = false;
	while (!done) {
		if (available == 0 && remaining > 0) {
			available = MIN(remaining, BUFFER_SIZE);
			if (p_encoded.get_buffer(input.ptr(), available) != available) {
				return ERR_FILE_CANT_READ;
			}
			remaining -= available;
			next = input.ptr();
		}
		const size_t before = available;
		size_t produced = 0;
		if (!p_decode(next, available, output.ptr(), produced, done, remaining == 0) || (!done && before == available && produced == 0)) {
			return ERR_INVALID_DATA;
		}
		if (produced > raw_remaining || p_original.get_buffer(expected.ptr(), produced) != produced || memcmp(expected.ptr(), output.ptr(), produced) != 0) {
			return ERR_INVALID_DATA;
		}
		raw_remaining -= produced;
	}
	return remaining == 0 && available == 0 && raw_remaining == 0 ? OK : ERR_INVALID_DATA;
}

Error check_representation(const String &p_temp, const String &p_raw, bool p_brotli) {
	Ref<FileAccess> encoded = FileAccess::open(p_temp, FileAccess::READ);
	Ref<FileAccess> raw = FileAccess::open(p_raw, FileAccess::READ);
	if (encoded.is_null() || raw.is_null()) {
		return ERR_FILE_CANT_READ;
	}
	if (p_brotli) {
#ifdef BROTLI_ENABLED
		BrotliDecoderState *state = BrotliDecoderCreateInstance(nullptr, nullptr, nullptr);
		if (!state) {
			return ERR_OUT_OF_MEMORY;
		}
		Error err = compare_decoded(**encoded, **raw, [&](const uint8_t *&r_next, size_t &r_available, uint8_t *p_output, size_t &r_produced, bool &r_done, bool) {
			size_t space = BUFFER_SIZE;
			BrotliDecoderResult result = BrotliDecoderDecompressStream(state, &r_available, &r_next, &space, &p_output, nullptr);
			r_produced = BUFFER_SIZE - space;
			r_done = result == BROTLI_DECODER_RESULT_SUCCESS;
			return result != BROTLI_DECODER_RESULT_ERROR;
		});
		BrotliDecoderDestroyInstance(state);
		return err;
#else
		return ERR_UNAVAILABLE;
#endif
	}
	z_stream stream = {};
	if (inflateInit2(&stream, MAX_WBITS + 16) != Z_OK) {
		return FAILED;
	}
	Error err = compare_decoded(**encoded, **raw, [&](const uint8_t *&r_next, size_t &r_available, uint8_t *p_output, size_t &r_produced, bool &r_done, bool p_last_input) {
		stream.next_in = const_cast<Bytef *>(r_next);
		stream.avail_in = r_available;
		stream.next_out = p_output;
		stream.avail_out = BUFFER_SIZE;
		int result = inflate(&stream, Z_NO_FLUSH);
		r_next = stream.next_in;
		r_available = stream.avail_in;
		r_produced = BUFFER_SIZE - stream.avail_out;
		r_done = result == Z_STREAM_END;
		if (r_done && (r_available || !p_last_input)) {
			// A gzip representation may contain concatenated members.
			r_done = false;
			return inflateReset(&stream) == Z_OK;
		}
		return r_done || result == Z_OK;
	});
	inflateEnd(&stream);
	return err;
}

bool valid_output_name(const String &p_name) {
	if (p_name.is_empty() || p_name.is_absolute_path() || p_name.contains_char(':') || p_name != p_name.simplify_path()) {
		return false;
	}
	for (const String &part : p_name.split("/")) {
		if (part.ends_with(".") || part.ends_with(" ") || part.nocasecmp_to(RECORD) == 0 || part.nocasecmp_to(WORK_DIR) == 0 || part.to_lower().ends_with(".godot-web-compression")) {
			return false;
		}
	}
	return true;
}

bool is_export_folder(DirAccess &p_dir, const String &p_path) {
	return p_dir.file_exists(p_path.path_join(RECORD)) || p_dir.dir_exists(p_path.path_join(WORK_DIR));
}

bool is_file_access_uri(const String &p_path) {
	const int scheme_end = p_path.find("://");
#ifdef WINDOWS_ENABLED
	if (scheme_end == 1) {
		return false; // A drive letter can precede repeated separators.
	}
#endif
	return scheme_end > 0 && p_path.find_char('/') == scheme_end + 1;
}

#ifdef WINDOWS_ENABLED
Char16String windows_extended_path(const String &p_path) {
	String native_path = p_path.simplify_path().replace_char('/', '\\');
	if (native_path.length() >= 3 && native_path[1] == ':') {
		native_path = R"(\\?\)" + native_path;
	} else if (native_path.is_network_share_path() && !native_path.begins_with(R"(\\?\)") && !native_path.begins_with(R"(\\.\)")) {
		native_path = R"(\\?\UNC\)" + native_path.substr(2);
	}
	return native_path.utf16();
}
#endif

// Resolve only the directory the user selected. Output names below it still go through check_path().
String resolve_output_root(DirAccess &p_dir, const String &p_root) {
#ifdef WINDOWS_ENABLED
	const Char16String path = windows_extended_path(p_root);
	HANDLE handle = CreateFileW((LPCWSTR)path.get_data(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
	if (handle == INVALID_HANDLE_VALUE) {
		return String();
	}
	// A UNC share root supports a directory handle but not GetFileAttributesW.
	FILE_STANDARD_INFO info;
	const bool is_directory = GetFileInformationByHandleEx(handle, FileStandardInfo, &info, sizeof(info)) && info.Directory;
	const DWORD flags = FILE_NAME_NORMALIZED | VOLUME_NAME_DOS;
	const DWORD size = is_directory ? GetFinalPathNameByHandleW(handle, nullptr, 0, flags) : 0;
	Char16String buffer;
	const DWORD length = size && buffer.resize_uninitialized(size) == OK ? GetFinalPathNameByHandleW(handle, (LPWSTR)buffer.ptrw(), size, flags) : 0;
	CloseHandle(handle);
	if (length == 0 || length >= size) {
		return String();
	}
	const String resolved = String::utf16(buffer.ptr(), length).replace_char('\\', '/');
	return resolved.begins_with("//?/UNC/") ? "//" + resolved.trim_prefix("//?/UNC/") : resolved.trim_prefix("//?/");
#else
	char *resolved = ::realpath(p_root.utf8().get_data(), nullptr);
	if (!resolved) {
		return String();
	}
	String root;
	Error err = root.append_utf8(resolved);
	::free(resolved);
	return err == OK && p_dir.dir_exists(root) ? root : String();
#endif
}

String get_stored_pack_name(DirAccess &p_dir, const String &p_path) {
#ifdef MACOS_ENABLED
	// DirAccessMacOS normalizes directory entries to NFC. Ask the filesystem for
	// the name of this specific entry, preserving its case and original UTF-8.
	struct attrlist attributes = {};
	attributes.bitmapcount = ATTR_BIT_MAP_COUNT;
	attributes.commonattr = ATTR_CMN_NAME;
	struct {
		uint32_t size;
		attrreference_t name;
		char buffer[PATH_MAX];
	} entry = {};
	if (::getattrlist(p_path.utf8().get_data(), &attributes, &entry, sizeof(entry), FSOPT_NOFOLLOW | FSOPT_REPORT_FULLSIZE) != 0 || entry.size > sizeof(entry)) {
		return String();
	}
	String stored;
	if (!entry.name.attr_length || stored.append_utf8((const char *)&entry.name + entry.name.attr_dataoffset, entry.name.attr_length - 1) != OK) {
		return String();
	}
	return p_dir.is_equivalent(p_path, p_path.get_base_dir().path_join(stored)) ? stored : String();
#else
	const String root = p_path.get_base_dir();
	if (p_dir.change_dir(root) != OK || p_dir.list_dir_begin() != OK) {
		return String();
	}
	const String name = p_path.get_file();
	String stored;
	for (String entry = p_dir.get_next(); !entry.is_empty(); entry = p_dir.get_next()) {
		if (entry == name) {
			stored = entry;
			break;
		}
		if (entry.nocasecmp_to(name) == 0 && p_dir.is_equivalent(p_path, root.path_join(entry))) {
			stored = entry;
		}
	}
	p_dir.list_dir_end();
	return stored;
#endif
}

bool crosses_output_boundary(DirAccess &p_dir, const String &p_root, String p_name) {
	while (!p_name.is_empty()) {
		if (p_dir.is_link(p_root.path_join(p_name))) {
			return true;
		}
		p_name = p_name.get_base_dir();
		if (!p_name.is_empty() && is_export_folder(p_dir, p_root.path_join(p_name))) {
			return true;
		}
	}
	return false;
}

// DirAccess can copy across Unix mount points or delete a Windows destination
// before moving. Keep the completed stream or ownership record intact on failure.
Error publish_file(const String &p_source, const String &p_destination, bool p_replace = false) {
#ifdef WINDOWS_ENABLED
	const Char16String src = windows_extended_path(p_source);
	const Char16String dst = windows_extended_path(p_destination);
	return MoveFileExW((LPCWSTR)src.get_data(), (LPCWSTR)dst.get_data(), p_replace ? MOVEFILE_REPLACE_EXISTING : 0) ? OK : ERR_FILE_CANT_WRITE;
#else
	return ::rename(p_source.utf8().get_data(), p_destination.utf8().get_data()) == 0 ? OK : ERR_FILE_CANT_WRITE;
#endif
}

} // namespace

Error EditorExportPlatformWeb::ExportOutput::fail(const String &p_message, Error p_error) const {
	platform.add_message(EXPORT_MESSAGE_ERROR, TTR("Web Export"), p_message);
	return p_error;
}

Error EditorExportPlatformWeb::ExportOutput::check_path(const String &p_name) const {
	if (!valid_output_name(p_name) || crosses_output_boundary(**directory, root, p_name)) {
		return fail(vformat(TTR("Web export requires an unlinked file inside the output folder: \"%s\"."), p_name), ERR_FILE_BAD_PATH);
	}
	return OK;
}

Error EditorExportPlatformWeb::ExportOutput::process_sidecars(const HashSet<String> &p_names, SidecarAction p_action, bool p_defer_sole_encodings) {
	HashSet<String> to_remove;
	auto recorded_name = [&](const String &p_name) -> String {
		const String *stored = recorded_names.getptr(key(p_name));
		return stored ? *stored : p_name;
	};
	// Validate the whole set before retiring any stream or forgetting its owner.
	for (const String &requested : p_names) {
		const String dest = root.path_join(requested);
		const String name = recorded_name(requested);
		const String hash = generated.get(name, supplied.get(name, ""));
		const bool outside = crosses_output_boundary(**directory, root, requested);
		if (outside || directory->file_exists(dest) || directory->dir_exists(dest)) {
			if (outside || hash.is_empty() || !directory->file_exists(dest) || (name != requested && (crosses_output_boundary(**directory, root, name) || !directory->is_equivalent(dest, root.path_join(name)))) || FileAccess::get_sha256(dest) != hash) {
				if (p_action != SidecarAction::REMOVE_OBSOLETE) {
					return fail(vformat(TTR("An existing file conflicts with this Web export: \"%s\". Move it aside or use another output folder."), dest), ERR_ALREADY_EXISTS);
				}
			} else {
				to_remove.insert(name);
			}
		}
	}
	if (p_action == SidecarAction::CHECK) {
		return OK;
	}
	for (const String &requested : p_names) {
		const String name = recorded_name(requested);
		if (p_defer_sole_encodings && sole_encodings.has(name)) {
			continue;
		}
		sole_encodings.erase(name);
		if (to_remove.erase(name) && directory->remove(root.path_join(requested)) != OK) {
			return fail(vformat(TTR("Could not remove compressed file: \"%s\"."), root.path_join(requested)), ERR_FILE_CANT_WRITE);
		}
		generated.erase(name);
		supplied.erase(name);
		recorded_names.erase(key(requested));
	}
	return OK;
}

void EditorExportPlatformWeb::ExportOutput::record_original_pck(const String &p_name) {
	if (!original_pcks.has(p_name)) {
		original_pcks.push_back(p_name);
	}
}

Error EditorExportPlatformWeb::ExportOutput::prepare_originals(const Vector<String> &p_names, bool p_check_only) {
	HashSet<String> sidecars;
	for (const String &name : p_names) {
		Error err = check_path(name);
		if (err != OK) {
			return err;
		}
		sidecars.insert(name + ".gz");
		sidecars.insert(name + ".br");
		// A template member may take the place of a previously recorded sidecar.
		if (p_check_only && recorded_names.has(key(name))) {
			sidecars.insert(name);
		} else if (!p_check_only && name.has_extension("pck")) {
			record_original_pck(name);
		}
	}
	return process_sidecars(sidecars, p_check_only ? SidecarAction::CHECK : SidecarAction::REMOVE, true);
}

String EditorExportPlatformWeb::ExportOutput::get_pack_hash_path() const {
	return EditorPaths::get_singleton()->get_project_settings_dir().path_join("web-pack-" + key(path).sha256_text() + ".sha256");
}

bool EditorExportPlatformWeb::ExportOutput::can_save_separate_pack(const String &p_name) const {
	const String original = is_representation(p_name) ? p_name.get_basename() : p_name;
	if (original != p_name) {
		// A compressed-only asset reserves both encoding suffixes for its original URL.
		if (recorded_names.has(key(original)) || directory->file_exists(root.path_join(original)) ||
				recorded_names.has(key(original + ".gz")) || recorded_names.has(key(original + ".br"))) {
			return false;
		}
	}
	for (const String &owned : original_pcks) {
		if (key(owned) == key(original) || directory->is_equivalent(root.path_join(owned), root.path_join(original))) {
			return false;
		}
	}
	for (const String &name : { p_name + ".gz", p_name + ".br" }) {
		const String dest = root.path_join(name);
		if (recorded_names.has(key(name)) || directory->file_exists(dest) || directory->dir_exists(dest) || directory->is_link(dest)) {
			return false;
		}
	}
	if (recorded_names.has(key(p_name)) || directory->dir_exists(path) || directory->is_link(path)) {
		return false;
	}
	if (!directory->file_exists(path)) {
		return true;
	}
	if (!p_name.has_extension("pck") && !FileAccess::exists(get_pack_hash_path())) {
		return false;
	}

	Ref<FileAccess> pack = FileAccess::open(path, FileAccess::READ);
	return pack.is_valid() && pack->get_32() == PACK_HEADER_MAGIC;
}

Error EditorExportPlatformWeb::ExportOutput::install_separate_pck() {
	if (!assets.is_empty()) { // read_pack_name() found an existing target.
		const String existing = FileAccess::get_sha256(path);
		Error err;
		const String previous = FileAccess::get_file_as_string(get_pack_hash_path(), &err);
		if (existing.is_empty() || err != OK || previous != existing) {
			// Older .pck saves can be recognized when the export reproduces their bytes.
			// A custom filename requires the digest of our own previous save.
			if (path.has_extension("pck") && !existing.is_empty() && FileAccess::get_sha256(staged_pck) == existing) {
				return OK;
			}
			return fail(vformat(TTR("An existing file conflicts with this Web export: \"%s\". Move it aside or use another output folder."), path), ERR_ALREADY_EXISTS);
		}
	}
	if (publish_file(staged_pck, path, !assets.is_empty()) != OK) {
		return fail(vformat(TTR("Could not write file: \"%s\"."), path), ERR_FILE_CANT_WRITE);
	}
	return OK;
}

Error EditorExportPlatformWeb::ExportOutput::begin(const String &p_path, CompressionFormat p_format, bool p_pack_only) {
	path = ProjectSettings::get_singleton()->globalize_path(p_path.replace_char('\\', '/'));
	if (is_file_access_uri(path)) {
		if (p_pack_only && p_format == COMPRESSION_DISABLED) {
			// The base pack API can write a single file through a document provider.
			return ERR_SKIP;
		}
		return fail(TTR("This Web export requires a filesystem output folder for its sidecar files. Use a filesystem path or export a pack with compression disabled."), ERR_UNAVAILABLE);
	}
#ifdef ANDROID_ENABLED
	// Coordination requires exclusive mkdir and link detection on the actual filesystem.
	// The Android document-provider adapter implements neither operation.
	directory = Ref<DirAccessUnix>(memnew(DirAccessUnix));
#else
	directory = DirAccess::create(DirAccess::ACCESS_FILESYSTEM);
#endif
	if (path.is_relative_path()) {
		path = directory->get_current_dir().path_join(path);
	}
	if (!valid_output_name(path.get_file()) || (!p_pack_only && is_representation(path))) {
		return fail(vformat(TTR("Invalid Web export target: \"%s\"."), path), ERR_FILE_BAD_PATH);
	}
	root = resolve_output_root(**directory, path.get_base_dir());
	if (root.is_empty()) {
		return fail(vformat(TTR("Expected an accessible output folder at \"%s\"."), path.get_base_dir()), ERR_FILE_BAD_PATH);
	}
	path = root.path_join(path.get_file());
	const String lock_path = root.path_join(WORK_DIR);
	if (directory->make_dir(lock_path) != OK) {
		return fail(vformat(TTR("Could not reserve the Web export folder at \"%s\". If a previous export was interrupted, move the lock directory aside after all exporters have stopped."), lock_path), ERR_CANT_CREATE);
	}
	work_dir = lock_path;
	// Check after taking our own lock so concurrent parent and child exports cannot both proceed.
	for (String child = root, parent = child.get_base_dir(); !parent.is_empty() && parent != child; child = parent, parent = child.get_base_dir()) {
		if (is_export_folder(**directory, parent)) {
			return fail(vformat(TTR("Web exports require separate output folders. An enclosing folder is already in use: \"%s\"."), parent), ERR_ALREADY_EXISTS);
		}
	}
	case_sensitive = directory->is_case_sensitive(root);
	const String record = root.path_join(RECORD);
	if (p_pack_only && (p_format != COMPRESSION_DISABLED || directory->file_exists(record)) && directory->file_exists(path)) {
		Error err = read_pack_name();
		if (err != OK) {
			return err;
		}
	}
	const String target = path.get_file().get_basename();
	const String legacy = root.path_join("." + target + ".html.godot-web-compression");
	if (directory->file_exists(legacy) || directory->is_link(legacy)) {
		return fail(TTR("This folder contains an older Web compression file list. Export to a fresh folder."), ERR_ALREADY_EXISTS);
	}
	if (directory->is_link(record) || directory->dir_exists(record)) {
		return fail(vformat(TTR("Expected a Web export ownership record at \"%s\"."), record), ERR_FILE_BAD_PATH);
	}
	if (!directory->file_exists(record)) {
		return OK;
	}

	Error err;
	const Variant data = JSON::parse_string(FileAccess::get_file_as_string(record, &err));
	if (err != OK || data.get_type() != Variant::DICTIONARY) {
		return fail(vformat(TTR("Could not read Web export ownership record: \"%s\"."), record), ERR_FILE_CORRUPT);
	}
	const Dictionary list = data;
	const Variant recorded_owner = list.get("godot_web_owner_v2", Variant());
	if (recorded_owner.get_type() != Variant::STRING || String(recorded_owner).length() != 64 || !String(recorded_owner).is_valid_hex_number(false)) {
		return fail(vformat(TTR("Invalid Web export ownership record: \"%s\"."), record), ERR_FILE_CORRUPT);
	}
	const String filename = path.get_file();
	if (list.has("original_pcks")) {
		const Variant names = list["original_pcks"];
		if (names.get_type() != Variant::ARRAY) {
			return fail(vformat(TTR("Invalid Web export ownership record: \"%s\"."), record), ERR_FILE_CORRUPT);
		}
		for (const Variant &name : Array(names)) {
			if (name.get_type() != Variant::STRING || !valid_output_name(name)) {
				return fail(vformat(TTR("Invalid Web export ownership record: \"%s\"."), record), ERR_FILE_CORRUPT);
			}
			original_pcks.push_back(name);
		}
	}
	bool owner_matches = recorded_owner == Variant(get_owner(filename, p_pack_only));
#ifdef MACOS_ENABLED
	// A pack-only refresh can record the on-disk spelling of a full export's PCK.
	if (!owner_matches && !p_pack_only) {
		const String pack = root.path_join(target + ".pck");
		if (directory->file_exists(pack) && !directory->is_link(pack)) {
			const String stored = get_stored_pack_name(**directory, pack);
			owner_matches = !stored.is_empty() && recorded_owner == Variant(get_owner(stored, true));
		}
	}
#endif
	for (const char *group : { "generated", "supplied" }) {
		const Variant entries = list.get(group, Variant());
		if (entries.get_type() != Variant::DICTIONARY) {
			return fail(vformat(TTR("Invalid Web export ownership record: \"%s\"."), record), ERR_FILE_CORRUPT);
		}
		for (const KeyValue<Variant, Variant> &entry : Dictionary(entries)) {
			if (entry.key.get_type() != Variant::STRING || !valid_output_name(entry.key) || !is_representation(entry.key) || entry.value.get_type() != Variant::STRING || String(entry.value).length() != 64 || !String(entry.value).is_valid_hex_number(false)) {
				return fail(vformat(TTR("Invalid Web export ownership record: \"%s\"."), record), ERR_FILE_CORRUPT);
			}
			String record_key = key(entry.key);
#ifdef MACOS_ENABLED
			// Older records may use the NFC spelling returned by DirAccessMacOS.
			// Accept it only when it names this exact pack directory entry.
			const String sidecar = entry.key;
			const String raw = sidecar.get_basename();
			if (p_pack_only && !assets.is_empty() && raw == raw.get_file() && valid_output_name(raw) && key(raw) != key(filename) && get_stored_pack_name(**directory, root.path_join(raw)) == filename) {
				record_key = key(filename + sidecar.substr(raw.length()));
				owner_matches |= recorded_owner == Variant(get_owner(raw, true));
			}
#endif
			if (recorded_names.has(record_key)) {
				return fail(vformat(TTR("Invalid Web export ownership record: \"%s\"."), record), ERR_FILE_CORRUPT);
			}
			recorded_names[record_key] = entry.key;
		}
	}
	if (!owner_matches) {
		// A distinct Disabled pack shares the folder without adopting its ownership record.
		if (p_pack_only && p_format == COMPRESSION_DISABLED && can_save_separate_pack(filename)) {
			staged_pck = new_temp();
			return OK;
		}
		return fail(TTR("This Web export folder belongs to another project or target. Use a separate folder for each compressed export."), ERR_ALREADY_EXISTS);
	}
	has_record = true;
	generated = list["generated"];
	supplied = list["supplied"];
	if (list.has("compressed_only_wasm")) {
		const Variant streams = list["compressed_only_wasm"];
		if (streams.get_type() != Variant::ARRAY) {
			return fail(vformat(TTR("Invalid Web export ownership record: \"%s\"."), record), ERR_FILE_CORRUPT);
		}
		for (const Variant &name : Array(streams)) {
			if (name.get_type() != Variant::STRING || (!generated.has(name) && !supplied.has(name))) {
				return fail(vformat(TTR("Invalid Web export ownership record: \"%s\"."), record), ERR_FILE_CORRUPT);
			}
			sole_encodings.insert(name);
		}
	}
	if (!p_pack_only) {
		original_pcks.clear();
	}
	return OK;
}

String EditorExportPlatformWeb::ExportOutput::get_owner(const String &p_filename, bool p_pack_only) const {
	String project = ProjectSettings::get_singleton()->get_resource_path().replace_char('\\', '/').simplify_path();
	if (!directory->is_case_sensitive(project)) {
		project = project.to_lower();
	}
	// Only the conventional PCK shares a target with a full Web export.
	if (p_pack_only && !p_filename.has_extension("pck")) {
		return ("pack\n" + project + "\n" + key(p_filename)).sha256_text();
	}
	return (project + "\n" + key(p_filename.get_basename())).sha256_text();
}

Error EditorExportPlatformWeb::ExportOutput::read_pack_name() {
	Error err = check_path(path.get_file());
	if (err != OK) {
		return err;
	}
	const String name = get_stored_pack_name(**directory, path);
	if (name.is_empty()) {
		return fail(vformat(TTR("Could not read the stored filename for \"%s\"."), path), ERR_FILE_CANT_READ);
	}
	path = root.path_join(name);
	assets[key(name)] = name;
	return OK;
}

String EditorExportPlatformWeb::ExportOutput::new_temp() {
	const String temp = work_dir.path_join(itos(temporary_files.size()));
	temporary_files.push_back(temp);
	return temp;
}

String EditorExportPlatformWeb::ExportOutput::stage(const String &p_name) {
	const String temp = new_temp();
	staged[key(p_name)] = { p_name, temp };
	return temp;
}

String EditorExportPlatformWeb::ExportOutput::source_path(const String &p_name) const {
	const StagedFile *file = staged.getptr(key(p_name));
	return file ? file->temp : root.path_join(p_name);
}

Error EditorExportPlatformWeb::ExportOutput::install_raw_modules() {
	// Template extraction has classified standalone Wasm modules, including .br and .gz.
	// Install these originals before export-end plugins open them by their final names.
	for (const KeyValue<String, String> &asset : assets) {
		const StagedFile *file = staged.getptr(asset.key);
		if (!file) {
			continue;
		}
		const String original = file->name.get_basename();
		bool conflicts = FileAccess::exists(source_path(original));
		// Even without a raw file, the previous export still owns this URL. Do
		// not install one of its encoding names as a different standalone module.
		for (const char *suffix : { ".gz", ".br" }) {
			const String *recorded = recorded_names.getptr(key(original + suffix));
			conflicts |= recorded && sole_encodings.has(*recorded);
		}
		if (conflicts) {
			return fail(vformat(TTR("Exported module name conflicts with a compressed representation: \"%s\"."), file->name), ERR_ALREADY_EXISTS);
		}
		// Retire any older sidecar ownership before replacing it with a raw original.
		// A failed export-end hook must leave the next export free to update the module.
		if (recorded_names.has(asset.key)) {
			Error err = process_sidecars({ file->name }, SidecarAction::REMOVE);
			if (err == OK) {
				err = write_record(false);
			}
			if (err != OK) {
				return err;
			}
		}
		const String dest = root.path_join(file->name);
		if (publish_file(file->temp, dest, true) != OK) {
			return fail(vformat(TTR("Could not write file: \"%s\"."), dest), ERR_FILE_CANT_WRITE);
		}
		staged.erase(asset.key);
	}
	return OK;
}

Error EditorExportPlatformWeb::ExportOutput::close() {
	if (work_dir.is_empty()) {
		return OK;
	}
	const String lock = work_dir;
	work_dir = String();
	if (!directory->is_link(lock)) {
		for (const String &temp : temporary_files) {
			if (!directory->is_link(temp) && directory->file_exists(temp)) {
				ERR_CONTINUE(directory->remove(temp) != OK);
			}
		}
		if (directory->remove(lock) == OK) {
			return OK;
		}
	}
	return fail(vformat(TTR("Could not release Web export folder: \"%s\"."), lock), ERR_FILE_CANT_WRITE);
}

EditorExportPlatformWeb::ExportOutput::~ExportOutput() {
	close();
}

Error EditorExportPlatformWeb::ExportOutput::write_record(bool p_pack_only) {
	const String record = root.path_join(RECORD);
	if (!generated.is_empty() || !supplied.is_empty()) {
		Dictionary list;
		list["godot_web_owner_v2"] = get_owner(path.get_file(), p_pack_only);
		list["generated"] = generated;
		list["supplied"] = supplied;
		list["original_pcks"] = original_pcks;
		if (!sole_encodings.is_empty()) {
			PackedStringArray streams;
			for (const String &name : sole_encodings) {
				streams.push_back(name);
			}
			streams.sort();
			list["compressed_only_wasm"] = streams;
		}
		const CharString data = JSON::stringify(list).utf8();
		const String temp = new_temp();
		Error err = platform._write_or_error((const uint8_t *)data.get_data(), data.length(), temp);
		if (err != OK || FileAccess::get_size(temp) != data.length() || publish_file(temp, record, has_record) != OK) {
			return fail(vformat(TTR("Could not write Web export ownership record: \"%s\"."), record), ERR_FILE_CANT_WRITE);
		}
		has_record = true;
	} else if (has_record) {
		if (directory->remove(record) != OK) {
			return fail(vformat(TTR("Could not remove Web export ownership record: \"%s\"."), record), ERR_FILE_CANT_WRITE);
		}
		has_record = false;
	}
	return OK;
}

Error EditorExportPlatformWeb::ExportOutput::publish(CompressionFormat p_format, bool p_pack_only, bool p_keep_originals) {
	if (!staged_pck.is_empty()) {
		// Remember the final bytes after export-end hooks, outside the deployment folder.
		const String hash = FileAccess::get_sha256(path);
		if (hash.is_empty()) {
			return fail(vformat(TTR("Could not read file: \"%s\"."), path), ERR_FILE_CANT_READ);
		}
		Ref<FileAccess> file = FileAccess::open(get_pack_hash_path(), FileAccess::WRITE);
		if (file.is_null() || !file->store_string(hash)) {
			return fail(vformat(TTR("Could not record the saved Web pack: \"%s\"."), path), ERR_FILE_CANT_WRITE);
		}
	}
	// Export-end plugins can report failure through messages without returning an Error.
	for (int i = first_message; i < platform.get_message_count(); i++) {
		if (platform.get_message(i).msg_type >= EXPORT_MESSAGE_ERROR) {
			return FAILED;
		}
	}
	Vector<String> omit_originals;
	const String pack_key = key(path.get_file().get_basename() + ".pck");
	const String suffix = p_format == COMPRESSION_BROTLI ? ".br" : ".gz";
	if (p_format != COMPRESSION_DISABLED) {
		for (const KeyValue<String, String> &asset : assets) {
			const String &name = asset.value;
			if (is_representation(name) && assets.has(key(name.get_basename()))) {
				return fail(vformat(TTR("Exported module name conflicts with a compressed representation: \"%s\"."), name), ERR_ALREADY_EXISTS);
			}
			staged.erase(key(name + (p_format == COMPRESSION_BROTLI ? ".gz" : ".br")));
			Error err;
			Ref<FileAccess> src = FileAccess::open(source_path(name), FileAccess::READ, &err);
			const String temp = stage(name + suffix);
			if (err == OK && !p_keep_originals) {
				// Only omit files written by this export. Later hooks or generated files can
				// replace a template member, so check the final bytes, not the extension.
				// This export always saves the pack at its own name.
				err = check_path(name);
				uint8_t magic[4];
				if (err == OK && (asset.key == pack_key || (src->get_buffer(magic, sizeof(magic)) == sizeof(magic) && memcmp(magic, "\0asm", sizeof(magic)) == 0))) {
					omit_originals.push_back(name);
				}
				src->seek(0);
			}
			if (err == OK) {
				err = encode_to_file(**src, temp, p_format == COMPRESSION_BROTLI);
			}
			if (err != OK) {
				return fail(vformat(TTR("Could not create compressed file \"%s\": %s."), name + suffix, error_names[err]), err);
			}
		}
	}
	Vector<String> publication_order;
	HashSet<String> publication_names;
	HashMap<String, String> publication_hashes;
	auto is_generated = [&](const StagedFile &p_file) {
		return p_format != COMPRESSION_DISABLED && assets.has(key(p_file.name.get_basename()));
	};
	for (const KeyValue<String, StagedFile> &entry : staged) {
		const StagedFile &file = entry.value;
		const String original = file.name.get_basename();
		const String raw = source_path(original);
		if (!is_generated(file) && FileAccess::exists(raw)) {
			Error err = check_representation(file.temp, raw, file.name.has_extension("br"));
			if (err != OK) {
				return fail(vformat(TTR("Could not verify the template file \"%s\" against its exported original: %s."), file.name, error_names[err]), err);
			}
		}
		const String hash = FileAccess::get_sha256(file.temp);
		if (hash.is_empty()) {
			return fail(vformat(TTR("Could not read file: \"%s\"."), file.temp), ERR_FILE_CANT_READ);
		}
		publication_names.insert(file.name);
		publication_hashes[entry.key] = hash;
		publication_order.push_back(entry.key);
	}

	// Validate every staged file and destination before removing any streams.
	Error err = process_sidecars(publication_names, SidecarAction::REMOVE, true);
	if (err != OK) {
		return err;
	}
	auto record_publication = [&](const String &p_key, const StagedFile &p_file) {
		Dictionary &group = is_generated(p_file) ? generated : supplied;
		group[p_file.name] = publication_hashes[p_key];
	};
	// Persist ownership of new files first. Keep the old digest for a previous
	// export's sole stream until it has been atomically replaced.
	for (const String &name : publication_order) {
		if (!recorded_names.has(name)) {
			record_publication(name, staged[name]);
		}
	}
	err = write_record(p_pack_only);
	if (err != OK) {
		return err;
	}
	// Publish a staged template file before any representation of that file.
	publication_order.sort();
	Error publication_error = OK;
	bool replaced_stream = false;
	HashSet<String> obsolete(sole_encodings);
	for (const String &name : publication_order) {
		const StagedFile &file = staged[name];
		const String dest = root.path_join(file.name);
		const String *previous = recorded_names.getptr(name); // Only deferred sole streams remain.
		if (publish_file(file.temp, dest, previous != nullptr) != OK) {
			publication_error = fail(vformat(TTR("Could not publish compressed file: \"%s\"."), dest), ERR_FILE_CANT_WRITE);
			break;
		}
		if (previous) {
			generated.erase(*previous);
			supplied.erase(*previous);
			obsolete.erase(*previous);
			sole_encodings.erase(*previous);
			sole_encodings.insert(file.name);
			recorded_names.erase(name);
			record_publication(name, file);
			replaced_stream = true;
		}
	}
	if (replaced_stream) {
		err = write_record(p_pack_only);
		if (err != OK) {
			return err;
		}
	}
	if (publication_error != OK) {
		return publication_error;
	}
	if (!p_pack_only) {
		// Retire the previous streams that were not replaced only once all new
		// representations are on disk. A pack-only export must leave them alone.
		err = process_sidecars(obsolete, SidecarAction::REMOVE_OBSOLETE);
		if (err != OK) {
			return err;
		}
		HashSet<String> next_sole_encodings;
		for (const String &name : omit_originals) {
			next_sole_encodings.insert(name + suffix);
		}
		if (!obsolete.is_empty() || next_sole_encodings != sole_encodings) {
			// Record the intentional omissions before removing the raw files. A
			// failed re-export may temporarily leave raw bytes at these paths.
			sole_encodings = std::move(next_sole_encodings);
			err = write_record(false);
			if (err != OK) {
				return err;
			}
		}
	}
	for (const String &name : omit_originals) {
		err = check_path(name);
		if (err != OK) {
			return err;
		}
		if (directory->remove(root.path_join(name)) != OK) {
			return fail(vformat(TTR("Could not remove uncompressed WebAssembly file: \"%s\"."), name), ERR_FILE_CANT_WRITE);
		}
	}
	return close();
}
