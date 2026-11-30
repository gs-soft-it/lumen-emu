#pragma once

#include "common/alignment.h"

#include <cstddef>
#include <cstdint>

namespace Libs::VideoDec2 {

inline constexpr size_t VIDEODEC2_MIN_MEMORY_SIZE = 16ull * 1024ull * 1024ull;
inline constexpr uint32_t CODEC_TYPE_HEVC = 974921;
inline constexpr uint32_t CODEC_TYPE_VP9  = 2382845;

using Videodec2Decoder      = void*;
using Videodec2ComputeQueue = void*;

struct Videodec2DecoderConfigInfo {
	size_t                this_size;
	uint32_t              resource_type;
	uint32_t              codec_type;
	uint32_t              profile;
	uint32_t              max_level;
	int32_t               max_frame_width;
	int32_t               max_frame_height;
	int32_t               max_dpb_frame_count;
	uint32_t              decode_input_queue_depth;
	Videodec2ComputeQueue compute_queue;
	uint64_t              cpu_affinity_mask;
	int32_t               cpu_thread_priority;
	bool                  optimize_progressive_video;
	bool                  check_memory_type;
	uint8_t               reserved0;
	uint8_t               reserved1;
	void*                 extra_config_info;
};

struct Videodec2HevcExtraConfigInfo {
	size_t   this_size;
	int32_t  tier_type;
	int8_t   max_bit_depth_luma;
	int8_t   max_bit_depth_chroma;
	uint16_t reserved0;
	int32_t  max_temporal_id_to_decode;
	uint32_t hdr_frame_format;
	uint32_t gpu_load_level;
};

struct Videodec2Vp9ExtraConfigInfo {
	size_t   this_size;
	int8_t   max_bit_depth;
	uint32_t hdr_frame_format;
};

static_assert(sizeof(Videodec2HevcExtraConfigInfo) == 32);
static_assert(sizeof(Videodec2Vp9ExtraConfigInfo) == 16);

using GuestMemoryReader = bool (*)(void*, uint64_t, void*, size_t) noexcept;

inline bool HasTenBitOutput(const Videodec2DecoderConfigInfo& config, GuestMemoryReader read) {
	constexpr uint32_t HEVC_PROFILE_MAIN10 = 2;
	constexpr uint32_t VP9_PROFILE_2 = 2;
	const auto address = reinterpret_cast<uint64_t>(config.extra_config_info);

	if (config.codec_type == CODEC_TYPE_VP9) {
		if (address == 0) return config.profile == VP9_PROFILE_2;
		Videodec2Vp9ExtraConfigInfo extra {};
		if (read(nullptr, address, &extra, sizeof(extra)) && extra.this_size >= sizeof(extra)) {
			return extra.max_bit_depth > 8;
		}
		// An unreadable or truncated optional config cannot establish an 8-bit limit.
		return true;
	}
	if (config.codec_type != CODEC_TYPE_HEVC || config.profile != HEVC_PROFILE_MAIN10) {
		return false;
	}
	if (address == 0) return true;
	Videodec2HevcExtraConfigInfo extra {};
	return !read(nullptr, address, &extra, sizeof(extra)) || extra.this_size < sizeof(extra) ||
	       extra.max_bit_depth_luma != 8 || extra.max_bit_depth_chroma != 8;
}

inline size_t FrameBufferSize(const Videodec2DecoderConfigInfo& config, GuestMemoryReader read) {
	if (config.max_frame_width <= 0 || config.max_frame_height <= 0) {
		return VIDEODEC2_MIN_MEMORY_SIZE;
	}
	const auto width  = static_cast<size_t>(config.max_frame_width);
	const auto height = static_cast<size_t>(config.max_frame_height);
	const bool vp9    = config.codec_type == CODEC_TYPE_VP9;
	const size_t pitch = Common::AlignUp(HasTenBitOutput(config, read) ? 2 * width : width, 256);
	const size_t luma  = pitch * Common::AlignUp(height, vp9 ? 64 : 16);
	// A 10-bit frame at the maximum signed 32-bit dimensions has 2^63 luma bytes.
	// Adding the half-size chroma plane separately keeps the result representable.
	return luma + luma / 2 + (vp9 ? 8192 : 4096);
}

} // namespace Libs::VideoDec2
