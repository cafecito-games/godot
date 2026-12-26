/**************************************************************************/
/*  gdscript_native.h                                                     */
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

#pragma once

#include <cstdint>
#include <initializer_list>

// This is an in-process interface between matching engine and kit builds.
// Slots are borrowed for the current call. The engine owns every Variant.
namespace GDScriptNative {
inline constexpr uint32_t ABI = 3;
inline constexpr uint32_t FORMAT = 0x10002;
using Slot = uint32_t;
using Args = std::initializer_list<Slot>;
inline constexpr Slot MEMBER = 0x80000000u;
inline constexpr Slot CONSTANT = 0x40000000u;
inline constexpr Slot NIL = 2;

struct Int2 {
	int32_t x, y;
};

// Borrowed only inside a closed scalar region that cannot resize arrays,
// call user code or rebind members. Writable access detaches COW storage.
struct FloatView {
	const double *read;
	double *data;
	int64_t length;

	bool load(int64_t p_index, double &r_value) const {
		int64_t i = p_index < 0 ? p_index + length : p_index;
		if (i < 0 || i >= length) {
			return false;
		}
		r_value = read[i];
		return true;
	}

	bool store(int64_t p_index, double p_value) const {
		int64_t i = p_index < 0 ? p_index + length : p_index;
		if (!data || i < 0 || i >= length) {
			return false;
		}
		data[i] = p_value;
		return true;
	}
};

// A validated core method has a stable binding for the exported process.
// All other methods continue through normal dynamic resolution.
struct CoreMethod {
	const void *binding = nullptr;
	const void *receiver = nullptr;
	uint8_t arguments[4]{};
	uint8_t count = 0;
	uint8_t result = 0;
};

class Frame {
	void *state;
	bool direct_property(Slot p_value, Slot p_base, uint32_t p_name, bool p_write, int64_t **r_integer = nullptr);

public:
	explicit Frame(void *p_state) : state(p_state) {}
	uint32_t resume_point() const;
	bool suspend(Slot p_dst, Slot p_src, uint32_t p_resume);
	bool resumed(Slot p_dst);
	bool read_int(Slot p_slot, int64_t &r_value) const;
	bool read_float(Slot p_slot, double &r_value) const;
	bool read_vec(Slot p_slot, Int2 &r_value) const;
	bool read_bool(Slot p_slot, bool &r_value) const;
	bool load(Slot p_slot, int64_t p_index, Int2 &r_value) const;
	bool load(Slot p_slot, int64_t p_index, double &r_value) const;
	bool store(Slot p_slot, int64_t p_index, Int2 p_value);
	bool store(Slot p_slot, int64_t p_index, double p_value);
	bool finish_bool(bool p_value);
	bool finish_float(double p_value);
	bool finish_vec(Int2 p_value);
	bool finish_int(int64_t p_value);
	bool exact_class() const;
	bool boxed() const;
	bool load(Slot p_slot, int64_t p_index, bool &r_value) const;
	bool load(Slot p_slot, int64_t p_index, int64_t &r_value) const;
	bool assign_int(Slot p_slot, int64_t p_value);
	bool vectors(Slot p_slot);
	bool floats(Slot p_slot, bool p_write, FloatView &r_view);
	bool get_default(Slot p_dst, Slot p_base, Slot p_index, Slot p_default);
	bool size(Slot p_base, int64_t &r_value);
	bool instantiate(Slot p_dst, Slot p_base, uint32_t p_method);
	bool set_and_get(Slot p_dst, Slot p_base, uint32_t p_name, Slot p_src);
	CoreMethod resolve_method(const char *p_class, uint32_t p_name) const;
	bool bound(Slot p_dst, Slot p_base, uint32_t p_method, Args p_args, const CoreMethod &p_site);
	bool dispatch(Slot p_dst, Slot p_base, uint32_t p_method, Args p_args);
	bool bind_integer(Slot p_base, uint32_t p_name, int64_t *&r_value);
	bool map_get(Slot p_slot, int64_t p_key, int64_t &r_value);
	bool map_set(Slot p_slot, int64_t p_key, int64_t p_value);
	bool unpack(Slot p_x, Slot p_y, Slot p_base);
	bool range(Slot p_value, Slot p_from, Slot p_to, Slot p_step, bool p_first, bool &r_more);
	bool cast(Slot p_dst, Slot p_src, uint32_t p_type);
	bool script_utility(Slot p_dst, uint32_t p_name, Args p_args);
	bool native_static(Slot p_dst, uint32_t p_class, uint32_t p_name, Args p_args);
	bool builtin_static(Slot p_dst, uint32_t p_type, uint32_t p_name, Args p_args);
	bool global(Slot p_dst, uint32_t p_name);
	bool member(Slot p_value, uint32_t p_name, bool p_set);
	bool script_static(Slot p_value, Slot p_class, uint32_t p_index, bool p_set);
	bool super_call(Slot p_dst, uint32_t p_method, Args p_args);
	bool lambda(Slot p_dst, uint32_t p_index, Args p_captures, bool p_self);
	bool take(Slot p_dst, Slot p_src, int32_t p_convert);
	bool lookup(Slot p_dst, Slot p_base, Slot p_key);
	bool assign(Slot p_dst, Slot p_src, int32_t p_convert = -1);
	bool boolean(Slot p_dst, bool p_value);
	bool truth(Slot p_src) const;
	bool shared(Slot p_src) const;
	bool test(Slot p_dst, Slot p_src, uint32_t p_type);
	bool evaluate(Slot p_dst, uint32_t p_operator, Slot p_left, Slot p_right = NIL);
	bool get(Slot p_dst, Slot p_base, Slot p_index);
	bool set(Slot p_base, Slot p_index, Slot p_value);
	bool get_named(Slot p_dst, Slot p_base, uint32_t p_name);
	bool set_named(Slot p_base, uint32_t p_name, Slot p_src);
	bool call(Slot p_dst, Slot p_base, uint32_t p_method, Args p_args, bool p_emit_signal = false);
	bool utility(Slot p_dst, uint32_t p_name, Args p_args);
	bool construct(Slot p_dst, uint32_t p_type, Args p_args);
	bool array(Slot p_dst, uint32_t p_type, Args p_args);
	bool dictionary(Slot p_dst, uint32_t p_key, uint32_t p_value, Args p_args);
	bool iterate(Slot p_value, Slot p_container, Slot p_counter, bool p_first, bool &r_more);
	bool finish(Slot p_value, int32_t p_convert = -1);
};

using Entry = bool (*)(Frame &, uint32_t);
struct Binding {
	const char *id;
	const char *signature;
	uint32_t slots;
	Entry entry;
	const char *literals = nullptr;
	uint32_t literal_bytes = 0;
	uint32_t constant_count = 0;
	uint32_t type_count = 0;
	const char *const *names = nullptr;
	uint32_t name_count = 0;
	bool leaf = false;
	bool template_safe = false;
	bool synchronous = false;
};
struct Registry {
	uint32_t abi;
	const char *build;
	uint32_t count;
	const Binding *bindings;
};
bool install(const Registry &p_registry);
} // namespace GDScriptNative
