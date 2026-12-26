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
	Variant discard;
	Variant *constants;
	const StringName *names;
	const GDScriptDataType *types;
	const GDScriptNative::Binding &binding;
	GDScriptAOT::Suspension &suspension;
	bool valid = true;
	bool type_error = false;
	const Variant **borrowed = nullptr;
	const GDScript *receiver = nullptr;
	bool miss = false;

	const Variant &input(uint32_t p_slot) {
		if (!stack && p_slot >= 3 && p_slot - 3 < uint32_t(function->get_argument_count())) {
			return *borrowed[p_slot - 3];
		}
		return slot(p_slot);
	}

	const StringName &name(uint32_t p_index) {
		if (unlikely(p_index >= binding.name_count)) {
			valid = false;
			static const StringName empty;
			return empty;
		}
		return names[p_index];
	}

	Variant &slot(uint32_t p_slot) {
		if (likely(stack && p_slot < binding.slots)) {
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

	bool check_reference(const Variant &p_src, int32_t p_type) {
		if (p_type >= 256) {
			// Release ASSIGN_TYPED_NATIVE and ASSIGN_TYPED_SCRIPT copy the value.
			// Typed container constraints still terminate the current function.
			if (unlikely(uint32_t(p_type - 256) >= binding.type_count)) {
				valid = false;
				return false;
			}
			const GDScriptDataType &target_type = types[p_type - 256];
			if (target_type.kind == GDScriptDataType::BUILTIN && !target_type.is_type(p_src)) {
				type_error = true;
				return false;
			}
		}
		return valid;
	}

	bool convert(Variant &r_dst, const Variant &p_src, int32_t p_type) {
		if (p_type >= 256) {
			if (!check_reference(p_src, p_type)) {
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

namespace {
// Most exports resolve thousands of small methods at startup. Build the same
// canonical decimal fields without formatting Variants or copying MethodInfo.
class NativeSignature {
	LocalVector<char32_t> chars;

public:
	explicit NativeSignature(uint32_t p_length) {
		chars.reserve(p_length + 192);
	}

	void separator(char32_t p_separator) {
		chars.push_back(p_separator);
	}

	void text(const String &p_text) {
		const uint32_t offset = chars.size();
		chars.resize(offset + p_text.length());
		if (!p_text.is_empty()) {
			memcpy(chars.ptr() + offset, p_text.ptr(), p_text.length() * sizeof(char32_t));
		}
	}

	void number(uint32_t p_number, char32_t p_separator = ':') {
		chars.push_back(p_separator);
		char32_t digits[10];
		int n = 0;
		do {
			digits[n++] = '0' + p_number % 10;
			p_number /= 10;
		} while (p_number);
		while (n) {
			chars.push_back(digits[--n]);
		}
	}

	void field(const String &p_name) {
		chars.push_back(':');
		text(p_name);
	}

	void type(const GDScriptDataType &p_type) {
		// Match write_data_type's canonical Dictionary[K, Variant] wire representation.
		const bool implicit_value = p_type.builtin_type == Variant::DICTIONARY && p_type.container_element_types.size() == 1;
		number(p_type.kind, '|');
		number(p_type.builtin_type);
		field(p_type.native_type);
		number(implicit_value ? 2 : p_type.container_element_types.size());
		for (const GDScriptDataType &element : p_type.container_element_types) {
			type(element);
		}
		if (implicit_value) {
			type(GDScriptDataType());
		}
	}

	void property(const PropertyInfo &p_property) {
		number(p_property.type, '|');
		field(p_property.class_name);
		number(p_property.hint);
		field(p_property.hint_string);
		number(p_property.usage);
	}

	String digest() const {
		return String::utf32_unchecked(Span(chars.ptr(), chars.size())).sha256_text();
	}
};
} // namespace

String GDScriptAOT::signature(const GDScriptFunction *p_function, const String &p_path) {
	const MethodInfo &method = p_function->method_info;
	NativeSignature sig(p_path.length());
	sig.text(p_path);
	sig.separator('|');
	sig.text(p_function->get_script()->get_fully_qualified_name());
	sig.separator(':');
	sig.separator(':');
	sig.text(method.name);
	sig.number(method.flags, '|');
	sig.number(method.arguments.size(), '|');
	sig.number(method.default_arguments.size(), '|');
	for (const PropertyInfo &argument : method.arguments) {
		sig.property(argument);
	}
	sig.property(method.return_val);
	for (const GDScriptDataType &type : p_function->argument_types) {
		sig.type(type);
	}
	sig.type(p_function->return_type);
	return sig.digest();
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
	if (p_id.length() != 64) {
		return nullptr;
	}
	char id[65];
	for (int j = 0; j < 64; ++j) {
		const char32_t c = p_id[j];
		if (c > 127) {
			return nullptr;
		}
		id[j] = char(c);
	}
	id[64] = 0;
	while (lo < hi) {
		uint32_t i = lo + (hi - lo) / 2;
		const GDScriptNative::Binding &entry = registry->bindings[i];
		int order = memcmp(id, entry.id, 64);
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
	NativeCall call{ p_function, p_stack, p_members, p_member_count, r_result, Variant(), p_function->_constants_ptr, p_function->_global_names_ptr, p_function->native_types.ptr(), p_native, r_suspension };
	GDScriptNative::Frame frame(&call);
	const bool completed = p_native.entry(frame, p_missing);
	if (!completed && call.type_error && call.valid) {
		// External calls break out with NIL on a container mismatch. A
		// nested, inline script call instead has a typed result slot.
		r_result = Variant();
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
	VariantInternal::assign_safe_fast(&ctx.target(p_dst), &ctx.suspension.previous->result);
	return ctx.valid;
}

bool Frame::suspend(Slot p_dst, Slot p_src, uint32_t p_resume) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	const Variant &source = ctx.slot(p_src);
	if (source.get_type() == Variant::SIGNAL) {
		VariantInternal::initialize(&ctx.result, Variant::SIGNAL);
		*VariantInternal::get_signal(&ctx.result) = *VariantInternal::get_signal(&source);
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
	const Variant &v = static_cast<NativeCall *>(state)->input(p_slot);
	if (v.get_type() != Variant::INT) {
		return false;
	}
	r_value = *VariantInternal::get_int(&v);
	return true;
}

bool Frame::read_float(Slot p_slot, double &r_value) const {
	const Variant &v = static_cast<NativeCall *>(state)->input(p_slot);
	if (v.get_type() != Variant::FLOAT) {
		return false;
	}
	r_value = *VariantInternal::get_float(&v);
	return true;
}

bool Frame::read_bool(Slot p_slot, bool &r_value) const {
	const Variant &v = static_cast<NativeCall *>(state)->input(p_slot);
	if (v.get_type() != Variant::BOOL) {
		return false;
	}
	r_value = *VariantInternal::get_bool(&v);
	return true;
}

bool Frame::read_vec(Slot p_slot, Int2 &r_value) const {
	const Variant &v = static_cast<NativeCall *>(state)->input(p_slot);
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

static const Variant *array_item(const Variant &p_base, int64_t p_index) {
	if (p_base.get_type() != Variant::ARRAY) {
		return nullptr;
	}
	const Array &array = *VariantInternal::get_array(&p_base);
	int64_t index = slot_index(p_index, array.size());
	return index >= 0 && index < array.size() ? &array[index] : nullptr;
}

bool Frame::load(Slot p_slot, int64_t p_index, int64_t &r_value) const {
	const Variant *item = array_item(static_cast<NativeCall *>(state)->slot(p_slot), p_index);
	if (!item || item->get_type() != Variant::INT) {
		return false;
	}
	r_value = *VariantInternal::get_int(item);
	return true;
}

bool Frame::load(Slot p_slot, int64_t p_index, bool &r_value) const {
	const Variant *item = array_item(static_cast<NativeCall *>(state)->slot(p_slot), p_index);
	if (!item || item->get_type() != Variant::BOOL) {
		return false;
	}
	r_value = *VariantInternal::get_bool(item);
	return true;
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
		const Variant *item = array_item(base, p_index);
		if (!item || item->get_type() != Variant::FLOAT) {
			return false;
		}
		r_value = *VariantInternal::get_float(item);
		return true;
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
	if (array.get_typed_builtin() == Variant::VECTOR2I && array[index].get_type() == Variant::VECTOR2I) {
		*VariantInternal::get_vector2i(&array[index]) = Vector2i(p_value.x, p_value.y);
	} else {
		array.set(index, Vector2i(p_value.x, p_value.y));
	}
	return ctx.valid;
}

bool Frame::store(Slot p_slot, int64_t p_index, double p_value) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	Variant &base = ctx.target(p_slot);
	if (base.get_type() != Variant::PACKED_FLOAT64_ARRAY) {
		return false;
	}
	PackedFloat64Array &items = *VariantInternal::get_float64_array(&base);
	int64_t index = slot_index(p_index, items.size());
	if (index < 0 || index >= items.size()) {
		return false;
	}
	items.set(index, p_value);
	return ctx.valid;
}

bool Frame::exact_class() const {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	if (!ctx.stack) {
		return ctx.receiver == ctx.function->get_script();
	}
	return *VariantInternal::get_object(&ctx.stack[1]) == ctx.function->get_script();
}

bool Frame::boxed() const {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	ctx.miss = !ctx.stack;
	return !ctx.miss;
}

bool Frame::assign_int(Slot p_slot, int64_t p_value) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	Variant &dst = ctx.target(p_slot);
	if (unlikely(dst.get_type() != Variant::INT)) {
		VariantInternal::initialize(&dst, Variant::INT);
	}
	*VariantInternal::get_int(&dst) = p_value;
	return ctx.valid;
}

bool Frame::finish_int(int64_t p_value) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	VariantInternal::initialize(&ctx.result, Variant::INT);
	*VariantInternal::get_int(&ctx.result) = p_value;
	return ctx.valid;
}

bool Frame::take(Slot p_dst, Slot p_src, int32_t p_convert) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	// Both operands are distinct owned slots in this stack. The compiler
	// has proved that the source is cleared directly after assignment.
	if (unlikely(!ctx.stack || p_dst < 3 || p_src < 3 || p_dst == p_src || p_dst >= ctx.binding.slots || p_src >= ctx.binding.slots)) {
		return false;
	}
	Variant &src = ctx.stack[p_src];
	if (p_convert > 0 && p_convert < 256 && p_convert != src.get_type()) {
		if (!ctx.convert(ctx.stack[p_dst], src, p_convert)) {
			return false;
		}
		VariantInternal::clear(&src);
	} else {
		if (!ctx.check_reference(src, p_convert)) {
			return false;
		}
		VariantInternal::assign_move_fast(ctx.stack + p_dst, src);
	}
	return ctx.valid;
}

bool Frame::lookup(Slot p_dst, Slot p_base, Slot p_key) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	const Variant &base = ctx.slot(p_base);
	if (unlikely(base.get_type() != Variant::DICTIONARY)) {
		ctx.valid = false;
		return false;
	}
	const Variant *found = VariantInternal::get_dictionary(&base)->getptr(ctx.slot(p_key));
	if (found) {
		VariantInternal::assign_safe_fast(&ctx.target(p_dst), found);
	}
	return ctx.valid && found != nullptr;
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
	if (unlikely(p_type - 256 >= ctx.binding.type_count)) {
		return false;
	}
	const GDScriptDataType &type = ctx.types[p_type - 256];
	if (type.kind == GDScriptDataType::NATIVE) {
		const Object *obj = src.get_type() == Variant::OBJECT && src.is_ref_counted() ? *VariantInternal::get_object(&src) : src.get_validated_object();
		return boolean(p_dst, obj && obj->is_class(type.native_type));
	}
	return boolean(p_dst, (type.kind == GDScriptDataType::BUILTIN || src.get_validated_object() != nullptr) && type.is_type(src));
}

bool Frame::cast(Slot p_dst, Slot p_src, uint32_t p_type) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	const Variant &src = ctx.slot(p_src);
	bool freed = false;
	const Object *obj = src.get_type() == Variant::OBJECT && src.is_ref_counted() ? *VariantInternal::get_object(&src) : src.get_validated_object_with_check(freed);
	if (freed) {
		ctx.function->_report_runtime_error("Trying to cast a freed object.");
		ctx.type_error = true;
		return false;
	}
	if (p_type < 256) {
		const Variant *arg = &src;
		Callable::CallError err;
		Variant converted;
		Variant::construct(Variant::Type(p_type), converted, &arg, 1, err);
		if (err.error != Callable::CallError::CALL_OK) {
			ctx.function->_report_runtime_error("Invalid cast: could not convert value to '" + Variant::get_type_name(Variant::Type(p_type)) + "'.");
			ctx.type_error = true;
			return false;
		}
		ctx.target(p_dst) = std::move(converted);
		return ctx.valid;
	}
	if (unlikely(p_type - 256 >= ctx.binding.type_count)) {
		return false;
	}
	const GDScriptDataType &type = ctx.types[p_type - 256];
	if (type.kind != GDScriptDataType::BUILTIN && src.get_type() != Variant::OBJECT && src.get_type() != Variant::NIL) {
		ctx.function->_report_runtime_error("Invalid cast: can't convert a non-object value to an object type.");
		ctx.type_error = true;
		return false;
	}
	if (type.kind == GDScriptDataType::NATIVE) {
		return assign(p_dst, !obj || obj->is_class(type.native_type) ? p_src : NIL);
	}
	return assign(p_dst, type.is_type(src) ? p_src : NIL);
}

bool Frame::evaluate(Slot p_dst, uint32_t p_operator, Slot p_left, Slot p_right) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	const Variant &left = ctx.slot(p_left);
	const Variant &right = ctx.slot(p_right);
	if ((p_operator == Variant::OP_EQUAL || p_operator == Variant::OP_NOT_EQUAL) && right.get_type() == Variant::NIL && (left.get_type() == Variant::OBJECT || left.get_type() == Variant::NIL)) {
		const bool present = left.get_type() == Variant::OBJECT && (left.is_ref_counted() ? *VariantInternal::get_object(&left) != nullptr : left.get_validated_object() != nullptr);
		return boolean(p_dst, p_operator == Variant::OP_NOT_EQUAL ? present : !present);
	}
	if (p_operator == Variant::OP_IN && right.get_type() == Variant::DICTIONARY) {
		return boolean(p_dst, VariantInternal::get_dictionary(&right)->has(left));
	}
	if (p_operator == Variant::OP_NOT && left.get_type() == Variant::BOOL) {
		return boolean(p_dst, !*VariantInternal::get_bool(&left));
	}
	if (p_operator == Variant::OP_MULTIPLY && left.get_type() == Variant::TRANSFORM2D) {
		const Transform2D &xform = *VariantInternal::get_transform2d(&left);
		if (right.get_type() == Variant::RECT2) {
			ctx.target(p_dst) = xform.xform(*VariantInternal::get_rect2(&right));
			return ctx.valid;
		}
		if (right.get_type() == Variant::VECTOR2) {
			ctx.target(p_dst) = xform.xform(*VariantInternal::get_vector2(&right));
			return ctx.valid;
		}
	}
	if (p_operator == Variant::OP_MULTIPLY && left.get_type() == Variant::VECTOR2 && right.get_type() == Variant::FLOAT) {
		ctx.target(p_dst) = *VariantInternal::get_vector2(&left) * *VariantInternal::get_float(&right);
		return ctx.valid;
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
					if (!b) {
						break;
					}
					return assign_int(p_dst, b == -1 ? 0 : a % b);
				case Variant::OP_DIVIDE:
					if (!b) {
						break;
					}
					return assign_int(p_dst, b == -1 ? int64_t(0u - uint64_t(a)) : a / b);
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
		} else if (left.get_type() == Variant::VECTOR2) {
			const Vector2 a = *VariantInternal::get_vector2(&left);
			const Vector2 b = *VariantInternal::get_vector2(&right);
			switch (p_operator) {
				case Variant::OP_ADD:
					ctx.target(p_dst) = a + b;
					return ctx.valid;
				case Variant::OP_SUBTRACT:
					ctx.target(p_dst) = a - b;
					return ctx.valid;
				case Variant::OP_MULTIPLY:
					ctx.target(p_dst) = a * b;
					return ctx.valid;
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
	} else if (p_operator == Variant::OP_DIVIDE || p_operator == Variant::OP_MODULE) {
		ctx.function->_report_runtime_error(String(result) + " in operator '" + Variant::get_operator_name(Variant::Operator(p_operator)) + "'.");
		ctx.type_error = true;
	}
	return valid && ctx.valid;
}

bool Frame::get_default(Slot p_dst, Slot p_base, Slot p_index, Slot p_default) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	const Variant &base = ctx.slot(p_base);
	if (base.get_type() != Variant::DICTIONARY) {
		return false;
	}
	const Variant *value = VariantInternal::get_dictionary(&base)->getptr(ctx.slot(p_index));
	VariantInternal::assign_safe_fast(&ctx.target(p_dst), value ? value : &ctx.slot(p_default));
	return ctx.valid;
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
	Variant &base = ctx.slot(p_base);
	if (base.get_type() == Variant::DICTIONARY) {
		VariantInternal::get_dictionary(&base)->set(ctx.slot(p_index), ctx.slot(p_value));
	} else {
		base.set(ctx.slot(p_index), ctx.slot(p_value), &valid);
	}
	return ctx.valid;
}

bool Frame::map_get(Slot p_slot, int64_t p_key, int64_t &r_value) {
	const Variant &dict = static_cast<NativeCall *>(state)->slot(p_slot);
	if (dict.get_type() != Variant::DICTIONARY) {
		return false;
	}
	const Variant *value = VariantInternal::get_dictionary(&dict)->getptr(p_key);
	if (!value || value->get_type() != Variant::INT) {
		return false;
	}
	r_value = *VariantInternal::get_int(value);
	return true;
}

bool Frame::map_set(Slot p_slot, int64_t p_key, int64_t p_value) {
	Variant &dict = static_cast<NativeCall *>(state)->slot(p_slot);
	return dict.get_type() == Variant::DICTIONARY && VariantInternal::get_dictionary(&dict)->set(p_key, p_value);
}

bool Frame::unpack(Slot p_x, Slot p_y, Slot p_base) {
	const Variant &base = static_cast<NativeCall *>(state)->slot(p_base);
	if (base.get_type() != Variant::VECTOR2I) {
		return false;
	}
	const Vector2i v = *VariantInternal::get_vector2i(&base);
	return assign_int(p_x, v.x) && assign_int(p_y, v.y);
}

bool Frame::bind_integer(Slot p_base, uint32_t p_name, int64_t *&r_value) {
	return direct_property(NIL, p_base, p_name, false, &r_value);
}

bool Frame::direct_property(Slot p_value, Slot p_base, uint32_t p_name, bool p_write, int64_t **r_integer) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	Variant &base = ctx.slot(p_base);
	if (base.get_type() != Variant::OBJECT || p_name >= ctx.binding.name_count) {
		return false;
	}
	Object *object = base.is_ref_counted() ? *VariantInternal::get_object(&base) : base.get_validated_object();
	ScriptInstance *candidate = object ? object->get_script_instance() : nullptr;
	if (object && !candidate && !r_integer) {
		return p_write ? ctx.function->_set_named_cached_fallback(p_name, &base, &ctx.slot(p_value), object, nullptr, nullptr)
					   : ctx.function->_get_named_cached_fallback(p_name, &base, &ctx.target(p_value), object, nullptr, nullptr);
	}
	if (!candidate || candidate->get_language() != GDScriptLanguage::get_singleton() || candidate->is_placeholder()) {
		return false;
	}
	GDScriptInstance *instance = static_cast<GDScriptInstance *>(candidate);
	const GDScript *script = instance->get_script_ptr();
	if (!script || !script->is_valid()) {
		return false;
	}
	const GDScriptFunction::MemberCacheSlot *field = ctx.function->_lookup_script_member_cache(p_name, script, object);
	if (!field) {
		field = ctx.function->_populate_gdscript_member_cache(p_name, script, object);
	}
	if (field && !r_integer && field->kind != GDScriptFunction::MemberCacheSlot::GDSCRIPT_DIRECT) {
		return p_write ? ctx.function->_set_named_cached_fallback(p_name, &base, &ctx.slot(p_value), object, script, field)
					   : ctx.function->_get_named_cached_fallback(p_name, &base, &ctx.target(p_value), object, script, field);
	}
	if (!field || field->kind != GDScriptFunction::MemberCacheSlot::GDSCRIPT_DIRECT) {
		return false;
	}
	if (r_integer) {
		// Only a closed scalar region with no calls or reference writes can
		// borrow this pointer. The receiver remains rooted by its member.
		if (!base.is_ref_counted() || field->member_data_type->kind != GDScriptDataType::BUILTIN || field->member_data_type->builtin_type != Variant::INT) {
			return false;
		}
		Variant *value = instance->members.ptrw() + field->member_index;
		if (value->get_type() != Variant::INT) {
			return false;
		}
		*r_integer = VariantInternal::get_int(value);
	} else if (p_write) {
		const Variant &source = ctx.slot(p_value);
		if (!field->member_data_type->is_type_exact_fast(source)) {
			return false;
		}
		VariantInternal::assign_fast(instance->members.ptrw() + field->member_index, &source);
	} else {
		VariantInternal::assign_safe_fast(&ctx.target(p_value), instance->members.ptr() + field->member_index);
	}
	return true;
}

bool Frame::get_named(Slot p_dst, Slot p_base, uint32_t p_name) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	bool valid = false;
	const Variant &base = ctx.slot(p_base);
	const StringName &name = ctx.name(p_name);
	if (base.get_type() == Variant::VECTOR2 && (name == SNAME("x") || name == SNAME("y"))) {
		const Vector2 &v = *VariantInternal::get_vector2(&base);
		const double component = name == SNAME("x") ? v.x : v.y;
		Variant &dst = ctx.target(p_dst);
		if (dst.get_type() != Variant::FLOAT) {
			VariantInternal::initialize(&dst, Variant::FLOAT);
		}
		*VariantInternal::get_float(&dst) = component;
		return ctx.valid;
	}
	if (base.get_type() == Variant::RECT2 && (name == SNAME("position") || name == SNAME("size"))) {
		const Rect2 &box = *VariantInternal::get_rect2(&base);
		const Vector2 result = name == SNAME("position") ? box.position : box.size;
		ctx.target(p_dst) = result;
		return ctx.valid;
	}
	if (base.get_type() == Variant::VECTOR2I) {
		if (name == SNAME("x")) {
			return assign_int(p_dst, VariantInternal::get_vector2i(&base)->x);
		}
		if (name == SNAME("y")) {
			return assign_int(p_dst, VariantInternal::get_vector2i(&base)->y);
		}
	}
	if (base.get_type() == Variant::VECTOR3I) {
		const Vector3i &v = *VariantInternal::get_vector3i(&base);
		if (name == SNAME("x")) {
			return assign_int(p_dst, v.x);
		}
		if (name == SNAME("y")) {
			return assign_int(p_dst, v.y);
		}
		if (name == SNAME("z")) {
			return assign_int(p_dst, v.z);
		}
	}
	if (base.get_type() == Variant::OBJECT) {
		if (direct_property(p_dst, p_base, p_name, false)) {
			return ctx.valid;
		}
	} else if (p_name < ctx.binding.name_count && ctx.function->_get_named_cached_fallback(p_name, &base, &ctx.target(p_dst), nullptr, nullptr, nullptr)) {
		return ctx.valid;
	}
	ctx.target(p_dst) = base.get_named(name, valid);
	return ctx.valid;
}

bool Frame::set_named(Slot p_base, uint32_t p_name, Slot p_src) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	bool valid = false;
	if (!direct_property(p_src, p_base, p_name, true)) {
		ctx.slot(p_base).set_named(ctx.name(p_name), ctx.slot(p_src), valid);
	}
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
	Callable::CallError error;
	// The VM uses an independent CallError per invocation. In release the
	// returned Variant (including utility diagnostics) is still observable.
	p_call(args, count, result, error);
	if (!p_ctx.valid || p_ctx.type_error) {
		return false;
	}
	if (p_dst != NIL) {
		VariantInternal::assign_move_fast(&p_ctx.target(p_dst), result);
	}
	return p_ctx.valid;
}

bool Frame::instantiate(Slot p_dst, Slot p_base, uint32_t p_method) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	Variant &base = ctx.slot(p_base);
	if (base.get_type() == Variant::OBJECT && base.is_ref_counted()) {
		Object *object = *VariantInternal::get_object(&base);
		if (object && object->is_class_ptr(GDScript::get_class_ptr_static()) && !object->get_script_instance()) {
			GDScript *script = static_cast<GDScript *>(object);
			if (script->is_valid()) {
				script->ensure_instantiation_cache();
				if (!script->get_cached_initializer()) {
					Callable::CallError error;
					GDScriptInstance *instance = script->_create_instance_without_init(error);
					Variant &dst = ctx.target(p_dst);
					VariantInternal::clear(&dst);
					if (instance) {
						VariantInternal::object_assign_without_ref_unsafe(&dst, instance->owner);
					}
					return ctx.valid;
				}
			}
		}
	}
	return call(p_dst, p_base, p_method, {});
}

bool Frame::vectors(Slot p_slot) {
	const Variant &base = static_cast<NativeCall *>(state)->slot(p_slot);
	if (base.get_type() != Variant::ARRAY) {
		return false;
	}
	const Array &array = *VariantInternal::get_array(&base);
	// Overwriting an arbitrary Variant could run an object destructor that
	// re-enters the script and resizes a borrowed packed array.
	return array.get_typed_builtin() == Variant::VECTOR2I && !array.is_read_only();
}

bool Frame::floats(Slot p_slot, bool p_write, FloatView &r_view) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	Variant &base = ctx.target(p_slot);
	if (base.get_type() != Variant::PACKED_FLOAT64_ARRAY) {
		return false;
	}
	PackedFloat64Array &array = *VariantInternal::get_float64_array(&base);
	r_view.length = array.size();
	r_view.data = p_write ? array.ptrw() : nullptr;
	r_view.read = array.ptr();
	return ctx.valid;
}

bool Frame::size(Slot p_base, int64_t &r_value) {
	const Variant &base = static_cast<NativeCall *>(state)->slot(p_base);
	if (base.get_type() != Variant::ARRAY) {
		return false;
	}
	r_value = VariantInternal::get_array(&base)->size();
	return true;
}

bool Frame::set_and_get(Slot p_dst, Slot p_base, uint32_t p_name, Slot p_src) {
	int64_t *field;
	int64_t value;
	if (read_int(p_src, value) && bind_integer(p_base, p_name, field)) {
		*field = value;
		return assign_int(p_dst, value);
	}
	return set_named(p_base, p_name, p_src) && get_named(p_dst, p_base, p_name);
}

CoreMethod Frame::resolve_method(const char *p_class, uint32_t p_name) const {
	const StringName &name = static_cast<NativeCall *>(state)->name(p_name);
	const StringName owner(String::utf8(p_class));
	if (ClassDB::get_api_type(owner) != ClassDB::API_CORE) {
		return {};
	}
	MethodBind *method = ClassDB::get_method(owner, name);
	if (!method || method->is_static() || method->is_vararg() || method->get_argument_count() > 4 || method->get_instance_class() != owner) {
		return {};
	}
	CoreMethod site;
	site.binding = method;
	site.receiver = ClassDB::get_gdtype(owner);
	site.count = method->get_argument_count();
	if (method->has_return()) {
		site.result = method->get_return_info().type;
		if (site.result == Variant::NIL) {
			return {};
		}
	}
	for (int i = 0; i < site.count; ++i) {
		const PropertyInfo info = method->get_argument_info(i);
		if (info.type == Variant::NIL || info.type == Variant::ARRAY || info.type == Variant::DICTIONARY || info.type == Variant::OBJECT || info.hint == PROPERTY_HINT_RESOURCE_TYPE) {
			return {};
		}
		site.arguments[i] = info.type;
	}
	return site;
}

bool Frame::bound(Slot p_dst, Slot p_base, uint32_t p_method, Args p_args, const CoreMethod &p_site) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	Variant &base = ctx.slot(p_base);
	if (unlikely(!p_site.binding || p_site.count > 4 || p_site.count != p_args.size() || base.get_type() != Variant::OBJECT)) {
		return dispatch(p_dst, p_base, p_method, p_args);
	}
	const MethodBind *method = static_cast<const MethodBind *>(p_site.binding);
	Object *obj = base.is_ref_counted() ? *VariantInternal::get_object(&base) : base.get_validated_object();
	if (unlikely(!obj || (&obj->get_gdtype() != p_site.receiver && !obj->is_class(method->get_instance_class())))) {
		return dispatch(p_dst, p_base, p_method, p_args);
	}
	const Variant *values[4];
	int count = 0;
	for (Slot slot : p_args) {
		const Variant &arg = ctx.slot(slot);
		if (unlikely(arg.get_type() != p_site.arguments[count])) {
			return dispatch(p_dst, p_base, p_method, p_args);
		}
		values[count++] = &arg;
	}
	if (unlikely(!ctx.valid)) {
		return false;
	}
	if (p_site.result == Variant::NIL) {
		method->validated_call(obj, values, nullptr);
		return p_dst == NIL || assign(p_dst, NIL);
	}
	// The method can re-enter script code. Own the result separately
	// so input slots, including a receiver reused as the target, stay live.
	Variant result;
	VariantInternal::initialize(&result, Variant::Type(p_site.result));
	method->validated_call(obj, values, &result);
	if (p_dst != NIL) {
		VariantInternal::assign_move_fast(&ctx.target(p_dst), result);
	}
	return ctx.valid;
}

bool Frame::dispatch(Slot p_dst, Slot p_base, uint32_t p_method, Args p_args) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	Variant &base = ctx.slot(p_base);
	if (base.get_type() == Variant::OBJECT && p_args.size() <= 4 && p_method < ctx.binding.name_count) {
		Object *object = base.is_ref_counted() ? *VariantInternal::get_object(&base) : base.get_validated_object();
		ScriptInstance *candidate = object ? object->get_script_instance() : nullptr;
		GDScriptInstance *instance = nullptr;
		const GDScript *script = nullptr;
		GDScriptFunction *fn = nullptr;
		if (candidate) {
			if (candidate->get_language() != GDScriptLanguage::get_singleton() || candidate->is_placeholder()) {
				return call(p_dst, p_base, p_method, p_args);
			}
			instance = static_cast<GDScriptInstance *>(candidate);
			script = instance->get_script_ptr();
			if (!script || !script->is_valid()) {
				return call(p_dst, p_base, p_method, p_args);
			}
			fn = ctx.function->_resolve_gdscript_call_cached(p_method, script);
			if (fn && ((fn->native_entry && fn->native_entry->leaf) || fn->return_type.has_container_element_types())) {
				return call(p_dst, p_base, p_method, p_args);
			}
		}
		if (object && !fn && p_args.size() == 2 && ctx.name(p_method) == SNAME("get_meta") && !object->is_class_ptr(GDScript::get_class_ptr_static())) {
			const Variant &key = ctx.slot(p_args.begin()[0]);
			if (key.get_type() == Variant::STRING_NAME) {
				Variant result = object->get_meta(*VariantInternal::get_string_name(&key), ctx.slot(p_args.begin()[1]));
				if (p_dst != NIL) {
					VariantInternal::assign_move_fast(&ctx.target(p_dst), result);
				}
				return ctx.valid;
			}
		}
		if (object && (fn || !object->is_class_ptr(GDScript::get_class_ptr_static()))) {
			Variant *args[4];
			int count = 0;
			for (Slot i : p_args) {
				args[count++] = &ctx.slot(i);
			}
			if (unlikely(!ctx.valid)) {
				return false;
			}
			Callable::CallError error;
			if (fn) {
				Variant result = fn->_call_nested(instance, const_cast<const Variant **>(args), count, error);
				if (p_dst != NIL) {
					VariantInternal::assign_move_fast(&ctx.target(p_dst), result);
				}
				return ctx.valid;
			}
#ifndef DEBUG_ENABLED
			if (ctx.function->_try_call_native_cached(p_method, object, script, &base, args, count, p_dst == NIL ? nullptr : &ctx.target(p_dst), error)) {
				return ctx.valid;
			}
#endif
		}
	}
	return call(p_dst, p_base, p_method, p_args);
}

bool Frame::call(Slot p_dst, Slot p_base, uint32_t p_method, Args p_args, bool p_emit_signal) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	Variant &base = ctx.slot(p_base);
	const StringName &method = ctx.name(p_method);
	if (p_emit_signal && base.get_type() == Variant::OBJECT && p_args.size() >= 1 && p_args.size() <= 5 && ctx.valid) {
		const Variant &name = ctx.slot(*p_args.begin());
		Object *obj = base.is_ref_counted() ? *VariantInternal::get_object(&base) : base.get_validated_object();
		if (obj && name.get_type() == Variant::STRING_NAME) {
			const Variant *values[4];
			for (size_t i = 1; i < p_args.size(); ++i) {
				values[i - 1] = &ctx.slot(p_args.begin()[i]);
			}
			const Error error = obj->emit_signalp(*VariantInternal::get_string_name(&name), values, p_args.size() - 1);
			return ctx.valid && (p_dst == NIL || assign_int(p_dst, error));
		}
	}
	if (base.get_type() == Variant::DICTIONARY) {
		const Dictionary *dict = VariantInternal::get_dictionary(&base);
		if ((p_args.size() == 1 || p_args.size() == 2) && method == SNAME("get")) {
			const Variant *value = dict->getptr(ctx.slot(*p_args.begin()));
			VariantInternal::assign_safe_fast(&ctx.target(p_dst), value ? value : &ctx.slot(p_args.size() == 2 ? p_args.begin()[1] : NIL));
			return ctx.valid;
		}
		if (p_args.size() == 1 && method == SNAME("has")) {
			return boolean(p_dst, dict->has(ctx.slot(*p_args.begin())));
		}
	}
	if (base.get_type() == Variant::STRING && !p_args.size() && method == SNAME("is_empty")) {
		return boolean(p_dst, VariantInternal::get_string(&base)->is_empty());
	}
	if (base.get_type() == Variant::VECTOR2 && p_args.size() == 0 && method == SNAME("round")) {
		ctx.target(p_dst) = VariantInternal::get_vector2(&base)->round();
		return ctx.valid;
	}
	if (base.get_type() == Variant::RECT2) {
		const Rect2 &rect = *VariantInternal::get_rect2(&base);
		if (p_args.size() == 0 && method == SNAME("has_area")) {
			return boolean(p_dst, rect.has_area());
		}
		if (p_args.size() == 1 && method == SNAME("intersects")) {
			const Variant &other = ctx.slot(*p_args.begin());
			if (other.get_type() == Variant::RECT2) {
				return boolean(p_dst, rect.intersects(*VariantInternal::get_rect2(&other)));
			}
		}
		if (p_args.size() == 1 && method == SNAME("intersection")) {
			const Variant &other = ctx.slot(*p_args.begin());
			if (other.get_type() == Variant::RECT2) {
				ctx.target(p_dst) = rect.intersection(*VariantInternal::get_rect2(&other));
				return ctx.valid;
			}
		}
	}
	if (base.get_type() == Variant::CALLABLE && p_args.size() == 0 && method == SNAME("is_valid")) {
		return boolean(p_dst, VariantInternal::get_callable(&base)->is_valid());
	}
	if (base.get_type() == Variant::ARRAY || base.get_type() == Variant::PACKED_FLOAT64_ARRAY) {
		Array *array = base.get_type() == Variant::ARRAY ? VariantInternal::get_array(&base) : nullptr;
		PackedFloat64Array *floats = array ? nullptr : VariantInternal::get_float64_array(&base);
		if (array && p_args.size() == 0 && method == SNAME("is_empty")) {
			return boolean(p_dst, array->is_empty());
		}
		if (array && p_args.size() == 1 && method == SNAME("assign") && !array->is_read_only() && ctx.slot(*p_args.begin()).get_type() == Variant::ARRAY) {
			array->assign(*VariantInternal::get_array(&ctx.slot(*p_args.begin())));
			return assign(p_dst, NIL);
		}
		if (array && p_args.size() == 0 && method == SNAME("duplicate")) {
			ctx.target(p_dst) = array->duplicate(false);
			return ctx.valid;
		}
		if (p_args.size() == 0 && method == SNAME("size")) {
			return assign_int(p_dst, array ? array->size() : floats->size());
		}
		if (p_args.size() == 1 && p_dst == NIL) {
			const Variant &arg = ctx.slot(*p_args.begin());
			if (method == SNAME("append")) {
				if (array) {
					Variant copy = arg;
					array->append(copy);
					return ctx.valid;
				}
				if (arg.get_type() == Variant::FLOAT) {
					floats->append(*VariantInternal::get_float(&arg));
					return ctx.valid;
				}
			} else if (method == SNAME("remove_at") && arg.get_type() == Variant::INT) {
				int64_t i = *VariantInternal::get_int(&arg);
				if (i >= 0 && i < (array ? array->size() : floats->size())) {
					if (array) {
						array->remove_at(i);
					} else {
						floats->remove_at(i);
					}
					return ctx.valid;
				}
			}
		}
	}
	return invoke_with_args(ctx, p_dst, p_args, [&](const Variant **p_values, int p_count, Variant &r_result, Callable::CallError &r_error) {
		auto try_leaf = [&](GDScriptFunction *fn, GDScriptInstance *instance, const GDScript *script, const Variant **p_values, int p_count) {
			const Binding *native = fn->native_entry;
			// Generated leaves read scalar arguments before touching members.
			// They cannot suspend, recurse, or escape borrowed slots. A guard
			// miss goes through the ordinary argument conversion path exactly once.
			if (native && native->leaf && p_count == fn->get_argument_count() && !GDScriptLanguage::get_singleton()->should_track_call_stack()) {
				GDScriptAOT::Suspension suspension{ nullptr };
				NativeCall child{ fn, nullptr, instance ? instance->members.ptrw() : nullptr, instance ? uint32_t(instance->members.size()) : 0, r_result, Variant(), nullptr, nullptr, nullptr, *native, suspension };
				child.borrowed = p_values;
				child.receiver = script;
				Frame frame(&child);
				const bool ok = native->entry(frame, 0);
				if (!child.miss) {
					ctx.valid = child.valid && ok;
					return true;
				}
			}
			return false;
		};
		if (base.get_type() == Variant::CALLABLE && method == SNAME("call")) {
			const Callable *callable = VariantInternal::get_callable(&base);
			if (callable->is_custom()) {
				const CallableCustom *custom = callable->get_custom_unchecked();
				if (custom->get_custom_kind() == CallableCustom::CUSTOM_KIND_GDSCRIPT_LAMBDA) {
					const GDScriptLambdaCallable *lambda = static_cast<const GDScriptLambdaCallable *>(custom);
					GDScriptFunction *fn = lambda->get_function();
					const Vector<Variant> &captured = lambda->get_captures();
					const int count = captured.size();
					if (fn && fn->native_entry && !lambda->has_object_captures() && count + p_count <= 8) {
						const Variant *args[8];
						for (int i = 0; i < count; ++i) {
							args[i] = &captured[i];
						}
						for (int i = 0; i < p_count; ++i) {
							args[i + count] = p_values[i];
						}
						if (try_leaf(fn, nullptr, lambda->get_script_ptr(), args, p_count + count)) {
							return;
						}
					}
				}
			} else if (callable->is_standard()) {
				Object *object = ObjectDB::get_instance(callable->get_object_id_standard_unchecked());
				ScriptInstance *candidate = object ? object->get_script_instance() : nullptr;
				const StringName &name = callable->get_method_standard_unchecked();
				if (candidate && name != SNAME("_ready") && name != SNAME("free") && candidate->get_language() == GDScriptLanguage::get_singleton() && !candidate->is_placeholder()) {
					GDScriptInstance *instance = static_cast<GDScriptInstance *>(candidate);
					const GDScript *script = instance->get_script_ptr();
					if (script && script->is_valid()) {
						GDScriptFunction *const *fn = script->get_member_functions().getptr(name);
						if (fn && try_leaf(*fn, instance, script, p_values, p_count)) {
							return;
						}
					}
				}
			}
			callable->callp(p_values, p_count, r_result, r_error);
			if (r_error.error == Callable::CallError::CALL_ERROR_INSTANCE_IS_NULL) {
				ctx.function->_report_runtime_error("Attempt to call function '" + String(base) + "' on a null instance.");
				ctx.type_error = true;
			}
			return;
		}
		if (base.get_type() == Variant::OBJECT && ctx.valid) {
			GDScriptInstance *instance = nullptr;
			const GDScript *script = nullptr;
			if (p_base == 1) {
				script = static_cast<GDScript *>(*VariantInternal::get_object(&base));
			} else {
				Object *object = base.is_ref_counted() ? *VariantInternal::get_object(&base) : base.get_validated_object();
				if (object && method == SNAME("new") && object->is_class_ptr(GDScript::get_class_ptr_static()) && !object->get_script_instance()) {
					r_result = static_cast<GDScript *>(object)->_new(p_values, p_count, r_error);
					return;
				}
				if (object && p_emit_signal && p_count > 0 && p_values[0]->get_type() == Variant::STRING_NAME) {
					r_result = int(object->emit_signalp(*VariantInternal::get_string_name(p_values[0]), p_values + 1, p_count - 1));
					return;
				}
				ScriptInstance *candidate = object ? object->get_script_instance() : nullptr;
#ifndef DEBUG_ENABLED
				if (!candidate && object && !(p_base & CONSTANT) && !object->is_class_ptr(GDScript::get_class_ptr_static()) && ctx.function->_try_call_native_cached(p_method, object, nullptr, &base, const_cast<Variant **>(p_values), p_count, &r_result, r_error)) {
					return;
				}
#endif
				if (candidate && candidate->get_language() == GDScriptLanguage::get_singleton() && !candidate->is_placeholder()) {
					instance = static_cast<GDScriptInstance *>(candidate);
					script = instance->get_script_ptr();
				} else if (!candidate && object && (p_base & CONSTANT) && object->is_class_ptr(GDScript::get_class_ptr_static())) {
					// A script constant dispatches static methods on the resource itself.
					script = static_cast<GDScript *>(object);
				}
			}
			if (script && script->is_valid()) {
				GDScriptFunction *fn = ctx.function->_resolve_gdscript_call_cached(p_method, script);
				if (fn && (instance || fn->is_static())) {
					if (try_leaf(fn, instance, script, p_values, p_count)) {
						return;
					}
					r_result = fn->native_entry && fn->native_entry->synchronous ? fn->_call_nested(instance, p_values, p_count, r_error) : fn->call(instance, p_values, p_count, r_error);
					if (!(p_base & CONSTANT) && r_result.get_type() == Variant::NIL && fn->return_type.has_container_element_types()) {
						r_result = fn->_get_default_variant_for_data_type(fn->return_type);
					}
					return;
				}
			}
		}
#ifndef DEBUG_ENABLED
		if (base.get_type() == Variant::OBJECT && (p_base & CONSTANT) && ctx.valid) {
			Object *object = base.get_validated_object();
			if (object && !object->get_script_instance() && ctx.function->_try_call_native_cached(p_method, object, nullptr, &base, const_cast<Variant **>(p_values), p_count, &r_result, r_error)) {
				return;
			}
		}
#endif
		base.callp(method, p_values, p_count, r_result, r_error);
	});
}

bool Frame::utility(Slot p_dst, uint32_t p_name, Args p_args) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	if (p_args.size() == 1 && ctx.name(p_name) == SNAME("str") && ctx.slot(*p_args.begin()).get_type() == Variant::STRING) {
		return assign(p_dst, *p_args.begin());
	}
	return invoke_with_args(ctx, p_dst, p_args, [&](const Variant **p_values, int p_count, Variant &r_result, Callable::CallError &r_error) {
		Variant::call_utility_function(ctx.name(p_name), &r_result, p_values, p_count, r_error);
	});
}

bool Frame::construct(Slot p_dst, uint32_t p_type, Args p_args) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	if (p_type == Variant::FLOAT && p_args.size() == 1) {
		int64_t number;
		if (read_int(*p_args.begin(), number)) {
			Variant &dst = ctx.target(p_dst);
			VariantInternal::initialize(&dst, Variant::FLOAT);
			*VariantInternal::get_float(&dst) = double(number);
			return ctx.valid;
		}
	}
	if (p_type == Variant::VECTOR2 && p_args.size() == 2) {
		const Variant &x = ctx.slot(p_args.begin()[0]);
		const Variant &y = ctx.slot(p_args.begin()[1]);
		if ((x.get_type() == Variant::FLOAT || x.get_type() == Variant::INT) && (y.get_type() == Variant::FLOAT || y.get_type() == Variant::INT)) {
			const Vector2 result((double)x, (double)y);
			ctx.target(p_dst) = result;
			return ctx.valid;
		}
	}
	if (p_type == Variant::VECTOR3I && p_args.size() == 3) {
		int64_t x, y, z;
		const Slot *args = p_args.begin();
		if (read_int(args[0], x) && read_int(args[1], y) && read_int(args[2], z)) {
			Variant &dst = ctx.target(p_dst);
			VariantInternal::initialize(&dst, Variant::VECTOR3I);
			*VariantInternal::get_vector3i(&dst) = Vector3i(int32_t(x), int32_t(y), int32_t(z));
			return ctx.valid;
		}
	}
	if (p_type == Variant::RECT2 && p_args.size() == 2) {
		const Variant &position = ctx.slot(p_args.begin()[0]);
		const Variant &size = ctx.slot(p_args.begin()[1]);
		if (position.get_type() == Variant::VECTOR2 && size.get_type() == Variant::VECTOR2) {
			const Rect2 value(*VariantInternal::get_vector2(&position), *VariantInternal::get_vector2(&size));
			ctx.target(p_dst) = value;
			return ctx.valid;
		}
	}
	if (p_type == Variant::VECTOR2I && p_args.size() == 2) {
		int64_t x, y;
		if (read_int(*p_args.begin(), x) && read_int(p_args.begin()[1], y)) {
			Variant &dst = ctx.target(p_dst);
			VariantInternal::initialize(&dst, Variant::VECTOR2I);
			*VariantInternal::get_vector2i(&dst) = Vector2i(int32_t(x), int32_t(y));
			return ctx.valid;
		}
	}
	if (p_type == Variant::COLOR && p_args.size() == 4) {
		double r, g, b, a;
		const Slot *args = p_args.begin();
		if (read_float(args[0], r) && read_float(args[1], g) && read_float(args[2], b) && read_float(args[3], a)) {
			Variant &dst = ctx.target(p_dst);
			VariantInternal::initialize(&dst, Variant::COLOR);
			*VariantInternal::get_color(&dst) = Color(r, g, b, a);
			return ctx.valid;
		}
	}
	return invoke_with_args(ctx, p_dst, p_args, [&](const Variant **p_values, int p_count, Variant &r_result, Callable::CallError &r_error) {
		Variant::construct(Variant::Type(p_type), r_result, p_values, p_count, r_error);
	});
}

bool Frame::script_utility(Slot p_dst, uint32_t p_name, Args p_args) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	GDScriptUtilityFunctions::FunctionPtr function = GDScriptUtilityFunctions::get_function(ctx.name(p_name));
	return function && invoke_with_args(ctx, p_dst, p_args, [&](const Variant **p_values, int p_count, Variant &r_result, Callable::CallError &r_error) {
		function(&r_result, p_values, p_count, r_error);
	});
}

bool Frame::builtin_static(Slot p_dst, uint32_t p_type, uint32_t p_name, Args p_args) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	return invoke_with_args(ctx, p_dst, p_args, [&](const Variant **p_values, int p_count, Variant &r_result, Callable::CallError &r_error) {
		Variant::call_static(Variant::Type(p_type), ctx.name(p_name), p_values, p_count, r_result, r_error);
	});
}

bool Frame::native_static(Slot p_dst, uint32_t p_class, uint32_t p_name, Args p_args) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	MethodBind *bind = ClassDB::get_method(ctx.name(p_class), ctx.name(p_name));
	return bind && bind->is_static() && invoke_with_args(ctx, p_dst, p_args, [&](const Variant **p_values, int p_count, Variant &r_result, Callable::CallError &r_error) {
		r_result = bind->call(nullptr, p_values, p_count, r_error);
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
	if (!owner || p_name >= ctx.binding.name_count) {
		return false;
	}
	if (p_set) {
		if (!ctx.function->_set_member_cached(p_name, owner, &ctx.slot(p_value))) {
			ClassDB::set_property(owner, ctx.name(p_name), ctx.slot(p_value), &valid);
		} else {
			valid = true;
		}
	} else {
		valid = ctx.function->_get_member_cached(p_name, owner, &ctx.target(p_value)) || ClassDB::get_property(owner, ctx.name(p_name), ctx.target(p_value));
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
	return invoke_with_args(ctx, p_dst, p_args, [&](const Variant **p_values, int p_count, Variant &r_result, Callable::CallError &r_error) {
		GDScript *script = ctx.function->get_script();
		while (script->base.is_valid()) {
			script = script->base.ptr();
			GDScriptFunction **fn = script->member_functions.getptr(method);
			if (fn) {
				r_result = (*fn)->call(static_cast<GDScriptInstance *>(instance), p_values, p_count, r_error);
				return;
			}
		}
		if (method == SNAME("_init")) {
			return;
		}
		MethodBind *bind = script->native.is_valid() ? ClassDB::get_method(script->native->get_name(), method) : nullptr;
		if (bind && owner) {
			r_result = bind->call(owner, p_values, p_count, r_error);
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
	return invoke_with_args(ctx, p_dst, p_args, [&](const Variant **p_values, int p_count, Variant &r_result, Callable::CallError &r_error) {
		VariantInternal::init_array(&r_result);
		Array *result = VariantInternal::get_array(&r_result);
		if (p_type) {
			const GDScriptDataType type = ctx.type(p_type);
			result->construct_typed_from_variants(type.builtin_type, type.native_type, type.script_type ? Variant(type.script_type) : Variant(), p_values, p_count);
		} else {
			result->construct_from_variants(p_values, p_count);
		}
	});
}

bool Frame::dictionary(Slot p_dst, uint32_t p_key, uint32_t p_value, Args p_args) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	if (p_args.size() % 2) {
		return false;
	}
	return invoke_with_args(ctx, p_dst, p_args, [&](const Variant **p_values, int p_count, Variant &r_result, Callable::CallError &r_error) {
		VariantInternal::init_dictionary(&r_result);
		Dictionary *result = VariantInternal::get_dictionary(&r_result);
		if (p_key || p_value) {
			const GDScriptDataType key = ctx.type(p_key);
			const GDScriptDataType value = ctx.type(p_value);
			result->construct_typed_from_pairs(key.builtin_type, key.native_type, key.script_type ? Variant(key.script_type) : Variant(),
					value.builtin_type, value.native_type, value.script_type ? Variant(value.script_type) : Variant(), p_values, p_count / 2);
		} else {
			result->construct_from_pairs(p_values, p_count / 2);
		}
	});
}

bool Frame::iterate(Slot p_value, Slot p_container, Slot p_counter, bool p_first, bool &r_more) {
	NativeCall &ctx = *static_cast<NativeCall *>(state);
	Variant &container = ctx.slot(p_container);
	Variant &counter = ctx.slot(p_counter);
	bool valid = false;
	if (container.get_type() == Variant::ARRAY || container.get_type() == Variant::INT) {
		int64_t i = 0;
		if (!p_first && (!read_int(p_counter, i) || i == INT64_MAX)) {
			return false;
		}
		i += !p_first;
		if (container.get_type() == Variant::INT) {
			r_more = i < *VariantInternal::get_int(&container);
			return !r_more || (assign_int(p_counter, i) && assign_int(p_value, i));
		}
		const Array &array = *VariantInternal::get_array(&container);
		r_more = i < array.size();
		if (r_more) {
			assign_int(p_counter, i);
			VariantInternal::assign_safe_fast(&ctx.target(p_value), &array[i]);
		}
		return ctx.valid;
	}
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
		ctx.result = ctx.function->_get_default_variant_for_data_type(ctx.function->return_type);
		return ctx.valid;
	}
	return ctx.convert(ctx.result, ctx.slot(p_value), p_convert);
}
} // namespace GDScriptNative
