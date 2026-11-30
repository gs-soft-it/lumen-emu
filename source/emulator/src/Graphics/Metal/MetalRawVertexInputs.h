// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#if __has_include(<spirv.hpp>)
#include <spirv.hpp>
#else
#include <spirv/unified1/spirv.hpp>
#endif
#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <map>
#include <set>
#include <utility>
#include <vector>

namespace Lumen::MetalVulkan {

struct MetalRawVertexInput
{
	uint32_t sourceLocation;
	uint32_t firstOutputLocation;
};

// An array decorated PerVertexKHR occupies one source location in the VS.
// Lower only its FS interface to three flat float4 locations. The assembly
// stage supplies them in triangle order. All original loads and barycentric
// builtins remain intact, including dynamic indexing into the corner array.
inline VkResult LowerMetalRawVertexInputs(std::vector<uint32_t>& words,
                                          std::vector<MetalRawVertexInput>& inputs)
{
	if (words.size() < 5 || words[0] != spv::MagicNumber) return VK_ERROR_INVALID_SHADER_NV;
	bool hasRaw = false;
	for (size_t i = 5; i < words.size();)
	{
		const uint32_t n = words[i] >> 16;
		if (!n || n > words.size() - i) return VK_ERROR_INVALID_SHADER_NV;
		const auto op = static_cast<spv::Op>(words[i] & 0xffffu);
		if (op == spv::OpMemberDecorate && n >= 4 && words[i + 3] == spv::DecorationPerVertexKHR)
			return VK_ERROR_FEATURE_NOT_PRESENT;
		if (op == spv::OpDecorate && n >= 3 && words[i + 2] == spv::DecorationPerVertexKHR)
			hasRaw = true;
		i += n;
	}
	if (!hasRaw) { inputs.clear(); return VK_SUCCESS; }

	struct Decorations
	{
		uint32_t location = UINT32_MAX;
		bool builtin = false, raw = false, flat = false, other = false;
	};
	std::map<uint32_t, Decorations> decorations;
	std::map<uint32_t, size_t> definitions;
	std::map<uint32_t, uint32_t> inputTypes;
	std::set<uint32_t> interface;
	bool hasEntry = false, hasWeights = false;
	for (size_t i = 5; i < words.size(); i += words[i] >> 16)
	{
		const auto* w = words.data() + i;
		const uint32_t n = w[0] >> 16;
		const auto op = static_cast<spv::Op>(w[0] & 0xffffu);
		switch (op)
		{
			case spv::OpEntryPoint: {
				if (n < 4 || hasEntry || w[1] != spv::ExecutionModelFragment) return VK_ERROR_FEATURE_NOT_PRESENT;
				const auto* name = reinterpret_cast<const char*>(w + 3);
				const auto* end = static_cast<const char*>(std::memchr(name, 0, (n - 3) * 4));
				if (!end) return VK_ERROR_INVALID_SHADER_NV;
				interface.insert(w + 3 + (end - name) / 4 + 1, w + n);
				hasEntry = true;
				break;
			}
			case spv::OpDecorationGroup: case spv::OpGroupDecorate: case spv::OpGroupMemberDecorate:
			case spv::OpDecorateId:
				return VK_ERROR_FEATURE_NOT_PRESENT;
			case spv::OpDecorate: {
				if (n < 3) return VK_ERROR_INVALID_SHADER_NV;
				auto& d = decorations[w[1]];
				switch (w[2])
				{
					case spv::DecorationLocation:
						if (n != 4 || d.location != UINT32_MAX) return VK_ERROR_INVALID_SHADER_NV;
						d.location = w[3];
						break;
					case spv::DecorationBuiltIn:
						if (n != 4) return VK_ERROR_INVALID_SHADER_NV;
						d.builtin = true;
						hasWeights |= w[3] == spv::BuiltInBaryCoordKHR || w[3] == spv::BuiltInBaryCoordNoPerspKHR;
						break;
					case spv::DecorationPerVertexKHR:
						if (n != 3 || d.raw) return VK_ERROR_INVALID_SHADER_NV;
						d.raw = true;
						break;
					case spv::DecorationFlat:
						if (n != 3) return VK_ERROR_INVALID_SHADER_NV;
						d.flat = true;
						break;
					case spv::DecorationRelaxedPrecision: break;
					default: d.other = true; break;
				}
				break;
			}
			case spv::OpMemberDecorate:
				if (n < 4) return VK_ERROR_INVALID_SHADER_NV;
				if (w[3] == spv::DecorationBuiltIn && n == 5 &&
				    (w[4] == spv::BuiltInBaryCoordKHR || w[4] == spv::BuiltInBaryCoordNoPerspKHR))
					return VK_ERROR_FEATURE_NOT_PRESENT;
				break;
			case spv::OpTypeInt: case spv::OpTypeFloat: case spv::OpTypeVector:
			case spv::OpTypeArray: case spv::OpTypePointer:
				if (n < 3 || !definitions.emplace(w[1], i).second) return VK_ERROR_INVALID_SHADER_NV;
				break;
			case spv::OpConstant:
				if (n < 4 || !definitions.emplace(w[2], i).second) return VK_ERROR_INVALID_SHADER_NV;
				break;
			case spv::OpVariable:
				if (n < 4) return VK_ERROR_INVALID_SHADER_NV;
				if (w[3] == spv::StorageClassInput) inputTypes.emplace(w[2], w[1]);
				break;
			default: break;
		}
	}
	if (!hasEntry) return VK_ERROR_INVALID_SHADER_NV;
	auto definition = [&](uint32_t id, spv::Op op, uint32_t count) -> const uint32_t* {
		const auto found = definitions.find(id);
		if (found == definitions.end()) return nullptr;
		const auto* w = words.data() + found->second;
		return w[0] == ((count << 16) | uint32_t(op)) ? w : nullptr;
	};
	// The bridge advertises 124 fragment input components. Unsupported
	// ordinary arrays, matrices or blocks could occupy more than one slot.
	std::array<bool, 31> occupied {};
	std::set<uint32_t> sourceLocations;
	std::map<uint32_t, uint32_t> rawLocations;
	for (const auto& [id, d] : decorations)
		if (d.raw && !inputTypes.count(id)) return VK_ERROR_FEATURE_NOT_PRESENT;
	for (const auto& [id, type] : inputTypes)
	{
		const auto& d = decorations[id];
		if (d.builtin && !d.raw) continue;
		if (d.builtin || !interface.count(id) || d.location >= occupied.size() ||
		    !sourceLocations.insert(d.location).second) return VK_ERROR_FEATURE_NOT_PRESENT;
		const auto* pointer = definition(type, spv::OpTypePointer, 4);
		if (!pointer || pointer[2] != spv::StorageClassInput) return VK_ERROR_INVALID_SHADER_NV;
		auto element = pointer[3];
		if (d.raw)
		{
			const auto* array = definition(element, spv::OpTypeArray, 4);
			const auto* length = array ? definition(array[3], spv::OpConstant, 4) : nullptr;
			const auto* integer = length ? definition(length[1], spv::OpTypeInt, 4) : nullptr;
			if (!integer || integer[2] != 32 || length[3] != 3 || d.other) return VK_ERROR_FEATURE_NOT_PRESENT;
			element = array[2];
		}
		const auto* vector = definition(element, spv::OpTypeVector, 4);
		if (vector && (vector[3] < 2 || vector[3] > 4)) return VK_ERROR_FEATURE_NOT_PRESENT;
		const auto scalar = vector ? vector[2] : element;
		const auto* floating = definition(scalar, spv::OpTypeFloat, 3);
		const auto* integer = definition(scalar, spv::OpTypeInt, 4);
		if (d.raw)
		{
			if (!vector || vector[3] != 4 || !floating || floating[2] != 32) return VK_ERROR_FEATURE_NOT_PRESENT;
			rawLocations.emplace(id, d.location);
		}
		else
		{
			if ((!floating || floating[2] != 32) && (!integer || integer[2] != 32))
				return VK_ERROR_FEATURE_NOT_PRESENT;
			occupied[d.location] = true;
		}
	}
	std::vector<MetalRawVertexInput> mappings;
	const auto fits = [&](uint32_t loc) {
		return loc <= occupied.size() - 3 && !occupied[loc] && !occupied[loc + 1] && !occupied[loc + 2];
	};
	for (auto& [id, first] : rawLocations)
	{
		const auto source = first;
		// Equal-size runs packed from the left leave the maximum number of
		// complete triples free when multiple raw arrays have to fit.
		if (rawLocations.size() > 1 || !fits(first)) {
			first = 0;
			while (first <= occupied.size() - 3 && !fits(first)) ++first;
			if (!fits(first)) return VK_ERROR_FEATURE_NOT_PRESENT;
		}
		std::fill_n(occupied.begin() + first, 3, true);
		mappings.push_back({source, first});
	}

	std::vector<uint32_t> rewritten(words.begin(), words.begin() + 5);
	rewritten.reserve(words.size());
	for (size_t i = 5; i < words.size(); i += words[i] >> 16)
	{
		const auto* w = words.data() + i;
		const uint32_t n = w[0] >> 16;
		const auto op = static_cast<spv::Op>(w[0] & 0xffffu);
		if (!hasWeights && op == spv::OpCapability && n == 2 && w[1] == spv::CapabilityFragmentBarycentricKHR)
			continue;
		if (!hasWeights && op == spv::OpExtension && n > 1)
		{
			const auto matches = [&](const char* name) {
				const size_t size = std::strlen(name) + 1;
				return size <= size_t(n - 1) * 4 && std::memcmp(w + 1, name, size) == 0;
			};
			if (matches("SPV_KHR_fragment_shader_barycentric") || matches("SPV_NV_fragment_shader_barycentric")) continue;
		}
		if (op == spv::OpDecorate && rawLocations.count(w[1]))
		{
			if (w[2] == spv::DecorationPerVertexKHR)
			{
				if (!decorations[w[1]].flat) rewritten.insert(rewritten.end(), {w[0], w[1], spv::DecorationFlat});
				continue;
			}
			if (w[2] == spv::DecorationLocation)
			{
				rewritten.insert(rewritten.end(), {w[0], w[1], w[2], rawLocations.at(w[1])});
				continue;
			}
		}
		rewritten.insert(rewritten.end(), w, w + n);
	}
	words = std::move(rewritten);
	inputs = std::move(mappings);
	return VK_SUCCESS;
}

} // namespace Lumen::MetalVulkan
