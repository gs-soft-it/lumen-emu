#include "libs/videoDec2FrameMemory.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace {
using namespace Libs::VideoDec2;

constexpr uint64_t GuestAddress = 0x100000;
const void* backing = nullptr;
size_t backing_size = 0;
unsigned reads = 0;

bool ReadGuest(void*, uint64_t address, void* output, size_t size) noexcept {
	++reads;
	if (address != GuestAddress || size > backing_size) return false;
	std::memcpy(output, backing, size);
	return true;
}

void Check(size_t actual, size_t expected, const char* label) {
	if (actual != expected) {
		std::fprintf(stderr, "%s: got %zu, expected %zu\n", label, actual, expected);
		std::exit(1);
	}
}
} // namespace

int main() {
	Videodec2DecoderConfigInfo config {};
	config.codec_type       = 1; // AVC
	config.max_frame_width  = 1920;
	config.max_frame_height = 1080;
	Check(FrameBufferSize(config, ReadGuest), 3346432, "1080p AVC");
	config.max_frame_width  = 257;
	config.max_frame_height = 17;
	Check(FrameBufferSize(config, ReadGuest), 28672, "odd AVC size");

	config.codec_type = CODEC_TYPE_HEVC;
	Check(FrameBufferSize(config, ReadGuest), 28672, "HEVC main");
	config.profile = 2;
	Check(FrameBufferSize(config, ReadGuest), 40960, "HEVC main10 default");
	Videodec2HevcExtraConfigInfo hevc {};
	hevc.this_size = sizeof(hevc);
	hevc.max_bit_depth_luma = hevc.max_bit_depth_chroma = 8;
	backing = &hevc;
	backing_size = sizeof(hevc);
	config.extra_config_info = reinterpret_cast<void*>(GuestAddress);
	Check(FrameBufferSize(config, ReadGuest), 28672, "HEVC 8-bit override");
	hevc.max_bit_depth_chroma = 10;
	Check(FrameBufferSize(config, ReadGuest), 40960, "HEVC 10-bit chroma");

	config.codec_type = CODEC_TYPE_VP9;
	config.extra_config_info = nullptr;
	Check(FrameBufferSize(config, ReadGuest), 81920, "VP9 profile 2");
	config.profile = 0;
	Check(FrameBufferSize(config, ReadGuest), 57344, "VP9 profile 0");
	Videodec2Vp9ExtraConfigInfo vp9 {};
	vp9.this_size = sizeof(vp9);
	vp9.max_bit_depth = 10;
	backing = &vp9;
	backing_size = sizeof(vp9);
	config.extra_config_info = reinterpret_cast<void*>(GuestAddress);
	Check(FrameBufferSize(config, ReadGuest), 81920, "VP9 10-bit override");
	vp9.max_bit_depth = 8;
	Check(FrameBufferSize(config, ReadGuest), 57344, "VP9 8-bit override");
	vp9.this_size = sizeof(size_t);
	Check(FrameBufferSize(config, ReadGuest), 81920, "truncated declaration");
	backing_size = 0;
	Check(FrameBufferSize(config, ReadGuest), 81920, "unreadable optional config");

	config.max_frame_width = -1;
	reads = 0;
	Check(FrameBufferSize(config, ReadGuest), 16u << 20, "unknown width");
	config.max_frame_width = 257;
	config.max_frame_height = -1;
	Check(FrameBufferSize(config, ReadGuest), 16u << 20, "unknown height");
	Check(reads, 0, "unknown dimensions skip optional config");

	config.max_frame_width = config.max_frame_height = std::numeric_limits<int32_t>::max();
	Check(FrameBufferSize(config, ReadGuest), (3ull << 62) + 8192, "maximum 10-bit VP9 frame");
	std::puts("VideoDec2FrameMemoryTests passed");
}
