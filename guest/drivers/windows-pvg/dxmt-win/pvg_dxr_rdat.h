// SPDX-License-Identifier: MIT
// Read DXIL library runtime data for a DXR library with no export filter.
// DXBC parts and RDAT tables use byte offsets relative to their own headers.
#pragma once

#include <stdint.h>
#include <string.h>

struct pvg_dxr_names {
	const uint8_t *strings;
	const uint8_t *functions;
	uint32_t bytes, count, stride;
};

static inline uint32_t pvg_dxr_u32(const uint8_t *p)
{
	uint32_t value;
	memcpy(&value, p, sizeof(value));
	return value;
}

static inline int pvg_dxr_names_init(struct pvg_dxr_names *out, const uint8_t *blob, uint32_t size)
{
	const uint8_t *rdat = NULL;
	uint32_t bytes = 0;

	memset(out, 0, sizeof(*out));
	if (size < 32 || memcmp(blob, "DXBC", 4) || pvg_dxr_u32(blob + 24) != size)
		return 0;
	uint32_t chunks = pvg_dxr_u32(blob + 28);
	if (chunks > (size - 32) / 4)
		return 0;
	for (uint32_t i = 0; i < chunks; ++i) {
		uint32_t at = pvg_dxr_u32(blob + 32 + 4*i);
		if (at > size - 8)
			return 0;
		if (memcmp(blob + at, "RDAT", 4))
			continue;
		bytes = pvg_dxr_u32(blob + at + 4);
		if (bytes < 8 || bytes > size - at - 8)
			return 0;
		rdat = blob + at + 8;
		break;
	}
	if (!rdat || pvg_dxr_u32(rdat) != 0x10)
		return 0;
	uint32_t parts = pvg_dxr_u32(rdat + 4);
	if (parts > (bytes - 8) / 4)
		return 0;
	for (uint32_t i = 0; i < parts; ++i) {
		uint32_t at = pvg_dxr_u32(rdat + 8 + 4*i);
		if (at > bytes - 8)
			return 0;
		uint32_t length = pvg_dxr_u32(rdat + at + 4);
		if (length > bytes - at - 8)
			return 0;
		const uint8_t *data = rdat + at + 8;
		switch (pvg_dxr_u32(rdat + at)) {
		case 1: // StringBuffer
			out->strings = data;
			out->bytes = length;
			break;
		case 4: // FunctionTable
			if (length < 8)
				return 0;
			out->count = pvg_dxr_u32(data);
			out->stride = pvg_dxr_u32(data + 4);
			if (out->stride < 20 || out->count > (length - 8) / out->stride)
				return 0;
			out->functions = data + 8;
			break;
		}
	}
	return out->functions && out->strings && out->bytes;
}

// Return 1 for a ray shader, 0 for another stage, and -1 for a bad record.
static inline int pvg_dxr_name(const struct pvg_dxr_names *names, uint32_t i, const char **name)
{
	if (i >= names->count)
		return -1;
	const uint8_t *record = names->functions + i * names->stride;
	uint32_t stage = pvg_dxr_u32(record + 16);
	if (stage < 7 || stage > 12)
		return 0;
	uint32_t at = pvg_dxr_u32(record + 4); // UnmangledName
	if (at >= names->bytes || !names->strings[at] ||
	    !memchr(names->strings + at, 0, names->bytes - at))
		return -1;
	*name = (const char *)(names->strings + at);
	return 1;
}
