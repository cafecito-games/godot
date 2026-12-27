/**************************************************************************/
/*  gdscript_initializer_proof.h                                          */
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

#ifdef TOOLS_ENABLED

#include "gdscript.h"
#include "gdscript_aot.h"

#include "core/crypto/crypto_core.h"
#include "core/io/marshalls.h"

// Hash the self-delimiting release FunctionRecord in wire order, independent
// of the owning script's table layout and the choice of mixed vs bytecode.
// Both producers feed the original wire slices between substitutions. This
// retains typed constants, dependencies and symbolic fixups even when the
// offline resolver would map different references to the same placeholder.
class GDScriptInitializerProof {
	CryptoCore::SHA256Context hash;
	size_t cursor = 0;
	bool valid = false;

	void append(const uint8_t *p_bytes, size_t p_size) {
		if (valid && p_size) {
			valid = hash.update(p_bytes, p_size) == OK;
		}
	}

	void number(uint32_t p_value) {
		uint8_t bytes[4];
		encode_uint32(p_value, bytes);
		append(bytes, sizeof(bytes));
	}

	void text(const String &p_value) {
		const CharString utf8 = p_value.utf8();
		number(utf8.length());
		append(reinterpret_cast<const uint8_t *>(utf8.ptr()), utf8.length());
	}

public:
	void start() {
		valid = hash.start() == OK;
		text("gdscript-abstract-init-v1");
	}

	// Offsets are relative to the beginning of this record. Skip only the
	// initial debug line, mixed tag and fields replaced by canonical values.
	void consume(const uint8_t *p_data, size_t p_end, size_t p_skip = 0) {
		if (p_end < cursor) {
			valid = false;
			return;
		}
		if (p_end > cursor) {
			append(p_data + cursor, p_end - cursor);
		}
		cursor = p_end + p_skip;
	}

	void symbol(const uint8_t *p_data, size_t p_offset, const String &p_symbol) {
		consume(p_data, p_offset, 4);
		text(p_symbol);
	}

	void code(const uint8_t *p_data, size_t p_offset, const Vector<int> &p_code) {
		consume(p_data, p_offset, p_code.size() * sizeof(uint32_t));
		for (int word : p_code) {
			number(word);
		}
	}

	// Child bodies are separately audited by selector. Bind each ordinal,
	// signature and capture layout here, independently of native selection.
	String finish(const GDScriptFunction *p_fn) {
		const auto &lambdas = p_fn->get_lambdas();
		const auto &metadata = p_fn->get_script()->get_lambda_info();
		number(lambdas.size());
		for (int i = 0; i < lambdas.size(); i++) {
			const auto *info = metadata.getptr(lambdas[i]);
			ERR_FAIL_NULL_V(info, String());
			text(GDScriptAOT::signature(lambdas[i], "@lambda" + itos(i)));
			number(info->capture_count);
			number(info->use_self);
		}
		uint8_t digest[32];
		ERR_FAIL_COND_V(!valid || hash.finish(digest) != OK, String());
		return String::hex_encode_buffer(digest, sizeof(digest));
	}
};

#endif // TOOLS_ENABLED
