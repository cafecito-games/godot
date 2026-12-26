/**************************************************************************/
/*  gdscript_aot.cpp                                                      */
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

#include "gdscript_aot.h"

#include "gdscript.h"

#include "core/io/marshalls.h"
#include "core/variant/variant.h"

namespace {
const GDScriptNative::Registry *registry = nullptr;
bool invalid_registry = false;

struct NativeCall {
	GDScriptFunction *function;
	Variant *stack;
	Variant *members;
	uint32_t member_count;
	Variant &result;
	Callable::CallError &error;
	Variant discard;
	bool valid = true;

	Variant &slot(uint32_t p_slot) {
		if (p_slot & GDScriptNative::MEMBER) {
			uint32_t index = p_slot & ~GDScriptNative::MEMBER;
			if (index < member_count) {
				return members[index];
			}
		} else if (p_slot < uint32_t(function->get_max_stack_size())) {
			return stack[p_slot];
		}
		valid = false;
		return discard;
	}

	Variant &target(uint32_t p_slot) {
		return p_slot == GDScriptNative::NIL ? discard : slot(p_slot);
	}

	bool convert(Variant &r_dst, const Variant &p_src, int32_t p_type) {
		if (p_type <= 0 || p_type == p_src.get_type()) {
			r_dst = p_src;
		} else {
			const Variant *arg = &p_src;
			Variant converted;
			Variant::construct(Variant::Type(p_type), converted, &arg, 1, error);
			if (error.error != Callable::CallError::CALL_OK) {
				return false;
			}
			r_dst = converted;
		}
		return valid;
	}
};
} // namespace

static void append_native_type(String &r_text, const GDScriptDataType &p_type) {
	r_text += vformat("|%d:%d:%s:%d", int(p_type.kind), int(p_type.builtin_type), p_type.native_type, p_type.container_element_types.size());
	for (const GDScriptDataType &element : p_type.container_element_types) {
		append_native_type(r_text, element);
	}
}

String GDScriptAOT::signature(const GDScriptFunction *p_function, const String &p_path) {
	// Include the owner and VM types so moving a record cannot redirect a call.
	const MethodInfo method = p_function->get_method_info();
	String text = p_path + "|" + p_function->get_script()->get_fully_qualified_name() + "::" + String(method.name);
	text += vformat("|%d|%d|%d", method.flags, method.arguments.size(), method.default_arguments.size());
	auto append_type = [&](const PropertyInfo &p_property) {
		text += vformat("|%d:%s:%d:%s:%d", int(p_property.type), p_property.class_name, int(p_property.hint), p_property.hint_string, p_property.usage);
	};
	for (const PropertyInfo &argument : method.arguments) {
		append_type(argument);
	}
	append_type(method.return_val);
	for (const GDScriptDataType &type : p_function->argument_types) {
		append_native_type(text, type);
	}
	append_native_type(text, p_function->return_type);
	return text.sha256_text();
}

static bool valid_identity(const char *p_value) {
	return p_value && strlen(p_value) == 64 && strspn(p_value, "0123456789abcdef") == 64;
}

bool GDScriptAOT::valid_registry(const GDScriptNative::Registry &p_registry) {
	if (p_registry.abi != GDScriptNative::ABI || !valid_identity(p_registry.build) || !p_registry.count || !p_registry.bindings) {
		return false;
	}
	for (uint32_t i = 0; i < p_registry.count; i++) {
		const GDScriptNative::Binding &entry = p_registry.bindings[i];
		if (!valid_identity(entry.id) || !valid_identity(entry.signature) || !entry.entry || entry.slots < 3 || (i && strcmp(p_registry.bindings[i - 1].id, entry.id) >= 0)) {
			return false;
		}
	}
	return true;
}

bool GDScriptNative::install(const Registry &p_registry) {
	if (invalid_registry || registry || !GDScriptAOT::valid_registry(p_registry)) {
		invalid_registry = true;
		return false;
	}
	registry = &p_registry;
	return true;
}

const GDScriptNative::Binding *GDScriptAOT::resolve(const String &p_build, const String &p_id, const String &p_signature) {
	if (!registry || invalid_registry || p_build != registry->build) {
		return nullptr;
	}
	for (uint32_t i = 0; i < registry->count; i++) {
		const GDScriptNative::Binding &entry = registry->bindings[i];
		if (p_id == entry.id && p_signature == entry.signature) {
			return &entry;
		}
	}
	return nullptr;
}

bool GDScriptAOT::invoke(const GDScriptNative::Binding &p_native, GDScriptFunction *p_function, Variant *p_stack, Variant *p_members, uint32_t p_member_count, uint32_t p_missing, Variant &r_result, Callable::CallError &r_error) {
	NativeCall call{ p_function, p_stack, p_members, p_member_count, r_result, r_error, Variant() };
	GDScriptNative::Frame frame(&call);
	return p_native.entry(frame, p_missing) && call.valid && r_error.error == Callable::CallError::CALL_OK;
}

namespace GDScriptNative {
bool Frame::literal(Slot p_dst, const uint8_t *p_data, uint32_t p_size) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	int used = 0;
	return decode_variant(ctx.target(p_dst), p_data, p_size, &used, false) == OK && uint32_t(used) == p_size && ctx.valid;
}

bool Frame::local_class(Slot p_dst, const char *p_name) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	GDScript *script = ctx.function->get_script()->get_root_script()->find_class(String::utf8(p_name));
	if (!script) {
		return false;
	}
	ctx.target(p_dst) = Ref<GDScript>(script);
	return ctx.valid;
}

bool Frame::assign(Slot p_dst, Slot p_src, int32_t p_convert) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	return ctx.convert(ctx.target(p_dst), ctx.slot(p_src), p_convert);
}

bool Frame::boolean(Slot p_dst, bool p_value) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	ctx.target(p_dst) = p_value;
	return ctx.valid;
}

bool Frame::truth(Slot p_src) const {
	return static_cast<NativeCall *>(state)->slot(p_src).booleanize();
}

bool Frame::shared(Slot p_src) const {
	return static_cast<NativeCall *>(state)->slot(p_src).is_shared();
}

bool Frame::test(Slot p_dst, Slot p_src, uint32_t p_type) {
	return boolean(p_dst, static_cast<NativeCall *>(state)->slot(p_src).get_type() == p_type);
}

bool Frame::evaluate(Slot p_dst, uint32_t p_operator, Slot p_left, Slot p_right) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	bool valid = false;
	Variant result;
	Variant::evaluate(Variant::Operator(p_operator), ctx.slot(p_left), ctx.slot(p_right), result, valid);
	if (valid) {
		ctx.target(p_dst) = result;
	}
	return valid && ctx.valid;
}

bool Frame::get(Slot p_dst, Slot p_base, Slot p_index) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	bool valid = false;
	ctx.target(p_dst) = ctx.slot(p_base).get(ctx.slot(p_index), &valid);
	return valid && ctx.valid;
}

bool Frame::set(Slot p_base, Slot p_index, Slot p_value) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	bool valid = false;
	ctx.slot(p_base).set(ctx.slot(p_index), ctx.slot(p_value), &valid);
	return valid && ctx.valid;
}

bool Frame::get_named(Slot p_dst, Slot p_base, const char *p_name) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	bool valid = false;
	ctx.target(p_dst) = ctx.slot(p_base).get_named(StringName(String::utf8(p_name)), valid);
	return valid && ctx.valid;
}

bool Frame::set_named(Slot p_base, const char *p_name, Slot p_src) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	bool valid = false;
	ctx.slot(p_base).set_named(StringName(String::utf8(p_name)), ctx.slot(p_src), valid);
	return valid && ctx.valid;
}

template <typename F>
static bool invoke_with_args(NativeCall &p_ctx, Slot p_dst, Args p_args, F p_call) {
	if (p_args.size() > 32) {
		return false;
	}
	const Variant *args[32];
	int count = 0;
	for (Slot slot : p_args) {
		args[count++] = &p_ctx.slot(slot);
	}
	Variant result;
	p_call(args, count, result);
	if (!p_ctx.valid || p_ctx.error.error != Callable::CallError::CALL_OK) {
		return false;
	}
	if (p_dst != NIL) {
		p_ctx.target(p_dst) = result;
	}
	return p_ctx.valid;
}

bool Frame::call(Slot p_dst, Slot p_base, const char *p_method, Args p_args) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	return invoke_with_args(ctx, p_dst, p_args, [&](const Variant **p_values, int p_count, Variant &r_result) {
		ctx.slot(p_base).callp(StringName(String::utf8(p_method)), p_values, p_count, r_result, ctx.error);
	});
}

bool Frame::utility(Slot p_dst, const char *p_name, Args p_args) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	return invoke_with_args(ctx, p_dst, p_args, [&](const Variant **p_values, int p_count, Variant &r_result) {
		Variant::call_utility_function(StringName(String::utf8(p_name)), &r_result, p_values, p_count, ctx.error);
	});
}

bool Frame::construct(Slot p_dst, uint32_t p_type, Args p_args) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	return invoke_with_args(ctx, p_dst, p_args, [&](const Variant **p_values, int p_count, Variant &r_result) {
		Variant::construct(Variant::Type(p_type), r_result, p_values, p_count, ctx.error);
	});
}

bool Frame::array(Slot p_dst, uint32_t p_type, Args p_args) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	Array result;
	if (p_type) {
		result.set_typed(p_type, StringName(), Variant());
	}
	for (Slot slot : p_args) {
		result.push_back(ctx.slot(slot));
	}
	ctx.target(p_dst) = result;
	return ctx.valid && result.size() == int(p_args.size());
}

bool Frame::dictionary(Slot p_dst, uint32_t p_key, uint32_t p_value, Args p_args) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	Dictionary result;
	if (p_key || p_value) {
		result.set_typed(p_key, StringName(), Variant(), p_value, StringName(), Variant());
	}
	if (p_args.size() % 2) {
		return false;
	}
	for (auto it = p_args.begin(); it != p_args.end(); it += 2) {
		result[ctx.slot(it[0])] = ctx.slot(it[1]);
	}
	ctx.target(p_dst) = result;
	return ctx.valid;
}

bool Frame::iterate(Slot p_value, Slot p_container, Slot p_counter, bool p_first, bool &r_more) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	Variant &container = ctx.slot(p_container);
	Variant &counter = ctx.slot(p_counter);
	bool valid = false;
	r_more = p_first ? container.iter_init(counter, valid) : container.iter_next(counter, valid);
	if (valid && r_more) {
		ctx.target(p_value) = container.iter_get(counter, valid);
	}
	return valid && ctx.valid;
}

bool Frame::finish(Slot p_value, int32_t p_convert) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	return ctx.convert(ctx.result, ctx.slot(p_value), p_convert);
}
} // namespace GDScriptNative
