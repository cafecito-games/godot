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
#include "gdscript_lambda_callable.h"
#include "gdscript_utility_functions.h"

#include "core/object/class_db.h"
#include "core/object/method_bind.h"
#include "core/variant/variant.h"
#include "core/variant/variant_internal.h"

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
	Variant *constants;
	const StringName *names;
	const GDScriptDataType *types;
	const GDScriptNative::Binding &binding;
	GDScriptAOT::Suspension &suspension;
	bool valid = true;
	bool type_error = false;

	const StringName &name(uint32_t p_index) {
		if (unlikely(p_index >= binding.name_count)) {
			valid = false;
			static const StringName empty;
			return empty;
		}
		return names[p_index];
	}

	Variant &slot(uint32_t p_slot) {
		if (likely(p_slot < binding.slots)) {
			return stack[p_slot];
		}
		if (p_slot & GDScriptNative::MEMBER) {
			uint32_t index = p_slot & ~GDScriptNative::MEMBER;
			if (index < member_count) {
				return members[index];
			}
		} else if ((p_slot ^ GDScriptNative::CONSTANT) < binding.constant_count) {
			return constants[p_slot ^ GDScriptNative::CONSTANT];
		}
		valid = false;
		return discard;
	}

	Variant &target(uint32_t p_slot) {
		if (unlikely(p_slot & GDScriptNative::CONSTANT)) {
			valid = false;
			return discard;
		}
		return p_slot == GDScriptNative::NIL ? discard : slot(p_slot);
	}

	GDScriptDataType type(uint32_t p_index) {
		if (p_index >= 256 && p_index - 256 < binding.type_count) {
			return types[p_index - 256];
		}
		GDScriptDataType result;
		if (p_index >= Variant::VARIANT_MAX) {
			valid = false;
		} else if (p_index) {
			result.kind = GDScriptDataType::BUILTIN;
			result.builtin_type = Variant::Type(p_index);
		}
		return result;
	}

	bool convert(Variant &r_dst, const Variant &p_src, int32_t p_type) {
		if (p_type >= 256) {
			// Release ASSIGN_TYPED_NATIVE and ASSIGN_TYPED_SCRIPT copy the value.
			// Typed container constraints still terminate the current function.
			const GDScriptDataType target_type = type(p_type);
			if (target_type.kind == GDScriptDataType::BUILTIN && !target_type.is_type(p_src)) {
				type_error = true;
				return false;
			}
			VariantInternal::assign_fast(&r_dst, &p_src);
		} else if (p_type <= 0 || p_type == p_src.get_type()) {
			VariantInternal::assign_fast(&r_dst, &p_src);
		} else {
			const Variant *arg = &p_src;
			Variant converted;
			Callable::CallError conversion_error;
			Variant::construct(Variant::Type(p_type), converted, &arg, 1, conversion_error);
			r_dst = converted;
		}
		return valid;
	}
};
} // namespace

static void append_native_type(String &r_text, const GDScriptDataType &p_type) {
	// Match write_data_type's canonical Dictionary[K, Variant] wire representation.
	const bool implicit_value = p_type.builtin_type == Variant::DICTIONARY && p_type.container_element_types.size() == 1;
	r_text += vformat("|%d:%d:%s:%d", int(p_type.kind), int(p_type.builtin_type), p_type.native_type, implicit_value ? 2 : p_type.container_element_types.size());
	for (const GDScriptDataType &element : p_type.container_element_types) {
		append_native_type(r_text, element);
	}
	if (implicit_value) {
		append_native_type(r_text, GDScriptDataType());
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
		if ((entry.literal_bytes && !entry.literals) || (!entry.literal_bytes && (entry.constant_count || entry.type_count)) ||
				entry.literal_bytes > (1u << 26) || entry.name_count > (1u << 20) || (entry.name_count && !entry.names)) {
			return false;
		}
		for (uint32_t j = 0; j < entry.name_count; j++) {
			if (!entry.names[j]) {
				return false;
			}
		}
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
	uint32_t lo = 0;
	uint32_t hi = registry->count;
	const CharString id = p_id.utf8();
	while (lo < hi) {
		uint32_t i = lo + (hi - lo) / 2;
		const GDScriptNative::Binding &entry = registry->bindings[i];
		int order = strcmp(id.get_data(), entry.id);
		if (order == 0) {
			return p_signature == entry.signature ? &entry : nullptr;
		}
		if (order < 0) {
			hi = i;
		} else {
			lo = i + 1;
		}
	}
	return nullptr;
}

bool GDScriptAOT::invoke(const GDScriptNative::Binding &p_native, GDScriptFunction *p_function, Variant *p_stack, Variant *p_members, uint32_t p_member_count, uint32_t p_missing, Suspension &r_suspension, Variant &r_result, Callable::CallError &r_error) {
	NativeCall call{ p_function, p_stack, p_members, p_member_count, r_result, r_error, Variant(), p_function->_constants_ptr, p_function->_global_names_ptr, p_function->native_types.ptr(), p_native, r_suspension };
	GDScriptNative::Frame frame(&call);
	const bool completed = p_native.entry(frame, p_missing);
	if (!completed && call.type_error && call.valid) {
		r_result = p_function->_get_default_variant_for_data_type(p_function->return_type);
		return true;
	}
	return completed && call.valid && r_error.error == Callable::CallError::CALL_OK;
}

namespace GDScriptNative {
uint32_t Frame::resume_point() const {
	const GDScriptFunction::CallState *previous = static_cast<NativeCall *>(state)->suspension.previous;
	return previous ? previous->ip : 0;
}

bool Frame::resumed(Slot p_dst) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	if (!ctx.suspension.previous) {
		return false;
	}
	ctx.target(p_dst) = ctx.suspension.previous->result;
	return ctx.valid;
}

bool Frame::suspend(Slot p_dst, Slot p_src, uint32_t p_resume) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	const Variant &source = ctx.slot(p_src);
	if (source.get_type() == Variant::SIGNAL) {
		ctx.result = source;
	} else {
		if (source.get_type() == Variant::OBJECT) {
			bool freed = false;
			Object *object = source.get_validated_object_with_check(freed);
			if (freed) {
				ctx.valid = false;
				return true;
			}
			if (object && object->is_class_ptr(GDScriptFunctionState::get_class_ptr_static())) {
				ctx.result = Signal(object, SNAME("completed"));
				ctx.suspension.next = p_resume;
				return true;
			}
		}
		ctx.target(p_dst) = source;
		return false;
	}
	ctx.suspension.next = p_resume;
	return true;
}

bool Frame::read_int(Slot p_slot, int64_t &r_value) const {
	const Variant &v = static_cast<NativeCall *>(state)->slot(p_slot);
	if (v.get_type() != Variant::INT) {
		return false;
	}
	r_value = *VariantInternal::get_int(&v);
	return true;
}

bool Frame::read_float(Slot p_slot, double &r_value) const {
	const Variant &v = static_cast<NativeCall *>(state)->slot(p_slot);
	if (v.get_type() != Variant::FLOAT) {
		return false;
	}
	r_value = *VariantInternal::get_float(&v);
	return true;
}

bool Frame::read_bool(Slot p_slot, bool &r_value) const {
	const Variant &v = static_cast<NativeCall *>(state)->slot(p_slot);
	if (v.get_type() != Variant::BOOL) {
		return false;
	}
	r_value = *VariantInternal::get_bool(&v);
	return true;
}

bool Frame::read_vec(Slot p_slot, Int2 &r_value) const {
	const Variant &v = static_cast<NativeCall *>(state)->slot(p_slot);
	if (v.get_type() != Variant::VECTOR2I) {
		return false;
	}
	const Vector2i &vec = *VariantInternal::get_vector2i(&v);
	r_value = { vec.x, vec.y };
	return true;
}

bool Frame::finish_float(double p_value) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	VariantInternal::initialize(&ctx.result, Variant::FLOAT);
	*VariantInternal::get_float(&ctx.result) = p_value;
	return ctx.valid;
}

bool Frame::finish_bool(bool p_value) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	VariantInternal::initialize(&ctx.result, Variant::BOOL);
	*VariantInternal::get_bool(&ctx.result) = p_value;
	return ctx.valid;
}

bool Frame::finish_vec(Int2 p_value) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	ctx.result = Vector2i(p_value.x, p_value.y);
	return ctx.valid;
}

static int64_t slot_index(int64_t p_index, int64_t p_size) {
	return p_index < 0 ? p_index + p_size : p_index;
}

bool Frame::load(Slot p_slot, int64_t p_index, Int2 &r_value) const {
	const Variant &base = static_cast<NativeCall *>(state)->slot(p_slot);
	if (base.get_type() != Variant::ARRAY) {
		return false;
	}
	const Array &array = *VariantInternal::get_array(&base);
	int64_t index = slot_index(p_index, array.size());
	if (index < 0 || index >= array.size()) {
		return false;
	}
	const Variant &v = array[index];
	if (v.get_type() != Variant::VECTOR2I) {
		return false;
	}
	const Vector2i &vec = *VariantInternal::get_vector2i(&v);
	r_value = { vec.x, vec.y };
	return true;
}

bool Frame::load(Slot p_slot, int64_t p_index, double &r_value) const {
	const Variant &base = static_cast<NativeCall *>(state)->slot(p_slot);
	if (base.get_type() != Variant::PACKED_FLOAT64_ARRAY) {
		return false;
	}
	const PackedFloat64Array &array = *VariantInternal::get_float64_array(&base);
	int64_t index = slot_index(p_index, array.size());
	if (index < 0 || index >= array.size()) {
		return false;
	}
	r_value = array[index];
	return true;
}

bool Frame::store(Slot p_slot, int64_t p_index, Int2 p_value) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	Variant &base = ctx.target(p_slot);
	if (base.get_type() != Variant::ARRAY) {
		return false;
	}
	Array &array = *VariantInternal::get_array(&base);
	int64_t index = slot_index(p_index, array.size());
	if (index < 0 || index >= array.size() || array.is_read_only()) {
		return false;
	}
	array.set(index, Vector2i(p_value.x, p_value.y));
	return ctx.valid;
}

bool Frame::store(Slot p_slot, int64_t p_index, double p_value) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	Variant &base = ctx.target(p_slot);
	if (base.get_type() != Variant::PACKED_FLOAT64_ARRAY) {
		return false;
	}
	bool valid = false;
	bool oob = false;
	base.set_indexed(p_index, p_value, valid, oob);
	return valid && !oob && ctx.valid;
}

bool Frame::exact_class() const {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	return *VariantInternal::get_object(&ctx.stack[1]) == ctx.function->get_script();
}

bool Frame::assign_int(Slot p_slot, int64_t p_value) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	Variant &dst = ctx.target(p_slot);
	VariantInternal::initialize(&dst, Variant::INT);
	*VariantInternal::get_int(&dst) = p_value;
	return ctx.valid;
}

bool Frame::finish_int(int64_t p_value) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	VariantInternal::initialize(&ctx.result, Variant::INT);
	*VariantInternal::get_int(&ctx.result) = p_value;
	return ctx.valid;
}

bool Frame::assign(Slot p_dst, Slot p_src, int32_t p_convert) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	return ctx.convert(ctx.target(p_dst), ctx.slot(p_src), p_convert);
}

bool Frame::boolean(Slot p_dst, bool p_value) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	Variant &dst = ctx.target(p_dst);
	VariantInternal::initialize(&dst, Variant::BOOL);
	*VariantInternal::get_bool(&dst) = p_value;
	return ctx.valid;
}

bool Frame::truth(Slot p_src) const {
	const Variant &v = static_cast<NativeCall *>(state)->slot(p_src);
	return v.get_type() == Variant::BOOL ? *VariantInternal::get_bool(&v) : v.booleanize();
}

bool Frame::shared(Slot p_src) const {
	return static_cast<NativeCall *>(state)->slot(p_src).is_shared();
}

bool Frame::test(Slot p_dst, Slot p_src, uint32_t p_type) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	const Variant &src = ctx.slot(p_src);
	if (p_type < 256) {
		return boolean(p_dst, src.get_type() == p_type);
	}
	const GDScriptDataType type = ctx.type(p_type);
	return boolean(p_dst, (type.kind == GDScriptDataType::BUILTIN || src.get_validated_object() != nullptr) && type.is_type(src));
}

bool Frame::cast(Slot p_dst, Slot p_src, uint32_t p_type) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	if (p_type < 256) {
		return assign(p_dst, p_src, p_type);
	}
	return assign(p_dst, ctx.type(p_type).is_type(ctx.slot(p_src)) ? p_src : NIL);
}

bool Frame::evaluate(Slot p_dst, uint32_t p_operator, Slot p_left, Slot p_right) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	const Variant &left = ctx.slot(p_left);
	const Variant &right = ctx.slot(p_right);
	if (p_operator == Variant::OP_NOT && left.get_type() == Variant::BOOL) {
		return boolean(p_dst, !*VariantInternal::get_bool(&left));
	}
	if (left.get_type() == right.get_type()) {
		if (left.get_type() == Variant::INT) {
			const int64_t a = *VariantInternal::get_int(&left);
			const int64_t b = *VariantInternal::get_int(&right);
			switch (p_operator) {
				case Variant::OP_ADD:
					return assign_int(p_dst, int64_t(uint64_t(a) + uint64_t(b)));
				case Variant::OP_SUBTRACT:
					return assign_int(p_dst, int64_t(uint64_t(a) - uint64_t(b)));
				case Variant::OP_MULTIPLY:
					return assign_int(p_dst, int64_t(uint64_t(a) * uint64_t(b)));
				case Variant::OP_BIT_AND:
					return assign_int(p_dst, a & b);
				case Variant::OP_BIT_OR:
					return assign_int(p_dst, a | b);
				case Variant::OP_BIT_XOR:
					return assign_int(p_dst, a ^ b);
				case Variant::OP_SHIFT_RIGHT:
					return uint64_t(b) < 64 && assign_int(p_dst, a >> b);
				case Variant::OP_SHIFT_LEFT:
					return uint64_t(b) < 64 && assign_int(p_dst, int64_t(uint64_t(a) << b));
				case Variant::OP_MODULE:
					return b && assign_int(p_dst, b == -1 ? 0 : a % b);
				case Variant::OP_DIVIDE:
					return b && assign_int(p_dst, b == -1 ? int64_t(0u - uint64_t(a)) : a / b);
				case Variant::OP_EQUAL:
					return boolean(p_dst, a == b);
				case Variant::OP_NOT_EQUAL:
					return boolean(p_dst, a != b);
				case Variant::OP_LESS:
					return boolean(p_dst, a < b);
				case Variant::OP_LESS_EQUAL:
					return boolean(p_dst, a <= b);
				case Variant::OP_GREATER:
					return boolean(p_dst, a > b);
				case Variant::OP_GREATER_EQUAL:
					return boolean(p_dst, a >= b);
			}
		} else if (left.get_type() == Variant::VECTOR2I) {
			const Vector2i a = *VariantInternal::get_vector2i(&left);
			const Vector2i b = *VariantInternal::get_vector2i(&right);
			switch (p_operator) {
				case Variant::OP_EQUAL:
					return boolean(p_dst, a == b);
				case Variant::OP_NOT_EQUAL:
					return boolean(p_dst, a != b);
				case Variant::OP_ADD:
					ctx.target(p_dst) = Vector2i(int32_t(uint32_t(a.x) + uint32_t(b.x)), int32_t(uint32_t(a.y) + uint32_t(b.y)));
					return ctx.valid;
			}
		} else if (left.get_type() == Variant::FLOAT) {
			const double a = *VariantInternal::get_float(&left);
			const double b = *VariantInternal::get_float(&right);
			switch (p_operator) {
				case Variant::OP_LESS:
					return boolean(p_dst, a < b);
				case Variant::OP_GREATER:
					return boolean(p_dst, a > b);
				case Variant::OP_LESS_EQUAL:
					return boolean(p_dst, a <= b);
				case Variant::OP_GREATER_EQUAL:
					return boolean(p_dst, a >= b);
				case Variant::OP_ADD:
				case Variant::OP_SUBTRACT:
				case Variant::OP_MULTIPLY: {
					Variant &dst = ctx.target(p_dst);
					VariantInternal::initialize(&dst, Variant::FLOAT);
					*VariantInternal::get_float(&dst) = p_operator == Variant::OP_ADD ? a + b : (p_operator == Variant::OP_SUBTRACT ? a - b : a * b);
					return ctx.valid;
				}
			}
		}
	}
	bool valid = false;
	Variant result;
	Variant::evaluate(Variant::Operator(p_operator), left, right, result, valid);
	if (valid) {
		ctx.target(p_dst) = result;
	}
	return valid && ctx.valid;
}

bool Frame::get(Slot p_dst, Slot p_base, Slot p_index) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	bool valid = false;
	const Variant &base = ctx.slot(p_base);
	const Variant &key = ctx.slot(p_index);
	if (base.get_type() == Variant::ARRAY && key.get_type() == Variant::INT) {
		const Array &array = *VariantInternal::get_array(&base);
		int64_t index = slot_index(*VariantInternal::get_int(&key), array.size());
		if (index >= 0 && index < array.size()) {
			VariantInternal::assign_safe_fast(&ctx.target(p_dst), &array[index]);
			return ctx.valid;
		}
	}
	if (base.get_type() == Variant::DICTIONARY) {
		const Variant *value = VariantInternal::get_dictionary(&base)->getptr(key);
		if (value) {
			VariantInternal::assign_safe_fast(&ctx.target(p_dst), value);
			return ctx.valid;
		}
	}
	ctx.target(p_dst) = base.get(key, &valid);
	return ctx.valid;
}

bool Frame::set(Slot p_base, Slot p_index, Slot p_value) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	bool valid = false;
	ctx.slot(p_base).set(ctx.slot(p_index), ctx.slot(p_value), &valid);
	return ctx.valid;
}

bool Frame::get_named(Slot p_dst, Slot p_base, uint32_t p_name) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	bool valid = false;
	const Variant &base = ctx.slot(p_base);
	const StringName &name = ctx.name(p_name);
	if (base.get_type() == Variant::VECTOR2I) {
		if (name == SNAME("x")) {
			return assign_int(p_dst, VariantInternal::get_vector2i(&base)->x);
		}
		if (name == SNAME("y")) {
			return assign_int(p_dst, VariantInternal::get_vector2i(&base)->y);
		}
	}
	ctx.target(p_dst) = base.get_named(name, valid);
	return ctx.valid;
}

bool Frame::set_named(Slot p_base, uint32_t p_name, Slot p_src) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	bool valid = false;
	ctx.slot(p_base).set_named(ctx.name(p_name), ctx.slot(p_src), valid);
	return ctx.valid;
}

template <typename F>
static bool invoke_with_args(NativeCall &p_ctx, Slot p_dst, Args p_args, F p_call) {
	const Variant *small[8];
	Vector<const Variant *> large;
	const Variant **args = small;
	if (p_args.size() > 8) {
		large.resize(p_args.size());
		args = large.ptrw();
	}
	int count = 0;
	for (Slot slot : p_args) {
		args[count++] = &p_ctx.slot(slot);
	}
	Variant result;
	p_call(args, count, result);
	// The VM uses an independent CallError per invocation. In release the
	// returned Variant (including utility diagnostics) is still observable.
	p_ctx.error.error = Callable::CallError::CALL_OK;
	if (!p_ctx.valid) {
		return false;
	}
	if (p_dst != NIL) {
		p_ctx.target(p_dst) = std::move(result);
	}
	return p_ctx.valid;
}

bool Frame::call(Slot p_dst, Slot p_base, uint32_t p_method, Args p_args) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	Variant &base = ctx.slot(p_base);
	const StringName &method = ctx.name(p_method);
	if (base.get_type() == Variant::DICTIONARY) {
		const Dictionary *dict = VariantInternal::get_dictionary(&base);
		if (p_args.size() == 2 && method == SNAME("get")) {
			const Variant *value = dict->getptr(ctx.slot(*p_args.begin()));
			VariantInternal::assign_safe_fast(&ctx.target(p_dst), value ? value : &ctx.slot(p_args.begin()[1]));
			return ctx.valid;
		}
		if (p_args.size() == 1 && method == SNAME("has")) {
			return boolean(p_dst, dict->has(ctx.slot(*p_args.begin())));
		}
	}
	if (base.get_type() == Variant::CALLABLE && p_args.size() == 0 && method == SNAME("is_valid")) {
		return boolean(p_dst, VariantInternal::get_callable(&base)->is_valid());
	}
	if (base.get_type() == Variant::ARRAY && p_args.size() == 0 && method == SNAME("size")) {
		return assign_int(p_dst, VariantInternal::get_array(&base)->size());
	}
	return invoke_with_args(ctx, p_dst, p_args, [&](const Variant **p_values, int p_count, Variant &r_result) {
		if (base.get_type() == Variant::OBJECT && ctx.valid) {
			Object *object = base.is_ref_counted() ? *VariantInternal::get_object(&base) : base.get_validated_object();
			ScriptInstance *instance = object ? object->get_script_instance() : nullptr;
			if (instance && instance->get_language() == GDScriptLanguage::get_singleton() && !instance->is_placeholder()) {
				GDScriptInstance *gds = static_cast<GDScriptInstance *>(instance);
				const GDScript *script = gds->get_script_ptr();
				if (script && script->is_valid()) {
					GDScriptFunction *fn = ctx.function->_resolve_gdscript_call_cached(p_method, script);
					if (fn) {
						r_result = fn->call(gds, p_values, p_count, ctx.error);
						return;
					}
				}
			}
		}
		base.callp(method, p_values, p_count, r_result, ctx.error);
	});
}

bool Frame::utility(Slot p_dst, uint32_t p_name, Args p_args) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	return invoke_with_args(ctx, p_dst, p_args, [&](const Variant **p_values, int p_count, Variant &r_result) {
		Variant::call_utility_function(ctx.name(p_name), &r_result, p_values, p_count, ctx.error);
	});
}

bool Frame::construct(Slot p_dst, uint32_t p_type, Args p_args) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	return invoke_with_args(ctx, p_dst, p_args, [&](const Variant **p_values, int p_count, Variant &r_result) {
		Variant::construct(Variant::Type(p_type), r_result, p_values, p_count, ctx.error);
	});
}

bool Frame::script_utility(Slot p_dst, uint32_t p_name, Args p_args) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	GDScriptUtilityFunctions::FunctionPtr function = GDScriptUtilityFunctions::get_function(ctx.name(p_name));
	return function && invoke_with_args(ctx, p_dst, p_args, [&](const Variant **p_values, int p_count, Variant &r_result) {
		function(&r_result, p_values, p_count, ctx.error);
	});
}

bool Frame::builtin_static(Slot p_dst, uint32_t p_type, uint32_t p_name, Args p_args) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	return invoke_with_args(ctx, p_dst, p_args, [&](const Variant **p_values, int p_count, Variant &r_result) {
		Variant::call_static(Variant::Type(p_type), ctx.name(p_name), p_values, p_count, r_result, ctx.error);
	});
}

bool Frame::native_static(Slot p_dst, uint32_t p_class, uint32_t p_name, Args p_args) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	MethodBind *bind = ClassDB::get_method(ctx.name(p_class), ctx.name(p_name));
	return bind && bind->is_static() && invoke_with_args(ctx, p_dst, p_args, [&](const Variant **p_values, int p_count, Variant &r_result) {
		r_result = bind->call(nullptr, p_values, p_count, ctx.error);
	});
}

bool Frame::script_static(Slot p_value, Slot p_class, uint32_t p_index, bool p_set) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	GDScript *script = Object::cast_to<GDScript>(ctx.slot(p_class).get_validated_object());
	if (!script || p_index >= uint32_t(script->static_variables.size())) {
		return false;
	}
	if (p_set) {
		script->static_variables.write[p_index] = ctx.slot(p_value);
	} else {
		ctx.target(p_value) = script->static_variables[p_index];
	}
	return ctx.valid;
}

bool Frame::global(Slot p_dst, uint32_t p_name) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	GDScriptLanguage *language = GDScriptLanguage::get_singleton();
	const int *index = language->get_global_map().getptr(ctx.name(p_name));
	if (!index || *index < 0 || *index >= language->get_global_array_size()) {
		return false;
	}
	ctx.target(p_dst) = language->get_global_array()[*index];
	return ctx.valid;
}

bool Frame::member(Slot p_value, uint32_t p_name, bool p_set) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	Object *owner = ctx.slot(0).get_validated_object();
	bool valid = false;
	if (!owner) {
		return false;
	}
	if (p_set) {
		ClassDB::set_property(owner, ctx.name(p_name), ctx.slot(p_value), &valid);
	} else {
		valid = ClassDB::get_property(owner, ctx.name(p_name), ctx.target(p_value));
	}
	return ctx.valid && valid;
}

bool Frame::super_call(Slot p_dst, uint32_t p_method, Args p_args) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	const StringName &method = ctx.name(p_method);
	Object *owner = ctx.stack[0].get_validated_object();
	ScriptInstance *instance = owner ? owner->get_script_instance() : nullptr;
	if (instance && (instance->get_language() != GDScriptLanguage::get_singleton() || instance->is_placeholder())) {
		return false;
	}
	return invoke_with_args(ctx, p_dst, p_args, [&](const Variant **p_values, int p_count, Variant &r_result) {
		GDScript *script = ctx.function->get_script();
		while (script->base.is_valid()) {
			script = script->base.ptr();
			GDScriptFunction **fn = script->member_functions.getptr(method);
			if (fn) {
				r_result = (*fn)->call(static_cast<GDScriptInstance *>(instance), p_values, p_count, ctx.error);
				return;
			}
		}
		if (method == SNAME("_init")) {
			return;
		}
		MethodBind *bind = script->native.is_valid() ? ClassDB::get_method(script->native->get_name(), method) : nullptr;
		if (bind && owner) {
			r_result = bind->call(owner, p_values, p_count, ctx.error);
		} else {
			ctx.valid = false;
		}
	});
}

bool Frame::lambda(Slot p_dst, uint32_t p_index, Args p_captures, bool p_self) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	if (p_index >= uint32_t(ctx.function->_lambdas_count)) {
		return false;
	}
	GDScriptFunction *fn = ctx.function->_lambdas_ptr[p_index];
	GDScript *script = ctx.function->get_script();
	const GDScript::LambdaInfo *info = script->lambda_info.getptr(fn);
	if (!info || info->use_self != p_self || uint32_t(info->capture_count) != p_captures.size()) {
		return false;
	}
	Vector<Variant> captures;
	captures.resize(p_captures.size());
	int index = 0;
	for (Slot slot : p_captures) {
		captures.write[index++] = ctx.slot(slot);
	}
	if (p_self) {
		Object *owner = ctx.stack[0].get_validated_object();
		if (!owner) {
			return false;
		}
		if (owner->is_ref_counted()) {
			ctx.target(p_dst) = Callable(memnew(GDScriptLambdaSelfCallable(Ref<RefCounted>(static_cast<RefCounted *>(owner)), fn, std::move(captures))));
		} else {
			ctx.target(p_dst) = Callable(memnew(GDScriptLambdaSelfCallable(owner, fn, std::move(captures))));
		}
	} else {
		ctx.target(p_dst) = Callable(memnew(GDScriptLambdaCallable(Ref<GDScript>(script), fn, std::move(captures))));
	}
	return ctx.valid;
}

bool Frame::range(Slot p_value, Slot p_from, Slot p_to, Slot p_step, bool p_first, bool &r_more) {
	int64_t i, end, step;
	if (!read_int(p_from, i) || !read_int(p_to, end) || !read_int(p_step, step)) {
		return false;
	}
	if (!p_first && __builtin_add_overflow(i, step, &i)) {
		r_more = false;
		return true;
	}
	r_more = step > 0 ? i < end : (step < 0 && i > end);
	return !r_more || (assign_int(p_from, i) && assign_int(p_value, i));
}

bool Frame::array(Slot p_dst, uint32_t p_type, Args p_args) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	Array result;
	if (p_type) {
		const GDScriptDataType type = ctx.type(p_type);
		result.set_typed(type.builtin_type, type.native_type, type.script_type ? Variant(type.script_type) : Variant());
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
		const GDScriptDataType key = ctx.type(p_key);
		const GDScriptDataType value = ctx.type(p_value);
		result.set_typed(key.builtin_type, key.native_type, key.script_type ? Variant(key.script_type) : Variant(),
				value.builtin_type, value.native_type, value.script_type ? Variant(value.script_type) : Variant());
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
	if (p_convert == Variant::OBJECT || p_convert == Variant::ARRAY || p_convert == Variant::DICTIONARY) {
		if (!ctx.function->return_type.is_type(ctx.slot(p_value))) {
			ctx.type_error = true;
			return false;
		}
		p_convert = -1;
	}
	if (p_convert > 0 && !Variant::can_convert_strict(ctx.slot(p_value).get_type(), Variant::Type(p_convert))) {
		ctx.type_error = true;
		return false;
	}
	return ctx.convert(ctx.result, ctx.slot(p_value), p_convert);
}
} // namespace GDScriptNative
