// SPDX-License-Identifier: GPL-2.0-only
#include <spirv_cfg.hpp>
#include <spirv_cross.hpp>
#include <pthread.h>

#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <vector>

namespace {
constexpr uint32_t SelectionCount = 4096;
constexpr uint32_t Entry = 6;

class TestCompiler : public spirv_cross::Compiler
{
public:
	using Compiler::Compiler;
	using Compiler::get;
};

// Each selection rejoins before the next one starts. The first true branch
// reaches every later selection before DFS can visit the first false branch.
std::vector<uint32_t> DiamondChain()
{
	std::vector<uint32_t> words {spv::MagicNumber, 0x10000, 0, Entry + 3 * SelectionCount + 1, 0};
	const auto emit = [&](spv::Op opcode, std::initializer_list<uint32_t> operands) {
		words.push_back((uint32_t(operands.size() + 1) << 16) | uint32_t(opcode));
		words.insert(words.end(), operands);
	};
	emit(spv::OpCapability, {spv::CapabilityShader});
	emit(spv::OpMemoryModel, {spv::AddressingModelLogical, spv::MemoryModelGLSL450});
	emit(spv::OpEntryPoint, {spv::ExecutionModelFragment, 5, 0x6e69616d, 0});
	emit(spv::OpExecutionMode, {5, spv::ExecutionModeOriginUpperLeft});
	emit(spv::OpTypeVoid, {1});
	emit(spv::OpTypeFunction, {2, 1});
	emit(spv::OpTypeBool, {3});
	emit(spv::OpConstantTrue, {3, 4});
	emit(spv::OpFunction, {1, 5, spv::FunctionControlMaskNone, 2});
	emit(spv::OpLabel, {Entry});
	for (uint32_t i = 0; i < SelectionCount; ++i)
	{
		const auto h = Entry + 3 * i;
		emit(spv::OpSelectionMerge, {h + 3, spv::SelectionControlMaskNone});
		emit(spv::OpBranchConditional, {4, h + 1, h + 2});
		emit(spv::OpLabel, {h + 1});
		emit(spv::OpBranch, {h + 3});
		emit(spv::OpLabel, {h + 2});
		emit(spv::OpBranch, {h + 3});
		emit(spv::OpLabel, {h + 3});
	}
	emit(spv::OpReturn, {});
	emit(spv::OpFunctionEnd, {});
	return words;
}

void* Inspect(void* result)
{
	TestCompiler compiler(DiamondChain());
	spirv_cross::CFG cfg(compiler, compiler.get<spirv_cross::SPIRFunction>(5));
	for (uint32_t i = 0; i < SelectionCount; ++i)
	{
		const auto h = Entry + 3 * i;
		const auto order = (SelectionCount - i) * 3 + 1;
		const auto& successors = cfg.get_succeeding_edges(h);
		const auto& predecessors = cfg.get_preceding_edges(h + 3);
		if (cfg.get_visit_order(h) != order || cfg.get_visit_order(h + 1) != order - 2 ||
		    cfg.get_visit_order(h + 2) != order - 1 || cfg.get_visit_order(h + 3) != order - 3 ||
		    cfg.get_immediate_dominator(h + 1) != h || cfg.get_immediate_dominator(h + 2) != h ||
		    cfg.get_immediate_dominator(h + 3) != h || successors.size() != 2 || predecessors.size() != 2 ||
		    successors[0] != h + 1 || successors[1] != h + 2 ||
		    predecessors[0] != h + 1 || predecessors[1] != h + 2)
		{
			std::fprintf(stderr, "Unexpected CFG at selection %u\n", i);
			return nullptr;
		}
	}
	*static_cast<bool*>(result) = true;
	return nullptr;
}
} // namespace

int main()
{
	pthread_attr_t attributes;
	if (pthread_attr_init(&attributes) != 0) return 1;
	pthread_t worker;
	bool success = false;
	const bool created = pthread_attr_setstacksize(&attributes, 128 * 1024) == 0 &&
	                     pthread_create(&worker, &attributes, Inspect, &success) == 0;
	pthread_attr_destroy(&attributes);
	if (!created || pthread_join(worker, nullptr) != 0 || !success) return 1;
	std::printf("SPIRV-Cross: %u blocks with exact postorder, edges and dominators on a 128 KiB stack\n",
	            SelectionCount * 3 + 1);
	return 0;
}
