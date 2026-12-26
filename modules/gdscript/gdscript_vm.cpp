/**************************************************************************/
/*  gdscript_vm.cpp                                                       */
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

#include "gdscript.h"
#include "gdscript_aot.h"
#include "gdscript_function.h"
#include "gdscript_lambda_callable.h"

#include "core/object/class_db.h"
#include "core/os/os.h"
#include "core/profiling/profiling.h"
#include "core/variant/callable_bind.h"
#include "scene/scene_string_names.h"

#include <atomic>
#include <cstring>
#ifdef _MSC_VER
#include <intrin.h>
#endif

// Keep the ordinary bound state (including its strong reference, comparator
// and connection introspection). Avoid the object and ClassDB lookups on the
// one-shot callback when there is no argument packing to perform.
class GDScriptNativeResume final : public CallableCustomBind {
	GDScriptFunctionState *state;

public:
	GDScriptNativeResume(GDScriptFunctionState *p_state, const Variant &p_owner) :
			CallableCustomBind(Callable(p_state, SNAME("_signal_callback")), { p_owner }), state(p_state) {}

	void call(const Variant **p_arguments, int p_argcount, Variant &r_return, Callable::CallError &r_error) const override {
		if (p_argcount > 1) {
			CallableCustomBind::call(p_arguments, p_argcount, r_return, r_error);
			return;
		}
		r_error.error = Callable::CallError::CALL_OK;
		r_return = p_argcount ? state->resume(*p_arguments[0]) : state->resume();
	}
};

struct GDScriptFunction::VMInlineFrame {
	GDScriptFunction *function = nullptr;
	GDScriptInstance *instance = nullptr;
	GDScript *script = nullptr;
	Variant *stack = nullptr;
	Variant **instruction_args = nullptr;
	int *code_ptr = nullptr;
	Variant *ret_slot = nullptr;
	GDScriptLanguage::CallLevel *caller_call_level = nullptr;
	GDScriptLanguage::CallLevel callee_call_level;
	int return_ip = 0;
	int defarg = 0;
	int line = 0;
	uint32_t alloca_size = 0;
	uint32_t callee_frame_bytes = 0;
	uint8_t caller_self_flags = 0;
#ifdef DEBUG_ENABLED
	bool call_ret = false;
	bool call_async = false;
#endif
};

constexpr uint8_t VM_SELF_FLAG_NONE = 0;
constexpr uint8_t VM_SELF_FLAG_OWNED_REF = 1;
constexpr uint8_t VM_SELF_FLAG_MOVE_TO_RET = 2;
constexpr int VM_INLINE_LAMBDA_MAX_ARGS = 16;

constexpr uint32_t VM_SINGLE_FRAME_ALLOCA_LIMIT = 4096;
constexpr uint32_t VM_TOTAL_ALLOCA_BUDGET = 256 * 1024;

struct GDScriptFunction::VMThreadState {
	enum ScriptNewInlineResult {
		SCRIPT_NEW_FALLBACK = 0,
		SCRIPT_NEW_DONE_NO_INIT = 1,
		SCRIPT_NEW_PUSH_INIT = 2,
		SCRIPT_NEW_FAILED = 3,
	};

	uint8_t *buffer = nullptr;
	GDScriptFunction::VMInlineFrame *frames = nullptr;
	const Variant *pending_lambda_args[VM_INLINE_LAMBDA_MAX_ARGS] = {};
	GDScriptInstance *prepared_callable_instance = nullptr;
	const Variant *const *prepared_callable_args = nullptr;
	int prepared_callable_argc = 0;
	int call_depth = 0;
	uint32_t alloca_bytes_in_use = 0;
	uint32_t inline_frame_top = 0;
#ifdef TESTS_ENABLED
	uint32_t alloca_peak_bytes = 0;
	uint32_t heap_spill_count = 0;
#endif

	// Standard callables often repeat with different receiver instances. Cache
	// only the script method and revalidate the receiver and epoch on each call.
	const void *callable_script = nullptr;
	GDScriptFunction *callable_method = nullptr;
	uint64_t callable_epoch = 0;

	_FORCE_INLINE_ uint8_t *ensure_buffer() {
		if (unlikely(buffer == nullptr)) {
			buffer = static_cast<uint8_t *>(memalloc(VM_TOTAL_ALLOCA_BUDGET));
		}
		return buffer;
	}

	_FORCE_INLINE_ GDScriptFunction::VMInlineFrame *ensure_frames() {
		if (unlikely(frames == nullptr)) {
			frames = memnew_arr(GDScriptFunction::VMInlineFrame, GDScriptFunction::MAX_CALL_DEPTH);
		}
		return frames;
	}

	_NO_INLINE_ GDScriptFunction *prepare_inline_callable_call(
			const Variant *p_base,
			const GDScript *p_caller_script,
			const Variant *p_caller_stack,
			int p_caller_stack_size,
			const Variant *const *p_arguments,
			int p_argc) {
		const Callable *callable = VariantInternal::get_callable(p_base);
		GDScriptFunction *target_function = nullptr;
		GDScriptInstance *target_instance = nullptr;
		const Variant *const *call_args = p_arguments;
		int call_argc = p_argc;

		if (likely(callable->is_custom())) {
			const CallableCustom *custom = callable->get_custom_unchecked();
			const CallableCustom::CustomKind custom_kind = custom->get_custom_kind();
			if (custom_kind == CallableCustom::CUSTOM_KIND_GDSCRIPT_LAMBDA) {
				const GDScriptLambdaCallable *lambda_callable = static_cast<const GDScriptLambdaCallable *>(custom);
				target_function = lambda_callable->get_function();
				if (unlikely(target_function == nullptr)) {
					return nullptr;
				}
				const bool base_on_caller_stack = p_base >= p_caller_stack && p_base < p_caller_stack + p_caller_stack_size;
				if (unlikely(lambda_callable->get_script_ptr() != p_caller_script && !base_on_caller_stack)) {
					return nullptr;
				}
				const Vector<Variant> &captures = lambda_callable->get_captures();
				const int captures_count = captures.size();
				if (captures_count > 0) {
					if (unlikely(lambda_callable->has_object_captures() || captures_count + p_argc > VM_INLINE_LAMBDA_MAX_ARGS)) {
						return nullptr;
					}
					const Variant *captures_ptr = captures.ptr();
					for (int index = 0; index < captures_count; index++) {
						pending_lambda_args[index] = &captures_ptr[index];
					}
					for (int index = 0; index < p_argc; index++) {
						pending_lambda_args[captures_count + index] = p_arguments[index];
					}
					call_args = pending_lambda_args;
					call_argc = captures_count + p_argc;
				}
			} else if (custom_kind == CallableCustom::CUSTOM_KIND_GDSCRIPT_SELF_LAMBDA) {
				const GDScriptLambdaSelfCallable *lambda_callable = static_cast<const GDScriptLambdaSelfCallable *>(custom);
				target_function = lambda_callable->get_function();
				if (unlikely(target_function == nullptr)) {
					return nullptr;
				}
				Object *self_object = lambda_callable->get_self_object();
				if (unlikely(!lambda_callable->is_self_ref_counted() && ObjectDB::get_instance(lambda_callable->get_self_object_id()) == nullptr)) {
					return nullptr;
				}
				ScriptInstance *script_instance = self_object->get_script_instance();
				if (unlikely(script_instance == nullptr || script_instance->get_language() != GDScriptLanguage::get_singleton() || script_instance->is_placeholder())) {
					return nullptr;
				}
				const Vector<Variant> &captures = lambda_callable->get_captures();
				const int captures_count = captures.size();
				if (captures_count > 0) {
					if (unlikely(lambda_callable->has_object_captures() || captures_count + p_argc > VM_INLINE_LAMBDA_MAX_ARGS)) {
						return nullptr;
					}
					const Variant *captures_ptr = captures.ptr();
					for (int index = 0; index < captures_count; index++) {
						pending_lambda_args[index] = &captures_ptr[index];
					}
					for (int index = 0; index < p_argc; index++) {
						pending_lambda_args[captures_count + index] = p_arguments[index];
					}
					call_args = pending_lambda_args;
					call_argc = captures_count + p_argc;
				}
				target_instance = static_cast<GDScriptInstance *>(script_instance);
			} else {
				return nullptr;
			}
		} else if (callable->is_standard()) {
			Object *target_object = ObjectDB::get_instance(callable->get_object_id_standard_unchecked());
			if (unlikely(target_object == nullptr)) {
				return nullptr;
			}
			ScriptInstance *script_instance = target_object->get_script_instance();
			if (unlikely(script_instance == nullptr || script_instance->get_language() != GDScriptLanguage::get_singleton() || script_instance->is_placeholder())) {
				return nullptr;
			}
			GDScriptInstance *gds_instance = static_cast<GDScriptInstance *>(script_instance);
			const StringName &method_name = callable->get_method_standard_unchecked();
			const GDScript *receiver = gds_instance->get_script_ptr();
			if (likely(callable_method && receiver == callable_script && callable_epoch == GDScriptFunction::get_script_clear_epoch() && receiver->is_valid() && callable_method->name == method_name)) {
				target_function = callable_method;
			} else {
				callable_method = static_cast<GDScriptFunction *>(gds_instance->resolve_cached_method(method_name, callable_script, callable_epoch));
				if (!callable_method) {
					return nullptr;
				}
				target_function = callable_method;
			}
			target_instance = gds_instance;
		} else {
			return nullptr;
		}

		const uint32_t callee_frame_bytes = likely(target_function->_frame_bytes != 0)
				? target_function->_frame_bytes
				: static_cast<uint32_t>(sizeof(Variant) * static_cast<size_t>(target_function->_stack_size) + sizeof(Variant *) * static_cast<size_t>(target_function->_instruction_args_size));
		if (unlikely(
					target_function->_code_ptr == nullptr ||
					target_function->is_vararg() ||
					uint32_t(target_function->_argument_count - call_argc) > uint32_t(target_function->_default_arg_count) ||
					call_depth >= GDScriptFunction::MAX_CALL_DEPTH ||
					inline_frame_top >= static_cast<uint32_t>(GDScriptFunction::MAX_CALL_DEPTH) ||
					callee_frame_bytes > VM_SINGLE_FRAME_ALLOCA_LIMIT ||
					alloca_bytes_in_use > VM_TOTAL_ALLOCA_BUDGET ||
					callee_frame_bytes > VM_TOTAL_ALLOCA_BUDGET - alloca_bytes_in_use)) {
			return nullptr;
		}

		if (likely(target_function->_all_args_fast_check)) {
			for (int arg_index = 0; arg_index < call_argc; arg_index++) {
				const uint8_t expected_type = target_function->_fast_arg_types[arg_index];
				if (unlikely(expected_type != Variant::NIL && static_cast<uint8_t>(call_args[arg_index]->get_type()) != expected_type)) {
					return nullptr;
				}
			}
		} else {
			const GDScriptDataType *arg_types_ptr = target_function->argument_types.ptr();
			for (int arg_index = 0; arg_index < call_argc; arg_index++) {
				if (unlikely(!arg_types_ptr[arg_index].is_type_exact_fast(*call_args[arg_index]))) {
					return nullptr;
				}
			}
		}

		if (unlikely(ensure_buffer() == nullptr || ensure_frames() == nullptr)) {
			return nullptr;
		}

		prepared_callable_instance = target_instance;
		prepared_callable_args = call_args;
		prepared_callable_argc = call_argc;
		return target_function;
	}

	_NO_INLINE_ int prepare_inline_script_new(
			GDScript *p_script,
			Variant *const *p_arguments,
			int p_argc,
			Callable::CallError &r_error,
			GDScriptFunction *&r_init_function,
			GDScriptInstance *&r_instance) {
		if (unlikely(!p_script->valid)) {
			return SCRIPT_NEW_FALLBACK;
		}
		p_script->ensure_instantiation_cache();
		GDScriptFunction *init_function = p_script->get_cached_initializer();
		if (init_function == nullptr) {
			if (unlikely(p_argc != 0)) {
				return SCRIPT_NEW_FALLBACK;
			}
			GDScriptInstance *new_instance = p_script->_create_instance_without_init(r_error);
			if (unlikely(new_instance == nullptr)) {
				return SCRIPT_NEW_FAILED;
			}
			r_instance = new_instance;
			return SCRIPT_NEW_DONE_NO_INIT;
		}

		const uint32_t callee_frame_bytes = likely(init_function->_frame_bytes != 0)
				? init_function->_frame_bytes
				: static_cast<uint32_t>(sizeof(Variant) * static_cast<size_t>(init_function->_stack_size) + sizeof(Variant *) * static_cast<size_t>(init_function->_instruction_args_size));
		if (unlikely(
					init_function->_code_ptr == nullptr ||
					init_function->is_vararg() ||
					p_argc > init_function->_argument_count ||
					p_argc < init_function->_argument_count - init_function->_default_arg_count ||
					call_depth >= GDScriptFunction::MAX_CALL_DEPTH ||
					inline_frame_top >= static_cast<uint32_t>(GDScriptFunction::MAX_CALL_DEPTH) ||
					callee_frame_bytes > VM_SINGLE_FRAME_ALLOCA_LIMIT ||
					alloca_bytes_in_use > VM_TOTAL_ALLOCA_BUDGET ||
					callee_frame_bytes > VM_TOTAL_ALLOCA_BUDGET - alloca_bytes_in_use)) {
			return SCRIPT_NEW_FALLBACK;
		}

		if (likely(init_function->_all_args_fast_check)) {
			for (int arg_index = 0; arg_index < p_argc; arg_index++) {
				const uint8_t expected_type = init_function->_fast_arg_types[arg_index];
				if (unlikely(expected_type != Variant::NIL && static_cast<uint8_t>(p_arguments[arg_index]->get_type()) != expected_type)) {
					return SCRIPT_NEW_FALLBACK;
				}
			}
		} else {
			const GDScriptDataType *arg_types_ptr = init_function->argument_types.ptr();
			for (int arg_index = 0; arg_index < p_argc; arg_index++) {
				if (unlikely(!arg_types_ptr[arg_index].is_type_exact_fast(*p_arguments[arg_index]))) {
					return SCRIPT_NEW_FALLBACK;
				}
			}
		}

		if (unlikely(ensure_buffer() == nullptr || ensure_frames() == nullptr)) {
			return SCRIPT_NEW_FALLBACK;
		}

		GDScriptInstance *new_instance = p_script->_create_instance_without_init(r_error);
		if (unlikely(new_instance == nullptr)) {
			return SCRIPT_NEW_FAILED;
		}

		r_init_function = init_function;
		r_instance = new_instance;
		return SCRIPT_NEW_PUSH_INIT;
	}

	~VMThreadState() {
		if (frames != nullptr) {
			memdelete_arr(frames);
			frames = nullptr;
		}
		if (buffer != nullptr) {
			memfree(buffer);
			buffer = nullptr;
		}
	}
};

GDScriptFunction::VMThreadState &GDScriptFunction::_get_vm_thread_state() {
	static thread_local VMThreadState state;
	return state;
}

namespace {

_FORCE_INLINE_ int _vm_ctz64(uint64_t p_mask) {
#if defined(__GNUC__) || defined(__clang__)
	return __builtin_ctzll(p_mask);
#elif defined(_MSC_VER) && defined(_M_X64)
	unsigned long index = 0;
	_BitScanForward64(&index, p_mask);
	return static_cast<int>(index);
#else
	int index = 0;
	while ((p_mask & 1ULL) == 0) {
		p_mask >>= 1;
		index++;
	}
	return index;
#endif
}

_FORCE_INLINE_ void _vm_zero_variant_slots(Variant *p_slots, int p_count) {
	if (likely(p_count <= 16)) {
		uint64_t *words = reinterpret_cast<uint64_t *>(p_slots);
		const int word_count = p_count * static_cast<int>(sizeof(Variant) / sizeof(uint64_t));
		for (int word_index = 0; word_index < word_count; word_index++) {
			words[word_index] = 0;
		}
	} else {
		memset(static_cast<void *>(p_slots), 0, sizeof(Variant) * static_cast<size_t>(p_count));
	}
}

} // namespace

struct GDScriptFunction::VMFrameMemoryGuard {
	GDScriptFunction::VMThreadState &vm_state;
	uint8_t *heap_buffer = nullptr;
	uint32_t alloca_bytes_reserved = 0;

	_FORCE_INLINE_ explicit VMFrameMemoryGuard(GDScriptFunction::VMThreadState &p_vm_state) :
			vm_state(p_vm_state) {}

	_FORCE_INLINE_ uint8_t *allocate_slab(uint32_t p_bytes) {
		uint8_t *slab_base = vm_state.ensure_buffer();
		if (unlikely(slab_base == nullptr)) {
			return nullptr;
		}
		uint8_t *frame_pointer = slab_base + vm_state.alloca_bytes_in_use;
		vm_state.alloca_bytes_in_use += p_bytes;
		alloca_bytes_reserved = p_bytes;
#ifdef TESTS_ENABLED
		if (vm_state.alloca_bytes_in_use > vm_state.alloca_peak_bytes) {
			vm_state.alloca_peak_bytes = vm_state.alloca_bytes_in_use;
		}
#endif
		return frame_pointer;
	}

	_FORCE_INLINE_ uint8_t *allocate_heap(size_t p_bytes) {
		heap_buffer = static_cast<uint8_t *>(memalloc(p_bytes));
#ifdef TESTS_ENABLED
		if (heap_buffer != nullptr) {
			vm_state.heap_spill_count++;
		}
#endif
		return heap_buffer;
	}

	_FORCE_INLINE_ ~VMFrameMemoryGuard() {
		if (alloca_bytes_reserved > 0) {
			vm_state.alloca_bytes_in_use -= alloca_bytes_reserved;
		}
		if (unlikely(heap_buffer != nullptr)) {
			memfree(heap_buffer);
		}
	}
};

#ifdef TESTS_ENABLED
GDScriptFunction::DebugVMAllocaStats GDScriptFunction::debug_get_vm_alloca_stats() {
	const VMThreadState &vm_state = _get_vm_thread_state();
	return DebugVMAllocaStats{ vm_state.alloca_bytes_in_use, vm_state.alloca_peak_bytes, vm_state.heap_spill_count };
}

void GDScriptFunction::debug_reset_vm_alloca_stats() {
	VMThreadState &vm_state = _get_vm_thread_state();
	vm_state.alloca_peak_bytes = vm_state.alloca_bytes_in_use;
	vm_state.heap_spill_count = 0;
}

void GDScriptFunction::debug_set_vm_alloca_bytes_in_use_for_test(uint32_t p_bytes) {
	_get_vm_thread_state().alloca_bytes_in_use = p_bytes;
}
#endif

#ifdef DEBUG_ENABLED

static bool _profile_count_as_native(const Object *p_base_obj, const StringName &p_methodname) {
	if (!p_base_obj) {
		return false;
	}
	StringName cname = p_base_obj->get_class_name();
	if ((p_methodname == "new" && cname == "GDScript") || p_methodname == "call") {
		return false;
	}
	return ClassDB::class_exists(cname) && ClassDB::has_method(cname, p_methodname, false);
}

static String _get_element_type(Variant::Type builtin_type, const StringName &native_type, const Ref<Script> &script_type) {
	if (script_type.is_valid() && script_type->is_valid()) {
		return GDScript::debug_get_script_name(script_type);
	} else if (native_type != StringName()) {
		return native_type.operator String();
	} else {
		return Variant::get_type_name(builtin_type);
	}
}

static String _get_var_type(const Variant *p_var) {
	String basestr;

	if (p_var->get_type() == Variant::OBJECT) {
		bool was_freed;
		Object *bobj = p_var->get_validated_object_with_check(was_freed);
		if (!bobj) {
			if (was_freed) {
				basestr = "previously freed";
			} else {
				basestr = "null instance";
			}
		} else {
			if (bobj->is_class_ptr(GDScriptNativeClass::get_class_ptr_static())) {
				basestr = Object::cast_to<GDScriptNativeClass>(bobj)->get_name();
			} else {
				basestr = bobj->get_class();
				if (bobj->get_script_instance()) {
					basestr += " (" + GDScript::debug_get_script_name(bobj->get_script_instance()->get_script()) + ")";
				}
			}
		}

	} else {
		if (p_var->get_type() == Variant::ARRAY) {
			basestr = "Array";
			const Array *p_array = VariantInternal::get_array(p_var);
			if (p_array->is_typed()) {
				basestr += "[" + _get_element_type((Variant::Type)p_array->get_typed_builtin(), p_array->get_typed_class_name(), p_array->get_typed_script()) + "]";
			}
		} else if (p_var->get_type() == Variant::DICTIONARY) {
			basestr = "Dictionary";
			const Dictionary *p_dictionary = VariantInternal::get_dictionary(p_var);
			if (p_dictionary->is_typed()) {
				basestr += "[" + _get_element_type((Variant::Type)p_dictionary->get_typed_key_builtin(), p_dictionary->get_typed_key_class_name(), p_dictionary->get_typed_key_script()) +
						", " + _get_element_type((Variant::Type)p_dictionary->get_typed_value_builtin(), p_dictionary->get_typed_value_class_name(), p_dictionary->get_typed_value_script()) + "]";
			}
		} else {
			basestr = Variant::get_type_name(p_var->get_type());
		}
	}

	return basestr;
}

void GDScriptFunction::_profile_native_call(uint64_t p_t_taken, const String &p_func_name, const String &p_instance_class_name) {
	HashMap<String, Profile::NativeProfile>::Iterator inner_prof = profile.native_calls.find(p_func_name);
	if (inner_prof) {
		inner_prof->value.call_count += 1;
	} else {
		String sig = vformat("%s::0::%s%s%s", get_script()->get_script_path(), p_instance_class_name, p_instance_class_name.is_empty() ? "" : ".", p_func_name);
		inner_prof = profile.native_calls.insert(p_func_name, Profile::NativeProfile{ 1, 0, sig });
	}
	inner_prof->value.total_time += p_t_taken;
}

#endif // DEBUG_ENABLED

void GDScriptFunction::_report_runtime_error(const String &p_message) const {
	// Release records have no line opcodes. Report the function and script
	// instead of fabricating a source line.
	_err_print_error(String(name).utf8().get_data(), _script ? _script->get_path().utf8().get_data() : "", 0, p_message.utf8().get_data(), false, ERR_HANDLER_SCRIPT);
}

Variant GDScriptFunction::_get_default_variant_for_data_type(const GDScriptDataType &p_data_type) {
	if (p_data_type.kind == GDScriptDataType::BUILTIN) {
		if (p_data_type.builtin_type == Variant::ARRAY) {
			Array array;
			// Typed array.
			if (p_data_type.has_container_element_type(0)) {
				const GDScriptDataType &element_type = p_data_type.get_container_element_type(0);
				array.set_typed(element_type.builtin_type, element_type.native_type, element_type.script_type);
			}

			return array;
		} else if (p_data_type.builtin_type == Variant::DICTIONARY) {
			Dictionary dict;
			// Typed dictionary.
			if (p_data_type.has_container_element_types()) {
				const GDScriptDataType &key_type = p_data_type.get_container_element_type_or_variant(0);
				const GDScriptDataType &value_type = p_data_type.get_container_element_type_or_variant(1);
				dict.set_typed(key_type.builtin_type, key_type.native_type, key_type.script_type, value_type.builtin_type, value_type.native_type, value_type.script_type);
			}

			return dict;
		} else {
			Callable::CallError ce;
			Variant variant;
			Variant::construct(p_data_type.builtin_type, variant, nullptr, 0, ce);

			ERR_FAIL_COND_V(ce.error != Callable::CallError::CALL_OK, Variant());

			return variant;
		}
	}

	return Variant();
}

String GDScriptFunction::_get_call_error(const String &p_where, const Variant **p_argptrs, int p_argcount, const Variant &p_ret, const Callable::CallError &p_err) const {
	switch (p_err.error) {
		case Callable::CallError::CALL_OK:
			return String();
		case Callable::CallError::CALL_ERROR_INVALID_METHOD:
			if (p_ret.get_type() == Variant::STRING && !p_ret.operator String().is_empty()) {
				return "Invalid call " + p_where + ": " + p_ret.operator String();
			}
			return "Invalid call. Nonexistent " + p_where + ".";
		case Callable::CallError::CALL_ERROR_INVALID_ARGUMENT:
			ERR_FAIL_INDEX_V_MSG(p_err.argument, p_argcount, "Bug: Invalid call error argument index.", "Bug: Invalid call error argument index.");
			ERR_FAIL_NULL_V_MSG(p_argptrs[p_err.argument], "Bug: Argument is null pointer.", "Bug: Argument is null pointer.");
			// Handle the Object to Object case separately as we don't have further class details.
#ifdef DEBUG_ENABLED
			if (p_err.expected == Variant::OBJECT && p_argptrs[p_err.argument]->get_type() == p_err.expected) {
				return "Invalid type in " + p_where + ". The Object-derived class of argument " + itos(p_err.argument + 1) + " (" + _get_var_type(p_argptrs[p_err.argument]) + ") is not a subclass of the expected argument class.";
			}
			if (p_err.expected == Variant::ARRAY && p_argptrs[p_err.argument]->get_type() == p_err.expected) {
				return "Invalid type in " + p_where + ". The array of argument " + itos(p_err.argument + 1) + " (" + _get_var_type(p_argptrs[p_err.argument]) + ") does not have the same element type as the expected typed array argument.";
			}
			if (p_err.expected == Variant::DICTIONARY && p_argptrs[p_err.argument]->get_type() == p_err.expected) {
				return "Invalid type in " + p_where + ". The dictionary of argument " + itos(p_err.argument + 1) + " (" + _get_var_type(p_argptrs[p_err.argument]) + ") does not have the same element type as the expected typed dictionary argument.";
			}
#endif // DEBUG_ENABLED
			return "Invalid type in " + p_where + ". Cannot convert argument " + itos(p_err.argument + 1) + " from " + Variant::get_type_name(p_argptrs[p_err.argument]->get_type()) + " to " + Variant::get_type_name(Variant::Type(p_err.expected)) + ".";
		case Callable::CallError::CALL_ERROR_TOO_MANY_ARGUMENTS:
		case Callable::CallError::CALL_ERROR_TOO_FEW_ARGUMENTS:
			return "Invalid call to " + p_where + ". Expected " + itos(p_err.expected) + " argument(s).";
		case Callable::CallError::CALL_ERROR_INSTANCE_IS_NULL:
			return "Attempt to call " + p_where + " on a null instance.";
		case Callable::CallError::CALL_ERROR_METHOD_NOT_CONST:
			return "Attempt to call " + p_where + " on a const instance.";
	}
	return "Bug: Invalid call error code " + itos(p_err.error) + ".";
}

String GDScriptFunction::_get_callable_call_error(const String &p_where, const Callable &p_callable, const Variant **p_argptrs, int p_argcount, const Variant &p_ret, const Callable::CallError &p_err) const {
	Vector<Variant> binds;
	p_callable.get_bound_arguments_ref(binds);

	int args_unbound = p_callable.get_unbound_arguments_count();

	if (p_argcount - args_unbound < 0) {
		return "Callable unbinds " + itos(args_unbound) + " arguments, but called with " + itos(p_argcount);
	} else {
		Vector<const Variant *> argptrs;
		argptrs.resize(p_argcount - args_unbound + binds.size());
		for (int i = 0; i < p_argcount - args_unbound; i++) {
			argptrs.write[i] = p_argptrs[i];
		}
		for (int i = 0; i < binds.size(); i++) {
			argptrs.write[i + p_argcount - args_unbound] = &binds[i];
		}
		return _get_call_error(p_where, (const Variant **)argptrs.ptr(), argptrs.size(), p_ret, p_err);
	}
}

void (*type_init_function_table[])(Variant *) = {
	nullptr, // NIL (shouldn't be called).
	&VariantInitializer<bool>::init, // BOOL.
	&VariantInitializer<int64_t>::init, // INT.
	&VariantInitializer<double>::init, // FLOAT.
	&VariantInitializer<String>::init, // STRING.
	&VariantInitializer<Vector2>::init, // VECTOR2.
	&VariantInitializer<Vector2i>::init, // VECTOR2I.
	&VariantInitializer<Rect2>::init, // RECT2.
	&VariantInitializer<Rect2i>::init, // RECT2I.
	&VariantInitializer<Vector3>::init, // VECTOR3.
	&VariantInitializer<Vector3i>::init, // VECTOR3I.
	&VariantInitializer<Transform2D>::init, // TRANSFORM2D.
	&VariantInitializer<Vector4>::init, // VECTOR4.
	&VariantInitializer<Vector4i>::init, // VECTOR4I.
	&VariantInitializer<Plane>::init, // PLANE.
	&VariantInitializer<Quaternion>::init, // QUATERNION.
	&VariantInitializer<AABB>::init, // AABB.
	&VariantInitializer<Basis>::init, // BASIS.
	&VariantInitializer<Transform3D>::init, // TRANSFORM3D.
	&VariantInitializer<Projection>::init, // PROJECTION.
	&VariantInitializer<Color>::init, // COLOR.
	&VariantInitializer<StringName>::init, // STRING_NAME.
	&VariantInitializer<NodePath>::init, // NODE_PATH.
	&VariantInitializer<RID>::init, // RID.
	&VariantInitializer<Object *>::init, // OBJECT.
	&VariantInitializer<Callable>::init, // CALLABLE.
	&VariantInitializer<Signal>::init, // SIGNAL.
	&VariantInitializer<Dictionary>::init, // DICTIONARY.
	&VariantInitializer<Array>::init, // ARRAY.
	&VariantInitializer<PackedByteArray>::init, // PACKED_BYTE_ARRAY.
	&VariantInitializer<PackedInt32Array>::init, // PACKED_INT32_ARRAY.
	&VariantInitializer<PackedInt64Array>::init, // PACKED_INT64_ARRAY.
	&VariantInitializer<PackedFloat32Array>::init, // PACKED_FLOAT32_ARRAY.
	&VariantInitializer<PackedFloat64Array>::init, // PACKED_FLOAT64_ARRAY.
	&VariantInitializer<PackedStringArray>::init, // PACKED_STRING_ARRAY.
	&VariantInitializer<PackedVector2Array>::init, // PACKED_VECTOR2_ARRAY.
	&VariantInitializer<PackedVector3Array>::init, // PACKED_VECTOR3_ARRAY.
	&VariantInitializer<PackedColorArray>::init, // PACKED_COLOR_ARRAY.
	&VariantInitializer<PackedVector4Array>::init, // PACKED_VECTOR4_ARRAY.
};

#if defined(__GNUC__) || defined(__clang__)
#define OPCODES_TABLE \
	static const void *switch_table_ops[] = { \
		&&OPCODE_OPERATOR, \
		&&OPCODE_OPERATOR_VALIDATED, \
		&&OPCODE_INT_ADD, \
		&&OPCODE_INT_SUB, \
		&&OPCODE_INT_MUL, \
		&&OPCODE_INT_BIT_AND, \
		&&OPCODE_INT_BIT_OR, \
		&&OPCODE_INT_BIT_XOR, \
		&&OPCODE_INT_EQ, \
		&&OPCODE_INT_NE, \
		&&OPCODE_INT_LT, \
		&&OPCODE_INT_LE, \
		&&OPCODE_INT_GT, \
		&&OPCODE_INT_GE, \
		&&OPCODE_FLOAT_ADD, \
		&&OPCODE_FLOAT_SUB, \
		&&OPCODE_FLOAT_MUL, \
		&&OPCODE_FLOAT_DIV, \
		&&OPCODE_FLOAT_LT, \
		&&OPCODE_FLOAT_LE, \
		&&OPCODE_FLOAT_GT, \
		&&OPCODE_FLOAT_GE, \
		&&OPCODE_VECTOR2_ADD, \
		&&OPCODE_VECTOR2_SUB, \
		&&OPCODE_VECTOR2_MUL_FLOAT, \
		&&OPCODE_VECTOR2_MUL, \
		&&OPCODE_INT_SHIFT_LEFT, \
		&&OPCODE_INT_SHIFT_RIGHT, \
		&&OPCODE_FLOAT_EQ, \
		&&OPCODE_FLOAT_NE, \
		&&OPCODE_VECTOR2I_ADD, \
		&&OPCODE_VECTOR2I_SUB, \
		&&OPCODE_VECTOR2I_EQ, \
		&&OPCODE_VECTOR2I_NE, \
		&&OPCODE_INT_NEGATE, \
		&&OPCODE_FLOAT_NEGATE, \
		&&OPCODE_VECTOR2_GET_X, \
		&&OPCODE_VECTOR2_GET_Y, \
		&&OPCODE_VECTOR2_SET_X, \
		&&OPCODE_VECTOR2_SET_Y, \
		&&OPCODE_VECTOR2I_GET_X, \
		&&OPCODE_VECTOR2I_GET_Y, \
		&&OPCODE_VECTOR2I_SET_X, \
		&&OPCODE_VECTOR2I_SET_Y, \
		&&OPCODE_ARRAY_SIZE, \
		&&OPCODE_ARRAY_IS_EMPTY, \
		&&OPCODE_ARRAY_APPEND, \
		&&OPCODE_VECTOR2_LENGTH_SQUARED, \
		&&OPCODE_VECTOR2_DOT, \
		&&OPCODE_UTILITY_ABSI, \
		&&OPCODE_UTILITY_ABSF, \
		&&OPCODE_UTILITY_MINI, \
		&&OPCODE_UTILITY_MAXI, \
		&&OPCODE_UTILITY_MINF, \
		&&OPCODE_UTILITY_MAXF, \
		&&OPCODE_UTILITY_CLAMPI, \
		&&OPCODE_UTILITY_CLAMPF, \
		&&OPCODE_UTILITY_LERPF, \
		&&OPCODE_TYPE_TEST_BUILTIN, \
		&&OPCODE_TYPE_TEST_ARRAY, \
		&&OPCODE_TYPE_TEST_DICTIONARY, \
		&&OPCODE_TYPE_TEST_NATIVE, \
		&&OPCODE_TYPE_TEST_SCRIPT, \
		&&OPCODE_SET_KEYED, \
		&&OPCODE_SET_KEYED_VALIDATED, \
		&&OPCODE_SET_INDEXED_VALIDATED, \
		&&OPCODE_GET_KEYED, \
		&&OPCODE_GET_KEYED_VALIDATED, \
		&&OPCODE_GET_INDEXED_VALIDATED, \
		&&OPCODE_SET_NAMED, \
		&&OPCODE_SET_NAMED_VALIDATED, \
		&&OPCODE_GET_NAMED, \
		&&OPCODE_GET_NAMED_VALIDATED, \
		&&OPCODE_SET_MEMBER, \
		&&OPCODE_GET_MEMBER, \
		&&OPCODE_SET_STATIC_VARIABLE, \
		&&OPCODE_GET_STATIC_VARIABLE, \
		&&OPCODE_ASSIGN, \
		&&OPCODE_ASSIGN_NULL, \
		&&OPCODE_ASSIGN_TRUE, \
		&&OPCODE_ASSIGN_FALSE, \
		&&OPCODE_ASSIGN_TYPED_BUILTIN, \
		&&OPCODE_ASSIGN_TYPED_ARRAY, \
		&&OPCODE_ASSIGN_TYPED_DICTIONARY, \
		&&OPCODE_ASSIGN_TYPED_NATIVE, \
		&&OPCODE_ASSIGN_TYPED_SCRIPT, \
		&&OPCODE_CAST_TO_BUILTIN, \
		&&OPCODE_CAST_TO_NATIVE, \
		&&OPCODE_CAST_TO_SCRIPT, \
		&&OPCODE_CONSTRUCT, \
		&&OPCODE_CONSTRUCT_VALIDATED, \
		&&OPCODE_CONSTRUCT_ARRAY, \
		&&OPCODE_CONSTRUCT_TYPED_ARRAY, \
		&&OPCODE_CONSTRUCT_DICTIONARY, \
		&&OPCODE_CONSTRUCT_TYPED_DICTIONARY, \
		&&OPCODE_CALL, \
		&&OPCODE_CALL_RETURN, \
		&&OPCODE_CALL_ASYNC, \
		&&OPCODE_CALL_UTILITY, \
		&&OPCODE_CALL_UTILITY_VALIDATED, \
		&&OPCODE_CALL_GDSCRIPT_UTILITY, \
		&&OPCODE_CALL_BUILTIN_TYPE_VALIDATED, \
		&&OPCODE_CALL_SELF_BASE, \
		&&OPCODE_CALL_METHOD_BIND, \
		&&OPCODE_CALL_METHOD_BIND_RET, \
		&&OPCODE_CALL_BUILTIN_STATIC, \
		&&OPCODE_CALL_NATIVE_STATIC, \
		&&OPCODE_CALL_NATIVE_STATIC_VALIDATED_RETURN, \
		&&OPCODE_CALL_NATIVE_STATIC_VALIDATED_NO_RETURN, \
		&&OPCODE_CALL_METHOD_BIND_VALIDATED_RETURN, \
		&&OPCODE_CALL_METHOD_BIND_VALIDATED_NO_RETURN, \
		&&OPCODE_AWAIT, \
		&&OPCODE_AWAIT_RESUME, \
		&&OPCODE_CREATE_LAMBDA, \
		&&OPCODE_CREATE_SELF_LAMBDA, \
		&&OPCODE_JUMP, \
		&&OPCODE_JUMP_IF, \
		&&OPCODE_JUMP_IF_NOT, \
		&&OPCODE_JUMP_IF_NOT_INT_EQ, \
		&&OPCODE_JUMP_IF_NOT_INT_NE, \
		&&OPCODE_JUMP_IF_NOT_INT_LT, \
		&&OPCODE_JUMP_IF_NOT_INT_LE, \
		&&OPCODE_JUMP_IF_NOT_INT_GT, \
		&&OPCODE_JUMP_IF_NOT_INT_GE, \
		&&OPCODE_JUMP_IF_NOT_FLOAT_LT, \
		&&OPCODE_JUMP_IF_NOT_FLOAT_LE, \
		&&OPCODE_JUMP_IF_NOT_FLOAT_GT, \
		&&OPCODE_JUMP_IF_NOT_FLOAT_GE, \
		&&OPCODE_JUMP_TO_DEF_ARGUMENT, \
		&&OPCODE_JUMP_IF_SHARED, \
		&&OPCODE_RETURN, \
		&&OPCODE_RETURN_TYPED_BUILTIN, \
		&&OPCODE_RETURN_TYPED_ARRAY, \
		&&OPCODE_RETURN_TYPED_DICTIONARY, \
		&&OPCODE_RETURN_TYPED_NATIVE, \
		&&OPCODE_RETURN_TYPED_SCRIPT, \
		&&OPCODE_ITERATE_BEGIN, \
		&&OPCODE_ITERATE_BEGIN_INT, \
		&&OPCODE_ITERATE_BEGIN_FLOAT, \
		&&OPCODE_ITERATE_BEGIN_VECTOR2, \
		&&OPCODE_ITERATE_BEGIN_VECTOR2I, \
		&&OPCODE_ITERATE_BEGIN_VECTOR3, \
		&&OPCODE_ITERATE_BEGIN_VECTOR3I, \
		&&OPCODE_ITERATE_BEGIN_STRING, \
		&&OPCODE_ITERATE_BEGIN_DICTIONARY, \
		&&OPCODE_ITERATE_BEGIN_ARRAY, \
		&&OPCODE_ITERATE_BEGIN_PACKED_BYTE_ARRAY, \
		&&OPCODE_ITERATE_BEGIN_PACKED_INT32_ARRAY, \
		&&OPCODE_ITERATE_BEGIN_PACKED_INT64_ARRAY, \
		&&OPCODE_ITERATE_BEGIN_PACKED_FLOAT32_ARRAY, \
		&&OPCODE_ITERATE_BEGIN_PACKED_FLOAT64_ARRAY, \
		&&OPCODE_ITERATE_BEGIN_PACKED_STRING_ARRAY, \
		&&OPCODE_ITERATE_BEGIN_PACKED_VECTOR2_ARRAY, \
		&&OPCODE_ITERATE_BEGIN_PACKED_VECTOR3_ARRAY, \
		&&OPCODE_ITERATE_BEGIN_PACKED_COLOR_ARRAY, \
		&&OPCODE_ITERATE_BEGIN_PACKED_VECTOR4_ARRAY, \
		&&OPCODE_ITERATE_BEGIN_OBJECT, \
		&&OPCODE_ITERATE_BEGIN_RANGE, \
		&&OPCODE_ITERATE, \
		&&OPCODE_ITERATE_INT, \
		&&OPCODE_ITERATE_FLOAT, \
		&&OPCODE_ITERATE_VECTOR2, \
		&&OPCODE_ITERATE_VECTOR2I, \
		&&OPCODE_ITERATE_VECTOR3, \
		&&OPCODE_ITERATE_VECTOR3I, \
		&&OPCODE_ITERATE_STRING, \
		&&OPCODE_ITERATE_DICTIONARY, \
		&&OPCODE_ITERATE_ARRAY, \
		&&OPCODE_ITERATE_PACKED_BYTE_ARRAY, \
		&&OPCODE_ITERATE_PACKED_INT32_ARRAY, \
		&&OPCODE_ITERATE_PACKED_INT64_ARRAY, \
		&&OPCODE_ITERATE_PACKED_FLOAT32_ARRAY, \
		&&OPCODE_ITERATE_PACKED_FLOAT64_ARRAY, \
		&&OPCODE_ITERATE_PACKED_STRING_ARRAY, \
		&&OPCODE_ITERATE_PACKED_VECTOR2_ARRAY, \
		&&OPCODE_ITERATE_PACKED_VECTOR3_ARRAY, \
		&&OPCODE_ITERATE_PACKED_COLOR_ARRAY, \
		&&OPCODE_ITERATE_PACKED_VECTOR4_ARRAY, \
		&&OPCODE_ITERATE_OBJECT, \
		&&OPCODE_ITERATE_RANGE, \
		&&OPCODE_STORE_GLOBAL, \
		&&OPCODE_STORE_NAMED_GLOBAL, \
		&&OPCODE_TYPE_ADJUST_BOOL, \
		&&OPCODE_TYPE_ADJUST_INT, \
		&&OPCODE_TYPE_ADJUST_FLOAT, \
		&&OPCODE_TYPE_ADJUST_STRING, \
		&&OPCODE_TYPE_ADJUST_VECTOR2, \
		&&OPCODE_TYPE_ADJUST_VECTOR2I, \
		&&OPCODE_TYPE_ADJUST_RECT2, \
		&&OPCODE_TYPE_ADJUST_RECT2I, \
		&&OPCODE_TYPE_ADJUST_VECTOR3, \
		&&OPCODE_TYPE_ADJUST_VECTOR3I, \
		&&OPCODE_TYPE_ADJUST_TRANSFORM2D, \
		&&OPCODE_TYPE_ADJUST_VECTOR4, \
		&&OPCODE_TYPE_ADJUST_VECTOR4I, \
		&&OPCODE_TYPE_ADJUST_PLANE, \
		&&OPCODE_TYPE_ADJUST_QUATERNION, \
		&&OPCODE_TYPE_ADJUST_AABB, \
		&&OPCODE_TYPE_ADJUST_BASIS, \
		&&OPCODE_TYPE_ADJUST_TRANSFORM3D, \
		&&OPCODE_TYPE_ADJUST_PROJECTION, \
		&&OPCODE_TYPE_ADJUST_COLOR, \
		&&OPCODE_TYPE_ADJUST_STRING_NAME, \
		&&OPCODE_TYPE_ADJUST_NODE_PATH, \
		&&OPCODE_TYPE_ADJUST_RID, \
		&&OPCODE_TYPE_ADJUST_OBJECT, \
		&&OPCODE_TYPE_ADJUST_CALLABLE, \
		&&OPCODE_TYPE_ADJUST_SIGNAL, \
		&&OPCODE_TYPE_ADJUST_DICTIONARY, \
		&&OPCODE_TYPE_ADJUST_ARRAY, \
		&&OPCODE_TYPE_ADJUST_PACKED_BYTE_ARRAY, \
		&&OPCODE_TYPE_ADJUST_PACKED_INT32_ARRAY, \
		&&OPCODE_TYPE_ADJUST_PACKED_INT64_ARRAY, \
		&&OPCODE_TYPE_ADJUST_PACKED_FLOAT32_ARRAY, \
		&&OPCODE_TYPE_ADJUST_PACKED_FLOAT64_ARRAY, \
		&&OPCODE_TYPE_ADJUST_PACKED_STRING_ARRAY, \
		&&OPCODE_TYPE_ADJUST_PACKED_VECTOR2_ARRAY, \
		&&OPCODE_TYPE_ADJUST_PACKED_VECTOR3_ARRAY, \
		&&OPCODE_TYPE_ADJUST_PACKED_COLOR_ARRAY, \
		&&OPCODE_TYPE_ADJUST_PACKED_VECTOR4_ARRAY, \
		&&OPCODE_ASSERT, \
		&&OPCODE_BREAKPOINT, \
		&&OPCODE_LINE, \
		&&OPCODE_END \
	}; \
	static_assert(std_size(switch_table_ops) == (OPCODE_END + 1), "Opcodes in jump table aren't the same as opcodes in enum.");

#define OPCODE(m_op) \
	m_op:
#define OPCODE_WHILE(m_test)
#define OPCODES_END \
	OPSEXIT:
#define OPCODES_OUT \
	OPSOUT:
#define OPCODE_SWITCH(m_test) goto *switch_table_ops[m_test];

#ifdef DEBUG_ENABLED
#define DISPATCH_OPCODE \
	do { \
		last_opcode = code_ptr[ip]; \
		__asm__ volatile("" : "+r"(last_opcode)); \
		goto *switch_table_ops[last_opcode]; \
	} while (0)
#else // !DEBUG_ENABLED
#define DISPATCH_OPCODE \
	do { \
		int _dispatch_opcode = code_ptr[ip]; \
		__asm__ volatile("" : "+r"(_dispatch_opcode)); \
		goto *switch_table_ops[_dispatch_opcode]; \
	} while (0)
#endif // DEBUG_ENABLED

#define OPCODE_BREAK goto OPSEXIT
#define OPCODE_OUT goto OPSOUT
#else // !(defined(__GNUC__) || defined(__clang__))
#define OPCODES_TABLE
#define OPCODE(m_op) case m_op:
#define OPCODE_WHILE(m_test) while (m_test)
#define OPCODES_END
#define OPCODES_OUT
#define DISPATCH_OPCODE continue

#ifdef _MSC_VER
#define OPCODE_SWITCH(m_test) \
	__assume(m_test <= OPCODE_END); \
	switch (m_test)
#else // !_MSC_VER
#define OPCODE_SWITCH(m_test) switch (m_test)
#endif // _MSC_VER

#define OPCODE_BREAK break
#define OPCODE_OUT break
#endif // defined(__GNUC__) || defined(__clang__)

// Helpers for VariantInternal methods in macros.
#define OP_GET_BOOL get_bool
#define OP_GET_INT get_int
#define OP_GET_FLOAT get_float
#define OP_GET_VECTOR2 get_vector2
#define OP_GET_VECTOR2I get_vector2i
#define OP_GET_VECTOR3 get_vector3
#define OP_GET_VECTOR3I get_vector3i
#define OP_GET_RECT2 get_rect2
#define OP_GET_VECTOR4 get_vector4
#define OP_GET_VECTOR4I get_vector4i
#define OP_GET_RECT2I get_rect2i
#define OP_GET_QUATERNION get_quaternion
#define OP_GET_COLOR get_color
#define OP_GET_STRING get_string
#define OP_GET_STRING_NAME get_string_name
#define OP_GET_NODE_PATH get_node_path
#define OP_GET_CALLABLE get_callable
#define OP_GET_SIGNAL get_signal
#define OP_GET_ARRAY get_array
#define OP_GET_DICTIONARY get_dictionary
#define OP_GET_PACKED_BYTE_ARRAY get_byte_array
#define OP_GET_PACKED_INT32_ARRAY get_int32_array
#define OP_GET_PACKED_INT64_ARRAY get_int64_array
#define OP_GET_PACKED_FLOAT32_ARRAY get_float32_array
#define OP_GET_PACKED_FLOAT64_ARRAY get_float64_array
#define OP_GET_PACKED_STRING_ARRAY get_string_array
#define OP_GET_PACKED_VECTOR2_ARRAY get_vector2_array
#define OP_GET_PACKED_VECTOR3_ARRAY get_vector3_array
#define OP_GET_PACKED_COLOR_ARRAY get_color_array
#define OP_GET_PACKED_VECTOR4_ARRAY get_vector4_array
#define OP_GET_TRANSFORM3D get_transform
#define OP_GET_TRANSFORM2D get_transform2d
#define OP_GET_PROJECTION get_projection
#define OP_GET_PLANE get_plane
#define OP_GET_AABB get_aabb
#define OP_GET_BASIS get_basis
#define OP_GET_RID get_rid

#define METHOD_CALL_ON_NULL_VALUE_ERROR(method_pointer) "Cannot call method '" + (method_pointer)->get_name() + "' on a null value."
#define METHOD_CALL_ON_FREED_INSTANCE_ERROR(method_pointer) "Cannot call method '" + (method_pointer)->get_name() + "' on a previously freed instance."

static _NO_INLINE_ void _assign_aliased_variant(Variant *p_destination, const Variant *p_source) {
	Variant temporary = *p_source;
	VariantInternal::assign_move_fast(p_destination, temporary);
}

static _NO_INLINE_ void _construct_array_into(Variant *p_destination, const Variant *const *p_arguments, int p_count) {
	Variant result;
	VariantInternal::init_array(&result);
	VariantInternal::get_array(&result)->construct_from_variants(p_arguments, p_count);
	VariantInternal::assign_move_fast(p_destination, result);
}

static _NO_INLINE_ void _construct_typed_array_into(Variant *p_destination, uint32_t p_type, const StringName &p_class_name, const Variant &p_script, const Variant *const *p_arguments, int p_count) {
	Variant result;
	VariantInternal::init_array(&result);
	VariantInternal::get_array(&result)->construct_typed_from_variants(p_type, p_class_name, p_script, p_arguments, p_count);
	VariantInternal::assign_move_fast(p_destination, result);
}

static _NO_INLINE_ void _construct_dictionary_into(Variant *p_destination, const Variant *const *p_arguments, int p_pair_count) {
	Variant result;
	VariantInternal::init_dictionary(&result);
	VariantInternal::get_dictionary(&result)->construct_from_pairs(p_arguments, p_pair_count);
	VariantInternal::assign_move_fast(p_destination, result);
}

static _NO_INLINE_ void _construct_typed_dictionary_into(Variant *p_destination, uint32_t p_key_type, const StringName &p_key_class_name, const Variant &p_key_script, uint32_t p_value_type, const StringName &p_value_class_name, const Variant &p_value_script, const Variant *const *p_arguments, int p_pair_count) {
	Variant result;
	VariantInternal::init_dictionary(&result);
	VariantInternal::get_dictionary(&result)->construct_typed_from_pairs(p_key_type, p_key_class_name, p_key_script, p_value_type, p_value_class_name, p_value_script, p_arguments, p_pair_count);
	VariantInternal::assign_move_fast(p_destination, result);
}

#ifdef DEBUG_ENABLED
static _NO_INLINE_ void _get_keyed_fallback(const Variant *p_source, const Variant *p_index, Variant *p_destination, bool &r_valid, Variant::VariantGetError &r_error_code) {
	Variant result = p_source->get(*p_index, &r_valid, &r_error_code);
	if (likely(r_valid)) {
		VariantInternal::assign_move_fast(p_destination, result);
	}
}

static _NO_INLINE_ void _get_keyed_validated_fallback(Variant::ValidatedKeyedGetter p_getter, const Variant *p_source, const Variant *p_key, Variant *p_destination, bool &r_valid) {
	Variant result;
	p_getter(p_source, p_key, &result, &r_valid);
	if (likely(r_valid)) {
		VariantInternal::assign_move_fast(p_destination, result);
	}
}
#else
static _NO_INLINE_ void _get_keyed_fallback(const Variant *p_source, const Variant *p_index, Variant *p_destination, bool &r_valid) {
	Variant result = p_source->get(*p_index, &r_valid);
	VariantInternal::assign_move_fast(p_destination, result);
}
#endif

static _NO_INLINE_ void _create_lambda_into(Variant *p_destination, GDScript *p_script, GDScriptFunction *p_lambda, Variant *const *p_arguments, int p_captures_count) {
	Vector<Variant> captures;
	if (p_captures_count > 0) {
		captures.resize(p_captures_count);
		Variant *write = captures.ptrw();
		for (int index = 0; index < p_captures_count; index++) {
			VariantInternal::assign_fast(&write[index], p_arguments[index]);
		}
	}
	GDScriptLambdaCallable *callable = memnew(GDScriptLambdaCallable(Ref<GDScript>(p_script), p_lambda, std::move(captures)));
	Variant result = Callable(callable);
	VariantInternal::assign_move_fast(p_destination, result);
}

static _NO_INLINE_ void _create_self_lambda_into(Variant *p_destination, GDScriptInstance *p_instance, GDScriptFunction *p_lambda, Variant *const *p_arguments, int p_captures_count) {
	Vector<Variant> captures;
	if (p_captures_count > 0) {
		captures.resize(p_captures_count);
		Variant *write = captures.ptrw();
		for (int index = 0; index < p_captures_count; index++) {
			VariantInternal::assign_fast(&write[index], p_arguments[index]);
		}
	}
	GDScriptLambdaSelfCallable *callable = nullptr;
	Object *owner = p_instance->get_owner();
	if (owner->is_ref_counted()) {
		callable = memnew(GDScriptLambdaSelfCallable(Ref<RefCounted>(static_cast<RefCounted *>(owner)), p_lambda, std::move(captures)));
	} else {
		callable = memnew(GDScriptLambdaSelfCallable(owner, p_lambda, std::move(captures)));
	}
	Variant result = Callable(callable);
	VariantInternal::assign_move_fast(p_destination, result);
}

Variant GDScriptFunction::call(GDScriptInstance *p_instance, const Variant **p_args, int p_argcount, Callable::CallError &r_err, CallState *p_state) {
#ifndef DEBUG_ENABLED
	// External synchronous calls can use the same exact-argument prologue
	// as script calls. Resumes still enter through the saved frame.
	if (native_entry && native_entry->synchronous && !p_state) {
		return _call_nested(p_instance, p_args, p_argcount, r_err);
	}
#endif
	return _call_vm(this, p_instance, p_args, p_argcount, r_err, p_state);
}

Variant GDScriptFunction::_call_vm(GDScriptFunction *func, GDScriptInstance *p_instance, const Variant **p_args, int p_argcount, Callable::CallError &r_err, CallState *p_state) {
	GodotProfileZoneScript(func, func->source, func->name, func->name, func->_initial_line);

	OPCODES_TABLE;

	if (!func->_code_ptr && !func->native_entry) {
		return func->_get_default_variant_for_data_type(func->return_type);
	}

	r_err.error = Callable::CallError::CALL_OK;

	VMThreadState &vm_state = _get_vm_thread_state();
	if (unlikely(++vm_state.call_depth > MAX_CALL_DEPTH)) {
		vm_state.call_depth--;
#ifdef DEBUG_ENABLED
		String err_file;
		if (p_instance && ObjectDB::get_instance(p_instance->owner_id) != nullptr && p_instance->script->is_valid() && !p_instance->script->path.is_empty()) {
			err_file = p_instance->script->path;
		} else if (func->_script) {
			err_file = func->_script->path;
		}
		if (err_file.is_empty()) {
			err_file = "<built-in>";
		}
		String err_func = func->name;
		if (p_instance && ObjectDB::get_instance(p_instance->owner_id) != nullptr && p_instance->script->is_valid() && p_instance->script->local_name != StringName()) {
			err_func = p_instance->script->local_name.operator String() + "." + err_func;
		}
		int err_line = func->_initial_line;
		const char *err_text = "Stack overflow. Check for infinite recursion in your script.";
		_err_print_error(err_func.utf8().get_data(), err_file.utf8().get_data(), err_line, err_text, false, ERR_HANDLER_SCRIPT);
		GDScriptLanguage::get_singleton()->debug_break(err_text, false);
#endif
		return func->_get_default_variant_for_data_type(func->return_type);
	}

	Variant retvalue;
	Variant *stack = nullptr;
	Variant **instruction_args = nullptr;
	int defarg = 0;

	uint32_t alloca_size = 0;
	VMFrameMemoryGuard frame_memory_guard(vm_state);
	GDScript *script;
	int ip = 0;
	int line = func->_initial_line;

	if (p_state) {
		// Use existing (supplied) state (awaited).
		stack = (Variant *)p_state->stack.ptr();
		instruction_args = (Variant **)&p_state->stack.ptr()[sizeof(Variant) * p_state->stack_size]; // `ptr()` to avoid bounds check.
		line = p_state->line;
		ip = p_state->ip;
		alloca_size = p_state->stack.size();
		script = p_state->script;
		p_instance = p_state->instance;
		defarg = p_state->defarg;

		// Responsibility for the stack is moved from `GDScriptFunctionState` to this method. So, we reset `p_state->stack_size`
		// to prevent `GDScriptFunctionState::_clear_stack()` from clearing the stack again.
		// NOTE: Strictly speaking, ownership doesn't move. However, we can be sure that `p_state->stack` won't be cleared
		// before the current call completes, and that `p_state` won't be resumed again.
		p_state->stack_size = 0;
	} else {
		if (p_argcount != func->_argument_count) {
			if (p_argcount > func->_argument_count) {
				if (!func->is_vararg()) {
					r_err.error = Callable::CallError::CALL_ERROR_TOO_MANY_ARGUMENTS;
					r_err.expected = func->_argument_count;
					vm_state.call_depth--;
					return func->_get_default_variant_for_data_type(func->return_type);
				}
			} else if (p_argcount < func->_argument_count - func->_default_arg_count) {
				r_err.error = Callable::CallError::CALL_ERROR_TOO_FEW_ARGUMENTS;
				r_err.expected = func->_argument_count - func->_default_arg_count;
				vm_state.call_depth--;
				return func->_get_default_variant_for_data_type(func->return_type);
			} else {
				defarg = func->_argument_count - p_argcount;
			}
		}

		const size_t frame_bytes = likely(func->_frame_bytes != 0) ? static_cast<size_t>(func->_frame_bytes) : (sizeof(Variant) * static_cast<size_t>(func->_stack_size) + sizeof(Variant *) * static_cast<size_t>(func->_instruction_args_size));
		alloca_size = static_cast<uint32_t>(frame_bytes);

		uint8_t *frame_buffer = nullptr;
		if (likely(frame_bytes <= VM_SINGLE_FRAME_ALLOCA_LIMIT && vm_state.alloca_bytes_in_use <= VM_TOTAL_ALLOCA_BUDGET && frame_bytes <= VM_TOTAL_ALLOCA_BUDGET - vm_state.alloca_bytes_in_use)) {
			frame_buffer = frame_memory_guard.allocate_slab(static_cast<uint32_t>(frame_bytes));
		}
		if (unlikely(frame_buffer == nullptr)) {
			frame_buffer = frame_memory_guard.allocate_heap(frame_bytes);
			if (unlikely(frame_buffer == nullptr)) {
				vm_state.call_depth--;
				ERR_FAIL_V_MSG(func->_get_default_variant_for_data_type(func->return_type), "Failed to allocate GDScript VM call frame.");
			}
		}
		stack = reinterpret_cast<Variant *>(frame_buffer);

		const int non_vararg_arg_count = MIN(p_argcount, func->_argument_count);
		int arg_copy_start = 0;
		if (likely(func->_all_args_fast_check)) {
			for (; arg_copy_start < non_vararg_arg_count; arg_copy_start++) {
				const Variant &arg = *p_args[arg_copy_start];
				const uint8_t expected_type = func->_fast_arg_types[arg_copy_start];
				if (likely(expected_type == Variant::NIL || static_cast<uint8_t>(arg.get_type()) == expected_type)) {
					VariantInternal::construct_copy_fast(&stack[arg_copy_start + FIXED_ADDRESSES_MAX], &arg);
					continue;
				}
				break;
			}
		}
		if (unlikely(arg_copy_start < non_vararg_arg_count)) {
			const GDScriptDataType *arg_types_ptr = func->argument_types.ptr();
			for (int i = arg_copy_start; i < non_vararg_arg_count; i++) {
				const Variant &arg = *p_args[i];
				// If types already match, don't call Variant::construct(). Constructors of some types
				// (e.g. packed arrays) do copies, whereas they pass by reference when inside a Variant.
				if (likely(arg_types_ptr[i].is_type_exact_fast(arg))) {
					VariantInternal::construct_copy_fast(&stack[i + FIXED_ADDRESSES_MAX], &arg);
					continue;
				}
				if (!arg_types_ptr[i].is_type(arg, true)) {
					for (int cleanup_index = 0; cleanup_index < i; cleanup_index++) {
						stack[cleanup_index + FIXED_ADDRESSES_MAX].~Variant();
					}
					r_err.error = Callable::CallError::CALL_ERROR_INVALID_ARGUMENT;
					r_err.argument = i;
					r_err.expected = arg_types_ptr[i].builtin_type;
					vm_state.call_depth--;
					return func->_get_default_variant_for_data_type(func->return_type);
				}
				if (arg_types_ptr[i].kind == GDScriptDataType::BUILTIN) {
					if (arg_types_ptr[i].builtin_type == Variant::DICTIONARY && arg_types_ptr[i].has_container_element_types()) {
						const GDScriptDataType &arg_key_type = arg_types_ptr[i].get_container_element_type_or_variant(0);
						const GDScriptDataType &arg_value_type = arg_types_ptr[i].get_container_element_type_or_variant(1);
						Dictionary dict(arg.operator Dictionary(), arg_key_type.builtin_type, arg_key_type.native_type, arg_key_type.script_type, arg_value_type.builtin_type, arg_value_type.native_type, arg_value_type.script_type);
						memnew_placement(&stack[i + FIXED_ADDRESSES_MAX], Variant(dict));
					} else if (arg_types_ptr[i].builtin_type == Variant::ARRAY && arg_types_ptr[i].has_container_element_type(0)) {
						const GDScriptDataType &arg_type = arg_types_ptr[i].container_element_types[0];
						Array array(arg.operator Array(), arg_type.builtin_type, arg_type.native_type, arg_type.script_type);
						memnew_placement(&stack[i + FIXED_ADDRESSES_MAX], Variant(array));
					} else {
						Variant variant;
						Variant::construct(arg_types_ptr[i].builtin_type, variant, &p_args[i], 1, r_err);
						if (unlikely(r_err.error)) {
							for (int cleanup_index = 0; cleanup_index < i; cleanup_index++) {
								stack[cleanup_index + FIXED_ADDRESSES_MAX].~Variant();
							}
							r_err.error = Callable::CallError::CALL_ERROR_INVALID_ARGUMENT;
							r_err.argument = i;
							r_err.expected = arg_types_ptr[i].builtin_type;
							vm_state.call_depth--;
							return func->_get_default_variant_for_data_type(func->return_type);
						}
						memnew_placement(&stack[i + FIXED_ADDRESSES_MAX], Variant(variant));
					}
				} else {
					VariantInternal::construct_copy_fast(&stack[i + FIXED_ADDRESSES_MAX], &arg);
				}
			}
		}
		const int remaining_start = non_vararg_arg_count + FIXED_ADDRESSES_MAX;
		if (remaining_start < func->_stack_size) {
			_vm_zero_variant_slots(&stack[remaining_start], func->_stack_size - remaining_start);
		}

		if (unlikely(func->is_vararg())) {
			Array vararg;
			stack[func->_vararg_index] = vararg;
			if (p_argcount > func->_argument_count) {
				vararg.resize(p_argcount - func->_argument_count);
				for (int i = 0; i < p_argcount - func->_argument_count; i++) {
					vararg[i] = *p_args[i + func->_argument_count];
				}
			}
		}

		if (func->_instruction_args_size) {
			instruction_args = reinterpret_cast<Variant **>(&frame_buffer[sizeof(Variant) * func->_stack_size]);
		} else {
			instruction_args = nullptr;
		}

		for (const ZeroInitTempSlot &entry : func->_zero_init_temp_slots) {
			VariantInternal::set_type_zero_init_unsafe(&stack[entry.slot], static_cast<Variant::Type>(entry.type));
		}
		if (unlikely(!func->_complex_temp_slots.is_empty())) {
			for (const Pair<int, Variant::Type> &entry : func->_complex_temp_slots) {
				type_init_function_table[entry.second](&stack[entry.first]);
			}
		}
	}

	uint8_t active_self_flags = VM_SELF_FLAG_NONE;
	if (p_instance) {
		if (p_instance->owner->is_ref_counted()) {
			memnew_placement(&stack[ADDR_STACK_SELF], Variant(p_instance->owner));
			active_self_flags = VM_SELF_FLAG_OWNED_REF;
		} else {
			memnew_placement(&stack[ADDR_STACK_SELF], Variant);
			VariantInternal::object_assign_without_ref_unsafe(&stack[ADDR_STACK_SELF], p_instance->owner);
		}
		script = p_instance->script.ptr();
	} else {
		memnew_placement(&stack[ADDR_STACK_SELF], Variant);
		script = func->_script;
	}

	// We must call a `Variant` constructor here, as accessing an object without doing so is undefined behavior.
	memnew_placement(&stack[ADDR_STACK_CLASS], Variant);
	VariantInternal::object_assign_without_ref_unsafe(&stack[ADDR_STACK_CLASS], script);

	memnew_placement(&stack[ADDR_STACK_NIL], Variant);

#ifdef DEBUG_ENABLED
	String err_text;
#endif

	const bool track_call_stack = GDScriptLanguage::get_singleton()->should_track_call_stack();
	GDScriptLanguage::CallLevel call_level;
	if (unlikely(track_call_stack)) {
		GDScriptLanguage::get_singleton()->enter_function(&call_level, p_instance, func, stack, &line);
	}

	struct VMColdFrameState {
		uint32_t entry_inline_frame_top = 0;
		Variant *active_ret_slot = nullptr;
		GDScriptLanguage::CallLevel *active_call_level = nullptr;
		GDScriptFunction *pending_callee = nullptr;
		GDScriptInstance *pending_instance = nullptr;
		const Variant *const *pending_args = nullptr;
		Variant *pending_single_arg = nullptr;
		Variant *pending_ret_slot = nullptr;
		int pending_argc = 0;
		int pending_return_ip = 0;
		uint8_t active_self_flags = VM_SELF_FLAG_NONE;
		uint8_t pending_self_flags = VM_SELF_FLAG_NONE;
		bool track_call_stack = false;
#ifdef DEBUG_ENABLED
		bool pending_call_ret = false;
		bool pending_call_async = false;
#endif
	} cold_state;
	cold_state.entry_inline_frame_top = vm_state.inline_frame_top;
	cold_state.active_ret_slot = &retvalue;
	cold_state.active_call_level = &call_level;
	cold_state.active_self_flags = active_self_flags;
	cold_state.track_call_stack = track_call_stack;
	int *code_ptr = func->_code_ptr;

#ifdef DEBUG_ENABLED
#define GD_ERR_BREAK(m_cond) \
	{ \
		if (unlikely(m_cond)) { \
			_err_print_error(FUNCTION_STR, __FILE__, __LINE__, "Condition ' " _STR(m_cond) " ' is true. Breaking..:"); \
			OPCODE_BREAK; \
		} \
	}

#define CHECK_SPACE(m_space) \
	GD_ERR_BREAK((ip + m_space) > func->_code_size)

#define GET_VARIANT_PTR(m_v, m_code_ofs) \
	Variant *m_v; \
	{ \
		int address = code_ptr[ip + 1 + (m_code_ofs)]; \
		int address_type = (address & ADDR_TYPE_MASK) >> ADDR_BITS; \
		if (unlikely(address_type < 0 || address_type >= ADDR_TYPE_MAX)) { \
			err_text = "Bad address type."; \
			OPCODE_BREAK; \
		} \
		int address_index = address & ADDR_MASK; \
		if (unlikely(address_index < 0 || address_index >= variant_address_limits[address_type])) { \
			if (address_type == ADDR_TYPE_MEMBER && !p_instance) { \
				err_text = "Cannot access member without instance."; \
			} else { \
				err_text = "Bad address index."; \
			} \
			OPCODE_BREAK; \
		} \
		m_v = &variant_addresses[address_type][address_index]; \
		if (unlikely(!m_v)) \
			OPCODE_BREAK; \
	}

#else // !DEBUG_ENABLED
#define GD_ERR_BREAK(m_cond)
#define CHECK_SPACE(m_space)

#define GET_VARIANT_PTR(m_v, m_code_ofs) \
	Variant *m_v; \
	{ \
		int address = code_ptr[ip + 1 + (m_code_ofs)]; \
		m_v = &variant_addresses[(address & ADDR_TYPE_MASK) >> ADDR_BITS][address & ADDR_MASK]; \
	}

#endif // DEBUG_ENABLED

#define LOAD_INSTRUCTION_ARGS \
	int instr_arg_count = code_ptr[ip + 1]; \
	for (int i = 0; i < instr_arg_count; i++) { \
		GET_VARIANT_PTR(v, i + 1); \
		instruction_args[i] = v; \
	} \
	ip += 1; // Offset to skip instruction argcount.

// Decode the receiver and result addresses directly for calls ending in
// these two slots. Only actual parameters need the argument pointer buffer.
#define LOAD_CALL_ARGS \
	const int instr_arg_count = code_ptr[ip + 1]; \
	CHECK_SPACE(4 + instr_arg_count); \
	GD_ERR_BREAK(instr_arg_count < 2); \
	const int argc = instr_arg_count - 2; \
	GET_VARIANT_PTR(base, argc + 1); \
	GET_VARIANT_PTR(ret_slot, argc + 2); \
	for (int i = 0; i < argc; ++i) { \
		GET_VARIANT_PTR(arg, i + 1); \
		instruction_args[i] = arg; \
	} \
	ip += 1 + instr_arg_count; \
	GD_ERR_BREAK(argc != code_ptr[ip + 1]);

#define GET_INSTRUCTION_ARG(m_v, m_idx) \
	Variant *m_v = instruction_args[m_idx]

#ifdef DEBUG_ENABLED
	uint64_t function_start_time = 0;
	uint64_t function_call_time = 0;

	if (GDScriptLanguage::get_singleton()->profiling) {
		function_start_time = OS::get_singleton()->get_ticks_usec();
		function_call_time = 0;
		func->profile.call_count.increment();
		func->profile.frame_call_count.increment();
	}
	bool exit_ok = false;
	int variant_address_limits[ADDR_TYPE_MAX] = { func->_stack_size, func->_constant_count, p_instance ? (int)p_instance->members.size() : 0 };
#endif

	bool awaited = false;
	Variant *variant_addresses[ADDR_TYPE_MAX] = { stack, func->_constants_ptr, p_instance ? p_instance->members.ptrw() : nullptr };

	// Both execution paths store live slots in an ordinary GDScriptFunctionState.
	// For native functions ip is the generated continuation ordinal.
	// Pass the active frame by value so that dispatch can keep hot pointers in registers.
	auto suspend_call = [&](GDScriptFunction *suspended_func, GDScriptInstance *suspended_instance, Variant *suspended_stack, uint32_t suspended_alloca_size, int suspended_line, int suspended_defarg, Signal &sig, int p_resume) -> bool {
		Ref<GDScriptFunctionState> gdfs = memnew(GDScriptFunctionState);
		gdfs->function = suspended_func;

		gdfs->state.stack.resize(suspended_alloca_size);

		// The caller reconstructs the three fixed slots on resume.
		Variant *slots = reinterpret_cast<Variant *>(gdfs->state.stack.ptrw());
		for (int i = FIXED_ADDRESSES_MAX; i < suspended_func->_stack_size; i++) {
			if (suspended_func->native_entry) {
				// The generated continuation has already returned its signal.
				// Only the saved frame can access these slots from now on.
				memnew_placement(slots + i, Variant);
				VariantInternal::assign_move_fast(slots + i, suspended_stack[i]);
			} else {
				VariantInternal::construct_copy_fast(slots + i, suspended_stack + i);
			}
		}
		gdfs->state.stack_size = suspended_func->_stack_size;
		gdfs->state.ip = p_resume;
		gdfs->state.line = suspended_line;
		gdfs->state.script = suspended_func->_script;
		{
			MutexLock lock(GDScriptLanguage::get_singleton()->mutex);
			suspended_func->_script->pending_func_states.add(&gdfs->scripts_list);
			if (suspended_instance) {
				gdfs->state.instance = suspended_instance;
				suspended_instance->pending_func_states.add(&gdfs->instances_list);
			} else {
				gdfs->state.instance = nullptr;
			}
		}
#ifdef DEBUG_ENABLED
		gdfs->state.function_name = suspended_func->name;
		gdfs->state.script_path = suspended_func->_script->get_script_path();
#endif
		gdfs->state.defarg = suspended_defarg;

		CallState *const current_state = (vm_state.inline_frame_top == cold_state.entry_inline_frame_top) ? p_state : nullptr;
		if (current_state) {
			// Pass down the signal from the first state.
			gdfs->state.completed = current_state->completed;
		} else {
			gdfs->state.completed = Signal(gdfs.ptr(), SNAME("completed"));
		}

		Variant state_variant(gdfs);
		Callable callback = suspended_func->native_entry ? Callable(memnew(GDScriptNativeResume(gdfs.ptr(), state_variant))) : Callable(gdfs.ptr(), SNAME("_signal_callback")).bind(state_variant);
		if (cold_state.active_ret_slot != nullptr) {
			VariantInternal::assign_move_fast(cold_state.active_ret_slot, state_variant);
		}

		Error err = sig.connect(callback, Object::CONNECT_ONE_SHOT);
		if (err != OK) {
#ifdef DEBUG_ENABLED
			err_text = "Error connecting to signal: " + sig.get_name() + " during await.";
#endif
			return false;
		}

		return true;
	};

	// A native record always has a null code pointer. All inline pushes require
	// bytecode, so direct and cached calls share argument validation and cleanup.
	if (unlikely(func->native_entry != nullptr)) {
		GDScriptAOT::Suspension suspension{ p_state };
		if (!GDScriptAOT::invoke(*func->native_entry, func, stack, p_instance ? p_instance->members.ptrw() : nullptr, p_instance ? p_instance->members.size() : 0, defarg, suspension, retvalue, r_err)) {
			if (r_err.error == Callable::CallError::CALL_OK) {
				r_err.error = Callable::CallError::CALL_ERROR_INVALID_METHOD;
			}
			retvalue = func->_get_default_variant_for_data_type(func->return_type);
			ERR_PRINT("Native script call failed: " + String(func->name));
		} else if (suspension.next) {
			// suspend_call replaces the return slot with the function state.
			Variant pending;
			VariantInternal::assign_move_fast(&pending, retvalue);
			awaited = suspend_call(func, p_instance, stack, alloca_size, line, defarg, *VariantInternal::get_signal(&pending), suspension.next);
			if (!awaited) {
				r_err.error = Callable::CallError::CALL_ERROR_INVALID_METHOD;
				retvalue = func->_get_default_variant_for_data_type(func->return_type);
			}
		}
		goto native_done;
	}
#ifdef DEBUG_ENABLED
	OPCODE_WHILE(ip < func->_code_size) {
		int last_opcode = code_ptr[ip];
#else
	OPCODE_WHILE(true) {
#endif

		OPCODE_SWITCH(code_ptr[ip]) {
			OPCODE(OPCODE_OPERATOR) {
				CHECK_SPACE(7 + OPERATOR_INLINE_CACHE_PTR_WORDS);

				bool valid;
				Variant::Operator op = (Variant::Operator)code_ptr[ip + 4];
				GD_ERR_BREAK(op >= Variant::OP_MAX);

				GET_VARIANT_PTR(a, 0);
				GET_VARIANT_PTR(b, 1);
				GET_VARIANT_PTR(dst, 2);
				// Compute signatures (types of operands) so it can be optimized when matching.
				uint32_t op_signature = code_ptr[ip + 5];
				uint32_t actual_signature = (a->get_type() << 8) | (b->get_type());

				// The validated evaluator assumes integer divisors are nonzero.
				// A type match cannot prove this, including on a warm cache hit.
				if (unlikely(op == Variant::OP_DIVIDE || op == Variant::OP_MODULE)) {
					op_signature = 0xFFFF;
				}

				// Check if this is the first run. If so, store the current signature for the optimized path.
				if (unlikely(op_signature == 0)) {
					static Mutex initializer_mutex;
					initializer_mutex.lock();
					Variant::Type a_type = (Variant::Type)((actual_signature >> 8) & 0xFF);
					Variant::Type b_type = (Variant::Type)(actual_signature & 0xFF);

					Variant::ValidatedOperatorEvaluator op_func = Variant::get_validated_operator_evaluator(op, a_type, b_type);

					if (unlikely(!op_func)) {
#ifdef DEBUG_ENABLED
						err_text = "Invalid operands '" + Variant::get_type_name(a->get_type()) + "' and '" + Variant::get_type_name(b->get_type()) + "' in operator '" + Variant::get_operator_name(op) + "'.";
#endif
						initializer_mutex.unlock();
						OPCODE_BREAK;
					} else {
						Variant::Type ret_type = Variant::get_operator_return_type(op, a_type, b_type);
						if (unlikely(dst->get_type() != ret_type)) {
							VariantInternal::initialize(dst, ret_type);
						}
						op_func(a, b, dst);

						// Check again in case another thread already set it.
						if (code_ptr[ip + 5] == 0) {
							code_ptr[ip + 6] = static_cast<int>(ret_type);
							memset(&code_ptr[ip + 7], 0, sizeof(int) * OPERATOR_INLINE_CACHE_PTR_WORDS);
							memcpy(&code_ptr[ip + 7], &op_func, sizeof(op_func));
							std::atomic_thread_fence(std::memory_order_release);
							code_ptr[ip + 5] = actual_signature;
						}
					}
					initializer_mutex.unlock();
				} else if (likely(op_signature == actual_signature)) {
					// If the signature matches, we can use the optimized path.
					std::atomic_thread_fence(std::memory_order_acquire);
					Variant::Type ret_type = static_cast<Variant::Type>(code_ptr[ip + 6]);
					Variant::ValidatedOperatorEvaluator op_func = nullptr;
					memcpy(&op_func, &code_ptr[ip + 7], sizeof(op_func));

					// Make sure the return value has the correct type.
					if (unlikely(dst->get_type() != ret_type)) {
						VariantInternal::initialize(dst, ret_type);
					}
					op_func(a, b, dst);
				} else {
					// If the signature doesn't match, we have to use the slow path.
#ifdef DEBUG_ENABLED

					Variant ret;
					Variant::evaluate(op, *a, *b, ret, valid);
#else
					Variant::evaluate(op, *a, *b, *dst, valid);
					if (unlikely(!valid && (op == Variant::OP_DIVIDE || op == Variant::OP_MODULE))) {
						func->_report_runtime_error(String(*dst) + " in operator '" + Variant::get_operator_name(op) + "'.");
						OPCODE_BREAK;
					}
#endif
#ifdef DEBUG_ENABLED
					if (!valid) {
						if (ret.get_type() == Variant::STRING) {
							//return a string when invalid with the error
							err_text = ret;
							err_text += " in operator '" + Variant::get_operator_name(op) + "'.";
						} else {
							err_text = "Invalid operands '" + Variant::get_type_name(a->get_type()) + "' and '" + Variant::get_type_name(b->get_type()) + "' in operator '" + Variant::get_operator_name(op) + "'.";
						}
						OPCODE_BREAK;
					}
					*dst = ret;
#endif
				}
				ip += 7 + OPERATOR_INLINE_CACHE_PTR_WORDS;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_OPERATOR_VALIDATED) {
				CHECK_SPACE(5);

				int operator_idx = code_ptr[ip + 4];
				GD_ERR_BREAK(operator_idx < 0 || operator_idx >= func->_operator_funcs_count);
				Variant::ValidatedOperatorEvaluator operator_func = func->_operator_funcs_ptr[operator_idx];

				GET_VARIANT_PTR(a, 0);
				GET_VARIANT_PTR(b, 1);
				GET_VARIANT_PTR(dst, 2);

				operator_func(a, b, dst);

				ip += 5;
			}
			DISPATCH_OPCODE;

#define OPCODE_BINARY_INLINE(m_opcode, m_left_getter, m_right_getter, m_dst_getter, m_expr) \
	OPCODE(m_opcode) { \
		CHECK_SPACE(4); \
		GET_VARIANT_PTR(a, 0); \
		GET_VARIANT_PTR(b, 1); \
		GET_VARIANT_PTR(dst, 2); \
		*VariantInternal::m_dst_getter(dst) = (m_expr); \
		ip += 4; \
	} \
	DISPATCH_OPCODE

			OPCODE_BINARY_INLINE(OPCODE_INT_ADD, get_int, get_int, get_int, *VariantInternal::get_int(a) + *VariantInternal::get_int(b));
			OPCODE_BINARY_INLINE(OPCODE_INT_SUB, get_int, get_int, get_int, *VariantInternal::get_int(a) - *VariantInternal::get_int(b));
			OPCODE_BINARY_INLINE(OPCODE_INT_MUL, get_int, get_int, get_int, *VariantInternal::get_int(a) * *VariantInternal::get_int(b));
			OPCODE_BINARY_INLINE(OPCODE_INT_BIT_AND, get_int, get_int, get_int, *VariantInternal::get_int(a) & *VariantInternal::get_int(b));
			OPCODE_BINARY_INLINE(OPCODE_INT_BIT_OR, get_int, get_int, get_int, *VariantInternal::get_int(a) | *VariantInternal::get_int(b));
			OPCODE_BINARY_INLINE(OPCODE_INT_BIT_XOR, get_int, get_int, get_int, *VariantInternal::get_int(a) ^ *VariantInternal::get_int(b));
			OPCODE_BINARY_INLINE(OPCODE_INT_EQ, get_int, get_int, get_bool, *VariantInternal::get_int(a) == *VariantInternal::get_int(b));
			OPCODE_BINARY_INLINE(OPCODE_INT_NE, get_int, get_int, get_bool, *VariantInternal::get_int(a) != *VariantInternal::get_int(b));
			OPCODE_BINARY_INLINE(OPCODE_INT_LT, get_int, get_int, get_bool, *VariantInternal::get_int(a) < *VariantInternal::get_int(b));
			OPCODE_BINARY_INLINE(OPCODE_INT_LE, get_int, get_int, get_bool, *VariantInternal::get_int(a) <= *VariantInternal::get_int(b));
			OPCODE_BINARY_INLINE(OPCODE_INT_GT, get_int, get_int, get_bool, *VariantInternal::get_int(a) > *VariantInternal::get_int(b));
			OPCODE_BINARY_INLINE(OPCODE_INT_GE, get_int, get_int, get_bool, *VariantInternal::get_int(a) >= *VariantInternal::get_int(b));
			OPCODE_BINARY_INLINE(OPCODE_FLOAT_ADD, get_float, get_float, get_float, *VariantInternal::get_float(a) + *VariantInternal::get_float(b));
			OPCODE_BINARY_INLINE(OPCODE_FLOAT_SUB, get_float, get_float, get_float, *VariantInternal::get_float(a) - *VariantInternal::get_float(b));
			OPCODE_BINARY_INLINE(OPCODE_FLOAT_MUL, get_float, get_float, get_float, *VariantInternal::get_float(a) * *VariantInternal::get_float(b));
			OPCODE_BINARY_INLINE(OPCODE_FLOAT_DIV, get_float, get_float, get_float, *VariantInternal::get_float(a) / *VariantInternal::get_float(b));
			OPCODE_BINARY_INLINE(OPCODE_FLOAT_LT, get_float, get_float, get_bool, *VariantInternal::get_float(a) < *VariantInternal::get_float(b));
			OPCODE_BINARY_INLINE(OPCODE_FLOAT_LE, get_float, get_float, get_bool, *VariantInternal::get_float(a) <= *VariantInternal::get_float(b));
			OPCODE_BINARY_INLINE(OPCODE_FLOAT_GT, get_float, get_float, get_bool, *VariantInternal::get_float(a) > *VariantInternal::get_float(b));
			OPCODE_BINARY_INLINE(OPCODE_FLOAT_GE, get_float, get_float, get_bool, *VariantInternal::get_float(a) >= *VariantInternal::get_float(b));
			OPCODE_BINARY_INLINE(OPCODE_VECTOR2_ADD, get_vector2, get_vector2, get_vector2, *VariantInternal::get_vector2(a) + *VariantInternal::get_vector2(b));
			OPCODE_BINARY_INLINE(OPCODE_VECTOR2_SUB, get_vector2, get_vector2, get_vector2, *VariantInternal::get_vector2(a) - *VariantInternal::get_vector2(b));
			OPCODE_BINARY_INLINE(OPCODE_VECTOR2_MUL_FLOAT, get_vector2, get_float, get_vector2, *VariantInternal::get_vector2(a) * static_cast<real_t>(*VariantInternal::get_float(b)));
			OPCODE_BINARY_INLINE(OPCODE_VECTOR2_MUL, get_vector2, get_vector2, get_vector2, *VariantInternal::get_vector2(a) * *VariantInternal::get_vector2(b));
			OPCODE_BINARY_INLINE(OPCODE_INT_SHIFT_LEFT, get_int, get_int, get_int, *VariantInternal::get_int(a) << *VariantInternal::get_int(b));
			OPCODE_BINARY_INLINE(OPCODE_INT_SHIFT_RIGHT, get_int, get_int, get_int, *VariantInternal::get_int(a) >> *VariantInternal::get_int(b));
			OPCODE_BINARY_INLINE(OPCODE_FLOAT_EQ, get_float, get_float, get_bool, *VariantInternal::get_float(a) == *VariantInternal::get_float(b));
			OPCODE_BINARY_INLINE(OPCODE_FLOAT_NE, get_float, get_float, get_bool, *VariantInternal::get_float(a) != *VariantInternal::get_float(b));
			OPCODE_BINARY_INLINE(OPCODE_VECTOR2I_ADD, get_vector2i, get_vector2i, get_vector2i, *VariantInternal::get_vector2i(a) + *VariantInternal::get_vector2i(b));
			OPCODE_BINARY_INLINE(OPCODE_VECTOR2I_SUB, get_vector2i, get_vector2i, get_vector2i, *VariantInternal::get_vector2i(a) - *VariantInternal::get_vector2i(b));
			OPCODE_BINARY_INLINE(OPCODE_VECTOR2I_EQ, get_vector2i, get_vector2i, get_bool, *VariantInternal::get_vector2i(a) == *VariantInternal::get_vector2i(b));
			OPCODE_BINARY_INLINE(OPCODE_VECTOR2I_NE, get_vector2i, get_vector2i, get_bool, *VariantInternal::get_vector2i(a) != *VariantInternal::get_vector2i(b));
#undef OPCODE_BINARY_INLINE

			OPCODE(OPCODE_INT_NEGATE) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(a, 0);
				GET_VARIANT_PTR(dst, 1);
				*VariantInternal::get_int(dst) = -*VariantInternal::get_int(a);
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_FLOAT_NEGATE) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(a, 0);
				GET_VARIANT_PTR(dst, 1);
				*VariantInternal::get_float(dst) = -*VariantInternal::get_float(a);
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_VECTOR2_GET_X) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(src, 0);
				GET_VARIANT_PTR(dst, 1);
				*VariantInternal::get_float(dst) = static_cast<double>(VariantInternal::get_vector2(src)->x);
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_VECTOR2_GET_Y) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(src, 0);
				GET_VARIANT_PTR(dst, 1);
				*VariantInternal::get_float(dst) = static_cast<double>(VariantInternal::get_vector2(src)->y);
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_VECTOR2_SET_X) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(value, 1);
				VariantInternal::get_vector2(dst)->x = static_cast<real_t>(*VariantInternal::get_float(value));
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_VECTOR2_SET_Y) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(value, 1);
				VariantInternal::get_vector2(dst)->y = static_cast<real_t>(*VariantInternal::get_float(value));
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_VECTOR2I_GET_X) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(src, 0);
				GET_VARIANT_PTR(dst, 1);
				*VariantInternal::get_int(dst) = static_cast<int64_t>(VariantInternal::get_vector2i(src)->x);
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_VECTOR2I_GET_Y) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(src, 0);
				GET_VARIANT_PTR(dst, 1);
				*VariantInternal::get_int(dst) = static_cast<int64_t>(VariantInternal::get_vector2i(src)->y);
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_VECTOR2I_SET_X) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(value, 1);
				VariantInternal::get_vector2i(dst)->x = static_cast<int32_t>(*VariantInternal::get_int(value));
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_VECTOR2I_SET_Y) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(value, 1);
				VariantInternal::get_vector2i(dst)->y = static_cast<int32_t>(*VariantInternal::get_int(value));
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ARRAY_SIZE) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(src, 0);
				GET_VARIANT_PTR(dst, 1);
				*VariantInternal::get_int(dst) = static_cast<int64_t>(VariantInternal::get_array(src)->size());
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ARRAY_IS_EMPTY) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(src, 0);
				GET_VARIANT_PTR(dst, 1);
				*VariantInternal::get_bool(dst) = VariantInternal::get_array(src)->is_empty();
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ARRAY_APPEND) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(base, 0);
				GET_VARIANT_PTR(value, 1);
				VariantInternal::get_array(base)->append(*value);
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_VECTOR2_LENGTH_SQUARED) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(src, 0);
				GET_VARIANT_PTR(dst, 1);
				*VariantInternal::get_float(dst) = static_cast<double>(VariantInternal::get_vector2(src)->length_squared());
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_VECTOR2_DOT) {
				CHECK_SPACE(4);
				GET_VARIANT_PTR(a, 0);
				GET_VARIANT_PTR(b, 1);
				GET_VARIANT_PTR(dst, 2);
				*VariantInternal::get_float(dst) = static_cast<double>(VariantInternal::get_vector2(a)->dot(*VariantInternal::get_vector2(b)));
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_UTILITY_ABSI) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(a, 0);
				GET_VARIANT_PTR(dst, 1);
				*VariantInternal::get_int(dst) = Math::abs(*VariantInternal::get_int(a));
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_UTILITY_ABSF) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(a, 0);
				GET_VARIANT_PTR(dst, 1);
				*VariantInternal::get_float(dst) = Math::abs(*VariantInternal::get_float(a));
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_UTILITY_MINI) {
				CHECK_SPACE(4);
				GET_VARIANT_PTR(a, 0);
				GET_VARIANT_PTR(b, 1);
				GET_VARIANT_PTR(dst, 2);
				const int64_t left = *VariantInternal::get_int(a);
				const int64_t right = *VariantInternal::get_int(b);
				*VariantInternal::get_int(dst) = MIN(left, right);
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_UTILITY_MAXI) {
				CHECK_SPACE(4);
				GET_VARIANT_PTR(a, 0);
				GET_VARIANT_PTR(b, 1);
				GET_VARIANT_PTR(dst, 2);
				const int64_t left = *VariantInternal::get_int(a);
				const int64_t right = *VariantInternal::get_int(b);
				*VariantInternal::get_int(dst) = MAX(left, right);
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_UTILITY_MINF) {
				CHECK_SPACE(4);
				GET_VARIANT_PTR(a, 0);
				GET_VARIANT_PTR(b, 1);
				GET_VARIANT_PTR(dst, 2);
				const double left = *VariantInternal::get_float(a);
				const double right = *VariantInternal::get_float(b);
				*VariantInternal::get_float(dst) = MIN(left, right);
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_UTILITY_MAXF) {
				CHECK_SPACE(4);
				GET_VARIANT_PTR(a, 0);
				GET_VARIANT_PTR(b, 1);
				GET_VARIANT_PTR(dst, 2);
				const double left = *VariantInternal::get_float(a);
				const double right = *VariantInternal::get_float(b);
				*VariantInternal::get_float(dst) = MAX(left, right);
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_UTILITY_CLAMPI) {
				CHECK_SPACE(5);
				GET_VARIANT_PTR(value, 0);
				GET_VARIANT_PTR(minimum, 1);
				GET_VARIANT_PTR(maximum, 2);
				GET_VARIANT_PTR(dst, 3);
				const int64_t v = *VariantInternal::get_int(value);
				const int64_t lo = *VariantInternal::get_int(minimum);
				const int64_t hi = *VariantInternal::get_int(maximum);
				*VariantInternal::get_int(dst) = CLAMP(v, lo, hi);
				ip += 5;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_UTILITY_CLAMPF) {
				CHECK_SPACE(5);
				GET_VARIANT_PTR(value, 0);
				GET_VARIANT_PTR(minimum, 1);
				GET_VARIANT_PTR(maximum, 2);
				GET_VARIANT_PTR(dst, 3);
				const double v = *VariantInternal::get_float(value);
				const double lo = *VariantInternal::get_float(minimum);
				const double hi = *VariantInternal::get_float(maximum);
				*VariantInternal::get_float(dst) = CLAMP(v, lo, hi);
				ip += 5;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_UTILITY_LERPF) {
				CHECK_SPACE(5);
				GET_VARIANT_PTR(from, 0);
				GET_VARIANT_PTR(to, 1);
				GET_VARIANT_PTR(weight, 2);
				GET_VARIANT_PTR(dst, 3);
				*VariantInternal::get_float(dst) = Math::lerp(*VariantInternal::get_float(from), *VariantInternal::get_float(to), *VariantInternal::get_float(weight));
				ip += 5;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_TYPE_TEST_BUILTIN) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(value, 1);

				Variant::Type builtin_type = (Variant::Type)code_ptr[ip + 3];
				GD_ERR_BREAK(builtin_type < 0 || builtin_type >= Variant::VARIANT_MAX);

				VariantInternal::assign_bool_fast(dst, value->get_type() == builtin_type);
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_TYPE_TEST_ARRAY) {
				CHECK_SPACE(6);

				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(value, 1);

				GET_VARIANT_PTR(script_type, 2);
				Variant::Type builtin_type = (Variant::Type)code_ptr[ip + 4];
				int native_type_idx = code_ptr[ip + 5];
				GD_ERR_BREAK(native_type_idx < 0 || native_type_idx >= func->_global_names_count);
				const StringName native_type = func->_global_names_ptr[native_type_idx];

				bool result = false;
				if (value->get_type() == Variant::ARRAY) {
					Array *array = VariantInternal::get_array(value);
					result = array->get_typed_builtin() == ((uint32_t)builtin_type) && array->get_typed_class_name() == native_type && array->get_typed_script() == *script_type;
				}

				*dst = result;
				ip += 6;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_TYPE_TEST_DICTIONARY) {
				CHECK_SPACE(9);

				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(value, 1);

				GET_VARIANT_PTR(key_script_type, 2);
				Variant::Type key_builtin_type = (Variant::Type)code_ptr[ip + 5];
				int key_native_type_idx = code_ptr[ip + 6];
				GD_ERR_BREAK(key_native_type_idx < 0 || key_native_type_idx >= func->_global_names_count);
				const StringName key_native_type = func->_global_names_ptr[key_native_type_idx];

				GET_VARIANT_PTR(value_script_type, 3);
				Variant::Type value_builtin_type = (Variant::Type)code_ptr[ip + 7];
				int value_native_type_idx = code_ptr[ip + 8];
				GD_ERR_BREAK(value_native_type_idx < 0 || value_native_type_idx >= func->_global_names_count);
				const StringName value_native_type = func->_global_names_ptr[value_native_type_idx];

				bool result = false;
				if (value->get_type() == Variant::DICTIONARY) {
					Dictionary *dictionary = VariantInternal::get_dictionary(value);
					result = dictionary->get_typed_key_builtin() == ((uint32_t)key_builtin_type) && dictionary->get_typed_key_class_name() == key_native_type && dictionary->get_typed_key_script() == *key_script_type &&
							dictionary->get_typed_value_builtin() == ((uint32_t)value_builtin_type) && dictionary->get_typed_value_class_name() == value_native_type && dictionary->get_typed_value_script() == *value_script_type;
				}

				*dst = result;
				ip += 9;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_TYPE_TEST_NATIVE) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(value, 1);

				int native_type_idx = code_ptr[ip + 3];
				GD_ERR_BREAK(native_type_idx < 0 || native_type_idx >= func->_global_names_count);
				const StringName &native_type = func->_global_names_ptr[native_type_idx];

				bool result = false;
				if (value->get_type() == Variant::OBJECT) {
					bool was_freed = false;
					Object *object = value->get_validated_object_with_check(was_freed);
					if (unlikely(was_freed)) {
#ifdef DEBUG_ENABLED
						err_text = "Left operand of 'is' is a previously freed instance.";
#endif
						OPCODE_BREAK;
					}
					if (likely(object != nullptr)) {
						result = func->_test_native_type_cached(native_type_idx, object, native_type);
					}
				}

				VariantInternal::assign_bool_fast(dst, result);
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_TYPE_TEST_SCRIPT) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(value, 1);

				GET_VARIANT_PTR(type, 2);
				Script *script_type = Object::cast_to<Script>(type->operator Object *());
				GD_ERR_BREAK(!script_type);

				bool result = false;
				if (value->get_type() == Variant::OBJECT) {
					bool was_freed = false;
					Object *object = value->get_validated_object_with_check(was_freed);
					if (unlikely(was_freed)) {
#ifdef DEBUG_ENABLED
						err_text = "Left operand of 'is' is a previously freed instance.";
#endif
						OPCODE_BREAK;
					}

					if (object != nullptr) {
						ScriptInstance *script_inst = object->get_script_instance();
						if (script_inst != nullptr) {
							if (likely(script_inst->get_language() == GDScriptLanguage::get_singleton() && !script_inst->is_placeholder())) {
								const GDScript *script_cursor = static_cast<const GDScriptInstance *>(script_inst)->script.ptr();
								while (script_cursor != nullptr) {
									if (script_cursor == script_type) {
										result = true;
										break;
									}
									script_cursor = script_cursor->base.ptr();
								}
							} else {
								Script *script_ptr = script_inst->get_script().ptr();
								while (script_ptr) {
									if (script_ptr == script_type) {
										result = true;
										break;
									}
									script_ptr = script_ptr->get_base_script().ptr();
								}
							}
						}
					}
				}

				VariantInternal::assign_bool_fast(dst, result);
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_SET_KEYED) {
				CHECK_SPACE(3);

				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(index, 1);
				GET_VARIANT_PTR(value, 2);

				bool valid;
#ifdef DEBUG_ENABLED
				Variant::VariantSetError err_code = Variant::VariantSetError::SET_OK;
#endif
				const Variant::Type dst_type = dst->get_type();
				if (likely(dst_type == Variant::DICTIONARY)) {
					valid = VariantInternal::get_dictionary(dst)->set(*index, *value);
#ifdef DEBUG_ENABLED
					if (unlikely(!valid)) {
						err_code = Variant::VariantSetError::SET_KEYED_ERR;
					}
#endif
				} else if (dst_type == Variant::ARRAY && index->get_type() == Variant::INT) {
					valid = VariantInternal::get_array(dst)->set_indexed_checked(*VariantInternal::get_int(index), *value);
#ifdef DEBUG_ENABLED
					if (unlikely(!valid)) {
						err_code = Variant::VariantSetError::SET_INDEXED_ERR;
					}
#endif
				} else {
#ifdef DEBUG_ENABLED
					dst->set(*index, *value, &valid, &err_code);
#else
					dst->set(*index, *value, &valid);
#endif
				}
#ifdef DEBUG_ENABLED
				if (!valid) {
					if (dst->is_read_only()) {
						err_text = "Invalid assignment on read-only value (on base: '" + _get_var_type(dst) + "').";
					} else {
						Object *obj = dst->get_validated_object();
						String v = index->operator String();
						bool read_only_property = false;
						if (obj) {
							read_only_property = ClassDB::has_property(obj->get_class_name(), v) && (ClassDB::get_property_setter(obj->get_class_name(), v) == StringName());
						}
						if (read_only_property) {
							err_text = vformat(R"(Cannot set value into property "%s" (on base "%s") because it is read-only.)", v, _get_var_type(dst));
						} else {
							if (!v.is_empty()) {
								v = "'" + v + "'";
							} else {
								v = "of type '" + _get_var_type(index) + "'";
							}
							err_text = "Invalid assignment of property or key " + v + " with value of type '" + _get_var_type(value) + "' on a base object of type '" + _get_var_type(dst) + "'.";
							if (err_code == Variant::VariantSetError::SET_INDEXED_ERR) {
								err_text = "Invalid assignment of index " + v + " (on base: '" + _get_var_type(dst) + "') with value of type '" + _get_var_type(value) + "'.";
							}
						}
					}
					OPCODE_BREAK;
				}
#endif
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_SET_KEYED_VALIDATED) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(index, 1);
				GET_VARIANT_PTR(value, 2);

				int index_setter = code_ptr[ip + 4];
				GD_ERR_BREAK(index_setter < 0 || index_setter >= func->_keyed_setters_count);

				bool valid;
				if (likely(dst->get_type() == Variant::DICTIONARY)) {
					valid = VariantInternal::get_dictionary(dst)->set(*index, *value);
				} else {
					const Variant::ValidatedKeyedSetter setter = func->_keyed_setters_ptr[index_setter];
					setter(dst, index, value, &valid);
				}

#ifdef DEBUG_ENABLED
				if (!valid) {
					if (dst->is_read_only()) {
						err_text = "Invalid assignment on read-only value (on base: '" + _get_var_type(dst) + "').";
					} else {
						String v = index->operator String();
						if (!v.is_empty()) {
							v = "'" + v + "'";
						} else {
							v = "of type '" + _get_var_type(index) + "'";
						}
						err_text = "Invalid assignment of property or key " + v + " with value of type '" + _get_var_type(value) + "' on a base object of type '" + _get_var_type(dst) + "'.";
					}
					OPCODE_BREAK;
				}
#endif
				ip += 5;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_SET_INDEXED_VALIDATED) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(index, 1);
				GET_VARIANT_PTR(value, 2);

				int index_setter = code_ptr[ip + 4];
				GD_ERR_BREAK(index_setter < 0 || index_setter >= func->_indexed_setters_count);

				int64_t int_index = *VariantInternal::get_int(index);

				bool oob = false;
				switch (dst->get_type()) {
					case Variant::ARRAY: {
						oob = !VariantInternal::get_array(dst)->set_indexed_checked(int_index, *value);
					} break;
					case Variant::PACKED_BYTE_ARRAY: {
						Vector<uint8_t> *arr = VariantInternal::get_byte_array(dst);
						const int64_t size = arr->size();
						if (unlikely(int_index < 0)) {
							int_index += size;
						}
						if (unlikely(static_cast<uint64_t>(int_index) >= static_cast<uint64_t>(size))) {
							oob = true;
						} else {
							arr->write[int_index] = static_cast<uint8_t>(*VariantInternal::get_int(value));
						}
					} break;
					case Variant::PACKED_INT32_ARRAY: {
						Vector<int32_t> *arr = VariantInternal::get_int32_array(dst);
						const int64_t size = arr->size();
						if (unlikely(int_index < 0)) {
							int_index += size;
						}
						if (unlikely(static_cast<uint64_t>(int_index) >= static_cast<uint64_t>(size))) {
							oob = true;
						} else {
							arr->write[int_index] = static_cast<int32_t>(*VariantInternal::get_int(value));
						}
					} break;
					case Variant::PACKED_FLOAT32_ARRAY: {
						Vector<float> *arr = VariantInternal::get_float32_array(dst);
						const int64_t size = arr->size();
						if (unlikely(int_index < 0)) {
							int_index += size;
						}
						if (unlikely(static_cast<uint64_t>(int_index) >= static_cast<uint64_t>(size))) {
							oob = true;
						} else {
							arr->write[int_index] = static_cast<float>(*VariantInternal::get_float(value));
						}
					} break;
					default: {
						const Variant::ValidatedIndexedSetter setter = func->_indexed_setters_ptr[index_setter];
						setter(dst, int_index, value, &oob);
					} break;
				}

#ifdef DEBUG_ENABLED
				if (oob) {
					if (dst->is_read_only()) {
						err_text = "Invalid assignment on read-only value (on base: '" + _get_var_type(dst) + "').";
					} else {
						String v = index->operator String();
						if (!v.is_empty()) {
							v = "'" + v + "'";
						} else {
							v = "of type '" + _get_var_type(index) + "'";
						}
						err_text = "Out of bounds set index " + v + " (on base: '" + _get_var_type(dst) + "')";
					}
					OPCODE_BREAK;
				}
#endif
				ip += 5;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_GET_KEYED) {
				CHECK_SPACE(3);

				GET_VARIANT_PTR(src, 0);
				GET_VARIANT_PTR(index, 1);
				GET_VARIANT_PTR(dst, 2);

				bool valid;
#ifdef DEBUG_ENABLED
				Variant::VariantGetError err_code = Variant::VariantGetError::GET_OK;
#endif
				const Variant::Type src_type = src->get_type();
				if (likely(src_type == Variant::DICTIONARY)) {
					const Variant *entry = VariantInternal::get_dictionary(src)->getptr(*index);
					if (likely(entry != nullptr)) {
						if (likely(src != dst)) {
							VariantInternal::assign_fast(dst, entry);
						} else {
							_assign_aliased_variant(dst, entry);
						}
						valid = true;
					} else {
						valid = false;
#ifdef DEBUG_ENABLED
						err_code = Variant::VariantGetError::GET_KEYED_ERR;
#else
						VariantInternal::clear(dst);
#endif
					}
				} else if (src_type == Variant::ARRAY && index->get_type() == Variant::INT) {
					const Variant *element = VariantInternal::get_array(src)->get_indexed_ptr(*VariantInternal::get_int(index));
					if (likely(element != nullptr)) {
						if (likely(src != dst)) {
							VariantInternal::assign_fast(dst, element);
						} else {
							_assign_aliased_variant(dst, element);
						}
						valid = true;
					} else {
						valid = false;
#ifdef DEBUG_ENABLED
						err_code = Variant::VariantGetError::GET_INDEXED_ERR;
#else
						VariantInternal::clear(dst);
#endif
					}
				} else {
#ifdef DEBUG_ENABLED
					_get_keyed_fallback(src, index, dst, valid, err_code);
#else
					_get_keyed_fallback(src, index, dst, valid);
#endif
				}
#ifdef DEBUG_ENABLED
				if (!valid) {
					String v = index->operator String();
					if (!v.is_empty()) {
						v = "'" + v + "'";
					} else {
						v = "of type '" + _get_var_type(index) + "'";
					}
					err_text = "Invalid access to property or key " + v + " on a base object of type '" + _get_var_type(src) + "'.";
					if (err_code == Variant::VariantGetError::GET_INDEXED_ERR) {
						err_text = "Invalid access of index " + v + " on a base object of type: '" + _get_var_type(src) + "'.";
					}
					OPCODE_BREAK;
				}
#endif
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_GET_KEYED_VALIDATED) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(src, 0);
				GET_VARIANT_PTR(key, 1);
				GET_VARIANT_PTR(dst, 2);

				int index_getter = code_ptr[ip + 4];
				GD_ERR_BREAK(index_getter < 0 || index_getter >= func->_keyed_getters_count);

				bool valid;
				if (likely(src->get_type() == Variant::DICTIONARY)) {
					const Variant *entry = VariantInternal::get_dictionary(src)->getptr(*key);
					if (likely(entry != nullptr)) {
						if (likely(src != dst)) {
							VariantInternal::assign_fast(dst, entry);
						} else {
							_assign_aliased_variant(dst, entry);
						}
						valid = true;
					} else {
						valid = false;
					}
				} else {
					const Variant::ValidatedKeyedGetter getter = func->_keyed_getters_ptr[index_getter];
#ifdef DEBUG_ENABLED
					_get_keyed_validated_fallback(getter, src, key, dst, valid);
#else
					getter(src, key, dst, &valid);
#endif
				}
#ifdef DEBUG_ENABLED
				if (!valid) {
					String v = key->operator String();
					if (!v.is_empty()) {
						v = "'" + v + "'";
					} else {
						v = "of type '" + _get_var_type(key) + "'";
					}
					err_text = "Invalid access to property or key " + v + " on a base object of type '" + _get_var_type(src) + "'.";
					OPCODE_BREAK;
				}
#endif
				ip += 5;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_GET_INDEXED_VALIDATED) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(src, 0);
				GET_VARIANT_PTR(index, 1);
				GET_VARIANT_PTR(dst, 2);

				int index_getter = code_ptr[ip + 4];
				GD_ERR_BREAK(index_getter < 0 || index_getter >= func->_indexed_getters_count);

				int64_t int_index = *VariantInternal::get_int(index);

				bool oob = false;
				switch (src->get_type()) {
					case Variant::ARRAY: {
						const Variant *element = VariantInternal::get_array(src)->get_indexed_ptr(int_index);
						if (unlikely(element == nullptr)) {
							oob = true;
						} else if (likely(src != dst)) {
							VariantInternal::assign_fast(dst, element);
						} else {
							_assign_aliased_variant(dst, element);
						}
					} break;
					case Variant::PACKED_BYTE_ARRAY: {
						const Vector<uint8_t> *arr = VariantInternal::get_byte_array(src);
						const int64_t size = arr->size();
						if (unlikely(int_index < 0)) {
							int_index += size;
						}
						if (unlikely(static_cast<uint64_t>(int_index) >= static_cast<uint64_t>(size))) {
							oob = true;
						} else {
							if (unlikely(dst->get_type() != Variant::INT)) {
								VariantTypeAdjust<int64_t>::adjust(dst);
							}
							*VariantInternal::get_int(dst) = arr->ptr()[int_index];
						}
					} break;
					case Variant::PACKED_INT32_ARRAY: {
						const Vector<int32_t> *arr = VariantInternal::get_int32_array(src);
						const int64_t size = arr->size();
						if (unlikely(int_index < 0)) {
							int_index += size;
						}
						if (unlikely(static_cast<uint64_t>(int_index) >= static_cast<uint64_t>(size))) {
							oob = true;
						} else {
							if (unlikely(dst->get_type() != Variant::INT)) {
								VariantTypeAdjust<int64_t>::adjust(dst);
							}
							*VariantInternal::get_int(dst) = arr->ptr()[int_index];
						}
					} break;
					case Variant::PACKED_FLOAT32_ARRAY: {
						const Vector<float> *arr = VariantInternal::get_float32_array(src);
						const int64_t size = arr->size();
						if (unlikely(int_index < 0)) {
							int_index += size;
						}
						if (unlikely(static_cast<uint64_t>(int_index) >= static_cast<uint64_t>(size))) {
							oob = true;
						} else {
							if (unlikely(dst->get_type() != Variant::FLOAT)) {
								VariantTypeAdjust<double>::adjust(dst);
							}
							*VariantInternal::get_float(dst) = arr->ptr()[int_index];
						}
					} break;
					default: {
						const Variant::ValidatedIndexedGetter getter = func->_indexed_getters_ptr[index_getter];
						getter(src, int_index, dst, &oob);
					} break;
				}

#ifdef DEBUG_ENABLED
				if (oob) {
					String v = index->operator String();
					if (!v.is_empty()) {
						v = "'" + v + "'";
					} else {
						v = "of type '" + _get_var_type(index) + "'";
					}
					err_text = "Out of bounds get index " + v + " (on base: '" + _get_var_type(src) + "')";
					OPCODE_BREAK;
				}
#endif
				ip += 5;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_SET_NAMED) {
				CHECK_SPACE(3);

				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(value, 1);

				int indexname = code_ptr[ip + 3];

				GD_ERR_BREAK(indexname < 0 || indexname >= func->_global_names_count);
				const StringName *index = &func->_global_names_ptr[indexname];

				bool handled = false;
				if (likely(dst->get_type() == Variant::OBJECT)) {
#ifdef DEBUG_ENABLED
					Object *target_obj = dst->get_validated_object();
#else
					Object *target_obj = dst->is_ref_counted() ? *VariantInternal::get_object(dst) : dst->get_validated_object();
#endif
					if (likely(target_obj != nullptr)) {
#ifndef TOOLS_ENABLED
						const MemberCacheSlot *native_slot = nullptr;
#endif
						ScriptInstance *script_inst = target_obj->get_script_instance();
						if (script_inst != nullptr) {
							if (likely(script_inst->get_language() == GDScriptLanguage::get_singleton() && !script_inst->is_placeholder())) {
								GDScriptInstance *gds_inst = static_cast<GDScriptInstance *>(script_inst);
								const GDScript *target_script = gds_inst->script.ptr();
								if (likely(target_script != nullptr && target_script->valid)) {
									const MemberCacheSlot *slot = func->_lookup_script_member_cache(indexname, target_script, target_obj);
									if (unlikely(slot == nullptr)) {
										slot = func->_populate_gdscript_member_cache(indexname, target_script, target_obj);
									}
									if (likely(slot != nullptr)) {
										if (likely(slot->kind == MemberCacheSlot::GDSCRIPT_DIRECT)) {
											if (likely(slot->member_data_type->is_type_exact_fast(*value))) {
												VariantInternal::assign_fast(&gds_inst->members.ptrw()[slot->member_index], value);
												ip += 4;
												DISPATCH_OPCODE;
											}
										} else if (slot->kind == MemberCacheSlot::GDSCRIPT_ACCESSOR) {
											if (likely(slot->member_data_type->is_type_exact_fast(*value))) {
												if (slot->setter_func == nullptr) {
													VariantInternal::assign_fast(&gds_inst->members.ptrw()[slot->member_index], value);
													ip += 4;
													DISPATCH_OPCODE;
												}
												GDScriptFunction *setter_func = slot->setter_func;
												const uint32_t callee_frame_bytes = likely(setter_func->_frame_bytes != 0)
														? setter_func->_frame_bytes
														: static_cast<uint32_t>(sizeof(Variant) * static_cast<size_t>(setter_func->_stack_size) + sizeof(Variant *) * static_cast<size_t>(setter_func->_instruction_args_size));
												if (likely(setter_func->_code_ptr != nullptr &&
															!setter_func->is_vararg() &&
															setter_func->_argument_count == 1 &&
															vm_state.call_depth < MAX_CALL_DEPTH &&
															vm_state.inline_frame_top < static_cast<uint32_t>(MAX_CALL_DEPTH) &&
															callee_frame_bytes <= VM_SINGLE_FRAME_ALLOCA_LIMIT &&
															vm_state.alloca_bytes_in_use <= VM_TOTAL_ALLOCA_BUDGET &&
															callee_frame_bytes <= VM_TOTAL_ALLOCA_BUDGET - vm_state.alloca_bytes_in_use
#ifdef DEBUG_ENABLED
															&& !GDScriptLanguage::get_singleton()->profiling
#endif
															)) {
													const bool arg_exact = setter_func->_all_args_fast_check
															? (setter_func->_fast_arg_types[0] == Variant::NIL || static_cast<uint8_t>(value->get_type()) == setter_func->_fast_arg_types[0])
															: setter_func->argument_types[0].is_type_exact_fast(*value);
													if (likely(arg_exact && vm_state.ensure_buffer() != nullptr && vm_state.ensure_frames() != nullptr)) {
														cold_state.pending_callee = setter_func;
														cold_state.pending_instance = gds_inst;
														cold_state.pending_single_arg = value;
														cold_state.pending_args = &cold_state.pending_single_arg;
														cold_state.pending_argc = 1;
														cold_state.pending_ret_slot = nullptr;
														cold_state.pending_return_ip = ip + 4;
#ifdef DEBUG_ENABLED
														cold_state.pending_call_ret = false;
														cold_state.pending_call_async = false;
#endif
														goto INLINE_FRAME_PUSH;
													}
												}
												const Variant *arg_ptr = value;
												Callable::CallError err;
												setter_func->call(gds_inst, &arg_ptr, 1, err);
												if (likely(err.error == Callable::CallError::CALL_OK)) {
													ip += 4;
													DISPATCH_OPCODE;
												}
											}
#ifndef TOOLS_ENABLED
										} else if (slot->kind == MemberCacheSlot::NATIVE_PROPERTY) {
											native_slot = slot;
#endif
										}
									}
								}
							}
						} else {
#ifndef TOOLS_ENABLED
							const void *gdtype_key = &target_obj->get_gdtype();
							native_slot = func->_lookup_member_cache(indexname, gdtype_key);
							if (unlikely(native_slot == nullptr)) {
								native_slot = func->_populate_native_member_cache(indexname, target_obj);
							}
#endif
						}
#ifndef TOOLS_ENABLED
						if (native_slot != nullptr && native_slot->kind == MemberCacheSlot::NATIVE_PROPERTY && native_slot->native_setter != nullptr && value->get_type() == native_slot->setter_arg_type) {
							const Variant *arg_ptr = value;
							native_slot->native_setter->validated_call(target_obj, &arg_ptr, nullptr);
							handled = true;
						}
#endif
					}
				} else {
					handled = func->_set_named_cached_fallback(indexname, dst, value, nullptr, nullptr, nullptr);
				}

				if (unlikely(!handled)) {
					bool valid;
					dst->set_named(*index, *value, valid);

#ifdef DEBUG_ENABLED
					if (!valid) {
						if (dst->is_read_only()) {
							err_text = "Invalid assignment on read-only value (on base: '" + _get_var_type(dst) + "').";
						} else {
							Object *obj = dst->get_validated_object();
							bool read_only_property = false;
							if (obj) {
								read_only_property = ClassDB::has_property(obj->get_class_name(), *index) && (ClassDB::get_property_setter(obj->get_class_name(), *index) == StringName());
							}
							if (read_only_property) {
								err_text = vformat(R"(Cannot set value into property "%s" (on base "%s") because it is read-only.)", String(*index), _get_var_type(dst));
							} else {
								err_text = "Invalid assignment of property or key '" + String(*index) + "' with value of type '" + _get_var_type(value) + "' on a base object of type '" + _get_var_type(dst) + "'.";
							}
						}
						OPCODE_BREAK;
					}
#endif
				}
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_SET_NAMED_VALIDATED) {
				CHECK_SPACE(3);

				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(value, 1);

				int index_setter = code_ptr[ip + 3];
				GD_ERR_BREAK(index_setter < 0 || index_setter >= func->_setters_count);
				const Variant::ValidatedSetter setter = func->_setters_ptr[index_setter];

				setter(dst, value);
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_GET_NAMED) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(src, 0);
				GET_VARIANT_PTR(dst, 1);

				int indexname = code_ptr[ip + 3];

				GD_ERR_BREAK(indexname < 0 || indexname >= func->_global_names_count);
				const StringName *index = &func->_global_names_ptr[indexname];

				bool handled = false;
				if (likely(src->get_type() == Variant::OBJECT)) {
#ifdef DEBUG_ENABLED
					Object *target_obj = src->get_validated_object();
#else
					Object *target_obj = src->is_ref_counted() ? *VariantInternal::get_object(src) : src->get_validated_object();
#endif
					if (likely(target_obj != nullptr)) {
						const MemberCacheSlot *native_slot = nullptr;
						ScriptInstance *script_inst = target_obj->get_script_instance();
						if (script_inst != nullptr) {
							if (likely(script_inst->get_language() == GDScriptLanguage::get_singleton() && !script_inst->is_placeholder())) {
								GDScriptInstance *gds_inst = static_cast<GDScriptInstance *>(script_inst);
								const GDScript *target_script = gds_inst->script.ptr();
								if (likely(target_script != nullptr && target_script->valid)) {
									const MemberCacheSlot *slot = func->_lookup_script_member_cache(indexname, target_script, target_obj);
									if (unlikely(slot == nullptr)) {
										slot = func->_populate_gdscript_member_cache(indexname, target_script, target_obj);
									}
									if (likely(slot != nullptr)) {
										if (likely(slot->kind == MemberCacheSlot::GDSCRIPT_DIRECT)) {
											if (likely(src != dst)) {
												VariantInternal::assign_fast(dst, &gds_inst->members.ptr()[slot->member_index]);
											} else {
												Variant temp_val = gds_inst->members.ptr()[slot->member_index];
												VariantInternal::assign_move_fast(dst, temp_val);
											}
											ip += 4;
											DISPATCH_OPCODE;
										} else if (slot->kind == MemberCacheSlot::GDSCRIPT_ACCESSOR) {
											if (slot->getter_func == nullptr) {
												if (likely(src != dst)) {
													VariantInternal::assign_fast(dst, &gds_inst->members.ptr()[slot->member_index]);
												} else {
													Variant temp_val = gds_inst->members.ptr()[slot->member_index];
													VariantInternal::assign_move_fast(dst, temp_val);
												}
												ip += 4;
												DISPATCH_OPCODE;
											}
											GDScriptFunction *getter_func = slot->getter_func;
											const uint32_t callee_frame_bytes = likely(getter_func->_frame_bytes != 0)
													? getter_func->_frame_bytes
													: static_cast<uint32_t>(sizeof(Variant) * static_cast<size_t>(getter_func->_stack_size) + sizeof(Variant *) * static_cast<size_t>(getter_func->_instruction_args_size));
											if (likely(getter_func->_code_ptr != nullptr &&
														!getter_func->is_vararg() &&
														getter_func->_argument_count == 0 &&
														vm_state.call_depth < MAX_CALL_DEPTH &&
														vm_state.inline_frame_top < static_cast<uint32_t>(MAX_CALL_DEPTH) &&
														callee_frame_bytes <= VM_SINGLE_FRAME_ALLOCA_LIMIT &&
														vm_state.alloca_bytes_in_use <= VM_TOTAL_ALLOCA_BUDGET &&
														callee_frame_bytes <= VM_TOTAL_ALLOCA_BUDGET - vm_state.alloca_bytes_in_use
#ifdef DEBUG_ENABLED
														&& !GDScriptLanguage::get_singleton()->profiling
#endif
														)) {
												if (likely(vm_state.ensure_buffer() != nullptr && vm_state.ensure_frames() != nullptr)) {
													cold_state.pending_callee = getter_func;
													cold_state.pending_instance = gds_inst;
													cold_state.pending_args = nullptr;
													cold_state.pending_argc = 0;
													cold_state.pending_ret_slot = dst;
													cold_state.pending_return_ip = ip + 4;
#ifdef DEBUG_ENABLED
													cold_state.pending_call_ret = false;
													cold_state.pending_call_async = false;
#endif
													goto INLINE_FRAME_PUSH;
												}
											}
											{
												Callable::CallError err;
												Variant getter_ret = getter_func->call(gds_inst, nullptr, 0, err);
												if (likely(err.error == Callable::CallError::CALL_OK)) {
													VariantInternal::assign_move_fast(dst, getter_ret);
												} else {
													*dst = Variant();
												}
											}
											ip += 4;
											DISPATCH_OPCODE;
										} else if (slot->kind == MemberCacheSlot::NATIVE_PROPERTY) {
											native_slot = slot;
										} else {
											handled = func->_get_named_cached_fallback(indexname, src, dst, target_obj, target_script, slot);
										}
									}
								}
							}
						} else {
							const void *gdtype_key = &target_obj->get_gdtype();
							native_slot = func->_lookup_member_cache(indexname, gdtype_key);
							if (unlikely(native_slot == nullptr)) {
								native_slot = func->_populate_native_member_cache(indexname, target_obj);
							}
						}
						if (native_slot != nullptr && native_slot->kind == MemberCacheSlot::NATIVE_PROPERTY && native_slot->native_getter != nullptr) {
							if (likely(src != dst)) {
								if (unlikely(dst->get_type() != native_slot->getter_return_type)) {
									VariantInternal::initialize(dst, native_slot->getter_return_type);
								}
								native_slot->native_getter->validated_call(target_obj, nullptr, dst);
							} else {
								Variant temp_ret;
								VariantInternal::initialize(&temp_ret, native_slot->getter_return_type);
								native_slot->native_getter->validated_call(target_obj, nullptr, &temp_ret);
								VariantInternal::assign_move_fast(dst, temp_ret);
							}
							handled = true;
						}
					}
				} else {
					handled = func->_get_named_cached_fallback(indexname, src, dst, nullptr, nullptr, nullptr);
				}

				if (unlikely(!handled)) {
					bool valid;
#ifdef DEBUG_ENABLED
					//allow better error message in cases where src and dst are the same stack position
					Variant ret = src->get_named(*index, valid);

#else
					*dst = src->get_named(*index, valid);
#endif
#ifdef DEBUG_ENABLED
					if (!valid) {
						err_text = "Invalid access to property or key '" + index->operator String() + "' on a base object of type '" + _get_var_type(src) + "'.";
						OPCODE_BREAK;
					}
					*dst = ret;
#endif
				}
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_GET_NAMED_VALIDATED) {
				CHECK_SPACE(3);

				GET_VARIANT_PTR(src, 0);
				GET_VARIANT_PTR(dst, 1);

				int index_getter = code_ptr[ip + 3];
				GD_ERR_BREAK(index_getter < 0 || index_getter >= func->_getters_count);
				const Variant::ValidatedGetter getter = func->_getters_ptr[index_getter];

				getter(src, dst);
				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_SET_MEMBER) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(src, 0);
				int indexname = code_ptr[ip + 2];
				GD_ERR_BREAK(indexname < 0 || indexname >= func->_global_names_count);
				const StringName *index = &func->_global_names_ptr[indexname];

				if (unlikely(!func->_set_member_cached(indexname, p_instance->owner, src))) {
					bool valid;
#ifndef DEBUG_ENABLED
					ClassDB::set_property(p_instance->owner, *index, *src, &valid);
#else
					bool ok = ClassDB::set_property(p_instance->owner, *index, *src, &valid);
					if (!ok) {
						err_text = "Internal error setting property: " + String(*index);
						OPCODE_BREAK;
					} else if (!valid) {
						err_text = "Error setting property '" + String(*index) + "' with value of type " + Variant::get_type_name(src->get_type()) + ".";
						OPCODE_BREAK;
					}
#endif
				}
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_GET_MEMBER) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(dst, 0);
				int indexname = code_ptr[ip + 2];
				GD_ERR_BREAK(indexname < 0 || indexname >= func->_global_names_count);
				const StringName *index = &func->_global_names_ptr[indexname];

				if (unlikely(!func->_get_member_cached(indexname, p_instance->owner, dst))) {
#ifndef DEBUG_ENABLED
					ClassDB::get_property(p_instance->owner, *index, *dst);
#else
					bool ok = ClassDB::get_property(p_instance->owner, *index, *dst);
					if (!ok) {
						err_text = "Internal error getting property: " + String(*index);
						OPCODE_BREAK;
					}
#endif
				}
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_SET_STATIC_VARIABLE) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(value, 0);

				GET_VARIANT_PTR(_class, 1);
				GDScript *gdscript = Object::cast_to<GDScript>(_class->operator Object *());
				GD_ERR_BREAK(!gdscript);

				int index = code_ptr[ip + 3];
				GD_ERR_BREAK(index < 0 || index >= gdscript->static_variables.size());

				gdscript->static_variables.write[index] = *value;

				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_GET_STATIC_VARIABLE) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(target, 0);

				GET_VARIANT_PTR(_class, 1);
				GDScript *gdscript = Object::cast_to<GDScript>(_class->operator Object *());
				GD_ERR_BREAK(!gdscript);

				int index = code_ptr[ip + 3];
				GD_ERR_BREAK(index < 0 || index >= gdscript->static_variables.size());

				*target = gdscript->static_variables[index];

				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ASSIGN) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(src, 1);

				VariantInternal::assign_fast(dst, src);

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ASSIGN_NULL) {
				CHECK_SPACE(2);
				GET_VARIANT_PTR(dst, 0);

				*dst = Variant();

				ip += 2;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ASSIGN_TRUE) {
				CHECK_SPACE(2);
				GET_VARIANT_PTR(dst, 0);

				*dst = true;

				ip += 2;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ASSIGN_FALSE) {
				CHECK_SPACE(2);
				GET_VARIANT_PTR(dst, 0);

				*dst = false;

				ip += 2;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ASSIGN_TYPED_BUILTIN) {
				CHECK_SPACE(4);
				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(src, 1);

				Variant::Type var_type = (Variant::Type)code_ptr[ip + 3];
				GD_ERR_BREAK(var_type < 0 || var_type >= Variant::VARIANT_MAX);

				if (src->get_type() != var_type) {
#ifdef DEBUG_ENABLED
					if (Variant::can_convert_strict(src->get_type(), var_type)) {
#endif // DEBUG_ENABLED
						Callable::CallError ce;
						Variant::construct(var_type, *dst, const_cast<const Variant **>(&src), 1, ce);
					} else {
#ifdef DEBUG_ENABLED
						err_text = "Trying to assign value of type '" + Variant::get_type_name(src->get_type()) +
								"' to a variable of type '" + Variant::get_type_name(var_type) + "'.";
						OPCODE_BREAK;
					}
				} else {
#endif // DEBUG_ENABLED
					*dst = *src;
				}

				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ASSIGN_TYPED_ARRAY) {
				CHECK_SPACE(6);
				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(src, 1);

				GET_VARIANT_PTR(script_type, 2);
				Variant::Type builtin_type = (Variant::Type)code_ptr[ip + 4];
				int native_type_idx = code_ptr[ip + 5];
				GD_ERR_BREAK(native_type_idx < 0 || native_type_idx >= func->_global_names_count);
				const StringName native_type = func->_global_names_ptr[native_type_idx];

				if (src->get_type() != Variant::ARRAY) {
#ifdef DEBUG_ENABLED
					err_text = vformat(R"(Trying to assign a value of type "%s" to a variable of type "Array[%s]".)",
							_get_var_type(src), _get_element_type(builtin_type, native_type, *script_type));
#endif // DEBUG_ENABLED
					OPCODE_BREAK;
				}

				Array *array = VariantInternal::get_array(src);

				if (array->get_typed_builtin() != ((uint32_t)builtin_type) || array->get_typed_class_name() != native_type || array->get_typed_script() != *script_type) {
#ifdef DEBUG_ENABLED
					err_text = vformat(R"(Trying to assign an array of type "%s" to a variable of type "Array[%s]".)",
							_get_var_type(src), _get_element_type(builtin_type, native_type, *script_type));
#endif // DEBUG_ENABLED
					OPCODE_BREAK;
				}

				*dst = *src;

				ip += 6;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ASSIGN_TYPED_DICTIONARY) {
				CHECK_SPACE(9);
				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(src, 1);

				GET_VARIANT_PTR(key_script_type, 2);
				Variant::Type key_builtin_type = (Variant::Type)code_ptr[ip + 5];
				int key_native_type_idx = code_ptr[ip + 6];
				GD_ERR_BREAK(key_native_type_idx < 0 || key_native_type_idx >= func->_global_names_count);
				const StringName key_native_type = func->_global_names_ptr[key_native_type_idx];

				GET_VARIANT_PTR(value_script_type, 3);
				Variant::Type value_builtin_type = (Variant::Type)code_ptr[ip + 7];
				int value_native_type_idx = code_ptr[ip + 8];
				GD_ERR_BREAK(value_native_type_idx < 0 || value_native_type_idx >= func->_global_names_count);
				const StringName value_native_type = func->_global_names_ptr[value_native_type_idx];

				if (src->get_type() != Variant::DICTIONARY) {
#ifdef DEBUG_ENABLED
					err_text = vformat(R"(Trying to assign a value of type "%s" to a variable of type "Dictionary[%s, %s]".)",
							_get_var_type(src), _get_element_type(key_builtin_type, key_native_type, *key_script_type),
							_get_element_type(value_builtin_type, value_native_type, *value_script_type));
#endif // DEBUG_ENABLED
					OPCODE_BREAK;
				}

				Dictionary *dictionary = VariantInternal::get_dictionary(src);

				if (dictionary->get_typed_key_builtin() != ((uint32_t)key_builtin_type) || dictionary->get_typed_key_class_name() != key_native_type || dictionary->get_typed_key_script() != *key_script_type ||
						dictionary->get_typed_value_builtin() != ((uint32_t)value_builtin_type) || dictionary->get_typed_value_class_name() != value_native_type || dictionary->get_typed_value_script() != *value_script_type) {
#ifdef DEBUG_ENABLED
					err_text = vformat(R"(Trying to assign a dictionary of type "%s" to a variable of type "Dictionary[%s, %s]".)",
							_get_var_type(src), _get_element_type(key_builtin_type, key_native_type, *key_script_type),
							_get_element_type(value_builtin_type, value_native_type, *value_script_type));
#endif // DEBUG_ENABLED
					OPCODE_BREAK;
				}

				*dst = *src;

				ip += 9;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ASSIGN_TYPED_NATIVE) {
				CHECK_SPACE(4);
				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(src, 1);

#ifdef DEBUG_ENABLED
				GET_VARIANT_PTR(type, 2);
				GDScriptNativeClass *nc = Object::cast_to<GDScriptNativeClass>(type->operator Object *());
				GD_ERR_BREAK(!nc);
				if (src->get_type() != Variant::OBJECT && src->get_type() != Variant::NIL) {
					err_text = "Trying to assign value of type '" + Variant::get_type_name(src->get_type()) +
							"' to a variable of type '" + nc->get_name() + "'.";
					OPCODE_BREAK;
				}

				if (src->get_type() == Variant::OBJECT) {
					bool was_freed = false;
					Object *src_obj = src->get_validated_object_with_check(was_freed);
					if (!src_obj && was_freed) {
						err_text = "Trying to assign invalid previously freed instance.";
						OPCODE_BREAK;
					}

					if (src_obj && !ClassDB::is_parent_class(src_obj->get_class_name(), nc->get_name())) {
						err_text = "Trying to assign value of type '" + src_obj->get_class_name() +
								"' to a variable of type '" + nc->get_name() + "'.";
						OPCODE_BREAK;
					}
				}
#endif // DEBUG_ENABLED
				*dst = *src;

				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ASSIGN_TYPED_SCRIPT) {
				CHECK_SPACE(4);
				GET_VARIANT_PTR(dst, 0);
				GET_VARIANT_PTR(src, 1);

#ifdef DEBUG_ENABLED
				GET_VARIANT_PTR(type, 2);
				Script *base_type = Object::cast_to<Script>(type->operator Object *());

				GD_ERR_BREAK(!base_type);

				if (src->get_type() != Variant::OBJECT && src->get_type() != Variant::NIL) {
					err_text = "Trying to assign a non-object value to a variable of type '" + base_type->get_path().get_file() + "'.";
					OPCODE_BREAK;
				}

				if (src->get_type() == Variant::OBJECT) {
					bool was_freed = false;
					Object *val_obj = src->get_validated_object_with_check(was_freed);
					if (!val_obj && was_freed) {
						err_text = "Trying to assign invalid previously freed instance.";
						OPCODE_BREAK;
					}

					if (val_obj) { // src is not null
						ScriptInstance *scr_inst = val_obj->get_script_instance();
						if (!scr_inst) {
							err_text = "Trying to assign value of type '" + val_obj->get_class_name() +
									"' to a variable of type '" + base_type->get_path().get_file() + "'.";
							OPCODE_BREAK;
						}

						Script *src_type = scr_inst->get_script().ptr();
						bool valid = false;

						while (src_type) {
							if (src_type == base_type) {
								valid = true;
								break;
							}
							src_type = src_type->get_base_script().ptr();
						}

						if (!valid) {
							err_text = "Trying to assign value of type '" + val_obj->get_script_instance()->get_script()->get_path().get_file() +
									"' to a variable of type '" + base_type->get_path().get_file() + "'.";
							OPCODE_BREAK;
						}
					}
				}
#endif // DEBUG_ENABLED

				*dst = *src;

				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CAST_TO_BUILTIN) {
				CHECK_SPACE(4);
				GET_VARIANT_PTR(src, 0);
				GET_VARIANT_PTR(dst, 1);
				Variant::Type to_type = (Variant::Type)code_ptr[ip + 3];

				GD_ERR_BREAK(to_type < 0 || to_type >= Variant::VARIANT_MAX);

				bool freed = false;
				if (src->get_type() == Variant::OBJECT && !src->get_validated_object_with_check(freed) && freed) {
#ifdef DEBUG_ENABLED
					err_text = "Trying to cast a freed object.";
#else
					func->_report_runtime_error("Trying to cast a freed object.");
#endif
					OPCODE_BREAK;
				}

				Callable::CallError err;
				Variant::construct(to_type, *dst, (const Variant **)&src, 1, err);

				if (unlikely(err.error != Callable::CallError::CALL_OK)) {
					String message = "Invalid cast: could not convert value to '" + Variant::get_type_name(to_type) + "'.";
#ifdef DEBUG_ENABLED
					err_text = message;
#else
					func->_report_runtime_error(message);
#endif
					OPCODE_BREAK;
				}

				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CAST_TO_NATIVE) {
				CHECK_SPACE(4);
				GET_VARIANT_PTR(src, 0);
				GET_VARIANT_PTR(dst, 1);
				GET_VARIANT_PTR(to_type, 2);

				GDScriptNativeClass *nc = Object::cast_to<GDScriptNativeClass>(to_type->operator Object *());
				GD_ERR_BREAK(!nc);

				bool freed = false;
				if (src->get_type() == Variant::OBJECT && !src->get_validated_object_with_check(freed) && freed) {
#ifdef DEBUG_ENABLED
					err_text = "Trying to cast a freed object.";
#else
					func->_report_runtime_error("Trying to cast a freed object.");
#endif
					OPCODE_BREAK;
				}
				if (unlikely(src->get_type() != Variant::OBJECT && src->get_type() != Variant::NIL)) {
#ifdef DEBUG_ENABLED
					err_text = "Invalid cast: can't convert a non-object value to an object type.";
#else
					func->_report_runtime_error("Invalid cast: can't convert a non-object value to an object type.");
#endif
					OPCODE_BREAK;
				}
				Object *src_obj = (src->get_type() == Variant::OBJECT) ? src->operator Object *() : nullptr;

				if (src_obj && src_obj->get_class_name() != nc->get_name() && !ClassDB::is_parent_class(src_obj->get_class_name(), nc->get_name())) {
					*dst = Variant(); // invalid cast, assign NULL
				} else {
					VariantInternal::assign_fast(dst, src);
				}

				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CAST_TO_SCRIPT) {
				CHECK_SPACE(4);
				GET_VARIANT_PTR(src, 0);
				GET_VARIANT_PTR(dst, 1);
				GET_VARIANT_PTR(to_type, 2);

				Script *base_type = Object::cast_to<Script>(to_type->operator Object *());

				GD_ERR_BREAK(!base_type);

				bool freed = false;
				if (src->get_type() == Variant::OBJECT && !src->get_validated_object_with_check(freed) && freed) {
#ifdef DEBUG_ENABLED
					err_text = "Trying to cast a freed object.";
#else
					func->_report_runtime_error("Trying to cast a freed object.");
#endif
					OPCODE_BREAK;
				}
				if (unlikely(src->get_type() != Variant::OBJECT && src->get_type() != Variant::NIL)) {
#ifdef DEBUG_ENABLED
					err_text = "Trying to assign a non-object value to a variable of type '" + base_type->get_path().get_file() + "'.";
#else
					func->_report_runtime_error("Invalid cast: can't convert a non-object value to an object type.");
#endif
					OPCODE_BREAK;
				}

				bool valid = false;

				if (src->get_type() == Variant::OBJECT) {
					Object *src_obj = src->operator Object *();
					if (src_obj != nullptr) {
						ScriptInstance *scr_inst = src_obj->get_script_instance();
						if (scr_inst != nullptr) {
							if (likely(scr_inst->get_language() == GDScriptLanguage::get_singleton() && !scr_inst->is_placeholder())) {
								const GDScript *script_cursor = static_cast<const GDScriptInstance *>(scr_inst)->script.ptr();
								while (script_cursor != nullptr) {
									if (script_cursor == base_type) {
										valid = true;
										break;
									}
									script_cursor = script_cursor->base.ptr();
								}
							} else {
								Script *src_type = scr_inst->get_script().ptr();
								while (src_type) {
									if (src_type == base_type) {
										valid = true;
										break;
									}
									src_type = src_type->get_base_script().ptr();
								}
							}
						}
					}
				}

				if (valid) {
					*dst = *src; // Valid cast, copy the source object
				} else {
					*dst = Variant(); // invalid cast, assign NULL
				}

				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CONSTRUCT) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(2 + instr_arg_count);

				ip += instr_arg_count;

				int argc = code_ptr[ip + 1];

				Variant::Type t = Variant::Type(code_ptr[ip + 2]);

				Variant **argptrs = instruction_args;

				GET_INSTRUCTION_ARG(dst, argc);

				Callable::CallError err;
				Variant::construct(t, *dst, (const Variant **)argptrs, argc, err);

#ifdef DEBUG_ENABLED
				if (err.error != Callable::CallError::CALL_OK) {
					err_text = func->_get_call_error("'" + Variant::get_type_name(t) + "' constructor", (const Variant **)argptrs, argc, *dst, err);
					OPCODE_BREAK;
				}
#endif

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CONSTRUCT_VALIDATED) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(2 + instr_arg_count);
				ip += instr_arg_count;

				int argc = code_ptr[ip + 1];

				int constructor_idx = code_ptr[ip + 2];
				GD_ERR_BREAK(constructor_idx < 0 || constructor_idx >= func->_constructors_count);
				Variant::ValidatedConstructor constructor = func->_constructors_ptr[constructor_idx];

				Variant **argptrs = instruction_args;

				GET_INSTRUCTION_ARG(dst, argc);

				constructor(dst, (const Variant **)argptrs);

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CONSTRUCT_ARRAY) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(1 + instr_arg_count);
				ip += instr_arg_count;

				int argc = code_ptr[ip + 1];
				GET_INSTRUCTION_ARG(dst, argc);
				_construct_array_into(dst, const_cast<const Variant *const *>(instruction_args), argc);

				ip += 2;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CONSTRUCT_TYPED_ARRAY) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(3 + instr_arg_count);
				ip += instr_arg_count;

				int argc = code_ptr[ip + 1];

				GET_INSTRUCTION_ARG(script_type, argc + 1);
				Variant::Type builtin_type = (Variant::Type)code_ptr[ip + 2];
				int native_type_idx = code_ptr[ip + 3];
				GD_ERR_BREAK(native_type_idx < 0 || native_type_idx >= func->_global_names_count);
				const StringName &native_type = func->_global_names_ptr[native_type_idx];

				GET_INSTRUCTION_ARG(dst, argc);
				_construct_typed_array_into(dst, builtin_type, native_type, *script_type, const_cast<const Variant *const *>(instruction_args), argc);

				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CONSTRUCT_DICTIONARY) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(2 + instr_arg_count);

				ip += instr_arg_count;

				int argc = code_ptr[ip + 1];
				GET_INSTRUCTION_ARG(dst, argc * 2);
				_construct_dictionary_into(dst, const_cast<const Variant *const *>(instruction_args), argc);

				ip += 2;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CONSTRUCT_TYPED_DICTIONARY) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(6 + instr_arg_count);
				ip += instr_arg_count;

				int argc = code_ptr[ip + 1];

				GET_INSTRUCTION_ARG(key_script_type, argc * 2 + 1);
				Variant::Type key_builtin_type = (Variant::Type)code_ptr[ip + 2];
				int key_native_type_idx = code_ptr[ip + 3];
				GD_ERR_BREAK(key_native_type_idx < 0 || key_native_type_idx >= func->_global_names_count);
				const StringName &key_native_type = func->_global_names_ptr[key_native_type_idx];

				GET_INSTRUCTION_ARG(value_script_type, argc * 2 + 2);
				Variant::Type value_builtin_type = (Variant::Type)code_ptr[ip + 4];
				int value_native_type_idx = code_ptr[ip + 5];
				GD_ERR_BREAK(value_native_type_idx < 0 || value_native_type_idx >= func->_global_names_count);
				const StringName &value_native_type = func->_global_names_ptr[value_native_type_idx];

				GET_INSTRUCTION_ARG(dst, argc * 2);
				_construct_typed_dictionary_into(dst, key_builtin_type, key_native_type, *key_script_type, value_builtin_type, value_native_type, *value_script_type, const_cast<const Variant *const *>(instruction_args), argc);

				ip += 6;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CALL_ASYNC)
			OPCODE(OPCODE_CALL_RETURN)
			OPCODE(OPCODE_CALL) {
				bool call_ret = (code_ptr[ip]) != OPCODE_CALL;
#ifdef DEBUG_ENABLED
				bool call_async = (code_ptr[ip]) == OPCODE_CALL_ASYNC;
#endif
				LOAD_CALL_ARGS
				int methodname_idx = code_ptr[ip + 2];
				GD_ERR_BREAK(methodname_idx < 0 || methodname_idx >= func->_global_names_count);
				const StringName *methodname = &func->_global_names_ptr[methodname_idx];

				Variant **argptrs = instruction_args;

#ifdef DEBUG_ENABLED
				uint64_t call_time = 0;

				if (GDScriptLanguage::get_singleton()->profiling) {
					call_time = OS::get_singleton()->get_ticks_usec();
				}
				Variant::Type base_type = base->get_type();
				Object *base_obj = base->get_validated_object();
#endif

#ifndef DEBUG_ENABLED
				Object *native_target_obj = nullptr;
				const GDScript *native_script_key = nullptr;
#endif
				GDScriptInstance *gds_target_instance = nullptr;
				if (base == &stack[ADDR_STACK_SELF] && p_instance != nullptr) {
					gds_target_instance = p_instance;
#ifndef DEBUG_ENABLED
					native_target_obj = p_instance->owner;
#endif
				} else if (base->get_type() == Variant::OBJECT) {
#ifdef DEBUG_ENABLED
					Object *target_obj = base_obj;
#else
					Object *target_obj = *VariantInternal::get_object(base);
#endif
					if (likely(target_obj != nullptr)) {
						ScriptInstance *script_inst = target_obj->get_script_instance();
						if (script_inst != nullptr) {
							if (likely(script_inst->get_language() == GDScriptLanguage::get_singleton() && !script_inst->is_placeholder())) {
								gds_target_instance = static_cast<GDScriptInstance *>(script_inst);
#ifndef DEBUG_ENABLED
								native_target_obj = target_obj;
#endif
							}
#ifndef DEBUG_ENABLED
						} else {
							native_target_obj = target_obj;
#endif
						}
					}
				}

				GDScriptFunction *cached_gdscript_func = nullptr;
				if (gds_target_instance != nullptr) {
					const GDScript *target_script = gds_target_instance->script.ptr();
					if (likely(target_script != nullptr && target_script->valid)) {
						cached_gdscript_func = func->_resolve_gdscript_call_cached(methodname_idx, target_script);
#ifndef DEBUG_ENABLED
						native_script_key = target_script;
					} else {
						native_target_obj = nullptr;
#endif
					}
				} else if (!call_ret && base->get_type() == Variant::SIGNAL && *methodname == CoreStringName(emit)
#ifdef DEBUG_ENABLED
						&& !GDScriptLanguage::get_singleton()->profiling
#endif
				) {
					VariantInternal::get_signal(base)->emit(const_cast<const Variant **>(argptrs), argc);
					ip += 3;
					DISPATCH_OPCODE;
				} else if (base->get_type() == Variant::CALLABLE && *methodname == CoreStringName(call)
#ifdef DEBUG_ENABLED
						&& !call_async &&
						!GDScriptLanguage::get_singleton()->profiling
#endif
				) {
					GDScriptFunction *callable_func = vm_state.prepare_inline_callable_call(base, script, stack, func->_stack_size, const_cast<const Variant *const *>(argptrs), argc);
					if (likely(callable_func != nullptr)) {
						cold_state.pending_callee = callable_func;
						cold_state.pending_instance = vm_state.prepared_callable_instance;
						cold_state.pending_args = vm_state.prepared_callable_args;
						cold_state.pending_argc = vm_state.prepared_callable_argc;
						cold_state.pending_ret_slot = call_ret ? ret_slot : nullptr;
						cold_state.pending_return_ip = ip + 3;
#ifdef DEBUG_ENABLED
						cold_state.pending_call_ret = call_ret;
						cold_state.pending_call_async = call_async;
#endif
						goto INLINE_FRAME_PUSH;
					}
				}

				if (likely(cached_gdscript_func != nullptr)) {
					const uint32_t callee_frame_bytes = likely(cached_gdscript_func->_frame_bytes != 0)
							? cached_gdscript_func->_frame_bytes
							: static_cast<uint32_t>(sizeof(Variant) * static_cast<size_t>(cached_gdscript_func->_stack_size) + sizeof(Variant *) * static_cast<size_t>(cached_gdscript_func->_instruction_args_size));
					const bool can_inline_push = likely(
							cached_gdscript_func->_code_ptr != nullptr &&
							!cached_gdscript_func->is_vararg() &&
							uint32_t(cached_gdscript_func->_argument_count - argc) <= uint32_t(cached_gdscript_func->_default_arg_count) &&
							vm_state.call_depth < MAX_CALL_DEPTH &&
							vm_state.inline_frame_top < static_cast<uint32_t>(MAX_CALL_DEPTH) &&
							callee_frame_bytes <= VM_SINGLE_FRAME_ALLOCA_LIMIT &&
							vm_state.alloca_bytes_in_use <= VM_TOTAL_ALLOCA_BUDGET &&
							callee_frame_bytes <= VM_TOTAL_ALLOCA_BUDGET - vm_state.alloca_bytes_in_use
#ifdef DEBUG_ENABLED
							&& !call_async &&
							!GDScriptLanguage::get_singleton()->profiling
#endif
					);
					if (likely(can_inline_push)) {
						bool args_exact_match = true;
						if (likely(cached_gdscript_func->_all_args_fast_check)) {
							for (int arg_index = 0; arg_index < argc; arg_index++) {
								const uint8_t expected_type = cached_gdscript_func->_fast_arg_types[arg_index];
								if (unlikely(expected_type != Variant::NIL && static_cast<uint8_t>(argptrs[arg_index]->get_type()) != expected_type)) {
									args_exact_match = false;
									break;
								}
							}
						} else {
							const GDScriptDataType *arg_types_ptr = cached_gdscript_func->argument_types.ptr();
							for (int arg_index = 0; arg_index < argc; arg_index++) {
								if (unlikely(!arg_types_ptr[arg_index].is_type_exact_fast(*argptrs[arg_index]))) {
									args_exact_match = false;
									break;
								}
							}
						}
						if (likely(args_exact_match && vm_state.ensure_buffer() != nullptr && vm_state.ensure_frames() != nullptr)) {
							cold_state.pending_callee = cached_gdscript_func;
							cold_state.pending_instance = gds_target_instance;
							cold_state.pending_args = argptrs;
							cold_state.pending_argc = argc;
							cold_state.pending_ret_slot = call_ret ? ret_slot : nullptr;
							cold_state.pending_return_ip = ip + 3;
#ifdef DEBUG_ENABLED
							cold_state.pending_call_ret = call_ret;
							cold_state.pending_call_async = call_async;
#endif
							goto INLINE_FRAME_PUSH;
						}
					}
				}

				GodotProfileZoneScriptSystemCall(methodname, func->source, func->name, *methodname, line);
#ifdef DEBUG_ENABLED
				StringName base_class = base_obj ? base_obj->get_class_name() : StringName();
#endif
				Variant temp_ret;
				Callable::CallError err;

				if (call_ret) {
					Variant *ret = ret_slot;
					if (likely(cached_gdscript_func != nullptr)) {
						Variant call_result = cached_gdscript_func->call(gds_target_instance, (const Variant **)argptrs, argc, err);
						VariantInternal::assign_move_fast(ret, call_result);
#ifndef DEBUG_ENABLED
					} else if (native_target_obj != nullptr && func->_try_call_native_cached(methodname_idx, native_target_obj, native_script_key, base, argptrs, argc, ret, err)) {
#endif
					} else {
						base->callp(*methodname, (const Variant **)argptrs, argc, temp_ret, err);
#ifdef DEBUG_ENABLED
						if (likely(err.error == Callable::CallError::CALL_OK)) {
							VariantInternal::assign_move_fast(ret, temp_ret);
						} else {
							*ret = temp_ret;
						}
#else
						VariantInternal::assign_move_fast(ret, temp_ret);
#endif
					}
#ifdef DEBUG_ENABLED
					if (ret->get_type() == Variant::NIL && cached_gdscript_func == nullptr) {
						if (base_type == Variant::OBJECT) {
							if (base_obj) {
								MethodBind *method = ClassDB::get_method(base_class, *methodname);
								if (*methodname == CoreStringName(free_) || (method && !method->has_return())) {
									err_text = R"(Trying to get a return value of a method that returns "void")";
									OPCODE_BREAK;
								}
							}
						} else if (Variant::has_builtin_method(base_type, *methodname) && !Variant::has_builtin_method_return_value(base_type, *methodname)) {
							err_text = R"(Trying to get a return value of a method that returns "void")";
							OPCODE_BREAK;
						}
					}

					if (!call_async && ret->get_type() == Variant::OBJECT) {
						// Check if getting a function state without await.
						bool was_freed = false;
						Object *obj = ret->get_validated_object_with_check(was_freed);

						if (obj && obj->is_class_ptr(GDScriptFunctionState::get_class_ptr_static())) {
							err_text = R"(Trying to call an async function without "await".)";
							OPCODE_BREAK;
						}
					}
#endif
				} else {
					if (likely(cached_gdscript_func != nullptr)) {
						temp_ret = cached_gdscript_func->call(gds_target_instance, (const Variant **)argptrs, argc, err);
#ifndef DEBUG_ENABLED
					} else if (native_target_obj != nullptr && func->_try_call_native_cached(methodname_idx, native_target_obj, native_script_key, base, argptrs, argc, nullptr, err)) {
#endif
					} else {
						base->callp(*methodname, (const Variant **)argptrs, argc, temp_ret, err);
					}
				}
#ifdef DEBUG_ENABLED

				if (GDScriptLanguage::get_singleton()->profiling) {
					uint64_t t_taken = OS::get_singleton()->get_ticks_usec() - call_time;
					if (GDScriptLanguage::get_singleton()->profile_native_calls && _profile_count_as_native(base_obj, *methodname)) {
						func->_profile_native_call(t_taken, *methodname, base_class);
					}
					function_call_time += t_taken;
				}

				if (err.error != Callable::CallError::CALL_OK) {
					String methodstr = *methodname;
					String basestr = _get_var_type(base);
					bool is_callable = false;

					if (methodstr == "call") {
						if (argc >= 1 && base->get_type() != Variant::CALLABLE) {
							methodstr = String(*argptrs[0]) + " (via call)";
							if (err.error == Callable::CallError::CALL_ERROR_INVALID_ARGUMENT) {
								err.argument += 1;
							}
						} else {
							methodstr = base->operator String() + " (Callable)";
							is_callable = true;
						}
					} else if (methodstr == "free") {
						if (err.error == Callable::CallError::CALL_ERROR_INVALID_METHOD) {
							if (base->is_ref_counted()) {
								err_text = "Attempted to free a RefCounted object.";
								OPCODE_BREAK;
							} else if (base->get_type() == Variant::OBJECT) {
								err_text = "Attempted to free a locked object (calling or emitting).";
								OPCODE_BREAK;
							}
						}
					} else if (methodstr == "call_recursive" && basestr == "TreeItem") {
						if (argc >= 1) {
							methodstr = String(*argptrs[0]) + " (via TreeItem.call_recursive)";
							if (err.error == Callable::CallError::CALL_ERROR_INVALID_ARGUMENT) {
								err.argument += 1;
							}
						}
					}

					if (is_callable) {
						err_text = func->_get_callable_call_error(vformat("function '%s'", methodstr), *base, (const Variant **)argptrs, argc, temp_ret, err);
					} else {
						err_text = func->_get_call_error(vformat("function '%s' in base '%s'", methodstr, basestr), (const Variant **)argptrs, argc, temp_ret, err);
					}
					OPCODE_BREAK;
				}
#else
				if (unlikely(err.error == Callable::CallError::CALL_ERROR_INSTANCE_IS_NULL && base->get_type() == Variant::CALLABLE)) {
					func->_report_runtime_error("Attempt to call function '" + String(*base) + "' on a null instance.");
					OPCODE_BREAK;
				}
#endif // DEBUG_ENABLED

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CALL_METHOD_BIND)
			OPCODE(OPCODE_CALL_METHOD_BIND_RET) {
				bool call_ret = (code_ptr[ip]) == OPCODE_CALL_METHOD_BIND_RET;
				LOAD_CALL_ARGS
				GD_ERR_BREAK(code_ptr[ip + 2] < 0 || code_ptr[ip + 2] >= func->_methods_count);
				MethodBind *method = func->_methods_ptr[code_ptr[ip + 2]];

				GodotProfileZoneScriptSystemCall(method, func->source, func->name, method->get_name(), line);

#ifdef DEBUG_ENABLED
				bool freed = false;
				Object *base_obj = base->get_validated_object_with_check(freed);
				if (freed) {
					err_text = METHOD_CALL_ON_FREED_INSTANCE_ERROR(method);
					OPCODE_BREAK;
				} else if (!base_obj) {
					err_text = METHOD_CALL_ON_NULL_VALUE_ERROR(method);
					OPCODE_BREAK;
				}
#else
				Object *base_obj = base->get_type() == Variant::OBJECT && base->is_ref_counted() ? *VariantInternal::get_object(base) : base->operator Object *();
#endif
				Variant **argptrs = instruction_args;

#ifdef DEBUG_ENABLED
				uint64_t call_time = 0;
				if (GDScriptLanguage::get_singleton()->profiling && GDScriptLanguage::get_singleton()->profile_native_calls) {
					call_time = OS::get_singleton()->get_ticks_usec();
				}
#endif

				Callable::CallError err;
				if (call_ret) {
					Variant *ret = ret_slot;
					bool handled_new = false;
					if (unlikely(method == GDScript::get_new_method_bind() && base_obj && base_obj->is_class_ptr(GDScript::get_class_ptr_static()))
#ifdef DEBUG_ENABLED
							&& !GDScriptLanguage::get_singleton()->profiling
#endif
					) {
						GDScriptFunction *init_func = nullptr;
						GDScriptInstance *new_instance = nullptr;
						const int new_result = vm_state.prepare_inline_script_new(static_cast<GDScript *>(base_obj), argptrs, argc, err, init_func, new_instance);
						if (likely(new_result == VMThreadState::SCRIPT_NEW_PUSH_INIT)) {
							cold_state.pending_callee = init_func;
							cold_state.pending_instance = new_instance;
							cold_state.pending_args = const_cast<const Variant *const *>(argptrs);
							cold_state.pending_argc = argc;
							cold_state.pending_ret_slot = ret;
							cold_state.pending_self_flags = VM_SELF_FLAG_MOVE_TO_RET;
							cold_state.pending_return_ip = ip + 3;
#ifdef DEBUG_ENABLED
							cold_state.pending_call_ret = false;
							cold_state.pending_call_async = false;
#endif
							goto INLINE_FRAME_PUSH;
						}
						if (likely(new_result == VMThreadState::SCRIPT_NEW_DONE_NO_INIT)) {
							VariantInternal::clear(ret);
							VariantInternal::object_assign_without_ref_unsafe(ret, new_instance->owner);
							ip += 3;
							DISPATCH_OPCODE;
						}
						if (unlikely(new_result == VMThreadState::SCRIPT_NEW_FAILED)) {
							VariantInternal::clear(ret);
							handled_new = true;
						}
					}
					if (!handled_new) {
						Variant temp_ret = method->call(base_obj, (const Variant **)argptrs, argc, err);
						VariantInternal::assign_move_fast(ret, temp_ret);
					}
				} else {
					method->call(base_obj, (const Variant **)argptrs, argc, err);
				}

#ifdef DEBUG_ENABLED

				if (GDScriptLanguage::get_singleton()->profiling && GDScriptLanguage::get_singleton()->profile_native_calls) {
					uint64_t t_taken = OS::get_singleton()->get_ticks_usec() - call_time;
					func->_profile_native_call(t_taken, method->get_name(), method->get_instance_class());
					function_call_time += t_taken;
				}

				if (err.error != Callable::CallError::CALL_OK) {
					String methodstr = method->get_name();
					String basestr = _get_var_type(base);

					if (methodstr == "call") {
						if (argc >= 1) {
							methodstr = String(*argptrs[0]) + " (via call)";
							if (err.error == Callable::CallError::CALL_ERROR_INVALID_ARGUMENT) {
								err.argument += 1;
							}
						}
					} else if (methodstr == "free") {
						if (err.error == Callable::CallError::CALL_ERROR_INVALID_METHOD) {
							if (base->is_ref_counted()) {
								err_text = "Attempted to free a RefCounted object.";
								OPCODE_BREAK;
							} else if (base->get_type() == Variant::OBJECT) {
								err_text = "Attempted to free a locked object (calling or emitting).";
								OPCODE_BREAK;
							}
						}
					}
					const Variant &error_ret = call_ret ? *instruction_args[argc + 1] : Variant();
					err_text = func->_get_call_error("function '" + methodstr + "' in base '" + basestr + "'", (const Variant **)argptrs, argc, error_ret, err);
					OPCODE_BREAK;
				}
#endif
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CALL_BUILTIN_STATIC) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(4 + instr_arg_count);

				ip += instr_arg_count;

				GD_ERR_BREAK(code_ptr[ip + 1] < 0 || code_ptr[ip + 1] >= Variant::VARIANT_MAX);
				Variant::Type builtin_type = (Variant::Type)code_ptr[ip + 1];

				int methodname_idx = code_ptr[ip + 2];
				GD_ERR_BREAK(methodname_idx < 0 || methodname_idx >= func->_global_names_count);
				const StringName *methodname = &func->_global_names_ptr[methodname_idx];

				GodotProfileZoneScriptSystemCall(methodname, func->source, func->name, *methodname, line);

				int argc = code_ptr[ip + 3];
				GD_ERR_BREAK(argc < 0);

				GET_INSTRUCTION_ARG(ret, argc);

				const Variant **argptrs = const_cast<const Variant **>(instruction_args);

				Callable::CallError err;
				Variant::call_static(builtin_type, *methodname, argptrs, argc, *ret, err);

#ifdef DEBUG_ENABLED
				if (err.error != Callable::CallError::CALL_OK) {
					err_text = func->_get_call_error("static function '" + methodname->operator String() + "' in type '" + Variant::get_type_name(builtin_type) + "'", argptrs, argc, *ret, err);
					OPCODE_BREAK;
				}
#endif

				ip += 4;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CALL_NATIVE_STATIC) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(3 + instr_arg_count);

				ip += instr_arg_count;

				GD_ERR_BREAK(code_ptr[ip + 1] < 0 || code_ptr[ip + 1] >= func->_methods_count);
				MethodBind *method = func->_methods_ptr[code_ptr[ip + 1]];

				GodotProfileZoneScriptSystemCall(method, func->source, func->name, method->get_name(), line);

				int argc = code_ptr[ip + 2];
				GD_ERR_BREAK(argc < 0);

				GET_INSTRUCTION_ARG(ret, argc);

				const Variant **argptrs = const_cast<const Variant **>(instruction_args);

#ifdef DEBUG_ENABLED
				uint64_t call_time = 0;
				if (GDScriptLanguage::get_singleton()->profiling && GDScriptLanguage::get_singleton()->profile_native_calls) {
					call_time = OS::get_singleton()->get_ticks_usec();
				}
#endif

				Callable::CallError err;
				*ret = method->call(nullptr, argptrs, argc, err);

#ifdef DEBUG_ENABLED
				if (GDScriptLanguage::get_singleton()->profiling && GDScriptLanguage::get_singleton()->profile_native_calls) {
					uint64_t t_taken = OS::get_singleton()->get_ticks_usec() - call_time;
					func->_profile_native_call(t_taken, method->get_name(), method->get_instance_class());
					function_call_time += t_taken;
				}
#endif

				if (err.error != Callable::CallError::CALL_OK) {
#ifdef DEBUG_ENABLED
					err_text = func->_get_call_error("static function '" + method->get_name().operator String() + "' in type '" + method->get_instance_class().operator String() + "'", argptrs, argc, *ret, err);
#endif
					OPCODE_BREAK;
				}

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CALL_NATIVE_STATIC_VALIDATED_RETURN) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(3 + instr_arg_count);

				ip += instr_arg_count;

				int argc = code_ptr[ip + 1];
				GD_ERR_BREAK(argc < 0);

				GD_ERR_BREAK(code_ptr[ip + 2] < 0 || code_ptr[ip + 2] >= func->_methods_count);
				MethodBind *method = func->_methods_ptr[code_ptr[ip + 2]];

				GodotProfileZoneScriptSystemCall(method, func->source, func->name, method->get_name(), line);

				Variant **argptrs = instruction_args;

#ifdef DEBUG_ENABLED
				uint64_t call_time = 0;
				if (GDScriptLanguage::get_singleton()->profiling && GDScriptLanguage::get_singleton()->profile_native_calls) {
					call_time = OS::get_singleton()->get_ticks_usec();
				}
#endif

				GET_INSTRUCTION_ARG(ret, argc);
				method->validated_call(nullptr, (const Variant **)argptrs, ret);

#ifdef DEBUG_ENABLED
				if (GDScriptLanguage::get_singleton()->profiling && GDScriptLanguage::get_singleton()->profile_native_calls) {
					uint64_t t_taken = OS::get_singleton()->get_ticks_usec() - call_time;
					func->_profile_native_call(t_taken, method->get_name(), method->get_instance_class());
					function_call_time += t_taken;
				}
#endif

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CALL_NATIVE_STATIC_VALIDATED_NO_RETURN) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(3 + instr_arg_count);

				ip += instr_arg_count;

				int argc = code_ptr[ip + 1];
				GD_ERR_BREAK(argc < 0);

				GD_ERR_BREAK(code_ptr[ip + 2] < 0 || code_ptr[ip + 2] >= func->_methods_count);
				MethodBind *method = func->_methods_ptr[code_ptr[ip + 2]];

				GodotProfileZoneScriptSystemCall(method, func->source, func->name, method->get_name(), line);

				Variant **argptrs = instruction_args;
#ifdef DEBUG_ENABLED
				uint64_t call_time = 0;
				if (GDScriptLanguage::get_singleton()->profiling && GDScriptLanguage::get_singleton()->profile_native_calls) {
					call_time = OS::get_singleton()->get_ticks_usec();
				}
#endif

				GET_INSTRUCTION_ARG(ret, argc);
				VariantInternal::initialize(ret, Variant::NIL);
				method->validated_call(nullptr, (const Variant **)argptrs, nullptr);

#ifdef DEBUG_ENABLED
				if (GDScriptLanguage::get_singleton()->profiling && GDScriptLanguage::get_singleton()->profile_native_calls) {
					uint64_t t_taken = OS::get_singleton()->get_ticks_usec() - call_time;
					func->_profile_native_call(t_taken, method->get_name(), method->get_instance_class());
					function_call_time += t_taken;
				}
#endif

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CALL_METHOD_BIND_VALIDATED_RETURN) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(3 + instr_arg_count);

				ip += instr_arg_count;

				int argc = code_ptr[ip + 1];
				GD_ERR_BREAK(argc < 0);

				GD_ERR_BREAK(code_ptr[ip + 2] < 0 || code_ptr[ip + 2] >= func->_methods_count);
				MethodBind *method = func->_methods_ptr[code_ptr[ip + 2]];

				GodotProfileZoneScriptSystemCall(method, func->source, func->name, method->get_name(), line);

				GET_INSTRUCTION_ARG(base, argc);

#ifdef DEBUG_ENABLED
				bool freed = false;
				Object *base_obj = base->get_validated_object_with_check(freed);
				if (freed) {
					err_text = METHOD_CALL_ON_FREED_INSTANCE_ERROR(method);
					OPCODE_BREAK;
				} else if (!base_obj) {
					err_text = METHOD_CALL_ON_NULL_VALUE_ERROR(method);
					OPCODE_BREAK;
				}
#else
				Object *base_obj = *VariantInternal::get_object(base);
#endif

				Variant **argptrs = instruction_args;

#ifdef DEBUG_ENABLED
				uint64_t call_time = 0;
				if (GDScriptLanguage::get_singleton()->profiling && GDScriptLanguage::get_singleton()->profile_native_calls) {
					call_time = OS::get_singleton()->get_ticks_usec();
				}
#endif

				GET_INSTRUCTION_ARG(ret, argc + 1);
				method->validated_call(base_obj, (const Variant **)argptrs, ret);

#ifdef DEBUG_ENABLED
				if (GDScriptLanguage::get_singleton()->profiling && GDScriptLanguage::get_singleton()->profile_native_calls) {
					uint64_t t_taken = OS::get_singleton()->get_ticks_usec() - call_time;
					func->_profile_native_call(t_taken, method->get_name(), method->get_instance_class());
					function_call_time += t_taken;
				}
#endif

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CALL_METHOD_BIND_VALIDATED_NO_RETURN) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(3 + instr_arg_count);

				ip += instr_arg_count;

				int argc = code_ptr[ip + 1];
				GD_ERR_BREAK(argc < 0);

				GD_ERR_BREAK(code_ptr[ip + 2] < 0 || code_ptr[ip + 2] >= func->_methods_count);
				MethodBind *method = func->_methods_ptr[code_ptr[ip + 2]];

				GodotProfileZoneScriptSystemCall(method, func->source, func->name, method->get_name(), line);

				GET_INSTRUCTION_ARG(base, argc);
#ifdef DEBUG_ENABLED
				bool freed = false;
				Object *base_obj = base->get_validated_object_with_check(freed);
				if (freed) {
					err_text = METHOD_CALL_ON_FREED_INSTANCE_ERROR(method);
					OPCODE_BREAK;
				} else if (!base_obj) {
					err_text = METHOD_CALL_ON_NULL_VALUE_ERROR(method);
					OPCODE_BREAK;
				}
#else
				Object *base_obj = *VariantInternal::get_object(base);
#endif
				Variant **argptrs = instruction_args;
#ifdef DEBUG_ENABLED
				uint64_t call_time = 0;
				if (GDScriptLanguage::get_singleton()->profiling && GDScriptLanguage::get_singleton()->profile_native_calls) {
					call_time = OS::get_singleton()->get_ticks_usec();
				}
#endif

				GET_INSTRUCTION_ARG(ret, argc + 1);
				VariantInternal::initialize(ret, Variant::NIL);
				method->validated_call(base_obj, (const Variant **)argptrs, nullptr);

#ifdef DEBUG_ENABLED
				if (GDScriptLanguage::get_singleton()->profiling && GDScriptLanguage::get_singleton()->profile_native_calls) {
					uint64_t t_taken = OS::get_singleton()->get_ticks_usec() - call_time;
					func->_profile_native_call(t_taken, method->get_name(), method->get_instance_class());
					function_call_time += t_taken;
				}
#endif

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CALL_BUILTIN_TYPE_VALIDATED) {
				LOAD_INSTRUCTION_ARGS

				CHECK_SPACE(3 + instr_arg_count);

				ip += instr_arg_count;

				int argc = code_ptr[ip + 1];
				GD_ERR_BREAK(argc < 0);

				GET_INSTRUCTION_ARG(base, argc);

				GD_ERR_BREAK(code_ptr[ip + 2] < 0 || code_ptr[ip + 2] >= func->_builtin_methods_count);
				Variant::ValidatedBuiltInMethod method = func->_builtin_methods_ptr[code_ptr[ip + 2]];
				Variant **argptrs = instruction_args;

				GET_INSTRUCTION_ARG(ret, argc + 1);
				method(base, (const Variant **)argptrs, argc, ret);

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CALL_UTILITY) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(3 + instr_arg_count);

				ip += instr_arg_count;

				int argc = code_ptr[ip + 1];
				GD_ERR_BREAK(argc < 0);

				GD_ERR_BREAK(code_ptr[ip + 2] < 0 || code_ptr[ip + 2] >= func->_global_names_count);
				StringName function = func->_global_names_ptr[code_ptr[ip + 2]];

				Variant **argptrs = instruction_args;

				GET_INSTRUCTION_ARG(dst, argc);

				Callable::CallError err;
				Variant::call_utility_function(function, dst, (const Variant **)argptrs, argc, err);

#ifdef DEBUG_ENABLED
				if (err.error != Callable::CallError::CALL_OK) {
					String methodstr = function;
					if (dst->get_type() == Variant::STRING && !dst->operator String().is_empty()) {
						// Call provided error string.
						err_text = vformat(R"*(Error calling utility function "%s()": %s)*", methodstr, *dst);
					} else {
						err_text = func->_get_call_error(vformat(R"*(utility function "%s()")*", methodstr), (const Variant **)argptrs, argc, *dst, err);
					}
					OPCODE_BREAK;
				}
#endif
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CALL_UTILITY_VALIDATED) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(3 + instr_arg_count);

				ip += instr_arg_count;

				int argc = code_ptr[ip + 1];
				GD_ERR_BREAK(argc < 0);

				GD_ERR_BREAK(code_ptr[ip + 2] < 0 || code_ptr[ip + 2] >= func->_utilities_count);
				Variant::ValidatedUtilityFunction function = func->_utilities_ptr[code_ptr[ip + 2]];

				Variant **argptrs = instruction_args;

				GET_INSTRUCTION_ARG(dst, argc);

				function(dst, (const Variant **)argptrs, argc);

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CALL_GDSCRIPT_UTILITY) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(3 + instr_arg_count);

				ip += instr_arg_count;

				int argc = code_ptr[ip + 1];
				GD_ERR_BREAK(argc < 0);

				GD_ERR_BREAK(code_ptr[ip + 2] < 0 || code_ptr[ip + 2] >= func->_gds_utilities_count);
				GDScriptUtilityFunctions::FunctionPtr function = func->_gds_utilities_ptr[code_ptr[ip + 2]];

				Variant **argptrs = instruction_args;

				GET_INSTRUCTION_ARG(dst, argc);

				Callable::CallError err;
				function(dst, (const Variant **)argptrs, argc, err);

#ifdef DEBUG_ENABLED
				if (err.error != Callable::CallError::CALL_OK) {
					String methodstr = func->gds_utilities_names[code_ptr[ip + 2]];
					if (dst->get_type() == Variant::STRING && !dst->operator String().is_empty()) {
						// Call provided error string.
						err_text = vformat(R"*(Error calling GDScript utility function "%s()": %s)*", methodstr, *dst);
					} else {
						err_text = func->_get_call_error(vformat(R"*(GDScript utility function "%s()")*", methodstr), (const Variant **)argptrs, argc, *dst, err);
					}
					OPCODE_BREAK;
				}
#endif
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CALL_SELF_BASE) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(3 + instr_arg_count);

				ip += instr_arg_count;

				int argc = code_ptr[ip + 1];
				GD_ERR_BREAK(argc < 0);

				int self_fun = code_ptr[ip + 2];
#ifdef DEBUG_ENABLED
				if (self_fun < 0 || self_fun >= func->_global_names_count) {
					err_text = "compiler bug, function name not found";
					OPCODE_BREAK;
				}
#endif
				const StringName *methodname = &func->_global_names_ptr[self_fun];

				GodotProfileZoneScriptSystemCall(methodname, func->source, func->name, *methodname, line);

				Variant **argptrs = instruction_args;

				GET_INSTRUCTION_ARG(dst, argc);

				const GDScript *gds = func->_script;

				HashMap<StringName, GDScriptFunction *>::ConstIterator E;
				while (gds->base.ptr()) {
					gds = gds->base.ptr();
					E = gds->member_functions.find(*methodname);
					if (E) {
						break;
					}
				}

				Callable::CallError err;

				if (E) {
					*dst = E->value->call(p_instance, (const Variant **)argptrs, argc, err);
				} else if (gds->native.ptr()) {
					if (*methodname != GDScriptLanguage::get_singleton()->strings._init) {
						MethodBind *mb = ClassDB::get_method(gds->native->get_name(), *methodname);
						if (!mb) {
							err.error = Callable::CallError::CALL_ERROR_INVALID_METHOD;
						} else {
							*dst = mb->call(p_instance->owner, (const Variant **)argptrs, argc, err);
						}
					} else {
						err.error = Callable::CallError::CALL_OK;
					}
				} else {
					if (*methodname != GDScriptLanguage::get_singleton()->strings._init) {
						err.error = Callable::CallError::CALL_ERROR_INVALID_METHOD;
					} else {
						err.error = Callable::CallError::CALL_OK;
					}
				}

				if (err.error != Callable::CallError::CALL_OK) {
#ifdef DEBUG_ENABLED
					String methodstr = *methodname;
					err_text = func->_get_call_error("function '" + methodstr + "'", (const Variant **)argptrs, argc, *dst, err);
#endif

					OPCODE_BREAK;
				}

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_AWAIT) {
				CHECK_SPACE(2);

				// Do the one-shot connect.
				GET_VARIANT_PTR(argobj, 0);

				Signal sig;
				bool is_signal = true;

				{
					Variant result = *argobj;

					if (argobj->get_type() == Variant::OBJECT) {
						bool was_freed = false;
						Object *obj = argobj->get_validated_object_with_check(was_freed);

						if (was_freed) {
#ifdef DEBUG_ENABLED
							err_text = "Trying to await on a freed object.";
#endif
							OPCODE_BREAK;
						}

						// Is this even possible to be null at this point?
						if (obj) {
							if (obj->is_class_ptr(GDScriptFunctionState::get_class_ptr_static())) {
								result = Signal(obj, SNAME("completed"));
							}
						}
					}

					if (result.get_type() != Variant::SIGNAL) {
						// Not async, return immediately using the target from OPCODE_AWAIT_RESUME.
						GET_VARIANT_PTR(target, 2);
						*target = result;
						ip += 4; // Skip OPCODE_AWAIT_RESUME and its data.
						is_signal = false;
					} else {
						sig = result;
					}
				}

				if (is_signal) {
					if (!suspend_call(func, p_instance, stack, alloca_size, line, defarg, sig, ip + 2)) {
						OPCODE_BREAK;
					}
					awaited = true;

#ifdef DEBUG_ENABLED
					exit_ok = true;
#endif
					OPCODE_BREAK;
				}
			}
			DISPATCH_OPCODE; // Needed for synchronous calls (when result is immediately available).

			OPCODE(OPCODE_AWAIT_RESUME) {
				CHECK_SPACE(2);
				CallState *const current_state = (vm_state.inline_frame_top == cold_state.entry_inline_frame_top) ? p_state : nullptr;
#ifdef DEBUG_ENABLED
				if (!current_state) {
					err_text = ("Invalid Resume (bug?)");
					OPCODE_BREAK;
				}
#endif
				GET_VARIANT_PTR(result, 0);
				*result = current_state->result;
				ip += 2;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CREATE_LAMBDA) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(2 + instr_arg_count);

				ip += instr_arg_count;

				int captures_count = code_ptr[ip + 1];
				GD_ERR_BREAK(captures_count < 0);

				int lambda_index = code_ptr[ip + 2];
				GD_ERR_BREAK(lambda_index < 0 || lambda_index >= func->_lambdas_count);
				GDScriptFunction *lambda = func->_lambdas_ptr[lambda_index];

				GET_INSTRUCTION_ARG(result, captures_count);
				_create_lambda_into(result, script, lambda, instruction_args, captures_count);

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_CREATE_SELF_LAMBDA) {
				LOAD_INSTRUCTION_ARGS
				CHECK_SPACE(2 + instr_arg_count);

				GD_ERR_BREAK(p_instance == nullptr);

				ip += instr_arg_count;

				int captures_count = code_ptr[ip + 1];
				GD_ERR_BREAK(captures_count < 0);

				int lambda_index = code_ptr[ip + 2];
				GD_ERR_BREAK(lambda_index < 0 || lambda_index >= func->_lambdas_count);
				GDScriptFunction *lambda = func->_lambdas_ptr[lambda_index];

				GET_INSTRUCTION_ARG(result, captures_count);
				_create_self_lambda_into(result, p_instance, lambda, instruction_args, captures_count);

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_JUMP) {
				CHECK_SPACE(2);
				int to = code_ptr[ip + 1];

				GD_ERR_BREAK(to < 0 || to > func->_code_size);
				ip = to;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_JUMP_IF) {
				CHECK_SPACE(3);

				GET_VARIANT_PTR(test, 0);

				bool result = likely(test->get_type() == Variant::BOOL) ? *VariantInternal::get_bool(test) : test->booleanize();

				if (result) {
					int to = code_ptr[ip + 2];
					GD_ERR_BREAK(to < 0 || to > func->_code_size);
					ip = to;
				} else {
					ip += 3;
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_JUMP_IF_NOT) {
				CHECK_SPACE(3);

				GET_VARIANT_PTR(test, 0);

				bool result = likely(test->get_type() == Variant::BOOL) ? *VariantInternal::get_bool(test) : test->booleanize();

				if (!result) {
					int to = code_ptr[ip + 2];
					GD_ERR_BREAK(to < 0 || to > func->_code_size);
					ip = to;
				} else {
					ip += 3;
				}
			}
			DISPATCH_OPCODE;

#define OPCODE_JUMP_IF_NOT_CMP(m_opcode, m_getter, m_cmp) \
	OPCODE(m_opcode) { \
		CHECK_SPACE(4); \
		GET_VARIANT_PTR(a, 0); \
		GET_VARIANT_PTR(b, 1); \
		if (!(*VariantInternal::m_getter(a) m_cmp * VariantInternal::m_getter(b))) { \
			int to = code_ptr[ip + 3]; \
			GD_ERR_BREAK(to < 0 || to > func->_code_size); \
			ip = to; \
		} else { \
			ip += 4; \
		} \
	} \
	DISPATCH_OPCODE

			OPCODE_JUMP_IF_NOT_CMP(OPCODE_JUMP_IF_NOT_INT_EQ, get_int, ==);
			OPCODE_JUMP_IF_NOT_CMP(OPCODE_JUMP_IF_NOT_INT_NE, get_int, !=);
			OPCODE_JUMP_IF_NOT_CMP(OPCODE_JUMP_IF_NOT_INT_LT, get_int, <);
			OPCODE_JUMP_IF_NOT_CMP(OPCODE_JUMP_IF_NOT_INT_LE, get_int, <=);
			OPCODE_JUMP_IF_NOT_CMP(OPCODE_JUMP_IF_NOT_INT_GT, get_int, >);
			OPCODE_JUMP_IF_NOT_CMP(OPCODE_JUMP_IF_NOT_INT_GE, get_int, >=);
			OPCODE_JUMP_IF_NOT_CMP(OPCODE_JUMP_IF_NOT_FLOAT_LT, get_float, <);
			OPCODE_JUMP_IF_NOT_CMP(OPCODE_JUMP_IF_NOT_FLOAT_LE, get_float, <=);
			OPCODE_JUMP_IF_NOT_CMP(OPCODE_JUMP_IF_NOT_FLOAT_GT, get_float, >);
			OPCODE_JUMP_IF_NOT_CMP(OPCODE_JUMP_IF_NOT_FLOAT_GE, get_float, >=);
#undef OPCODE_JUMP_IF_NOT_CMP

			OPCODE(OPCODE_JUMP_TO_DEF_ARGUMENT) {
				CHECK_SPACE(2);
				ip = func->_default_arg_ptr[defarg];
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_JUMP_IF_SHARED) {
				CHECK_SPACE(3);

				GET_VARIANT_PTR(val, 0);

				if (val->is_shared()) {
					int to = code_ptr[ip + 2];
					GD_ERR_BREAK(to < 0 || to > func->_code_size);
					ip = to;
				} else {
					ip += 3;
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_RETURN) {
				CHECK_SPACE(2);
				GET_VARIANT_PTR(r, 0);
				if (likely(cold_state.active_ret_slot != nullptr)) {
					VariantInternal::assign_fast(cold_state.active_ret_slot, r);
				}
				if (likely(vm_state.inline_frame_top > cold_state.entry_inline_frame_top)) {
					goto INLINE_FRAME_RETURN;
				}
#ifdef DEBUG_ENABLED
				exit_ok = true;
#endif
				OPCODE_BREAK;
			}

			OPCODE(OPCODE_RETURN_TYPED_BUILTIN) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(r, 0);

				Variant::Type ret_type = (Variant::Type)code_ptr[ip + 2];
				GD_ERR_BREAK(ret_type < 0 || ret_type >= Variant::VARIANT_MAX);

				if (unlikely(r->get_type() != ret_type)) {
					if (Variant::can_convert_strict(r->get_type(), ret_type)) {
						if (likely(cold_state.active_ret_slot != nullptr)) {
							Callable::CallError ce;
							Variant converted;
							Variant::construct(ret_type, converted, const_cast<const Variant **>(&r), 1, ce);
							VariantInternal::assign_move_fast(cold_state.active_ret_slot, converted);
						}
					} else {
#ifdef DEBUG_ENABLED
						err_text = vformat(R"(Trying to return a value of type "%s" from a function whose return type is "%s".)",
								_get_var_type(r), Variant::get_type_name(ret_type));
#endif // DEBUG_ENABLED

						// Construct a base type anyway so type constraints are met.
						if (cold_state.active_ret_slot != nullptr) {
							Callable::CallError ce;
							Variant default_ret;
							Variant::construct(ret_type, default_ret, nullptr, 0, ce);
							VariantInternal::assign_move_fast(cold_state.active_ret_slot, default_ret);
						}
						OPCODE_BREAK;
					}
				} else if (likely(cold_state.active_ret_slot != nullptr)) {
					VariantInternal::assign_fast(cold_state.active_ret_slot, r);
				}
				if (likely(vm_state.inline_frame_top > cold_state.entry_inline_frame_top)) {
					goto INLINE_FRAME_RETURN;
				}
#ifdef DEBUG_ENABLED
				exit_ok = true;
#endif // DEBUG_ENABLED
				OPCODE_BREAK;
			}

			OPCODE(OPCODE_RETURN_TYPED_ARRAY) {
				CHECK_SPACE(5);
				GET_VARIANT_PTR(r, 0);

				GET_VARIANT_PTR(script_type, 1);
				Variant::Type builtin_type = (Variant::Type)code_ptr[ip + 3];
				int native_type_idx = code_ptr[ip + 4];
				GD_ERR_BREAK(native_type_idx < 0 || native_type_idx >= func->_global_names_count);
				const StringName native_type = func->_global_names_ptr[native_type_idx];

				if (r->get_type() != Variant::ARRAY) {
#ifdef DEBUG_ENABLED
					err_text = vformat(R"(Trying to return a value of type "%s" from a function whose return type is "Array[%s]".)",
							_get_var_type(r), Variant::get_type_name(builtin_type));
#endif // DEBUG_ENABLED
					OPCODE_BREAK;
				}

				Array *array = VariantInternal::get_array(r);

				if (array->get_typed_builtin() != ((uint32_t)builtin_type) || array->get_typed_class_name() != native_type || array->get_typed_script() != *script_type) {
#ifdef DEBUG_ENABLED
					err_text = vformat(R"(Trying to return a value of type "%s" from a function whose return type is "Array[%s]".)",
							_get_var_type(r), _get_element_type(builtin_type, native_type, *script_type));
#endif // DEBUG_ENABLED
					OPCODE_BREAK;
				}

				if (likely(cold_state.active_ret_slot != nullptr)) {
					*cold_state.active_ret_slot = *array;
				}
				if (likely(vm_state.inline_frame_top > cold_state.entry_inline_frame_top)) {
					goto INLINE_FRAME_RETURN;
				}

#ifdef DEBUG_ENABLED
				exit_ok = true;
#endif // DEBUG_ENABLED
				OPCODE_BREAK;
			}

			OPCODE(OPCODE_RETURN_TYPED_DICTIONARY) {
				CHECK_SPACE(8);
				GET_VARIANT_PTR(r, 0);

				GET_VARIANT_PTR(key_script_type, 1);
				Variant::Type key_builtin_type = (Variant::Type)code_ptr[ip + 4];
				int key_native_type_idx = code_ptr[ip + 5];
				GD_ERR_BREAK(key_native_type_idx < 0 || key_native_type_idx >= func->_global_names_count);
				const StringName key_native_type = func->_global_names_ptr[key_native_type_idx];

				GET_VARIANT_PTR(value_script_type, 2);
				Variant::Type value_builtin_type = (Variant::Type)code_ptr[ip + 6];
				int value_native_type_idx = code_ptr[ip + 7];
				GD_ERR_BREAK(value_native_type_idx < 0 || value_native_type_idx >= func->_global_names_count);
				const StringName value_native_type = func->_global_names_ptr[value_native_type_idx];

				if (r->get_type() != Variant::DICTIONARY) {
#ifdef DEBUG_ENABLED
					err_text = vformat(R"(Trying to return a value of type "%s" from a function whose return type is "Dictionary[%s, %s]".)",
							_get_var_type(r), _get_element_type(key_builtin_type, key_native_type, *key_script_type),
							_get_element_type(value_builtin_type, value_native_type, *value_script_type));
#endif // DEBUG_ENABLED
					OPCODE_BREAK;
				}

				Dictionary *dictionary = VariantInternal::get_dictionary(r);

				if (dictionary->get_typed_key_builtin() != ((uint32_t)key_builtin_type) || dictionary->get_typed_key_class_name() != key_native_type || dictionary->get_typed_key_script() != *key_script_type ||
						dictionary->get_typed_value_builtin() != ((uint32_t)value_builtin_type) || dictionary->get_typed_value_class_name() != value_native_type || dictionary->get_typed_value_script() != *value_script_type) {
#ifdef DEBUG_ENABLED
					err_text = vformat(R"(Trying to return a value of type "%s" from a function whose return type is "Dictionary[%s, %s]".)",
							_get_var_type(r), _get_element_type(key_builtin_type, key_native_type, *key_script_type),
							_get_element_type(value_builtin_type, value_native_type, *value_script_type));
#endif // DEBUG_ENABLED
					OPCODE_BREAK;
				}

				if (likely(cold_state.active_ret_slot != nullptr)) {
					*cold_state.active_ret_slot = *dictionary;
				}
				if (likely(vm_state.inline_frame_top > cold_state.entry_inline_frame_top)) {
					goto INLINE_FRAME_RETURN;
				}

#ifdef DEBUG_ENABLED
				exit_ok = true;
#endif // DEBUG_ENABLED
				OPCODE_BREAK;
			}

			OPCODE(OPCODE_RETURN_TYPED_NATIVE) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(r, 0);

				GET_VARIANT_PTR(type, 1);
				GDScriptNativeClass *nc = Object::cast_to<GDScriptNativeClass>(type->operator Object *());
				GD_ERR_BREAK(!nc);

				if (r->get_type() != Variant::OBJECT && r->get_type() != Variant::NIL) {
#ifdef DEBUG_ENABLED
					err_text = vformat(R"(Trying to return a value of type "%s" from a function whose return type is "%s".)",
							_get_var_type(r), nc->get_name());
#endif // DEBUG_ENABLED
					OPCODE_BREAK;
				}

#ifdef DEBUG_ENABLED
				bool freed = false;
				Object *ret_obj = r->get_validated_object_with_check(freed);

				if (freed) {
					err_text = "Trying to return a previously freed instance.";
					OPCODE_BREAK;
				}
#else
				Object *ret_obj = r->operator Object *();
#endif // DEBUG_ENABLED
				if (ret_obj && !ClassDB::is_parent_class(ret_obj->get_class_name(), nc->get_name())) {
#ifdef DEBUG_ENABLED
					err_text = vformat(R"(Trying to return a value of type "%s" from a function whose return type is "%s".)",
							_get_var_type(r), nc->get_name());
#endif // DEBUG_ENABLED
					OPCODE_BREAK;
				}
				if (likely(cold_state.active_ret_slot != nullptr)) {
					*cold_state.active_ret_slot = *r;
				}
				if (likely(vm_state.inline_frame_top > cold_state.entry_inline_frame_top)) {
					goto INLINE_FRAME_RETURN;
				}

#ifdef DEBUG_ENABLED
				exit_ok = true;
#endif // DEBUG_ENABLED
				OPCODE_BREAK;
			}

			OPCODE(OPCODE_RETURN_TYPED_SCRIPT) {
				CHECK_SPACE(3);
				GET_VARIANT_PTR(r, 0);

				GET_VARIANT_PTR(type, 1);
				Script *base_type = Object::cast_to<Script>(type->operator Object *());
				GD_ERR_BREAK(!base_type);

				if (r->get_type() != Variant::OBJECT && r->get_type() != Variant::NIL) {
#ifdef DEBUG_ENABLED
					err_text = vformat(R"(Trying to return a value of type "%s" from a function whose return type is "%s".)",
							_get_var_type(r), GDScript::debug_get_script_name(Ref<Script>(base_type)));
#endif // DEBUG_ENABLED
					OPCODE_BREAK;
				}

#ifdef DEBUG_ENABLED
				bool freed = false;
				Object *ret_obj = r->get_validated_object_with_check(freed);

				if (freed) {
					err_text = "Trying to return a previously freed instance.";
					OPCODE_BREAK;
				}
#else
				Object *ret_obj = r->operator Object *();
#endif // DEBUG_ENABLED

				if (ret_obj) {
					ScriptInstance *ret_inst = ret_obj->get_script_instance();
					if (!ret_inst) {
#ifdef DEBUG_ENABLED
						err_text = vformat(R"(Trying to return a value of type "%s" from a function whose return type is "%s".)",
								_get_var_type(r), GDScript::debug_get_script_name(Ref<GDScript>(base_type)));
#endif // DEBUG_ENABLED
						OPCODE_BREAK;
					}

					bool valid = false;
					if (likely(ret_inst->get_language() == GDScriptLanguage::get_singleton() && !ret_inst->is_placeholder())) {
						const GDScript *script_cursor = static_cast<const GDScriptInstance *>(ret_inst)->script.ptr();
						while (script_cursor != nullptr) {
							if (script_cursor == base_type) {
								valid = true;
								break;
							}
							script_cursor = script_cursor->base.ptr();
						}
					} else {
						Script *ret_type = ret_inst->get_script().ptr();
						while (ret_type) {
							if (ret_type == base_type) {
								valid = true;
								break;
							}
							ret_type = ret_type->get_base_script().ptr();
						}
					}

					if (!valid) {
#ifdef DEBUG_ENABLED
						err_text = vformat(R"(Trying to return a value of type "%s" from a function whose return type is "%s".)",
								_get_var_type(r), GDScript::debug_get_script_name(Ref<GDScript>(base_type)));
#endif // DEBUG_ENABLED
						OPCODE_BREAK;
					}
				}
				if (likely(cold_state.active_ret_slot != nullptr)) {
					*cold_state.active_ret_slot = *r;
				}
				if (likely(vm_state.inline_frame_top > cold_state.entry_inline_frame_top)) {
					goto INLINE_FRAME_RETURN;
				}

#ifdef DEBUG_ENABLED
				exit_ok = true;
#endif // DEBUG_ENABLED
				OPCODE_BREAK;
			}

			OPCODE(OPCODE_ITERATE_BEGIN) {
				CHECK_SPACE(8); // Space for this and a regular iterate.

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				*counter = Variant();

				bool valid;
				if (!container->iter_init(*counter, valid)) {
#ifdef DEBUG_ENABLED
					if (!valid) {
						err_text = "Unable to iterate on object of type '" + Variant::get_type_name(container->get_type()) + "'.";
						OPCODE_BREAK;
					}
#endif
					int jumpto = code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > func->_code_size);
					ip = jumpto;
				} else {
					GET_VARIANT_PTR(iterator, 2);

					*iterator = container->iter_get(*counter, valid);
#ifdef DEBUG_ENABLED
					if (!valid) {
						err_text = "Unable to obtain iterator object of type '" + Variant::get_type_name(container->get_type()) + "'.";
						OPCODE_BREAK;
					}
#endif
					ip += 5; // Skip regular iterate which is always next.
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_BEGIN_INT) {
				CHECK_SPACE(8); // Check space for iterate instruction too.

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				int64_t size = *VariantInternal::get_int(container);

				VariantInternal::initialize(counter, Variant::INT);
				*VariantInternal::get_int(counter) = 0;

				if (size > 0) {
					GET_VARIANT_PTR(iterator, 2);
					VariantInternal::initialize(iterator, Variant::INT);
					*VariantInternal::get_int(iterator) = 0;

					// Skip regular iterate.
					ip += 5;
				} else {
					// Jump to end of loop.
					int jumpto = code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > func->_code_size);
					ip = jumpto;
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_BEGIN_FLOAT) {
				CHECK_SPACE(8); // Check space for iterate instruction too.

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				double size = *VariantInternal::get_float(container);

				VariantInternal::initialize(counter, Variant::FLOAT);
				*VariantInternal::get_float(counter) = 0.0;

				if (size > 0) {
					GET_VARIANT_PTR(iterator, 2);
					VariantInternal::initialize(iterator, Variant::FLOAT);
					*VariantInternal::get_float(iterator) = 0;

					// Skip regular iterate.
					ip += 5;
				} else {
					// Jump to end of loop.
					int jumpto = code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > func->_code_size);
					ip = jumpto;
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_BEGIN_VECTOR2) {
				CHECK_SPACE(8); // Check space for iterate instruction too.

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				Vector2 *bounds = VariantInternal::get_vector2(container);

				VariantInternal::initialize(counter, Variant::FLOAT);
				*VariantInternal::get_float(counter) = bounds->x;

				if (bounds->x < bounds->y) {
					GET_VARIANT_PTR(iterator, 2);
					VariantInternal::initialize(iterator, Variant::FLOAT);
					*VariantInternal::get_float(iterator) = bounds->x;

					// Skip regular iterate.
					ip += 5;
				} else {
					// Jump to end of loop.
					int jumpto = code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > func->_code_size);
					ip = jumpto;
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_BEGIN_VECTOR2I) {
				CHECK_SPACE(8); // Check space for iterate instruction too.

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				Vector2i *bounds = VariantInternal::get_vector2i(container);

				VariantInternal::initialize(counter, Variant::FLOAT);
				*VariantInternal::get_int(counter) = bounds->x;

				if (bounds->x < bounds->y) {
					GET_VARIANT_PTR(iterator, 2);
					VariantInternal::initialize(iterator, Variant::INT);
					*VariantInternal::get_int(iterator) = bounds->x;

					// Skip regular iterate.
					ip += 5;
				} else {
					// Jump to end of loop.
					int jumpto = code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > func->_code_size);
					ip = jumpto;
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_BEGIN_VECTOR3) {
				CHECK_SPACE(8); // Check space for iterate instruction too.

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				Vector3 *bounds = VariantInternal::get_vector3(container);
				double from = bounds->x;
				double to = bounds->y;
				double step = bounds->z;

				VariantInternal::initialize(counter, Variant::FLOAT);
				*VariantInternal::get_float(counter) = from;

				bool do_continue = from == to ? false : (from < to ? step > 0 : step < 0);

				if (do_continue) {
					GET_VARIANT_PTR(iterator, 2);
					VariantInternal::initialize(iterator, Variant::FLOAT);
					*VariantInternal::get_float(iterator) = from;

					// Skip regular iterate.
					ip += 5;
				} else {
					// Jump to end of loop.
					int jumpto = code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > func->_code_size);
					ip = jumpto;
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_BEGIN_VECTOR3I) {
				CHECK_SPACE(8); // Check space for iterate instruction too.

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				Vector3i *bounds = VariantInternal::get_vector3i(container);
				int64_t from = bounds->x;
				int64_t to = bounds->y;
				int64_t step = bounds->z;

				VariantInternal::initialize(counter, Variant::INT);
				*VariantInternal::get_int(counter) = from;

				bool do_continue = from == to ? false : (from < to ? step > 0 : step < 0);

				if (do_continue) {
					GET_VARIANT_PTR(iterator, 2);
					VariantInternal::initialize(iterator, Variant::INT);
					*VariantInternal::get_int(iterator) = from;

					// Skip regular iterate.
					ip += 5;
				} else {
					// Jump to end of loop.
					int jumpto = code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > func->_code_size);
					ip = jumpto;
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_BEGIN_STRING) {
				CHECK_SPACE(8); // Check space for iterate instruction too.

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				String *str = VariantInternal::get_string(container);

				VariantInternal::initialize(counter, Variant::INT);
				*VariantInternal::get_int(counter) = 0;

				if (!str->is_empty()) {
					GET_VARIANT_PTR(iterator, 2);
					VariantInternal::initialize(iterator, Variant::STRING);
					*VariantInternal::get_string(iterator) = str->substr(0, 1);

					// Skip regular iterate.
					ip += 5;
				} else {
					// Jump to end of loop.
					int jumpto = code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > func->_code_size);
					ip = jumpto;
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_BEGIN_DICTIONARY) {
				CHECK_SPACE(8); // Check space for iterate instruction too.

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				Dictionary *dict = VariantInternal::get_dictionary(container);
				const Variant *next = dict->next(nullptr);

				if (!dict->is_empty()) {
					GET_VARIANT_PTR(iterator, 2);
					*counter = *next;
					*iterator = *next;

					// Skip regular iterate.
					ip += 5;
				} else {
					// Jump to end of loop.
					int jumpto = code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > func->_code_size);
					ip = jumpto;
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_BEGIN_ARRAY) {
				CHECK_SPACE(8); // Check space for iterate instruction too.

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				const Array *array = VariantInternal::get_array((const Variant *)container);

				VariantInternal::initialize(counter, Variant::INT);
				*VariantInternal::get_int(counter) = 0;

				const Variant *element = array->get_element_ptr_if_valid(0);
				if (likely(element != nullptr)) {
					GET_VARIANT_PTR(iterator, 2);
					if (likely(iterator != container)) {
						VariantInternal::assign_fast(iterator, element);
					} else {
						_assign_aliased_variant(iterator, element);
					}

					// Skip regular iterate.
					ip += 5;
				} else {
					// Jump to end of loop.
					int jumpto = code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > func->_code_size);
					ip = jumpto;
				}
			}
			DISPATCH_OPCODE;

#define OPCODE_ITERATE_BEGIN_PACKED_ARRAY(m_var_type, m_elem_type, m_get_func, m_var_ret_type, m_ret_type, m_ret_get_func) \
	OPCODE(OPCODE_ITERATE_BEGIN_PACKED_##m_var_type##_ARRAY) { \
		CHECK_SPACE(8); \
		GET_VARIANT_PTR(counter, 0); \
		GET_VARIANT_PTR(container, 1); \
		const Vector<m_elem_type> *array = VariantInternal::m_get_func((const Variant *)container); \
		VariantInternal::initialize(counter, Variant::INT); \
		*VariantInternal::get_int(counter) = 0; \
		if (likely(!array->is_empty())) { \
			GET_VARIANT_PTR(iterator, 2); \
			VariantInternal::initialize(iterator, Variant::m_var_ret_type); \
			m_ret_type *it = VariantInternal::m_ret_get_func(iterator); \
			*it = array->ptr()[0]; \
			ip += 5; \
		} else { \
			int jumpto = code_ptr[ip + 4]; \
			GD_ERR_BREAK(jumpto < 0 || jumpto > func->_code_size); \
			ip = jumpto; \
		} \
	} \
	DISPATCH_OPCODE

			OPCODE_ITERATE_BEGIN_PACKED_ARRAY(BYTE, uint8_t, get_byte_array, INT, int64_t, get_int);
			OPCODE_ITERATE_BEGIN_PACKED_ARRAY(INT32, int32_t, get_int32_array, INT, int64_t, get_int);
			OPCODE_ITERATE_BEGIN_PACKED_ARRAY(INT64, int64_t, get_int64_array, INT, int64_t, get_int);
			OPCODE_ITERATE_BEGIN_PACKED_ARRAY(FLOAT32, float, get_float32_array, FLOAT, double, get_float);
			OPCODE_ITERATE_BEGIN_PACKED_ARRAY(FLOAT64, double, get_float64_array, FLOAT, double, get_float);
			OPCODE_ITERATE_BEGIN_PACKED_ARRAY(STRING, String, get_string_array, STRING, String, get_string);
			OPCODE_ITERATE_BEGIN_PACKED_ARRAY(VECTOR2, Vector2, get_vector2_array, VECTOR2, Vector2, get_vector2);
			OPCODE_ITERATE_BEGIN_PACKED_ARRAY(VECTOR3, Vector3, get_vector3_array, VECTOR3, Vector3, get_vector3);
			OPCODE_ITERATE_BEGIN_PACKED_ARRAY(COLOR, Color, get_color_array, COLOR, Color, get_color);
			OPCODE_ITERATE_BEGIN_PACKED_ARRAY(VECTOR4, Vector4, get_vector4_array, VECTOR4, Vector4, get_vector4);

			OPCODE(OPCODE_ITERATE_BEGIN_OBJECT) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

#ifdef DEBUG_ENABLED
				bool freed = false;
				Object *obj = container->get_validated_object_with_check(freed);
				if (freed) {
					err_text = "Trying to iterate on a previously freed object.";
					OPCODE_BREAK;
				} else if (!obj) {
					err_text = "Trying to iterate on a null value.";
					OPCODE_BREAK;
				}
#else
				Object *obj = *VariantInternal::get_object(container);
#endif

				*counter = Variant();
				Array ref = { *counter };
				Variant vref;
				VariantInternal::initialize(&vref, Variant::ARRAY);
				*VariantInternal::get_array(&vref) = ref;

				const Variant *args[] = { &vref };

				Callable::CallError ce;
				Variant has_next = obj->callp(CoreStringName(_iter_init), args, 1, ce);

#ifdef DEBUG_ENABLED
				if (ref.size() != 1 || ce.error != Callable::CallError::CALL_OK) {
					err_text = vformat(R"(There was an error calling "_iter_next" on iterator object of type %s.)", *container);
					OPCODE_BREAK;
				}
#endif
				if (!has_next.booleanize()) {
					int jumpto = code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > func->_code_size);
					ip = jumpto;
				} else {
					*counter = ref[0];

					GET_VARIANT_PTR(iterator, 2);
					*iterator = obj->callp(CoreStringName(_iter_get), (const Variant **)&counter, 1, ce);
#ifdef DEBUG_ENABLED
					if (ce.error != Callable::CallError::CALL_OK) {
						err_text = vformat(R"(There was an error calling "_iter_get" on iterator object of type %s.)", *container);
						OPCODE_BREAK;
					}
#endif

					ip += 5; // Loop again.
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_BEGIN_RANGE) {
				CHECK_SPACE(6);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(from_ptr, 1);
				GET_VARIANT_PTR(to_ptr, 2);
				GET_VARIANT_PTR(step_ptr, 3);

				int64_t from = *VariantInternal::get_int(from_ptr);
				int64_t to = *VariantInternal::get_int(to_ptr);
				int64_t step = *VariantInternal::get_int(step_ptr);

				VariantInternal::initialize(counter, Variant::INT);
				*VariantInternal::get_int(counter) = from;

				bool do_continue = from == to ? false : (from < to ? step > 0 : step < 0);

				if (do_continue) {
					GET_VARIANT_PTR(iterator, 4);
					VariantInternal::initialize(iterator, Variant::INT);
					*VariantInternal::get_int(iterator) = from;

					// Skip regular iterate.
					ip += 7;
				} else {
					// Jump to end of loop.
					int jumpto = code_ptr[ip + 6];
					GD_ERR_BREAK(jumpto < 0 || jumpto > func->_code_size);
					ip = jumpto;
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				bool valid;
				if (!container->iter_next(*counter, valid)) {
#ifdef DEBUG_ENABLED
					if (!valid) {
						err_text = "Unable to iterate on object of type '" + Variant::get_type_name(container->get_type()) + "' (type changed since first iteration?).";
						OPCODE_BREAK;
					}
#endif
					int jumpto = code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > func->_code_size);
					ip = jumpto;
				} else {
					GET_VARIANT_PTR(iterator, 2);

					*iterator = container->iter_get(*counter, valid);
#ifdef DEBUG_ENABLED
					if (!valid) {
						err_text = "Unable to obtain iterator object of type '" + Variant::get_type_name(container->get_type()) + "' (but was obtained on first iteration?).";
						OPCODE_BREAK;
					}
#endif
					ip += 5; //loop again
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_INT) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				int64_t size = *VariantInternal::get_int(container);
				int64_t *count = VariantInternal::get_int(counter);

				(*count)++;

				if (*count >= size) {
					int jumpto = code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > func->_code_size);
					ip = jumpto;
				} else {
					GET_VARIANT_PTR(iterator, 2);
					*VariantInternal::get_int(iterator) = *count;

					ip += 5; // Loop again.
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_FLOAT) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				double size = *VariantInternal::get_float(container);
				double *count = VariantInternal::get_float(counter);

				(*count)++;

				if (*count >= size) {
					int jumpto = code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > func->_code_size);
					ip = jumpto;
				} else {
					GET_VARIANT_PTR(iterator, 2);
					*VariantInternal::get_float(iterator) = *count;

					ip += 5; // Loop again.
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_VECTOR2) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				const Vector2 *bounds = VariantInternal::get_vector2((const Variant *)container);
				double *count = VariantInternal::get_float(counter);

				(*count)++;

				if (*count >= bounds->y) {
					int jumpto = code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > func->_code_size);
					ip = jumpto;
				} else {
					GET_VARIANT_PTR(iterator, 2);
					*VariantInternal::get_float(iterator) = *count;

					ip += 5; // Loop again.
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_VECTOR2I) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				const Vector2i *bounds = VariantInternal::get_vector2i((const Variant *)container);
				int64_t *count = VariantInternal::get_int(counter);

				(*count)++;

				if (*count >= bounds->y) {
					int jumpto = code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > func->_code_size);
					ip = jumpto;
				} else {
					GET_VARIANT_PTR(iterator, 2);
					*VariantInternal::get_int(iterator) = *count;

					ip += 5; // Loop again.
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_VECTOR3) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				const Vector3 *bounds = VariantInternal::get_vector3((const Variant *)container);
				double *count = VariantInternal::get_float(counter);

				*count += bounds->z;

				if ((bounds->z < 0 && *count <= bounds->y) || (bounds->z > 0 && *count >= bounds->y)) {
					int jumpto = code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > func->_code_size);
					ip = jumpto;
				} else {
					GET_VARIANT_PTR(iterator, 2);
					*VariantInternal::get_float(iterator) = *count;

					ip += 5; // Loop again.
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_VECTOR3I) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				const Vector3i *bounds = VariantInternal::get_vector3i((const Variant *)container);
				int64_t *count = VariantInternal::get_int(counter);

				*count += bounds->z;

				if ((bounds->z < 0 && *count <= bounds->y) || (bounds->z > 0 && *count >= bounds->y)) {
					int jumpto = code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > func->_code_size);
					ip = jumpto;
				} else {
					GET_VARIANT_PTR(iterator, 2);
					*VariantInternal::get_int(iterator) = *count;

					ip += 5; // Loop again.
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_STRING) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				const String *str = VariantInternal::get_string((const Variant *)container);
				int64_t *idx = VariantInternal::get_int(counter);
				(*idx)++;

				if (*idx >= str->length()) {
					int jumpto = code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > func->_code_size);
					ip = jumpto;
				} else {
					GET_VARIANT_PTR(iterator, 2);
					*VariantInternal::get_string(iterator) = str->substr(*idx, 1);

					ip += 5; // Loop again.
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_DICTIONARY) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				const Dictionary *dict = VariantInternal::get_dictionary((const Variant *)container);
				const Variant *next = dict->next(counter);

				if (!next) {
					int jumpto = code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > func->_code_size);
					ip = jumpto;
				} else {
					GET_VARIANT_PTR(iterator, 2);
					*counter = *next;
					*iterator = *next;

					ip += 5; // Loop again.
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_ARRAY) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

				const Array *array = VariantInternal::get_array((const Variant *)container);
				int64_t *idx = VariantInternal::get_int(counter);
				const int64_t next_index = ++(*idx);

				const Variant *element = array->get_element_ptr_if_valid(next_index);
				if (unlikely(element == nullptr)) {
					int jumpto = code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > func->_code_size);
					ip = jumpto;
				} else {
					GET_VARIANT_PTR(iterator, 2);
					if (likely(iterator != container)) {
						VariantInternal::assign_fast(iterator, element);
					} else {
						_assign_aliased_variant(iterator, element);
					}

					ip += 5; // Loop again.
				}
			}
			DISPATCH_OPCODE;

#define OPCODE_ITERATE_PACKED_ARRAY(m_var_type, m_elem_type, m_get_func, m_ret_get_func) \
	OPCODE(OPCODE_ITERATE_PACKED_##m_var_type##_ARRAY) { \
		CHECK_SPACE(4); \
		GET_VARIANT_PTR(counter, 0); \
		GET_VARIANT_PTR(container, 1); \
		const Vector<m_elem_type> *array = VariantInternal::m_get_func((const Variant *)container); \
		int64_t *idx = VariantInternal::get_int(counter); \
		const int64_t next_index = ++(*idx); \
		if (unlikely(next_index >= array->size())) { \
			int jumpto = code_ptr[ip + 4]; \
			GD_ERR_BREAK(jumpto < 0 || jumpto > func->_code_size); \
			ip = jumpto; \
		} else { \
			GET_VARIANT_PTR(iterator, 2); \
			*VariantInternal::m_ret_get_func(iterator) = array->ptr()[next_index]; \
			ip += 5; \
		} \
	} \
	DISPATCH_OPCODE

			OPCODE_ITERATE_PACKED_ARRAY(BYTE, uint8_t, get_byte_array, get_int);
			OPCODE_ITERATE_PACKED_ARRAY(INT32, int32_t, get_int32_array, get_int);
			OPCODE_ITERATE_PACKED_ARRAY(INT64, int64_t, get_int64_array, get_int);
			OPCODE_ITERATE_PACKED_ARRAY(FLOAT32, float, get_float32_array, get_float);
			OPCODE_ITERATE_PACKED_ARRAY(FLOAT64, double, get_float64_array, get_float);
			OPCODE_ITERATE_PACKED_ARRAY(STRING, String, get_string_array, get_string);
			OPCODE_ITERATE_PACKED_ARRAY(VECTOR2, Vector2, get_vector2_array, get_vector2);
			OPCODE_ITERATE_PACKED_ARRAY(VECTOR3, Vector3, get_vector3_array, get_vector3);
			OPCODE_ITERATE_PACKED_ARRAY(COLOR, Color, get_color_array, get_color);
			OPCODE_ITERATE_PACKED_ARRAY(VECTOR4, Vector4, get_vector4_array, get_vector4);

			OPCODE(OPCODE_ITERATE_OBJECT) {
				CHECK_SPACE(4);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(container, 1);

#ifdef DEBUG_ENABLED
				bool freed = false;
				Object *obj = container->get_validated_object_with_check(freed);
				if (freed) {
					err_text = "Trying to iterate on a previously freed object.";
					OPCODE_BREAK;
				} else if (!obj) {
					err_text = "Trying to iterate on a null value.";
					OPCODE_BREAK;
				}
#else
				Object *obj = *VariantInternal::get_object(container);
#endif

				Array ref = { *counter };
				Variant vref;
				VariantInternal::initialize(&vref, Variant::ARRAY);
				*VariantInternal::get_array(&vref) = ref;

				const Variant *args[] = { &vref };

				Callable::CallError ce;
				Variant has_next = obj->callp(CoreStringName(_iter_next), args, 1, ce);

#ifdef DEBUG_ENABLED
				if (ref.size() != 1 || ce.error != Callable::CallError::CALL_OK) {
					err_text = vformat(R"(There was an error calling "_iter_next" on iterator object of type %s.)", *container);
					OPCODE_BREAK;
				}
#endif
				if (!has_next.booleanize()) {
					int jumpto = code_ptr[ip + 4];
					GD_ERR_BREAK(jumpto < 0 || jumpto > func->_code_size);
					ip = jumpto;
				} else {
					*counter = ref[0];

					GET_VARIANT_PTR(iterator, 2);
					*iterator = obj->callp(CoreStringName(_iter_get), (const Variant **)&counter, 1, ce);
#ifdef DEBUG_ENABLED
					if (ce.error != Callable::CallError::CALL_OK) {
						err_text = vformat(R"(There was an error calling "_iter_get" on iterator object of type %s.)", *container);
						OPCODE_BREAK;
					}
#endif

					ip += 5; // Loop again.
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_ITERATE_RANGE) {
				CHECK_SPACE(5);

				GET_VARIANT_PTR(counter, 0);
				GET_VARIANT_PTR(to_ptr, 1);
				GET_VARIANT_PTR(step_ptr, 2);

				int64_t to = *VariantInternal::get_int(to_ptr);
				int64_t step = *VariantInternal::get_int(step_ptr);

				int64_t *count = VariantInternal::get_int(counter);

				*count += step;

				if ((step < 0 && *count <= to) || (step > 0 && *count >= to)) {
					int jumpto = code_ptr[ip + 5];
					GD_ERR_BREAK(jumpto < 0 || jumpto > func->_code_size);
					ip = jumpto;
				} else {
					GET_VARIANT_PTR(iterator, 3);
					*VariantInternal::get_int(iterator) = *count;

					ip += 6; // Loop again.
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_STORE_GLOBAL) {
				CHECK_SPACE(3);
				int global_idx = code_ptr[ip + 2];
				GD_ERR_BREAK(global_idx < 0 || global_idx >= GDScriptLanguage::get_singleton()->get_global_array_size());

				GET_VARIANT_PTR(dst, 0);
				*dst = GDScriptLanguage::get_singleton()->get_global_array()[global_idx];

				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_STORE_NAMED_GLOBAL) {
				CHECK_SPACE(3);
				int globalname_idx = code_ptr[ip + 2];
				GD_ERR_BREAK(globalname_idx < 0 || globalname_idx >= func->_global_names_count);
				const StringName *globalname = &func->_global_names_ptr[globalname_idx];
				if (unlikely(!GDScriptLanguage::get_singleton()->get_named_globals_map().has(*globalname))) {
#ifdef DEBUG_ENABLED
					err_text = vformat(R"(Trying to access non-existent autoload singleton "%s".)", *globalname);
#endif
					OPCODE_BREAK;
				}

				GET_VARIANT_PTR(dst, 0);
				*dst = GDScriptLanguage::get_singleton()->get_named_globals_map()[*globalname];

				ip += 3;
			}
			DISPATCH_OPCODE;

#define OPCODE_TYPE_ADJUST(m_v_type, m_c_type) \
	OPCODE(OPCODE_TYPE_ADJUST_##m_v_type) { \
		CHECK_SPACE(2); \
		GET_VARIANT_PTR(arg, 0); \
		VariantTypeAdjust<m_c_type>::adjust(arg); \
		ip += 2; \
	} \
	DISPATCH_OPCODE

			OPCODE_TYPE_ADJUST(BOOL, bool);
			OPCODE_TYPE_ADJUST(INT, int64_t);
			OPCODE_TYPE_ADJUST(FLOAT, double);
			OPCODE_TYPE_ADJUST(STRING, String);
			OPCODE_TYPE_ADJUST(VECTOR2, Vector2);
			OPCODE_TYPE_ADJUST(VECTOR2I, Vector2i);
			OPCODE_TYPE_ADJUST(RECT2, Rect2);
			OPCODE_TYPE_ADJUST(RECT2I, Rect2i);
			OPCODE_TYPE_ADJUST(VECTOR3, Vector3);
			OPCODE_TYPE_ADJUST(VECTOR3I, Vector3i);
			OPCODE_TYPE_ADJUST(TRANSFORM2D, Transform2D);
			OPCODE_TYPE_ADJUST(VECTOR4, Vector4);
			OPCODE_TYPE_ADJUST(VECTOR4I, Vector4i);
			OPCODE_TYPE_ADJUST(PLANE, Plane);
			OPCODE_TYPE_ADJUST(QUATERNION, Quaternion);
			OPCODE_TYPE_ADJUST(AABB, AABB);
			OPCODE_TYPE_ADJUST(BASIS, Basis);
			OPCODE_TYPE_ADJUST(TRANSFORM3D, Transform3D);
			OPCODE_TYPE_ADJUST(PROJECTION, Projection);
			OPCODE_TYPE_ADJUST(COLOR, Color);
			OPCODE_TYPE_ADJUST(STRING_NAME, StringName);
			OPCODE_TYPE_ADJUST(NODE_PATH, NodePath);
			OPCODE_TYPE_ADJUST(RID, RID);
			OPCODE_TYPE_ADJUST(OBJECT, Object *);
			OPCODE_TYPE_ADJUST(CALLABLE, Callable);
			OPCODE_TYPE_ADJUST(SIGNAL, Signal);
			OPCODE_TYPE_ADJUST(DICTIONARY, Dictionary);
			OPCODE_TYPE_ADJUST(ARRAY, Array);
			OPCODE_TYPE_ADJUST(PACKED_BYTE_ARRAY, PackedByteArray);
			OPCODE_TYPE_ADJUST(PACKED_INT32_ARRAY, PackedInt32Array);
			OPCODE_TYPE_ADJUST(PACKED_INT64_ARRAY, PackedInt64Array);
			OPCODE_TYPE_ADJUST(PACKED_FLOAT32_ARRAY, PackedFloat32Array);
			OPCODE_TYPE_ADJUST(PACKED_FLOAT64_ARRAY, PackedFloat64Array);
			OPCODE_TYPE_ADJUST(PACKED_STRING_ARRAY, PackedStringArray);
			OPCODE_TYPE_ADJUST(PACKED_VECTOR2_ARRAY, PackedVector2Array);
			OPCODE_TYPE_ADJUST(PACKED_VECTOR3_ARRAY, PackedVector3Array);
			OPCODE_TYPE_ADJUST(PACKED_COLOR_ARRAY, PackedColorArray);
			OPCODE_TYPE_ADJUST(PACKED_VECTOR4_ARRAY, PackedVector4Array);

			OPCODE(OPCODE_ASSERT) {
				CHECK_SPACE(3);

#ifdef DEBUG_ENABLED
				GET_VARIANT_PTR(test, 0);
				bool result = test->booleanize();

				if (!result) {
					String message_str;
					if (code_ptr[ip + 2] != 0) {
						GET_VARIANT_PTR(message, 1);
						Variant message_var = *message;
						if (message->get_type() != Variant::NIL) {
							message_str = message_var;
						}
					}
					if (message_str.is_empty()) {
						err_text = "Assertion failed.";
					} else {
						err_text = "Assertion failed: " + message_str;
					}
					OPCODE_BREAK;
				}

#endif
				ip += 3;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_BREAKPOINT) {
#ifdef DEBUG_ENABLED
				if (EngineDebugger::is_active()) {
					GDScriptLanguage::get_singleton()->debug_break("Breakpoint Statement", true);
				}
#endif
				ip += 1;
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_LINE) {
				CHECK_SPACE(2);

				line = code_ptr[ip + 1];
				ip += 2;

				if (EngineDebugger::is_active()) {
					// line
					bool do_break = false;

					if (unlikely(EngineDebugger::get_script_debugger()->get_lines_left() > 0)) {
						if (EngineDebugger::get_script_debugger()->get_depth() <= 0) {
							EngineDebugger::get_script_debugger()->set_lines_left(EngineDebugger::get_script_debugger()->get_lines_left() - 1);
						}
						if (EngineDebugger::get_script_debugger()->get_lines_left() <= 0) {
							do_break = true;
						}
					}

					if (EngineDebugger::get_script_debugger()->is_breakpoint(line, func->source)) {
						do_break = true;
					}

					if (unlikely(do_break)) {
						GDScriptLanguage::get_singleton()->debug_break("Breakpoint", true);
					}

					EngineDebugger::get_singleton()->line_poll();
				}
			}
			DISPATCH_OPCODE;

			OPCODE(OPCODE_END) {
				if (likely(vm_state.inline_frame_top > cold_state.entry_inline_frame_top)) {
					if (cold_state.active_ret_slot != nullptr) {
						Variant nil_value;
						VariantInternal::assign_move_fast(cold_state.active_ret_slot, nil_value);
					}
					goto INLINE_FRAME_RETURN;
				}
#ifdef DEBUG_ENABLED
				exit_ok = true;
#endif
				OPCODE_BREAK;
			}

#if 0 // Enable for debugging.
			default: {
				err_text = "Illegal opcode " + itos(code_ptr[ip]) + " at address " + itos(ip);
				OPCODE_BREAK;
			}
#endif
		}
		goto OPSEXIT_DISPATCH;

	INLINE_FRAME_PUSH: {
		GDScriptFunction *callee = cold_state.pending_callee;
		GDScriptInstance *target_instance = cold_state.pending_instance;
		const Variant *const *call_args = cold_state.pending_args;
		const int call_argc = cold_state.pending_argc;
		const uint32_t callee_frame_bytes = likely(callee->_frame_bytes != 0)
				? callee->_frame_bytes
				: static_cast<uint32_t>(sizeof(Variant) * static_cast<size_t>(callee->_stack_size) + sizeof(Variant *) * static_cast<size_t>(callee->_instruction_args_size));
		uint8_t *callee_frame_buffer = vm_state.buffer + vm_state.alloca_bytes_in_use;
		Variant *callee_stack = reinterpret_cast<Variant *>(callee_frame_buffer);
		for (int arg_index = 0; arg_index < call_argc; arg_index++) {
			VariantInternal::construct_copy_fast(&callee_stack[arg_index + FIXED_ADDRESSES_MAX], call_args[arg_index]);
		}
		vm_state.alloca_bytes_in_use += callee_frame_bytes;
#ifdef TESTS_ENABLED
		if (vm_state.alloca_bytes_in_use > vm_state.alloca_peak_bytes) {
			vm_state.alloca_peak_bytes = vm_state.alloca_bytes_in_use;
		}
#endif
		const int callee_remaining_start = call_argc + FIXED_ADDRESSES_MAX;
		if (callee_remaining_start < callee->_stack_size) {
			_vm_zero_variant_slots(&callee_stack[callee_remaining_start], callee->_stack_size - callee_remaining_start);
		}
		for (const ZeroInitTempSlot &entry : callee->_zero_init_temp_slots) {
			VariantInternal::set_type_zero_init_unsafe(&callee_stack[entry.slot], static_cast<Variant::Type>(entry.type));
		}
		if (unlikely(!callee->_complex_temp_slots.is_empty())) {
			for (const Pair<int, Variant::Type> &entry : callee->_complex_temp_slots) {
				type_init_function_table[entry.second](&callee_stack[entry.first]);
			}
		}

		uint8_t callee_self_flags = cold_state.pending_self_flags;
		cold_state.pending_self_flags = VM_SELF_FLAG_NONE;
		GDScript *callee_script = nullptr;
		if (likely(target_instance != nullptr)) {
			if (unlikely(callee_self_flags == VM_SELF_FLAG_MOVE_TO_RET)) {
				memnew_placement(&callee_stack[ADDR_STACK_SELF], Variant);
				VariantInternal::object_assign_without_ref_unsafe(&callee_stack[ADDR_STACK_SELF], target_instance->owner);
			} else if (likely(target_instance == p_instance || !target_instance->owner->is_ref_counted())) {
				memnew_placement(&callee_stack[ADDR_STACK_SELF], Variant);
				VariantInternal::object_assign_without_ref_unsafe(&callee_stack[ADDR_STACK_SELF], target_instance->owner);
			} else {
				callee_self_flags = VM_SELF_FLAG_OWNED_REF;
				memnew_placement(&callee_stack[ADDR_STACK_SELF], Variant(target_instance->owner));
			}
			callee_script = target_instance->script.ptr();
		} else {
			memnew_placement(&callee_stack[ADDR_STACK_SELF], Variant);
			callee_script = callee->_script;
		}
		memnew_placement(&callee_stack[ADDR_STACK_CLASS], Variant);
		VariantInternal::object_assign_without_ref_unsafe(&callee_stack[ADDR_STACK_CLASS], callee_script);
		memnew_placement(&callee_stack[ADDR_STACK_NIL], Variant);

		VMInlineFrame &saved = vm_state.frames[vm_state.inline_frame_top++];
		saved.function = func;
		saved.instance = p_instance;
		saved.script = script;
		saved.stack = stack;
		saved.instruction_args = instruction_args;
		saved.code_ptr = code_ptr;
		saved.ret_slot = cold_state.active_ret_slot;
		saved.caller_call_level = cold_state.active_call_level;
		saved.return_ip = cold_state.pending_return_ip;
		saved.defarg = defarg;
		saved.line = line;
		saved.alloca_size = alloca_size;
		saved.callee_frame_bytes = callee_frame_bytes;
		saved.caller_self_flags = cold_state.active_self_flags;
#ifdef DEBUG_ENABLED
		saved.call_ret = cold_state.pending_call_ret;
		saved.call_async = cold_state.pending_call_async;
#endif

		func = callee;
		p_instance = target_instance;
		script = callee_script;
		stack = callee_stack;
		instruction_args = func->_instruction_args_size ? reinterpret_cast<Variant **>(&callee_frame_buffer[sizeof(Variant) * func->_stack_size]) : nullptr;
		code_ptr = func->_code_ptr;
		variant_addresses[0] = stack;
		variant_addresses[1] = func->_constants_ptr;
		variant_addresses[2] = p_instance ? p_instance->members.ptrw() : nullptr;
#ifdef DEBUG_ENABLED
		variant_address_limits[0] = func->_stack_size;
		variant_address_limits[1] = func->_constant_count;
		variant_address_limits[2] = p_instance ? static_cast<int>(p_instance->members.size()) : 0;
#endif
		cold_state.active_ret_slot = cold_state.pending_ret_slot;
		cold_state.active_self_flags = callee_self_flags;
		defarg = func->_argument_count - call_argc;
		alloca_size = callee_frame_bytes;
		line = func->_initial_line;
		ip = 0;
		vm_state.call_depth++;

		if (unlikely(cold_state.track_call_stack)) {
			cold_state.active_call_level->line = &saved.line;
			cold_state.active_call_level = &saved.callee_call_level;
			GDScriptLanguage::get_singleton()->enter_function(cold_state.active_call_level, p_instance, func, stack, &line);
		}
	}
		DISPATCH_OPCODE;

	INLINE_FRAME_RETURN: {
		if (unlikely(cold_state.track_call_stack)) {
			GDScriptLanguage::get_singleton()->exit_function();
		}
		if (likely(func->_has_deinit_slot_mask)) {
			uint64_t deinit_mask = func->_deinit_slot_mask;
			while (deinit_mask != 0) {
				const int slot_index = _vm_ctz64(deinit_mask);
				stack[slot_index].~Variant();
				deinit_mask &= deinit_mask - 1;
			}
		} else {
			for (int i = FIXED_ADDRESSES_MAX; i < func->_stack_size; i++) {
				stack[i].~Variant();
			}
		}
		if (unlikely(cold_state.active_self_flags != VM_SELF_FLAG_NONE)) {
			if (likely(cold_state.active_self_flags == VM_SELF_FLAG_OWNED_REF)) {
				stack[ADDR_STACK_SELF].~Variant();
			} else {
				VariantInternal::assign_move_fast(cold_state.active_ret_slot, stack[ADDR_STACK_SELF]);
			}
		}
		vm_state.call_depth--;
		const VMInlineFrame &saved = vm_state.frames[--vm_state.inline_frame_top];
		vm_state.alloca_bytes_in_use -= saved.callee_frame_bytes;
		func = saved.function;
		p_instance = saved.instance;
		script = saved.script;
		stack = saved.stack;
		instruction_args = saved.instruction_args;
		code_ptr = saved.code_ptr;
		cold_state.active_ret_slot = saved.ret_slot;
		cold_state.active_self_flags = saved.caller_self_flags;
		defarg = saved.defarg;
		alloca_size = saved.alloca_size;
		line = saved.line;
		ip = saved.return_ip;
		variant_addresses[0] = stack;
		variant_addresses[1] = func->_constants_ptr;
		variant_addresses[2] = p_instance ? p_instance->members.ptrw() : nullptr;
#ifdef DEBUG_ENABLED
		variant_address_limits[0] = func->_stack_size;
		variant_address_limits[1] = func->_constant_count;
		variant_address_limits[2] = p_instance ? (int)p_instance->members.size() : 0;
#endif
		if (unlikely(cold_state.track_call_stack)) {
			cold_state.active_call_level = saved.caller_call_level;
			cold_state.active_call_level->line = &line;
		}
	}
		DISPATCH_OPCODE;

	OPSEXIT_DISPATCH:
		OPCODES_END
#ifdef DEBUG_ENABLED
		if (!exit_ok) {
			//error
			// function, file, line, error, explanation
			String err_file;
			bool instance_valid_with_script = p_instance && ObjectDB::get_instance(p_instance->owner_id) != nullptr && p_instance->script->is_valid();
			if (instance_valid_with_script && !func->get_script()->path.is_empty()) {
				err_file = func->get_script()->path;
			} else if (script) {
				err_file = script->path;
			}
			if (err_file.is_empty()) {
				err_file = "<built-in>";
			}
			String err_func = func->name;
			if (instance_valid_with_script && p_instance->script->local_name != StringName()) {
				err_func = p_instance->script->local_name.operator String() + "." + err_func;
			}
			int err_line = line;
			if (err_text.is_empty()) {
				err_text = "Internal script error! Opcode: " + itos(last_opcode) + " (please report).";
			}

			_err_print_error(err_func.utf8().get_data(), err_file.utf8().get_data(), err_line, err_text.utf8().get_data(), false, ERR_HANDLER_SCRIPT);
			GDScriptLanguage::get_singleton()->debug_break(err_text, false);

			// Get a default return type in case of failure
			if (cold_state.active_ret_slot != nullptr) {
				*cold_state.active_ret_slot = func->_get_default_variant_for_data_type(func->return_type);
			}
		}
#endif
		if (vm_state.inline_frame_top > cold_state.entry_inline_frame_top) {
			const bool was_awaited = awaited;
			awaited = false;
#ifdef DEBUG_ENABLED
			exit_ok = false;
			err_text = String();
#else
			if (!was_awaited && cold_state.active_ret_slot != nullptr) {
				*cold_state.active_ret_slot = func->_get_default_variant_for_data_type(func->return_type);
			}
#endif
			if (unlikely(cold_state.track_call_stack)) {
				GDScriptLanguage::get_singleton()->exit_function();
			}
			if (likely(func->_has_deinit_slot_mask)) {
				uint64_t deinit_mask = func->_deinit_slot_mask;
				while (deinit_mask != 0) {
					const int slot_index = _vm_ctz64(deinit_mask);
					stack[slot_index].~Variant();
					deinit_mask &= deinit_mask - 1;
				}
			} else {
				for (int i = FIXED_ADDRESSES_MAX; i < func->_stack_size; i++) {
					stack[i].~Variant();
				}
			}
			if (unlikely(cold_state.active_self_flags != VM_SELF_FLAG_NONE)) {
				if (likely(cold_state.active_self_flags == VM_SELF_FLAG_OWNED_REF)) {
					stack[ADDR_STACK_SELF].~Variant();
				} else {
					VariantInternal::assign_move_fast(cold_state.active_ret_slot, stack[ADDR_STACK_SELF]);
				}
			}
			vm_state.call_depth--;
			const VMInlineFrame &saved = vm_state.frames[--vm_state.inline_frame_top];
			vm_state.alloca_bytes_in_use -= saved.callee_frame_bytes;
			func = saved.function;
			p_instance = saved.instance;
			script = saved.script;
			stack = saved.stack;
			instruction_args = saved.instruction_args;
			code_ptr = saved.code_ptr;
			cold_state.active_ret_slot = saved.ret_slot;
			cold_state.active_self_flags = saved.caller_self_flags;
			defarg = saved.defarg;
			alloca_size = saved.alloca_size;
			line = saved.line;
			ip = saved.return_ip;
			variant_addresses[0] = stack;
			variant_addresses[1] = func->_constants_ptr;
			variant_addresses[2] = p_instance ? p_instance->members.ptrw() : nullptr;
#ifdef DEBUG_ENABLED
			variant_address_limits[0] = func->_stack_size;
			variant_address_limits[1] = func->_constant_count;
			variant_address_limits[2] = p_instance ? (int)p_instance->members.size() : 0;
#endif
			if (unlikely(cold_state.track_call_stack)) {
				cold_state.active_call_level = saved.caller_call_level;
				cold_state.active_call_level->line = &line;
			}
#ifdef DEBUG_ENABLED
			if (unlikely(was_awaited && saved.call_ret && !saved.call_async)) {
				err_text = R"(Trying to call an async function without "await".)";
				goto OPSEXIT_DISPATCH;
			}
#endif
			DISPATCH_OPCODE;
		}

		OPCODE_OUT;
	}

	OPCODES_OUT
native_done:
#ifdef DEBUG_ENABLED
	if (GDScriptLanguage::get_singleton()->profiling) {
		uint64_t time_taken = OS::get_singleton()->get_ticks_usec() - function_start_time;
		func->profile.total_time.add(time_taken);
		func->profile.self_time.add(time_taken - function_call_time);
		func->profile.frame_total_time.add(time_taken);
		func->profile.frame_self_time.add(time_taken - function_call_time);
		if (Thread::get_caller_id() == Thread::get_main_id()) {
			GDScriptLanguage::get_singleton()->script_frame_time += time_taken - function_call_time;
		}
	}
#endif

	if (p_state && !awaited) {
		// This means we have finished executing a resumed function and it was not awaited again.
		// Exit function only after executing the remaining function states to preserve async call stack.
		// Postpone the function exiting and the call stack clearing until the last `await` is completed.
		// This ensures the call stack can be properly shown when using `await`, showing what resumed the function.

		// Signal the next function-state to resume.
		const Variant *args[1] = { &retvalue };
		p_state->completed.emit(args, 1);
	}

	if (unlikely(cold_state.track_call_stack)) {
		GDScriptLanguage::get_singleton()->exit_function();
	}

	// We deliberately avoid calling the destructor for `ADDR_STACK_CLASS`, since we initialized it
	// without incrementing any reference count that it might have, and `ADDR_STACK_NIL` is always NIL.
	if (cold_state.active_self_flags == VM_SELF_FLAG_OWNED_REF) {
		stack[ADDR_STACK_SELF].~Variant();
	}

	if (likely(func->_has_deinit_slot_mask)) {
		uint64_t deinit_mask = func->_deinit_slot_mask;
		while (deinit_mask != 0) {
			const int slot_index = _vm_ctz64(deinit_mask);
			stack[slot_index].~Variant();
			deinit_mask &= deinit_mask - 1;
		}
	} else {
		for (int i = FIXED_ADDRESSES_MAX; i < func->_stack_size; i++) {
			stack[i].~Variant();
		}
	}

	vm_state.call_depth--;

	return retvalue;
}

Variant GDScriptFunction::_call_nested(GDScriptInstance *p_instance, const Variant **p_args, int p_argcount, Callable::CallError &r_err) {
#ifndef DEBUG_ENABLED
	// A synchronous native call needs neither an interpreter
	// dispatch frame nor a continuation. Keep the VM slab, lifetime and
	// depth limits, and defer conversions to the ordinary call prologue.
	if (native_entry && native_entry->synchronous && p_argcount == _argument_count && !is_vararg() && _frame_bytes && _frame_bytes <= VM_SINGLE_FRAME_ALLOCA_LIMIT && !GDScriptLanguage::get_singleton()->should_track_call_stack()) {
		VMThreadState &state = _get_vm_thread_state();
		if (likely(state.buffer && state.call_depth < MAX_CALL_DEPTH && state.alloca_bytes_in_use <= VM_TOTAL_ALLOCA_BUDGET - _frame_bytes)) {
			for (int i = 0; i < p_argcount; ++i) {
				const Variant &arg = *p_args[i];
				if (_all_args_fast_check) {
					const uint8_t expected = _fast_arg_types[i];
					if (unlikely(expected != Variant::NIL && expected != uint8_t(arg.get_type()))) {
						return _call_vm(this, p_instance, p_args, p_argcount, r_err, nullptr);
					}
				} else if (!argument_types[i].is_type_exact_fast(arg)) {
					return _call_vm(this, p_instance, p_args, p_argcount, r_err, nullptr);
				}
			}
			VMFrameMemoryGuard memory(state);
			Variant *stack = reinterpret_cast<Variant *>(memory.allocate_slab(_frame_bytes));
			if (likely(stack)) {
				state.call_depth++;
				for (int i = 0; i < p_argcount; ++i) {
					VariantInternal::construct_copy_fast(&stack[FIXED_ADDRESSES_MAX + i], p_args[i]);
				}
				const int start = FIXED_ADDRESSES_MAX + p_argcount;
				_vm_zero_variant_slots(stack + start, _stack_size - start);
				const bool pin_self = p_instance && p_instance->owner->is_ref_counted();
				if (pin_self) {
					memnew_placement(&stack[ADDR_STACK_SELF], Variant(p_instance->owner));
				} else {
					memnew_placement(&stack[ADDR_STACK_SELF], Variant);
					if (p_instance) {
						VariantInternal::object_assign_without_ref_unsafe(&stack[ADDR_STACK_SELF], p_instance->owner);
					}
				}
				memnew_placement(&stack[ADDR_STACK_CLASS], Variant);
				VariantInternal::object_assign_without_ref_unsafe(&stack[ADDR_STACK_CLASS], p_instance ? p_instance->script.ptr() : _script);
				memnew_placement(&stack[ADDR_STACK_NIL], Variant);

				GDScriptAOT::Suspension suspension{ nullptr };
				r_err.error = Callable::CallError::CALL_OK;
				Variant result;
				if (unlikely(!GDScriptAOT::invoke(*native_entry, this, stack, p_instance ? p_instance->members.ptrw() : nullptr, p_instance ? p_instance->members.size() : 0, 0, suspension, result, r_err) || suspension.next)) {
					r_err.error = Callable::CallError::CALL_ERROR_INVALID_METHOD;
					result = _get_default_variant_for_data_type(return_type);
					ERR_PRINT("Native script call failed: " + String(name));
				}
				if (pin_self) {
					stack[ADDR_STACK_SELF].~Variant();
				}
				for (int i = FIXED_ADDRESSES_MAX; i < _stack_size; ++i) {
					stack[i].~Variant();
				}
				state.call_depth--;
				return result;
			}
		}
	}
#endif
	return _call_vm(this, p_instance, p_args, p_argcount, r_err, nullptr);
}
