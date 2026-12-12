/**************************************************************************/
/*  export_plugin.cpp                                                     */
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

#include "logo_svg.gen.h"
#include "run_icon_svg.gen.h"

#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/io/file_access_pack.h"
#include "core/io/marshalls.h"
#include "core/io/zip_io.h"
#include "core/os/os.h"
#include "editor/editor_string_names.h"
#include "editor/export/editor_export.h"
#include "editor/import/resource_importer_texture_settings.h"
#include "editor/settings/editor_settings.h"
#include "editor/themes/editor_scale.h"
#include "scene/resources/image_texture.h"

#include "modules/modules_enabled.gen.h" // IWYU pragma: keep. For mono.
#include "modules/svg/image_loader_svg.h"

static Error read_web_template_member(unzFile p_zip, const String &p_dest, uint64_t p_size, LocalVector<uint8_t> &r_buffer, bool &r_wasm, bool &r_pck) {
	if (unzOpenCurrentFile(p_zip) != UNZ_OK) {
		return ERR_FILE_CORRUPT;
	}
	const int header_size = MIN(p_size, uint64_t(4));
	int count = unzReadCurrentFile(p_zip, r_buffer.ptr(), p_dest.is_empty() ? header_size : r_buffer.size());
	r_wasm = count >= 4 && memcmp(r_buffer.ptr(), "\0asm", 4) == 0;
	r_pck = count >= 4 && decode_uint32(r_buffer.ptr()) == PACK_HEADER_MAGIC;
	if (p_dest.is_empty()) {
		return unzCloseCurrentFile(p_zip) == UNZ_OK && count == header_size ? OK : ERR_FILE_CORRUPT;
	}
	Ref<FileAccess> file = FileAccess::open(p_dest, FileAccess::WRITE);
	Error err = file.is_valid() ? OK : ERR_FILE_CANT_WRITE;
	while (err == OK && count > 0) {
		if (!file->store_buffer(r_buffer.ptr(), count)) {
			err = ERR_FILE_CANT_WRITE;
			break;
		}
		count = unzReadCurrentFile(p_zip, r_buffer.ptr(), r_buffer.size());
	}
	if (unzCloseCurrentFile(p_zip) != UNZ_OK || count < 0) {
		return ERR_FILE_CORRUPT;
	}
	file.unref();
	if (err == OK && FileAccess::get_size(p_dest) != (int64_t)p_size) {
		return ERR_FILE_CANT_WRITE;
	}
	return err;
}

struct EditorExportPlatformWeb::TemplateArchive {
	Ref<FileAccess> file;
	unzFile zip;

	explicit TemplateArchive(const String &p_path) {
		zlib_filefunc_def io = zipio_create_io(&file);
		zip = unzOpen2(p_path.utf8().get_data(), &io);
	}
	TemplateArchive(const TemplateArchive &) = delete;
	TemplateArchive &operator=(const TemplateArchive &) = delete;

	~TemplateArchive() {
		if (zip) {
			unzClose(zip);
		}
	}
};

Error EditorExportPlatformWeb::_process_template(const TemplateArchive &p_template, bool pwa, ExportOutput &r_output, Vector<String> *r_names) {
	const unzFile pkg = p_template.zip;
	const String basename = r_output.path.get_file().get_basename();
	const String pack_key = r_output.key(basename + ".pck");
	HashSet<String> members;
	Vector<String> wasm_with_suffix;
	HashSet<String> sidecars_to_check;
	LocalVector<uint8_t> buffer;
	buffer.resize(65536); // Also fits the longest ZIP filename.
	auto extract = [&](const String &p_name, uint64_t p_size) -> Error {
		const String key = r_output.key(p_name);
		if (members.has(key)) {
			return r_output.fail(vformat(TTR("Duplicate file in Web export template: \"%s\"."), p_name), ERR_FILE_CORRUPT);
		}
		members.insert(key);
		const bool suffix = p_name.has_extension("gz") || p_name.has_extension("br");
		String dest;
		if (r_names) {
			r_names->push_back(p_name);
			if (!suffix) {
				return OK;
			}
			sidecars_to_check.insert(p_name);
		} else {
			Error err = r_output.prepare_originals({ p_name });
			if (err != OK) {
				return err;
			}
			dest = suffix ? r_output.stage(p_name) : r_output.root.path_join(p_name);
		}
		bool wasm = false;
		bool pck = false;
		Error err = read_web_template_member(pkg, dest, p_size, buffer, wasm, pck);
		if (err != OK) {
			return r_output.fail(vformat(TTR("Could not extract template file \"%s\": %s."), p_name, error_names[err]), err);
		}
		if (suffix && wasm) {
			wasm_with_suffix.push_back(p_name);
		} else if (!r_names) {
			if (wasm) {
				r_output.assets[key] = p_name;
			} else if (key != pack_key) {
				r_output.assets.erase(key);
			}
		}
		if (!r_names && pck) {
			r_output.record_original_pck(p_name);
		}
		return OK;
	};

	Error err = OK;
	int next = unzGoToFirstFile(pkg);
	while (next == UNZ_OK) {
		unz_file_info64 info = {};
		if (unzGetCurrentFileInfo64(pkg, &info, (char *)buffer.ptr(), buffer.size(), nullptr, 0, nullptr, 0) != UNZ_OK || info.size_filename >= buffer.size()) {
			break;
		}
		const String file = String::utf8((const char *)buffer.ptr(), info.size_filename).replace_char('\\', '/');
		if (!file.ends_with("/") && (pwa || (file != "godot.service.worker.js" && file != "godot.offline.html"))) {
			err = extract(file.replace("godot", basename).simplify_path(), info.uncompressed_size);
			if (err != OK) {
				break;
			}
		}
		next = unzGoToNextFile(pkg);
	}
	if (err == OK && next != UNZ_END_OF_LIST_OF_FILE) {
		err = ERR_FILE_CORRUPT;
	}
	if (err == ERR_FILE_CORRUPT) {
		add_message(EXPORT_MESSAGE_ERROR, TTR("Prepare Templates"), vformat(TTR("Invalid export template: \"%s\"."), p_template.file->get_path()));
	}
	if (err != OK) {
		return err;
	}
	for (const String &name : wasm_with_suffix) {
		const String base_key = r_output.key(name.get_basename());
		if (!members.has(base_key) && !r_output.assets.has(base_key)) {
			// A standalone Wasm module is published as an original even with a .gz or .br suffix.
			if (r_names) {
				sidecars_to_check.erase(name);
			} else {
				r_output.assets[r_output.key(name)] = name;
			}
		}
	}
	if (r_names) {
		err = r_output.prepare_originals(*r_names, true);
		if (err == OK) {
			err = r_output.process_sidecars(sidecars_to_check, ExportOutput::SidecarAction::CHECK);
		}
	}
	return err;
}

Error EditorExportPlatformWeb::_write_or_error(const uint8_t *p_content, int p_size, String p_path) {
	Ref<FileAccess> f = FileAccess::open(p_path, FileAccess::WRITE);
	if (f.is_null() || !f->store_buffer(p_content, p_size)) {
		add_message(EXPORT_MESSAGE_ERROR, TTR("Export"), vformat(TTR("Could not write file: \"%s\"."), p_path));
		return ERR_FILE_CANT_WRITE;
	}
	return OK;
}

void EditorExportPlatformWeb::_replace_strings(const HashMap<String, String> &p_replaces, Vector<uint8_t> &r_template) {
	String str_template = String::utf8(reinterpret_cast<const char *>(r_template.ptr()), r_template.size());
	String out;
	Vector<String> lines = str_template.split("\n");
	for (int i = 0; i < lines.size(); i++) {
		String current_line = lines[i];
		for (const KeyValue<String, String> &E : p_replaces) {
			current_line = current_line.replace(E.key, E.value);
		}
		out += current_line + "\n";
	}
	CharString cs = out.utf8();
	r_template.resize(cs.length());
	for (int i = 0; i < cs.length(); i++) {
		r_template.write[i] = cs[i];
	}
}

void EditorExportPlatformWeb::_fix_html(Vector<uint8_t> &p_html, const Ref<EditorExportPreset> &p_preset, const String &p_name, bool p_debug, BitField<EditorExportPlatform::DebugFlags> p_flags, const Vector<SharedObject> p_shared_objects, const Dictionary &p_file_sizes, const Dictionary &p_compressed_urls) {
	// Engine.js config
	Dictionary config;
	Array libs;
	for (int i = 0; i < p_shared_objects.size(); i++) {
		libs.push_back(p_shared_objects[i].path.get_file());
	}
	Vector<String> flags = gen_export_flags(p_flags & (~DEBUG_FLAG_DUMB_CLIENT));
	Array args;
	for (int i = 0; i < flags.size(); i++) {
		args.push_back(flags[i]);
	}
	config["canvasResizePolicy"] = p_preset->get("html/canvas_resize_policy");
	config["experimentalVK"] = p_preset->get("html/experimental_virtual_keyboard");
	config["focusCanvas"] = p_preset->get("html/focus_canvas_on_start");
	config["gdextensionLibs"] = libs;
	config["executable"] = p_name;
	config["args"] = args;
	config["fileSizes"] = p_file_sizes;
	if (!p_compressed_urls.is_empty()) {
		config["compressedUrls"] = p_compressed_urls;
	}
	config["ensureCrossOriginIsolationHeaders"] = (bool)p_preset->get("progressive_web_app/ensure_cross_origin_isolation_headers");

	config["godotPoolSize"] = p_preset->get("threads/godot_pool_size");
	config["emscriptenPoolSize"] = p_preset->get("threads/emscripten_pool_size");

	String head_include;
	if (p_preset->get("html/export_icon")) {
		head_include += "<link id=\"-gd-engine-icon\" rel=\"icon\" type=\"image/png\" href=\"" + p_name + ".icon.png\" />\n";
		head_include += "<link rel=\"apple-touch-icon\" href=\"" + p_name + ".apple-touch-icon.png\"/>\n";
	}
	if (p_preset->get("progressive_web_app/enabled")) {
		head_include += "<link rel=\"manifest\" href=\"" + p_name + ".manifest.json\">\n";
		config["serviceWorker"] = p_name + ".service.worker.js";
	}

	// Replaces HTML string
	const String str_config = Variant(config).to_json_string();
	const String custom_head_include = p_preset->get("html/head_include");
	HashMap<String, String> replaces;
	replaces["$GODOT_URL"] = p_name + ".js";
	replaces["$GODOT_PROJECT_NAME"] = get_project_setting(p_preset, "application/config/name");
	replaces["$GODOT_HEAD_INCLUDE"] = head_include + custom_head_include;
	replaces["$GODOT_CONFIG"] = str_config;
	replaces["$GODOT_SPLASH_COLOR"] = "#" + Color(get_project_setting(p_preset, "application/boot_splash/bg_color")).to_html(false);

	Vector<String> godot_splash_classes;
	godot_splash_classes.push_back("show-image--" + String(get_project_setting(p_preset, "application/boot_splash/show_image")));
	RSE::SplashStretchMode boot_splash_stretch_mode = get_project_setting(p_preset, "application/boot_splash/stretch_mode");
	godot_splash_classes.push_back("fullsize--" + String(((boot_splash_stretch_mode != RSE::SplashStretchMode::SPLASH_STRETCH_MODE_DISABLED) ? "true" : "false")));
	godot_splash_classes.push_back("use-filter--" + String(get_project_setting(p_preset, "application/boot_splash/use_filter")));
	replaces["$GODOT_SPLASH_CLASSES"] = String(" ").join(godot_splash_classes);
	replaces["$GODOT_SPLASH"] = p_name + ".png";

	if (p_preset->get("variant/thread_support")) {
		replaces["$GODOT_THREADS_ENABLED"] = "true";
	} else {
		replaces["$GODOT_THREADS_ENABLED"] = "false";
	}

	_replace_strings(replaces, p_html);
}

Error EditorExportPlatformWeb::_add_manifest_icon(const Ref<EditorExportPreset> &p_preset, const String &p_path, const String &p_icon, int p_size, Array &r_arr) {
	const String name = p_path.get_file().get_basename();
	const String icon_name = vformat("%s.%dx%d.png", name, p_size, p_size);
	const String icon_dest = p_path.get_base_dir().path_join(icon_name);

	Ref<Image> icon;
	if (!p_icon.is_empty()) {
		Error err = OK;
		icon = _load_icon_or_splash_image(p_icon, &err);
		if (err != OK || icon.is_null() || icon->is_empty()) {
			add_message(EXPORT_MESSAGE_ERROR, TTR("Icon Creation"), vformat(TTR("Could not read file: \"%s\"."), p_icon));
			return err;
		}
		if (icon->get_width() != p_size || icon->get_height() != p_size) {
			icon->resize(p_size, p_size);
		}
	} else {
		icon = _get_project_icon(p_preset);
		icon->resize(p_size, p_size);
	}
	const Error err = icon->save_png(icon_dest);
	if (err != OK) {
		add_message(EXPORT_MESSAGE_ERROR, TTR("Icon Creation"), vformat(TTR("Could not write file: \"%s\"."), icon_dest));
		return err;
	}
	Dictionary icon_dict;
	icon_dict["sizes"] = vformat("%dx%d", p_size, p_size);
	icon_dict["type"] = "image/png";
	icon_dict["src"] = icon_name;
	r_arr.push_back(icon_dict);
	return err;
}

Error EditorExportPlatformWeb::_build_pwa(const Ref<EditorExportPreset> &p_preset, const String p_path, const Vector<SharedObject> &p_shared_objects, const Dictionary &p_compressed_urls) {
	String proj_name = get_project_setting(p_preset, "application/config/name");
	if (proj_name.is_empty()) {
		proj_name = "Godot Game";
	}

	// Service worker
	const String dir = p_path.get_base_dir();
	const String name = p_path.get_file().get_basename();
	bool extensions = (bool)p_preset->get("variant/extensions_support");
	bool ensure_crossorigin_isolation_headers = (bool)p_preset->get("progressive_web_app/ensure_cross_origin_isolation_headers");
	HashMap<String, String> replaces;
	replaces["___GODOT_VERSION___"] = String::num_int64(OS::get_singleton()->get_unix_time()) + "|" + String::num_int64(OS::get_singleton()->get_ticks_usec());
	replaces["___GODOT_NAME___"] = proj_name.substr(0, 16);
	replaces["___GODOT_OFFLINE_PAGE___"] = name + ".offline.html";
	replaces["___GODOT_ENSURE_CROSSORIGIN_ISOLATION_HEADERS___"] = ensure_crossorigin_isolation_headers ? "true" : "false";

	// Files cached during worker install.
	Array cache_files = {
		name + ".html",
		name + ".js",
		name + ".offline.html"
	};
	if (p_preset->get("html/export_icon")) {
		cache_files.push_back(name + ".icon.png");
		cache_files.push_back(name + ".apple-touch-icon.png");
	}

	cache_files.push_back(name + ".audio.worklet.js");
	cache_files.push_back(name + ".audio.position.worklet.js");
	replaces["___GODOT_CACHE___"] = Variant(cache_files).to_json_string();

	// Heavy files that are cached on demand.
	Array opt_cache_files = {
		p_compressed_urls.get(name + ".wasm", name + ".wasm"),
		p_compressed_urls.get(name + ".pck", name + ".pck")
	};
	if (extensions) {
		opt_cache_files.push_back(p_compressed_urls.get(name + ".side.wasm", name + ".side.wasm"));
		for (int i = 0; i < p_shared_objects.size(); i++) {
			const String file = p_shared_objects[i].path.get_file();
			opt_cache_files.push_back(p_compressed_urls.get(file, file));
		}
	}
	replaces["___GODOT_OPT_CACHE___"] = Variant(opt_cache_files).to_json_string();

	const String sw_path = dir.path_join(name + ".service.worker.js");
	Vector<uint8_t> sw;
	{
		Ref<FileAccess> f = FileAccess::open(sw_path, FileAccess::READ);
		if (f.is_null()) {
			add_message(EXPORT_MESSAGE_ERROR, TTR("PWA"), vformat(TTR("Could not read file: \"%s\"."), sw_path));
			return ERR_FILE_CANT_READ;
		}
		sw.resize(f->get_length());
		f->get_buffer(sw.ptrw(), sw.size());
	}
	_replace_strings(replaces, sw);
	Error err = _write_or_error(sw.ptr(), sw.size(), dir.path_join(name + ".service.worker.js"));
	if (err != OK) {
		// Message is supplied by the subroutine method.
		return err;
	}

	// Custom offline page
	const String offline_page = p_preset->get("progressive_web_app/offline_page");
	if (!offline_page.is_empty()) {
		Ref<DirAccess> da = DirAccess::create(DirAccess::ACCESS_FILESYSTEM);
		const String offline_dest = dir.path_join(name + ".offline.html");
		err = da->copy(ProjectSettings::get_singleton()->globalize_path(offline_page), offline_dest);
		if (err != OK) {
			add_message(EXPORT_MESSAGE_ERROR, TTR("PWA"), vformat(TTR("Could not read file: \"%s\"."), offline_dest));
			return err;
		}
	}

	// Manifest
	const char *modes[4] = { "fullscreen", "standalone", "minimal-ui", "browser" };
	const char *orientations[3] = { "any", "landscape", "portrait" };
	const int display = CLAMP(int(p_preset->get("progressive_web_app/display")), 0, 4);
	const int orientation = CLAMP(int(p_preset->get("progressive_web_app/orientation")), 0, 3);

	Dictionary manifest;
	manifest["name"] = proj_name;
	manifest["start_url"] = "./" + name + ".html";
	manifest["display"] = String::utf8(modes[display]);
	manifest["orientation"] = String::utf8(orientations[orientation]);
	manifest["background_color"] = "#" + p_preset->get("progressive_web_app/background_color").operator Color().to_html(false);

	Array icons_arr;
	const String icon144_path = p_preset->get("progressive_web_app/icon_144x144");
	err = _add_manifest_icon(p_preset, p_path, icon144_path, 144, icons_arr);
	if (err != OK) {
		// Message is supplied by the subroutine method.
		return err;
	}
	const String icon180_path = p_preset->get("progressive_web_app/icon_180x180");
	err = _add_manifest_icon(p_preset, p_path, icon180_path, 180, icons_arr);
	if (err != OK) {
		// Message is supplied by the subroutine method.
		return err;
	}
	const String icon512_path = p_preset->get("progressive_web_app/icon_512x512");
	err = _add_manifest_icon(p_preset, p_path, icon512_path, 512, icons_arr);
	if (err != OK) {
		// Message is supplied by the subroutine method.
		return err;
	}
	manifest["icons"] = icons_arr;

	CharString cs = Variant(manifest).to_json_string().utf8();
	err = _write_or_error((const uint8_t *)cs.get_data(), cs.length(), dir.path_join(name + ".manifest.json"));
	if (err != OK) {
		// Message is supplied by the subroutine method.
		return err;
	}

	return OK;
}

void EditorExportPlatformWeb::get_preset_features(const Ref<EditorExportPreset> &p_preset, List<String> *r_features) const {
	if (p_preset->get("vram_texture_compression/for_desktop")) {
		r_features->push_back("s3tc");
		r_features->push_back("bptc");
	}
	if (p_preset->get("vram_texture_compression/for_mobile")) {
		r_features->push_back("etc2");
		r_features->push_back("astc");
	}
	if (p_preset->get("variant/thread_support").operator bool()) {
		r_features->push_back("threads");
	} else {
		r_features->push_back("nothreads");
	}
	if (p_preset->get("variant/extensions_support").operator bool()) {
		r_features->push_back("web_extensions");
	} else {
		r_features->push_back("web_noextensions");
	}
	r_features->push_back("wasm32");
}

void EditorExportPlatformWeb::get_export_options(List<ExportOption> *r_options) const {
	r_options->push_back(ExportOption(PropertyInfo(Variant::STRING, "custom_template/debug", PROPERTY_HINT_GLOBAL_FILE, "*.zip"), ""));
	r_options->push_back(ExportOption(PropertyInfo(Variant::STRING, "custom_template/release", PROPERTY_HINT_GLOBAL_FILE, "*.zip"), ""));

	r_options->push_back(ExportOption(PropertyInfo(Variant::BOOL, "variant/extensions_support"), false)); // GDExtension support.
	r_options->push_back(ExportOption(PropertyInfo(Variant::BOOL, "variant/thread_support"), false, true)); // Thread support (i.e. run with or without COEP/COOP headers).
	String compression_formats = "Disabled,Gzip";
#ifdef WEB_BROTLI_ENABLED
	compression_formats += ",Brotli";
#endif
	r_options->push_back(ExportOption(PropertyInfo(Variant::INT, "variant/compression_format", PROPERTY_HINT_ENUM, compression_formats), COMPRESSION_DISABLED, true));
	r_options->push_back(ExportOption(PropertyInfo(Variant::BOOL, "variant/keep_uncompressed_files"), false));
	r_options->push_back(ExportOption(PropertyInfo(Variant::BOOL, "vram_texture_compression/for_desktop"), true)); // S3TC
	r_options->push_back(ExportOption(PropertyInfo(Variant::BOOL, "vram_texture_compression/for_mobile"), false)); // ETC or ETC2, depending on renderer

	r_options->push_back(ExportOption(PropertyInfo(Variant::BOOL, "html/export_icon"), true));
	r_options->push_back(ExportOption(PropertyInfo(Variant::STRING, "html/custom_html_shell", PROPERTY_HINT_FILE, "*.html"), ""));
	r_options->push_back(ExportOption(PropertyInfo(Variant::STRING, "html/head_include", PROPERTY_HINT_MULTILINE_TEXT, "monospace,no_wrap"), ""));
	r_options->push_back(ExportOption(PropertyInfo(Variant::INT, "html/canvas_resize_policy", PROPERTY_HINT_ENUM, "None,Project,Adaptive"), 2));
	r_options->push_back(ExportOption(PropertyInfo(Variant::BOOL, "html/focus_canvas_on_start"), true));
	r_options->push_back(ExportOption(PropertyInfo(Variant::BOOL, "html/experimental_virtual_keyboard"), false));
	r_options->push_back(ExportOption(PropertyInfo(Variant::BOOL, "progressive_web_app/enabled"), false));
	r_options->push_back(ExportOption(PropertyInfo(Variant::BOOL, "progressive_web_app/ensure_cross_origin_isolation_headers"), true));
	r_options->push_back(ExportOption(PropertyInfo(Variant::STRING, "progressive_web_app/offline_page", PROPERTY_HINT_FILE, "*.html"), ""));
	r_options->push_back(ExportOption(PropertyInfo(Variant::INT, "progressive_web_app/display", PROPERTY_HINT_ENUM, "Fullscreen,Standalone,Minimal UI,Browser"), 1));
	r_options->push_back(ExportOption(PropertyInfo(Variant::INT, "progressive_web_app/orientation", PROPERTY_HINT_ENUM, "Any,Landscape,Portrait"), 0));
	r_options->push_back(ExportOption(PropertyInfo(Variant::STRING, "progressive_web_app/icon_144x144", PROPERTY_HINT_FILE, "*.png,*.webp,*.svg"), ""));
	r_options->push_back(ExportOption(PropertyInfo(Variant::STRING, "progressive_web_app/icon_180x180", PROPERTY_HINT_FILE, "*.png,*.webp,*.svg"), ""));
	r_options->push_back(ExportOption(PropertyInfo(Variant::STRING, "progressive_web_app/icon_512x512", PROPERTY_HINT_FILE, "*.png,*.webp,*.svg"), ""));
	r_options->push_back(ExportOption(PropertyInfo(Variant::COLOR, "progressive_web_app/background_color", PROPERTY_HINT_COLOR_NO_ALPHA), Color()));

	r_options->push_back(ExportOption(PropertyInfo(Variant::INT, "threads/emscripten_pool_size"), 8));
	r_options->push_back(ExportOption(PropertyInfo(Variant::INT, "threads/godot_pool_size"), 4));
}

bool EditorExportPlatformWeb::get_export_option_visibility(const EditorExportPreset *p_preset, const String &p_option) const {
	bool advanced_options_enabled = p_preset->are_advanced_options_enabled();
	if (p_option == "custom_template/debug" || p_option == "custom_template/release") {
		return advanced_options_enabled;
	}

	if (p_option == "variant/keep_uncompressed_files") {
		return int(p_preset->get("variant/compression_format")) != COMPRESSION_DISABLED;
	}

	if (p_option == "threads/godot_pool_size" || p_option == "threads/emscripten_pool_size") {
		return p_preset->get("variant/thread_support").operator bool();
	}

	return true;
}

String EditorExportPlatformWeb::get_name() const {
	return "Web";
}

String EditorExportPlatformWeb::get_os_name() const {
	return "Web";
}

Ref<Texture2D> EditorExportPlatformWeb::get_logo() const {
	return logo;
}

bool EditorExportPlatformWeb::has_valid_export_configuration(const Ref<EditorExportPreset> &p_preset, String &r_error, bool &r_missing_templates, bool p_debug) const {
	String err;
	bool valid = false;
	bool extensions = (bool)p_preset->get("variant/extensions_support");
	bool thread_support = (bool)p_preset->get("variant/thread_support");

#ifdef MODULE_MONO_ENABLED
	// No .NET runtime exists on the Web, so a C# game can only ship as an
	// ahead-of-time compiled drop-in that GDMono dlopen()s — the dn2cpp export
	// backend. That drop-in is a WebAssembly side module, so the engine has to
	// be a "dlink" build (Extensions Support), and it is single-threaded.
	// Whether the project is even a C# one is not knowable here, so this stays
	// a warning; the .NET export plugin refuses the unworkable combinations,
	// and does so only for projects that actually carry C#.
	err += TTR("Exporting to Web when using C#/.NET is experimental, and requires the dn2cpp export backend.") + "\n";
	if (!extensions) {
		err += TTR("A C#/.NET Web export needs \"Extensions Support\": the compiled game is loaded as a WebAssembly side module.") + "\n";
	}
	if (thread_support) {
		err += TTR("A C#/.NET Web export needs \"Thread Support\" disabled: the compiled game is single-threaded.") + "\n";
	}
#endif // MODULE_MONO_ENABLED

	// Look for export templates (first official, and if defined custom templates).
	bool dvalid = exists_export_template(_get_template_name(extensions, thread_support, true), &err);
	bool rvalid = exists_export_template(_get_template_name(extensions, thread_support, false), &err);

	if (p_preset->get("custom_template/debug") != "") {
		dvalid = FileAccess::exists(p_preset->get("custom_template/debug"));
		if (!dvalid) {
			err += TTR("Custom debug template not found.") + "\n";
		}
	}
	if (p_preset->get("custom_template/release") != "") {
		rvalid = FileAccess::exists(p_preset->get("custom_template/release"));
		if (!rvalid) {
			err += TTR("Custom release template not found.") + "\n";
		}
	}

	valid = dvalid || rvalid;
	r_missing_templates = !valid;

	if (!err.is_empty()) {
		r_error = err;
	}

	return valid;
}

bool EditorExportPlatformWeb::has_valid_project_configuration(const Ref<EditorExportPreset> &p_preset, String &r_error) const {
	String err;
	bool valid = true;

	// Validate the project configuration.

	if (p_preset->get("vram_texture_compression/for_mobile")) {
		if (!ResourceImporterTextureSettings::should_import_etc2_astc()) {
			if (EditorNode::is_cmdline_mode()) {
				err += TTR("ETC2/ASTC texture compression is required for Web export. In the Project Settings, search for 'ETC2' in the search field, or enable 'Advanced Settings', and go to Rendering > Textures > VRAM Compression to enable 'Import ETC2 ASTC'.") + "\n";
			}
			valid = false;
		}
	}

	if (!err.is_empty()) {
		r_error = err;
	}

	return valid;
}

List<String> EditorExportPlatformWeb::get_binary_extensions(const Ref<EditorExportPreset> &p_preset) const {
	List<String> list;
	list.push_back("html");
	return list;
}

Error EditorExportPlatformWeb::export_project(const Ref<EditorExportPreset> &p_preset, bool p_debug, const String &p_path, BitField<EditorExportPlatform::DebugFlags> p_flags, bool p_notify) {
	return _export_web_project(p_preset, p_debug, p_path, p_flags, p_notify);
}

Error EditorExportPlatformWeb::_get_compression_format(const Ref<EditorExportPreset> &p_preset, CompressionFormat &r_format) {
	const Variant setting = p_preset->get("variant/compression_format");
	if (setting.get_type() != Variant::INT || (int64_t)setting < COMPRESSION_DISABLED || (int64_t)setting > COMPRESSION_BROTLI) {
		add_message(EXPORT_MESSAGE_ERROR, TTR("Export"), vformat(TTR("Invalid Web export compression format: %s."), setting));
		return ERR_INVALID_PARAMETER;
	}
	r_format = (CompressionFormat)(int)setting;
#ifndef WEB_BROTLI_ENABLED
	if (r_format == COMPRESSION_BROTLI) {
		add_message(EXPORT_MESSAGE_ERROR, TTR("Export"), TTR("Brotli Web export requires an editor built with the bundled Brotli encoder."));
		return ERR_UNAVAILABLE;
	}
#endif
	return OK;
}

Error EditorExportPlatformWeb::export_pack(const Ref<EditorExportPreset> &p_preset, bool p_debug, const String &p_path, BitField<DebugFlags> p_flags) {
	return _export_web_pack(p_preset, p_debug, p_path, p_flags, nullptr);
}

Error EditorExportPlatformWeb::export_pack_patch(const Ref<EditorExportPreset> &p_preset, bool p_debug, const String &p_path, const Vector<String> &p_patches, BitField<DebugFlags> p_flags) {
	return _export_web_pack(p_preset, p_debug, p_path, p_flags, &p_patches);
}

Error EditorExportPlatformWeb::_export_web_pack(const Ref<EditorExportPreset> &p_preset, bool p_debug, const String &p_path, BitField<DebugFlags> p_flags, const Vector<String> *p_patches) {
	CompressionFormat format;
	Error err = _get_compression_format(p_preset, format);
	if (err != OK) {
		return err;
	}
	ExportOutput output(*this);
	err = output.begin(p_path, format, true);
	if (err == ERR_SKIP) {
		return p_patches ? EditorExportPlatform::export_pack_patch(p_preset, p_debug, p_path, *p_patches, p_flags) : EditorExportPlatform::export_pack(p_preset, p_debug, p_path, p_flags);
	}
	if (err != OK) {
		return err;
	}
	const String name = output.path.get_file();
	const String &pack_path = output.staged_pck.is_empty() ? output.path : output.staged_pck;
	// The page of a compressed-only project export requests its pack by the encoded name.
	bool keep_pack = true;
	for (const CompressionFormat encoding : { COMPRESSION_GZIP, COMPRESSION_BROTLI }) {
		const String *stream = output.recorded_names.getptr(output.key(name + (encoding == COMPRESSION_BROTLI ? ".br" : ".gz")));
		if (stream && output.sole_encodings.has(*stream)) {
			if (format != encoding) {
				return output.fail(vformat(TTR("The exported page requests the compressed pack \"%s\". Export the pack with the same compression format, or export the project again."), *stream), ERR_INVALID_PARAMETER);
			}
			keep_pack = false;
		}
	}
	if (!p_patches) {
		err = output.prepare_originals({ name });
		if (err != OK) {
			return err;
		}
	}
	{
		ExportNotifier notifier(*this, p_preset, p_debug, p_path, p_flags);
		if (p_patches) {
			err = _load_patches(p_preset, p_patches->is_empty() ? p_preset->get_patches() : *p_patches);
			if (err != OK) {
				return err;
			}
			// Keep the previous patch encoding until all its inputs have loaded.
			err = output.prepare_originals({ name });
			if (err == OK) {
				err = save_pack_patch(p_preset, p_debug, pack_path);
			}
			_unload_patches();
		} else {
			err = save_pack(p_preset, p_debug, pack_path);
		}
		if (err == OK && !output.staged_pck.is_empty()) {
			err = output.install_separate_pck();
		}
	}
	if (err == OK && (format != COMPRESSION_DISABLED || !output.staged_pck.is_empty()) && output.assets.is_empty()) {
		// A filesystem may normalize the name when creating a new pack.
		err = output.read_pack_name();
	}
	return err == OK ? output.publish(format, true, keep_pack) : err;
}

static Vector<String> get_generated_web_files(const String &p_filename, bool p_export_icon, bool p_pwa) {
	const String base = p_filename.get_basename();
	Vector<String> names = { p_filename, base + ".png", base + ".pck", base + ".wasm" };
	if (p_export_icon) {
		names.push_back(base + ".icon.png");
		names.push_back(base + ".apple-touch-icon.png");
	}
	if (p_pwa) {
		for (const char *suffix : { ".service.worker.js", ".offline.html", ".manifest.json", ".144x144.png", ".180x180.png", ".512x512.png" }) {
			names.push_back(base + suffix);
		}
	}
	return names;
}

Error EditorExportPlatformWeb::_export_web_project(const Ref<EditorExportPreset> &p_preset, bool p_debug, const String &p_path, BitField<DebugFlags> p_flags, bool p_notify, HashSet<String> *r_wasm_files) {
	CompressionFormat format;
	Error err = _get_compression_format(p_preset, format);
	if (err != OK) {
		return err;
	}
	// Check the selected archive before retiring any previous encodings.
	String template_path = String(p_preset->get(p_debug ? "custom_template/debug" : "custom_template/release")).strip_edges();
	if (template_path.is_empty()) {
		const String name = _get_template_name(p_preset->get("variant/extensions_support"), p_preset->get("variant/thread_support"), p_debug);
		template_path = find_export_template(name);
		if (template_path.is_empty()) {
			add_message(EXPORT_MESSAGE_ERROR, TTR("Prepare Templates"), vformat(TTR("Template file not found: \"%s\"."), name));
			return ERR_FILE_NOT_FOUND;
		}
	}
	TemplateArchive archive(template_path);
	if (!archive.zip) {
		add_message(EXPORT_MESSAGE_ERROR, TTR("Prepare Templates"), vformat(FileAccess::exists(template_path) ? TTR("Could not open template for export: \"%s\".") : TTR("Template file not found: \"%s\"."), template_path));
		return ERR_FILE_NOT_FOUND;
	}

	ExportOutput output(*this);
	err = output.begin(p_path, format, false);
	if (err != OK) {
		return err;
	}
	const String base_name = output.path.get_file().get_basename();
	const bool pwa = p_preset->get("progressive_web_app/enabled");
	Vector<String> known_names = get_generated_web_files(output.path.get_file(), p_preset->get("html/export_icon"), pwa);
	err = _process_template(archive, pwa, output, &known_names);
	if (err != OK) {
		return err;
	}
	// Retire obsolete generated streams before a hook can change any originals.
	for (const Variant &name : output.generated.keys()) {
		err = output.process_sidecars({ name }, ExportOutput::SidecarAction::REMOVE_OBSOLETE, true);
		if (err != OK) {
			return err;
		}
	}
	// An export-end hook can modify the engine even if saving the pack fails.
	err = output.prepare_originals({ base_name + ".wasm" });
	if (err != OK) {
		return err;
	}
	// The built-in run server also supports clients that request the identity encoding.
	const bool keep_files = r_wasm_files || bool(p_preset->get("variant/keep_uncompressed_files"));
	const String encoded_suffix = (format == COMPRESSION_DISABLED || keep_files) ? String() : (format == COMPRESSION_BROTLI ? ".br" : ".gz");
	{
		ExportNotifier notifier(*this, p_preset, p_debug, p_path, p_flags, p_notify);
		err = _export_project_files(p_preset, p_debug, p_flags, archive, known_names, encoded_suffix, output);
	}
	if (err == OK) {
		err = output.publish(format, false, keep_files);
	}
	if (err == OK && r_wasm_files) {
		output.assets.erase(output.key(base_name + ".pck"));
		for (const KeyValue<String, String> &asset : output.assets) {
			r_wasm_files->insert(asset.value);
		}
	}
	return err;
}

Error EditorExportPlatformWeb::_export_project_files(const Ref<EditorExportPreset> &p_preset, bool p_debug, BitField<DebugFlags> p_flags, const TemplateArchive &p_template, const Vector<String> &p_output_names, const String &p_encoded_suffix, ExportOutput &r_output) {
	const String &path = r_output.path;

	const String custom_html = p_preset->get("html/custom_html_shell");
	const bool export_icon = p_preset->get("html/export_icon");
	const bool pwa = p_preset->get("progressive_web_app/enabled");

	const String base_dir = path.get_base_dir();
	const String base_path = path.get_basename();
	const String base_name = path.get_file().get_basename();

	// Recheck the generated destinations after export-begin plugins have run.
	Error error = r_output.prepare_originals(get_generated_web_files(path.get_file(), export_icon, pwa));
	if (error != OK) {
		return error;
	}
	// Export pck and shared objects
	Vector<SharedObject> shared_objects;
	String pck_path = base_path + ".pck";
	r_output.assets[r_output.key(pck_path.get_file())] = pck_path.get_file();
	error = save_pack(p_preset, p_debug, pck_path, &shared_objects);
	if (error != OK) {
		add_message(EXPORT_MESSAGE_ERROR, TTR("Export"), vformat(TTR("Could not write file: \"%s\"."), pck_path));
		return error;
	}

	// Shared objects are flattened beside the page. A different library or a
	// template file must not silently replace the preloaded dn2cpp game module.
	const String game_key = r_output.key("libdn2cpp.wasm");
	String game_source;
	for (const SharedObject &object : shared_objects) {
		if (r_output.key(object.path.get_file()) != game_key) {
			continue;
		}
		const String source = ProjectSettings::get_singleton()->globalize_path(object.path);
		if (!game_source.is_empty()) {
			if (!r_output.directory->is_equivalent(game_source, source)) {
				return r_output.fail(vformat(TTR("Two shared libraries would be exported as \"%s\": \"%s\" and \"%s\"."), object.path.get_file(), game_source, object.path), ERR_ALREADY_EXISTS);
			}
			continue;
		}
		game_source = source;
		for (const String &name : p_output_names) {
			if (r_output.key(name) == game_key) {
				return r_output.fail(vformat(TTR("Web export output \"%s\" conflicts with the dn2cpp game module. Choose a different export filename or template."), name), ERR_ALREADY_EXISTS);
			}
		}
	}

	{
		Ref<DirAccess> da = DirAccess::create(DirAccess::ACCESS_FILESYSTEM);
		for (int i = 0; i < shared_objects.size(); i++) {
			const String name = shared_objects[i].path.get_file();
			String dst = base_dir.path_join(name);
			// Third-party Wasm libraries may use any extension.
			Ref<FileAccess> src = FileAccess::open(shared_objects[i].path, FileAccess::READ);
			uint8_t magic[4];
			if (src.is_null()) {
				add_message(EXPORT_MESSAGE_ERROR, TTR("Export"), vformat(TTR("Could not read file: \"%s\"."), shared_objects[i].path));
				return ERR_FILE_CANT_READ;
			}
			const int64_t size = src->get_length();
			const uint64_t bytes_read = src->get_buffer(magic, sizeof(magic));
			if (bytes_read != MIN((uint64_t)size, sizeof(magic))) {
				add_message(EXPORT_MESSAGE_ERROR, TTR("Export"), vformat(TTR("Could not read file: \"%s\"."), shared_objects[i].path));
				return ERR_FILE_CANT_READ;
			}
			error = r_output.prepare_originals({ name });
			if (error != OK) {
				return error;
			}
			if (bytes_read == sizeof(magic) && memcmp(magic, "\0asm", sizeof(magic)) == 0) {
				r_output.assets[r_output.key(name)] = name;
			} else {
				r_output.assets.erase(r_output.key(name));
			}
			if (bytes_read == sizeof(magic) && decode_uint32(magic) == PACK_HEADER_MAGIC) {
				r_output.record_original_pck(name);
			}
			src.unref();
			if (name.has_extension("gz") || name.has_extension("br")) {
				dst = r_output.stage(name);
			}
			error = da->copy(shared_objects[i].path, dst);
			if (error == OK && FileAccess::get_size(dst) != size) {
				error = ERR_FILE_CANT_WRITE;
			}
			if (error != OK) {
				add_message(EXPORT_MESSAGE_ERROR, TTR("Export"), vformat(TTR("Could not write file: \"%s\"."), shared_objects[i].path.get_file()));
				return error;
			}
		}
	}

	// Extract templates.
	error = _process_template(p_template, pwa, r_output);
	if (error) {
		// Message is supplied by the subroutine method.
		return error;
	}

	// Parse generated file sizes (pck and wasm, to help show a meaningful loading bar).
	Dictionary file_sizes;
	Ref<FileAccess> f = FileAccess::open(pck_path, FileAccess::READ);
	if (f.is_valid()) {
		file_sizes[pck_path.get_file()] = (uint64_t)f->get_length();
	}
	f = FileAccess::open(base_path + ".wasm", FileAccess::READ);
	if (f.is_valid()) {
		file_sizes[base_name + ".wasm"] = (uint64_t)f->get_length();
	}

	// Without uncompressed files, the page requests the pack and each module by its encoded name.
	// Publication encodes every asset, even one that a hook makes non-Wasm.
	Dictionary compressed_urls;
	if (!p_encoded_suffix.is_empty()) {
		Vector<String> requested = { pck_path.get_file(), base_name + ".wasm", base_name + ".side.wasm" };
		for (const SharedObject &object : shared_objects) {
			requested.push_back(object.path.get_file());
		}
		for (const String &name : requested) {
			const String *asset = r_output.assets.getptr(r_output.key(name));
			if (asset) {
				compressed_urls[name] = *asset + p_encoded_suffix;
			}
		}
	}

	// Read the HTML shell file (custom or from template).
	const String html_path = custom_html.is_empty() ? base_path + ".html" : custom_html;
	Vector<uint8_t> html;
	f = FileAccess::open(html_path, FileAccess::READ);
	if (f.is_null()) {
		add_message(EXPORT_MESSAGE_ERROR, TTR("Export"), vformat(TTR("Could not read HTML shell: \"%s\"."), html_path));
		return ERR_FILE_CANT_READ;
	}
	html.resize(f->get_length());
	f->get_buffer(html.ptrw(), html.size());
	f.unref(); // close file.

	// Generate HTML file with replaced strings.
	_fix_html(html, p_preset, base_name, p_debug, p_flags, shared_objects, file_sizes, compressed_urls);
	Error err = _write_or_error(html.ptr(), html.size(), path);
	if (err != OK) {
		// Message is supplied by the subroutine method.
		return err;
	}
	html.resize(0);

	// Export splash (why?)
	Ref<Image> splash = _get_project_splash(p_preset);
	const String splash_png_path = base_path + ".png";
	if (splash->save_png(splash_png_path) != OK) {
		add_message(EXPORT_MESSAGE_ERROR, TTR("Export"), vformat(TTR("Could not write file: \"%s\"."), splash_png_path));
		return ERR_FILE_CANT_WRITE;
	}

	// Save a favicon that can be accessed without waiting for the project to finish loading.
	// This way, the favicon can be displayed immediately when loading the page.
	if (export_icon) {
		Ref<Image> favicon = _get_project_icon(p_preset);
		const String favicon_png_path = base_path + ".icon.png";
		if (favicon->save_png(favicon_png_path) != OK) {
			add_message(EXPORT_MESSAGE_ERROR, TTR("Export"), vformat(TTR("Could not write file: \"%s\"."), favicon_png_path));
			return ERR_FILE_CANT_WRITE;
		}
		favicon->resize(180, 180);
		const String apple_icon_png_path = base_path + ".apple-touch-icon.png";
		if (favicon->save_png(apple_icon_png_path) != OK) {
			add_message(EXPORT_MESSAGE_ERROR, TTR("Export"), vformat(TTR("Could not write file: \"%s\"."), apple_icon_png_path));
			return ERR_FILE_CANT_WRITE;
		}
	}

	// Generate the PWA worker and manifest
	if (pwa) {
		err = _build_pwa(p_preset, path, shared_objects, compressed_urls);
		if (err != OK) {
			// Message is supplied by the subroutine method.
			return err;
		}
	}

	return r_output.install_raw_modules();
}

bool EditorExportPlatformWeb::poll_export() {
	Ref<EditorExportPreset> preset = EditorExport::get_singleton()->get_runnable_preset_for_platform(this);

	RemoteDebugState prev_remote_debug_state = remote_debug_state;
	remote_debug_state = REMOTE_DEBUG_STATE_UNAVAILABLE;

	if (preset.is_valid()) {
		const bool debug = true;
		// Throwaway variables to pass to validation functions.
		String err;
		bool missing_templates;

		bool valid = has_valid_export_configuration(preset, err, missing_templates, debug) &&
				has_valid_project_configuration(preset, err);

		if (valid) {
			if (server->is_listening()) {
				remote_debug_state = REMOTE_DEBUG_STATE_SERVING;
			} else {
				remote_debug_state = REMOTE_DEBUG_STATE_AVAILABLE;
			}
		}
	}

	if (remote_debug_state != REMOTE_DEBUG_STATE_SERVING && server->is_listening()) {
		server->stop();
	}

	return remote_debug_state != prev_remote_debug_state;
}

Ref<Texture2D> EditorExportPlatformWeb::get_option_icon(int p_index) const {
	Ref<Texture2D> play_icon = EditorExportPlatform::get_option_icon(p_index);

	switch (remote_debug_state) {
		case REMOTE_DEBUG_STATE_UNAVAILABLE: {
			return nullptr;
		} break;

		case REMOTE_DEBUG_STATE_AVAILABLE: {
			switch (p_index) {
				case 0:
				case 1:
					return play_icon;
				default:
					ERR_FAIL_V(nullptr);
			}
		} break;

		case REMOTE_DEBUG_STATE_SERVING: {
			switch (p_index) {
				case 0:
					return play_icon;
				case 1:
					return restart_icon;
				case 2:
					return stop_icon;
				default:
					ERR_FAIL_V(nullptr);
			}
		} break;
	}

	return nullptr;
}

int EditorExportPlatformWeb::get_options_count() const {
	switch (remote_debug_state) {
		case REMOTE_DEBUG_STATE_UNAVAILABLE: {
			return 0;
		} break;

		case REMOTE_DEBUG_STATE_AVAILABLE: {
			return 2;
		} break;

		case REMOTE_DEBUG_STATE_SERVING: {
			return 3;
		} break;
	}

	return 0;
}

String EditorExportPlatformWeb::get_option_label(int p_index) const {
	String run_in_browser = TTR("Run in Browser");
	String start_http_server = TTR("Start HTTP Server");
	String reexport_project = TTR("Re-export Project");
	String stop_http_server = TTR("Stop HTTP Server");

	switch (remote_debug_state) {
		case REMOTE_DEBUG_STATE_UNAVAILABLE:
			return "";

		case REMOTE_DEBUG_STATE_AVAILABLE: {
			switch (p_index) {
				case 0:
					return run_in_browser;
				case 1:
					return start_http_server;
				default:
					ERR_FAIL_V("");
			}
		} break;

		case REMOTE_DEBUG_STATE_SERVING: {
			switch (p_index) {
				case 0:
					return run_in_browser;
				case 1:
					return reexport_project;
				case 2:
					return stop_http_server;
				default:
					ERR_FAIL_V("");
			}
		} break;
	}

	return "";
}

String EditorExportPlatformWeb::get_option_tooltip(int p_index) const {
	String run_in_browser = TTR("Run exported HTML in the system's default browser.");
	String start_http_server = TTR("Start the HTTP server.");
	String reexport_project = TTR("Export project again to account for updates.");
	String stop_http_server = TTR("Stop the HTTP server.");

	switch (remote_debug_state) {
		case REMOTE_DEBUG_STATE_UNAVAILABLE:
			return "";

		case REMOTE_DEBUG_STATE_AVAILABLE: {
			switch (p_index) {
				case 0:
					return run_in_browser;
				case 1:
					return start_http_server;
				default:
					ERR_FAIL_V("");
			}
		} break;

		case REMOTE_DEBUG_STATE_SERVING: {
			switch (p_index) {
				case 0:
					return run_in_browser;
				case 1:
					return reexport_project;
				case 2:
					return stop_http_server;
				default:
					ERR_FAIL_V("");
			}
		} break;
	}

	return "";
}

Error EditorExportPlatformWeb::run(const Ref<EditorExportPreset> &p_preset, int p_option, BitField<EditorExportPlatform::DebugFlags> p_debug_flags) {
	const uint16_t bind_port = EDITOR_GET("export/web/http_port");
	// Resolve host if needed.
	const String bind_host = EDITOR_GET("export/web/http_host");
	const bool use_tls = EDITOR_GET("export/web/use_tls");

	switch (remote_debug_state) {
		case REMOTE_DEBUG_STATE_UNAVAILABLE: {
			return FAILED;
		} break;

		case REMOTE_DEBUG_STATE_AVAILABLE: {
			switch (p_option) {
				// Run in Browser.
				case 0: {
					RETURN_IF_ERROR(_export_project(p_preset, p_debug_flags));
					RETURN_IF_ERROR(_start_server(bind_host, bind_port, use_tls));
					return _launch_browser(bind_host, bind_port, use_tls);
				} break;

				// Start HTTP Server.
				case 1: {
					RETURN_IF_ERROR(_export_project(p_preset, p_debug_flags));
					return _start_server(bind_host, bind_port, use_tls);
				} break;

				default: {
					ERR_FAIL_V_MSG(FAILED, vformat(R"(Invalid option "%s" for the current state.)", p_option));
				}
			}
		} break;

		case REMOTE_DEBUG_STATE_SERVING: {
			switch (p_option) {
				// Run in Browser.
				case 0: {
					RETURN_IF_ERROR(_export_project(p_preset, p_debug_flags));
					return _launch_browser(bind_host, bind_port, use_tls);
				} break;

				// Re-export Project.
				case 1: {
					return _export_project(p_preset, p_debug_flags);
				} break;

				// Stop HTTP Server.
				case 2: {
					return _stop_server();
				} break;

				default: {
					ERR_FAIL_V_MSG(FAILED, vformat(R"(Invalid option "%s" for the current state.)", p_option));
				}
			}
		} break;
	}

	return FAILED;
}

Error EditorExportPlatformWeb::_export_project(const Ref<EditorExportPreset> &p_preset, int p_debug_flags) {
	const String dest = EditorHTTPServer::get_web_root();
	Ref<DirAccess> da = DirAccess::create(DirAccess::ACCESS_FILESYSTEM);
	if (!da->dir_exists(dest)) {
		Error err = da->make_dir_recursive(dest);
		if (err != OK) {
			add_message(EXPORT_MESSAGE_ERROR, TTR("Run"), vformat(TTR("Could not create HTTP server directory: %s."), dest));
			return err;
		}
	}

	const String basepath = dest.path_join("tmp_js_export");
	HashSet<String> files;
	Error err = _export_web_project(p_preset, true, basepath + ".html", p_debug_flags, true, &files);
	if (err != OK) {
		// Export writes in place. The previous page may now refer to a partially updated build.
		server->stop();
		return err;
	}
	server->set_wasm_files(files);
	return OK;
}

Error EditorExportPlatformWeb::_launch_browser(const String &p_bind_host, const uint16_t p_bind_port, const bool p_use_tls) {
	OS::get_singleton()->shell_open(String((p_use_tls ? "https://" : "http://") + p_bind_host + ":" + itos(p_bind_port) + "/tmp_js_export.html"));
	// FIXME: Find out how to clean up export files after running the successfully
	// exported game. Might not be trivial.
	return OK;
}

Error EditorExportPlatformWeb::_start_server(const String &p_bind_host, const uint16_t p_bind_port, const bool p_use_tls) {
	IPAddress bind_ip;
	if (p_bind_host.is_valid_ip_address()) {
		bind_ip = p_bind_host;
	} else {
		bind_ip = IP::get_singleton()->resolve_hostname(p_bind_host);
	}
	ERR_FAIL_COND_V_MSG(!bind_ip.is_valid(), ERR_INVALID_PARAMETER, "Invalid editor setting 'export/web/http_host': '" + p_bind_host + "'. Try using '127.0.0.1'.");

	const String tls_key = EDITOR_GET("export/web/tls_key");
	const String tls_cert = EDITOR_GET("export/web/tls_certificate");

	// Restart server.
	server->stop();
	Error err = server->listen(p_bind_port, bind_ip, p_use_tls, tls_key, tls_cert);
	if (err != OK) {
		add_message(EXPORT_MESSAGE_ERROR, TTR("Run"), vformat(TTR("Error starting HTTP server: %d."), err));
	}
	return err;
}

Error EditorExportPlatformWeb::_stop_server() {
	server->stop();
	return OK;
}

Ref<Texture2D> EditorExportPlatformWeb::get_run_icon() const {
	return run_icon;
}

String EditorExportPlatformWeb::get_debug_protocol() const {
#ifdef WEB_ENABLED
	return "messageport://";
#else
	return "ws://";
#endif
}

void EditorExportPlatformWeb::initialize() {
	if (EditorNode::get_singleton()) {
		server.instantiate();

		Ref<Image> img = memnew(Image);
		const bool upsample = !Math::is_equal_approx(Math::round(EDSCALE), EDSCALE);

		ImageLoaderSVG::create_image_from_string(img, _web_logo_svg, EDSCALE, upsample, HashMap<Color, Color>());
		logo = ImageTexture::create_from_image(img);

		ImageLoaderSVG::create_image_from_string(img, _web_run_icon_svg, EDSCALE, upsample, HashMap<Color, Color>());
		run_icon = ImageTexture::create_from_image(img);

		Ref<Theme> theme = EditorNode::get_singleton()->get_editor_theme();
		if (theme.is_valid()) {
			stop_icon = theme->get_icon(SNAME("Stop"), EditorStringName(EditorIcons));
			restart_icon = theme->get_icon(SNAME("Reload"), EditorStringName(EditorIcons));
		} else {
			stop_icon.instantiate();
			restart_icon.instantiate();
		}
	}
}

EditorExportPlatformWeb::~EditorExportPlatformWeb() {
}
