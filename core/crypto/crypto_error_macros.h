/**************************************************************************/
/*  crypto_error_macros.h                                                 */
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

#include "core/error/error_macros.h"

// The usual error macros embed the expanded condition, file and function in
// every build. Keep those in debug builds. In release builds, keep the error
// handler, return value and line number without exposing the implementation.
#ifdef DEBUG_ENABLED
#define CRYPTO_FAIL_COND_V_MSG ERR_FAIL_COND_V_MSG
#define CRYPTO_FAIL_COND_MSG ERR_FAIL_COND_MSG
#define CRYPTO_FAIL_COND_V ERR_FAIL_COND_V
#define CRYPTO_FAIL_NULL_V ERR_FAIL_NULL_V
#define CRYPTO_FAIL_V_MSG ERR_FAIL_V_MSG
#else
#define CRYPTO_FAIL_COND_V_MSG(m_cond, m_retval, m_msg) \
	if (unlikely(m_cond)) { \
		_err_print_error("Godot", "core", __LINE__, "Operation failed. Returning: " _STR(m_retval)); \
		return m_retval; \
	} else \
		((void)0)

#define CRYPTO_FAIL_COND_MSG(m_cond, m_msg) \
	if (unlikely(m_cond)) { \
		_err_print_error("Godot", "core", __LINE__, "Operation failed."); \
		return; \
	} else \
		((void)0)

#define CRYPTO_FAIL_COND_V(m_cond, m_retval) CRYPTO_FAIL_COND_V_MSG(m_cond, m_retval, "")
#define CRYPTO_FAIL_NULL_V(m_param, m_retval) CRYPTO_FAIL_COND_V(!(m_param), m_retval)
#define CRYPTO_FAIL_V_MSG(m_retval, m_msg) CRYPTO_FAIL_COND_V_MSG(true, m_retval, m_msg)
#endif
