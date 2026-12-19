#pragma once

#include <cstdint>

namespace CafecitoExtensions {

// Optional registration at static initialization. Old archives leave this unset.
// Only serialized bytecode uses this profile. PCK and VM formats are independent.
struct BytecodeProfile {
	uint8_t id[16];
	uint32_t (*encode_word)(uint32_t p_word);
	uint32_t (*decode_word)(uint32_t p_word);
	void (*encode_payload)(uint8_t *p_bytes, uint32_t p_size);
	void (*decode_payload)(uint8_t *p_bytes, uint32_t p_size);
};

inline const BytecodeProfile *bytecode_profile = nullptr;

void initialize_extensions(int p_level);
void uninitialize_extensions(int p_level);
const char *get_extension_build_id();

} // namespace CafecitoExtensions
