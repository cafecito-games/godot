/**************************************************************************/
/*  gdscript_aot_export.cpp                                               */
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

#include "gdscript_aot_export.h"

#include "gdscript_aot.h"
#include "gdscript_byte_codegen.h"
#include "gdscript_bytecode_abi.gen.h"
#include "gdscript_bytecode_export.h"
#include "gdscript_bytecode_loader.h"

#include "core/extension/cafecito_extensions.h"
#include "core/io/file_access.h"
#include "core/io/file_access_pack.h"
#include "core/io/json.h"
#include "core/io/marshalls.h"
#include "core/object/method_bind.h"
#include "core/os/os.h"
#include "core/version.h"

#include <initializer_list>

namespace {
template <typename... T>
Array make_operands(const T &...p_values) {
	// A single Array operand must stay nested. Array{ array } can select the copy constructor.
	return Array(std::initializer_list<Variant>{ p_values... });
}
struct AOTPlan {
	String output;
	Dictionary selection;
	Dictionary inventory;
	Dictionary context;
	Array paths;
	HashMap<const GDScriptFunction *, Dictionary> captures;
	HashMap<const GDScriptFunction *, Dictionary> bindings;
	HashMap<const GDScriptFunction *, Vector<GDScriptDataType>> types;
	HashSet<const GDScript *> mixed;
};
AOTPlan *plan = nullptr;

class ExportGenerator : public GDScriptByteCodeGenerator {
	bool forwarding = false;
	int first;
	int last;
	int line;
	Array operations;
	Vector<GDScriptDataType> types;

	void record(const String &p_name, const Array &p_operands) {
		operations.push_back(make_operands(p_name, line, p_operands));
	}

	Array operand(const GDScriptDataType &p_type) {
		Array type = make_operands(int(p_type.kind), int(p_type.builtin_type));
		if (p_type.kind > GDScriptDataType::BUILTIN || p_type.has_container_element_types()) {
			type.push_back(types.size());
			types.push_back(p_type);
		}
		return type;
	}
	Array destination(const Address &p_value) {
		return make_operands(int(p_value.mode), int(p_value.address), operand(p_value.type));
	}
	Array operand(const Address &p_value) {
		return make_operands(int(p_value.mode), int(p_value.address), make_operands(int(p_value.type.kind), int(p_value.type.builtin_type)));
	}
	Array operand(const Vector<Address> &p_values) {
		Array result;
		for (const Address &item : p_values) {
			result.push_back(operand(item));
		}
		return result;
	}
	static String operand(const StringName &p_value) { return p_value; }
	static String operand(MethodBind *p_method) { return String(p_method->get_instance_class()) + "::" + String(p_method->get_name()); }
	static String operand(GDScriptFunction *) { return "lambda"; }
	static int operand(int p_number) { return p_number; }

public:
	ExportGenerator(int p_line, int p_end) : first(p_line), last(p_end), line(p_line) {}

	// Capture outer operations only. Internal bytecode lowering may itself call write_*.
#include "gdscript_aot_capture.gen.inc"

	void write_newline(int p_line) override {
		line = p_line;
		GDScriptByteCodeGenerator::write_newline(p_line);
	}

	GDScriptFunction *write_end() override {
		// Bytecode peephole optimization can renumber or drop temporaries.
		const int captured_temporaries = temporary_count();
		GDScriptFunction *function = GDScriptByteCodeGenerator::write_end();
		Dictionary data;
		data["ops"] = operations;
		data["span"] = make_operands(first, last);
		data["temp_base"] = function->get_max_stack_size() - temporary_count();
		data["slots"] = function->get_max_stack_size() - temporary_count() + captured_temporaries;
		plan->captures.insert(function, data);
		plan->types.insert(function, types);
		return function;
	}
};

Error collect_function(const GDScriptFunction *fn, const String &key) {
	ERR_FAIL_COND_V_MSG(!plan->captures.has(fn) || plan->inventory.has(key), ERR_INVALID_DATA, "Missing or ambiguous compiler capture: " + key);
	Dictionary data = plan->captures[fn];
	const MethodInfo method = fn->get_method_info();
	data["static"] = fn->is_static();
	data["args"] = fn->get_argument_count();
	data["vararg"] = fn->is_vararg();
	data["defaults"] = method.default_arguments.size();
	data["return"] = int(method.return_val.type);
	data["signature"] = GDScriptAOT::signature(fn, key);
	if (method.flags & METHOD_FLAG_VIRTUAL_REQUIRED) {
		Dictionary initialization;
		ERR_FAIL_COND_V(GDScriptBytecodeExporter::abstract_initialization(fn, initialization) != OK, ERR_INVALID_DATA);
		data["unsupported"] = "abstract";
		data["initialization"] = initialization;
	}

	// Keep the same typed, read-only and reference semantics as compiled scripts.
	// The executable owns the literals. No code stream or fixups enter this blob.
	Vector<uint8_t> literals;
	const Vector<GDScriptDataType> &types = plan->types[fn];
	Error err = GDScriptBytecodeExporter::native_literals(fn, types, literals);
	ERR_FAIL_COND_V_MSG(err != OK, err, "Cannot encode native literals: " + key);
	data["literals"] = String::hex_encode_buffer(literals.ptr(), literals.size());
	data["type_count"] = types.size();
	data["constant_count"] = fn->get_constant_count();
	Dictionary integers;
	Dictionary booleans;
	Dictionary float_bits;
	for (int i = 0; i < fn->get_constant_count(); i++) {
		const Variant value = fn->get_constant(i);
		if (value.get_type() == Variant::INT) {
			integers[itos(i)] = itos(int64_t(value));
		} else if (value.get_type() == Variant::FLOAT) {
			// Preserve the exact double, including signed zero, across JSON.
			const double number = value;
			uint64_t bits;
			memcpy(&bits, &number, sizeof(bits));
			float_bits[itos(i)] = String::num_uint64(bits);
		} else if (value.get_type() == Variant::BOOL) {
			booleans[itos(i)] = bool(value);
		}
	}
	data["integers"] = integers;
	data["booleans"] = booleans;
	data["float_bits"] = float_bits;
	data["id"] = (key + "\n" + JSON::stringify(data, "", true)).sha256_text();
	plan->inventory[key] = data;
	const Dictionary entries = plan->selection.get("entries", Dictionary());
	if (entries.has(key)) {
		Dictionary binding = entries[key];
		ERR_FAIL_COND_V_MSG(binding.get("id", "") != data["id"] || binding.get("signature", "") != data["signature"] || data.has("unsupported"), ERR_INVALID_DATA, "Stale native selection: " + key);
		binding["build"] = plan->selection["build"];
		plan->bindings.insert(fn, binding);
		plan->mixed.insert(fn->get_script()->get_root_script());
	}
	int index = 0;
	for (const GDScriptFunction *lambda : fn->get_lambdas()) {
		err = collect_function(lambda, key + "@lambda" + itos(index++));
		if (err != OK) {
			return err;
		}
	}
	return OK;
}

Error collect_inventory(const Ref<GDScript> &p_script, const String &p_prefix) {
	for (const KeyValue<StringName, GDScriptFunction *> &member : p_script->get_member_functions()) {
		Error err = collect_function(member.value, p_prefix + member.key);
		if (err != OK) {
			return err;
		}
	}
	for (const GDScriptFunction *fn : { p_script->get_implicit_initializer(), p_script->get_implicit_ready(), p_script->get_static_initializer() }) {
		if (fn) {
			Error err = collect_function(fn, p_prefix + fn->get_name());
			if (err != OK) {
				return err;
			}
		}
	}
	for (const KeyValue<StringName, Ref<GDScript>> &nested : p_script->get_subclasses()) {
		Error err = collect_inventory(nested.value, p_prefix + String(nested.key) + ".");
		if (err != OK) {
			return err;
		}
	}
	return OK;
}
} // namespace

Error GDScriptAOTExport::begin(const String &p_preset, const HashSet<String> &p_features) {
	const List<String> args = OS::get_singleton()->get_cmdline_args();
	const auto *planning = args.find("--aot-plan");
	const auto *selection = args.find("--aot-selection");
	if (!planning && !selection) {
		return OK;
	}
	ERR_FAIL_COND_V(plan || (planning && selection) || (selection && !args.find("--export-release")), ERR_INVALID_PARAMETER);
	plan = memnew(AOTPlan);
	const auto *profile = CafecitoExtensions::bytecode_profile;
	Array features;
	for (const String &feature : p_features) {
		features.push_back(feature);
	}
	features.sort();
	plan->context["version"] = 3;
	plan->context["abi"] = int(GDScriptNative::ABI);
	plan->context["engine"] = String(GODOT_VERSION_HASH);
	plan->context["bytecode"] = String::hex_encode_buffer(GDSCRIPT_BYTECODE_ABI_ID, 16);
	plan->context["profile"] = profile ? String::hex_encode_buffer(profile->id, sizeof(profile->id)) : String();
	plan->context["preset"] = p_preset;
	plan->context["features"] = features;
	const String paths = OS::get_singleton()->get_environment("CAFECITO_AOT_PATHS");
	if (!paths.is_empty()) {
		plan->paths = JSON::parse_string(paths);
		ERR_FAIL_COND_V(plan->paths.is_empty(), ERR_INVALID_PARAMETER);
	}
	if (planning) {
		ERR_FAIL_COND_V(!planning->next() || !planning->next()->next(), ERR_INVALID_PARAMETER);
		plan->output = planning->next()->next()->get();
		ERR_FAIL_COND_V(!plan->output.is_absolute_path() || FileAccess::exists(plan->output), ERR_INVALID_PARAMETER);
	} else {
		ERR_FAIL_COND_V(!selection->next(), ERR_INVALID_PARAMETER);
		plan->selection = JSON::parse_string(FileAccess::get_file_as_string(selection->next()->get()));
		const Dictionary entries = plan->selection.get("entries", Dictionary());
		ERR_FAIL_COND_V_MSG(entries.is_empty() || String(plan->selection.get("build", "")).length() != 64 ||
						plan->selection.get("context", Variant()) != JSON::parse_string(JSON::stringify(plan->context)),
				ERR_INVALID_DATA, "Incompatible AOT plan.");
	}
	return OK;
}

bool GDScriptAOTExport::active() {
	return plan != nullptr;
}

bool GDScriptAOTExport::capture(const String &p_path) {
	return plan && (plan->paths.is_empty() || plan->paths.has(p_path));
}

GDScriptCodeGenerator *GDScriptAOTExport::generator(int p_line, int p_end) {
	return memnew(ExportGenerator(p_line, p_end));
}

Error GDScriptAOTExport::inventory(const String &p_path, const Ref<GDScript> &p_script) {
	return capture(p_path) ? collect_inventory(p_script, p_path + "::") : OK;
}

bool GDScriptAOTExport::mixed(const GDScript *p_root) {
	return plan && plan->mixed.has(p_root);
}

Dictionary GDScriptAOTExport::selected(const GDScriptFunction *p_function) {
	return plan && plan->bindings.has(p_function) ? plan->bindings[p_function] : Dictionary();
}

Error GDScriptAOTExport::finish() {
	if (!plan) {
		return OK;
	}
	Error error = OK;
	if (!plan->output.is_empty()) {
		Ref<FileAccess> file = FileAccess::open(plan->output, FileAccess::WRITE, &error);
		if (file.is_valid()) {
			Dictionary result;
			result["context"] = plan->context;
			result["functions"] = plan->inventory;
			if (!file->store_string(JSON::stringify(result))) {
				error = ERR_FILE_CANT_WRITE;
			}
		}
	} else {
		const Dictionary entries = plan->selection.get("entries", Dictionary());
		if (entries.is_empty() || entries.size() != plan->bindings.size()) {
			error = ERR_INVALID_DATA;
		}
	}
	memdelete(plan);
	plan = nullptr;
	return error;
}

Error GDScriptAOTExport::inspect(const String &p_path, const String &p_report) {
	PackedData *packs = PackedData::get_singleton();
	ERR_FAIL_COND_V(!p_path.is_absolute_path() || !p_report.is_absolute_path() || FileAccess::exists(p_report), ERR_INVALID_PARAMETER);
	ERR_FAIL_COND_V(!packs->get_file_paths().is_empty(), ERR_ALREADY_IN_USE);
	Vector<String> assets;
	PackedSourcePCK source(&assets);
	struct ResetPack {
		~ResetPack() { PackedData::get_singleton()->clear(); }
	} reset_pack;
	ERR_FAIL_COND_V(!source.try_open_pack(p_path, false, 0), ERR_FILE_CORRUPT);
	Array paths;
	Dictionary scripts;
	const auto *profile = CafecitoExtensions::bytecode_profile;
	ERR_FAIL_NULL_V(profile, ERR_UNCONFIGURED);
	for (const String &name : packs->get_file_paths()) {
		String path = "res://" + name.trim_prefix("res://");
		paths.push_back(path);
		Ref<FileAccess> file = packs->try_open_path(path);
		ERR_FAIL_COND_V_MSG(file.is_null() || !file->is_open(), ERR_FILE_CORRUPT, path);
		const uint64_t size = file->get_length();
		Vector<uint8_t> data = file->get_buffer(size);
		ERR_FAIL_COND_V(uint64_t(data.size()) != size, ERR_FILE_CORRUPT);
		const bool compiled = size >= sizeof(profile->id) && memcmp(data.ptr(), profile->id, sizeof(profile->id)) == 0;
		ERR_FAIL_COND_V_MSG(compiled != path.ends_with(".gdb") || path.ends_with(".gd") || path.ends_with(".gdc") ||
						(size >= 4 && (memcmp(data.ptr(), "GDSC", 4) == 0 || memcmp(data.ptr(), "GDBC", 4) == 0)),
				ERR_INVALID_DATA, "Unexpected script payload: " + path);
		if (compiled) {
			String logical = path.get_basename() + ".gd";
			Array records;
			String message;
			Error err = GDScriptBytecodeLoader::inspect(data, logical, records, &message);
			ERR_FAIL_COND_V_MSG(err != OK, err, path + ": " + message);
			scripts[logical] = records;
		}
	}
	ERR_FAIL_COND_V(scripts.is_empty(), ERR_INVALID_DATA);
	paths.sort();
	Dictionary summary;
	summary["version"] = 1;
	summary["encrypted"] = true;
	summary["profile"] = String::hex_encode_buffer(profile->id, sizeof(profile->id));
	summary["paths"] = paths;
	summary["scripts"] = scripts;
	if (!assets.is_empty()) {
		ERR_FAIL_COND_V(assets.size() != paths.size() || p_report.simplify_path().get_base_dir() == p_path.simplify_path().get_base_dir(), ERR_INVALID_DATA);
		assets.sort();
		summary["assets"] = assets;
	}
	Ref<DirAccess> dir = DirAccess::open(p_report.get_base_dir());
	const String temporary = p_report + ".partial";
	ERR_FAIL_COND_V(dir.is_null() || dir->is_link(p_report) || dir->is_link(temporary) || dir->file_exists(temporary), ERR_FILE_CANT_WRITE);
	Ref<FileAccess> out = FileAccess::open(temporary, FileAccess::WRITE);
	ERR_FAIL_COND_V(out.is_null(), ERR_FILE_CANT_WRITE);
	const bool written = out->store_string(JSON::stringify(summary));
	out->flush();
	const bool success = written && out->get_error() == OK;
	out.unref();
	if (!success || dir->file_exists(p_report) || dir->is_link(p_report) || dir->rename(temporary, p_report) != OK) {
		dir->remove(temporary);
		return ERR_FILE_CANT_WRITE;
	}
	return OK;
}
