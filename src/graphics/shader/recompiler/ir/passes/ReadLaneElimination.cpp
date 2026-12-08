#include "graphics/shader/recompiler/ir/passes/ReadLaneElimination.h"

#include <algorithm>
#include <optional>

#include <queue>

#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Libs::Graphics::ShaderRecompiler::IR {
namespace {

// A value built exclusively from draw constants is identical in every real
// fragment lane, irrespective of the host's subgroup partition. Do not use the
// scalar-provenance validator here: it also accepts masked reads and memory,
// which need not have the same value in two independently executing SIMD groups.
class DrawUniformProof {
public:
	bool Prove(Value value, uint32_t depth = 0) {
		value = value.Resolve();
		if (value.IsImmediate()) {
			return value.GetType() == Type::U32 || value.GetType() == Type::U1 ||
			       value.GetType() == Type::U64;
		}
		const auto* inst = value.TryInstruction();
		if (inst == nullptr || depth >= 128u) return false;
		if (const auto found = proven.find(inst); found != proven.end()) return found->second;
		bool result = false;
		switch (inst->GetOpcode()) {
			case ValueOpcode::GetUserData:
			case ValueOpcode::GetShaderBase:
				// Push constants and the shader base are invariant for a draw.
				result = true;
				break;
			case ValueOpcode::IAdd32:
			case ValueOpcode::ISub32:
			case ValueOpcode::IMul32:
			case ValueOpcode::IAdd64:
			case ValueOpcode::ISub64:
			case ValueOpcode::IMul64:
			case ValueOpcode::BitwiseAnd32:
			case ValueOpcode::BitwiseOr32:
			case ValueOpcode::BitwiseXor32:
			case ValueOpcode::BitwiseNot32:
			case ValueOpcode::ShiftLeftLogical32:
			case ValueOpcode::ShiftRightLogical32:
			case ValueOpcode::ShiftRightArithmetic32:
			case ValueOpcode::CompositeConstructU64:
			case ValueOpcode::CompositeExtractU64:
			case ValueOpcode::IEqual32:
			case ValueOpcode::ULessThan32:
			case ValueOpcode::SelectU32:
			case ValueOpcode::SelectU1:
				result = true;
				for (size_t index = 0; index < inst->NumArgs(); ++index) {
					if (!Prove(inst->Arg(index), depth + 1u)) {
						result = false;
						break;
					}
				}
				break;
			default:
				// In particular, reject PHI, lane ID, ballots, subgroup results,
				// interpolants, memory loads, undefined values and register reads.
				break;
		}
		proven.emplace(inst, result);
		return result;
	}

private:
	std::unordered_map<const Inst*, bool> proven;
};

struct ChainResult {
	Value value;
	Inst* write = nullptr;
};

ChainResult SearchChain(Value value, uint32_t lane, uint32_t wave_size) {
	for (;;) {
		value      = value.Resolve();
		auto* inst = value.TryInstruction();
		if (inst == nullptr || inst->GetOpcode() != ValueOpcode::WriteLane) {
			return {value};
		}
		const auto selector = inst->Arg(2).Resolve();
		if (!selector.IsImmediate() || selector.GetType() != Type::U32) {
			return {value};
		}
		if (selector.U32() % wave_size == lane) {
			return {value, inst};
		}
		value = inst->Arg(0);
	}
}

bool IsPossibleToEliminate(Value source, uint32_t lane, uint32_t wave_size) {
	std::queue<Value>         queue;
	std::unordered_set<Inst*> visited;
	queue.push(source);

	while (!queue.empty()) {
		const auto chain = SearchChain(queue.front(), lane, wave_size);
		queue.pop();
		if (chain.write != nullptr) {
			continue;
		}
		auto* inst = chain.value.TryInstruction();
		if (inst == nullptr || inst->GetOpcode() != ValueOpcode::Phi || inst->NumArgs() == 0) {
			return false;
		}
		if (!visited.insert(inst).second) {
			continue;
		}
		for (size_t index = inst->NumArgs(); index-- > 0;) {
			queue.push(inst->Arg(index));
		}
	}
	return true;
}

using PhiMap = std::unordered_map<Inst*, Inst*>;

Value GetRealValue(PhiMap& phi_map, Value source, uint32_t lane, uint32_t wave_size) {
	const auto chain = SearchChain(source, lane, wave_size);
	if (chain.write != nullptr) {
		return chain.write->Arg(1);
	}

	auto* inst = chain.value.ResolveInstruction();
	EXIT_IF(inst->GetOpcode() != ValueOpcode::Phi);
	const auto [entry, is_new] = phi_map.try_emplace(inst);
	if (!is_new) {
		return Value(entry->second);
	}

	auto* block           = inst->Parent();
	auto  insertion_point = std::find_if(block->begin(), block->end(),
	                                     [&](const Inst& candidate) { return &candidate == inst; });
	EXIT_IF(insertion_point == block->end());
	auto& phi = *block->PrependNewInst(insertion_point, ValueOpcode::Phi);
	phi.SetFlags(Type::U32);
	entry->second = &phi;

	std::vector<Value> arguments;
	arguments.reserve(inst->NumArgs());
	for (size_t index = 0; index < inst->NumArgs(); index++) {
		arguments.push_back(GetRealValue(phi_map, inst->Arg(index), lane, wave_size));
	}
	const auto first = arguments.front().Resolve();
	if (std::ranges::all_of(arguments,
	                        [&](Value argument) { return argument.Resolve() == first; })) {
		phi.ReplaceUsesWith(first);
	} else {
		for (size_t index = 0; index < arguments.size(); index++) {
			phi.AddPhiOperand(inst->PhiBlock(index), arguments[index]);
		}
	}
	return Value(&phi);
}

// A full-EXEC prefix scan with both half-wave endpoint reads is a reduction.
// Fragment subgroups may have no physical invocation at either endpoint.
class WaveReductionMatcher {
public:
	explicit WaveReductionMatcher(Block* block, ValueOpcode operation, uint32_t neutral, uint32_t wave_size)
	    : block(block), operation(operation), neutral(neutral), wave_size(wave_size) {}

	Value Match(const Inst& minimum) {
		const auto* low  = Get(minimum.Arg(0), ValueOpcode::ReadLane);
		const auto* high = Get(minimum.Arg(1), ValueOpcode::ReadLane);
		if (low == nullptr || high == nullptr || low->Arg(0).Resolve() != high->Arg(0).Resolve()) {
			return {};
		}
		const auto lane = [&](Value value) {
			value = value.Resolve();
			return value.IsImmediate() && value.GetType() == Type::U32
			           ? value.U32() % wave_size : wave_size;
		};
		const auto first = lane(low->Arg(1));
		const auto second = lane(high->Arg(1));
		const auto half = wave_size / 2u;
		if (first == wave_size || second == wave_size || (first < half) == (second < half))
			return {};
		const bool endpoints = std::min(first, second) == half - 1u &&
		                       std::max(first, second) == wave_size - 1u;
		for (const uint32_t row_control: {0x110u, 0x160u}) {
			if (row_control == 0x110u && !endpoints) continue;
			auto attempt = *this;
			if (auto seed = attempt.MatchHalves(low->Arg(0), row_control); !seed.IsEmpty())
				return seed;
		}
		return {};
	}

	// A single row endpoint is sufficient if the entire row scan is proven.
	// Keep this separate from whole-wave matching so a pair of reads is
	// reduced together first. The caller limits this to pixel Wave32.
	Value MatchRowRead(const Inst& read) {
		const auto selector = read.Arg(1).Resolve();
		if (!selector.IsImmediate() || selector.GetType() != Type::U32) return {};
		const uint32_t lane = selector.U32() & 31u;
		for (const uint32_t control: {0x110u, 0x160u}) {
			if (control == 0x110u && (lane & 15u) != 15u) continue;
			auto attempt = *this;
			const auto seed = attempt.MatchScan(read.Arg(0), control);
			// In a sparse fragment subgroup, absent lanes must have been
			// initialized to the identity by an EXEC-derived predicate.
			if (!seed.IsEmpty() && !attempt.saved_exec.IsEmpty()) return seed;
		}
		return {};
	}

private:
	Value MatchHalves(Value source, uint32_t row_control) {
		// Wave32 consists of two rows; Wave64 must first join the two rows
		// of each half. XOR butterflies yield a full row result in every lane.
		if (wave_size == 32u) return MatchScan(source, row_control);

		const auto* joined = Get(Unwrap(source), operation);
		if (joined == nullptr) return {};
		for (size_t index = 0; index < 2; index++) {
			auto attempt = *this;
			const auto* cross = attempt.Get(attempt.Unwrap(joined->Arg(index)), ValueOpcode::Permlane16U32);
			if (cross == nullptr) continue;
			const auto flags = cross->Flags<PermlaneFlags>();
			auto prefix = attempt.Unwrap(joined->Arg(1 - index));
			if (!flags.x16 || flags.fetch_inactive || !flags.bound_control ||
			    cross->Arg(1).Resolve() != Value(UINT32_MAX) ||
			    cross->Arg(2).Resolve() != Value(UINT32_MAX) ||
			    !attempt.FullExec(cross->Arg(3)) || attempt.Unwrap(cross->Arg(0)) != prefix) {
				continue;
			}
			if (const auto seed = attempt.MatchScan(prefix, row_control); !seed.IsEmpty()) return seed;
		}
		return {};
	}

	Value MatchScan(Value prefix, uint32_t row_control) {
		for (const uint32_t shift: {8u, 4u, 2u, 1u}) {
			prefix = MatchRow(prefix, row_control + shift);
			if (prefix.IsEmpty()) return {};
		}
		prefix = Unwrap(prefix);
		if (prefix.IsEmpty() || saved_exec.IsEmpty()) return prefix;
		const auto* seed = Get(prefix, ValueOpcode::SelectU32);
		if (seed != nullptr && seed->Arg(2).Resolve() == Value(neutral)) {
			const auto predicate = seed->Arg(0).Resolve();
			const auto* subset = Get(predicate, ValueOpcode::LogicalAnd);
			if (predicate == saved_exec ||
			    (subset != nullptr && (subset->Arg(0).Resolve() == saved_exec ||
			                           subset->Arg(1).Resolve() == saved_exec))) return prefix;
		}
		return {};
	}

	Inst* Get(Value value, ValueOpcode opcode) const {
		auto* inst = value.Resolve().TryInstruction();
		return inst != nullptr && inst->Parent() == block && inst->GetOpcode() == opcode
		           ? inst : nullptr;
	}

	bool FullExec(Value predicate) {
		predicate = predicate.Resolve();
		if (predicate == Value(true)) return true;
		const auto* either = Get(predicate, ValueOpcode::LogicalOr);
		if (either == nullptr) return false;
		for (size_t index = 0; index < 2; index++) {
			const auto* negate = Get(either->Arg(index), ValueOpcode::LogicalNot);
			if (negate == nullptr || negate->Arg(0).Resolve() != either->Arg(1 - index).Resolve()) continue;
			const auto original = negate->Arg(0).Resolve();
			if (saved_exec.IsEmpty()) saved_exec = original;
			return saved_exec == original;
		}
		return false;
	}

	Value Unwrap(Value value) {
		while (const auto* select = Get(value, ValueOpcode::SelectU32)) {
			if (!FullExec(select->Arg(0))) break;
			value = select->Arg(1);
		}
		return value.Resolve();
	}

	static bool IsRowStep(const Inst& inst, uint32_t control) {
		const auto flags = inst.Flags<DppMoveFlags>();
		return flags.control == control && flags.row_mask == 0xf &&
		       flags.bank_mask == 0xf && !flags.fetch_inactive && !flags.bound_control && !flags.dpp8;
	}

	Value MatchRow(Value value, uint32_t shift) {
		const auto* update = Get(Unwrap(value), ValueOpcode::DppUpdateU32);
		if (update == nullptr || !IsRowStep(*update, shift) || !FullExec(update->Arg(2))) return {};
		const auto* minimum = Get(update->Arg(0), operation);
		if (minimum == nullptr) return {};
		for (size_t index = 0; index < 2; index++) {
			const auto* move = Get(minimum->Arg(index), ValueOpcode::DppMoveU32);
			if (move == nullptr || !IsRowStep(*move, shift) || !FullExec(move->Arg(1))) continue;
			const auto previous = Unwrap(minimum->Arg(1 - index));
			if (Unwrap(move->Arg(0)) == previous && Unwrap(update->Arg(1)) == previous) return previous;
		}
		return {};
	}

	Block* block;
	ValueOpcode operation;
	uint32_t neutral;
	uint32_t wave_size;
	Value saved_exec;
};

struct ReductionInfo { ValueOpcode opcode; uint32_t neutral; };
std::optional<ReductionInfo> WaveReduction(ValueOpcode opcode) {
	switch (opcode) {
		case ValueOpcode::UMin32: return ReductionInfo{ValueOpcode::SubgroupUMinU32, UINT32_MAX};
		case ValueOpcode::SMin32: return ReductionInfo{ValueOpcode::SubgroupSMinU32, 0x7fffffffu};
		case ValueOpcode::SMax32: return ReductionInfo{ValueOpcode::SubgroupSMaxU32, 0x80000000u};
		case ValueOpcode::IAdd32: return ReductionInfo{ValueOpcode::SubgroupIAddU32, 0u};
		case ValueOpcode::UMax32: return ReductionInfo{ValueOpcode::SubgroupUMaxU32, 0u};
		case ValueOpcode::BitwiseOr32: return ReductionInfo{ValueOpcode::SubgroupOrU32, 0u};
		case ValueOpcode::BitwiseAnd32: return ReductionInfo{ValueOpcode::SubgroupAndU32, UINT32_MAX};
		case ValueOpcode::BitwiseXor32: return ReductionInfo{ValueOpcode::SubgroupXorU32, 0u};
		default: return std::nullopt;
	}
}

} // namespace

ReadLaneStats EliminateReadLane(Program& program, uint32_t wave_size) {
	ReadLaneStats stats;
	if (wave_size != 32u && wave_size != 64u) {
		return stats;
	}

	DrawUniformProof draw_uniform;
	for (auto* block: program.blocks) {
		for (auto& inst: *block) {
			// Exact even on Wave32-only hosts: no physical read is necessary when
			// every possible source lane holds the same draw-invariant value.
			if (program.stage == ShaderType::Pixel && wave_size == 64u &&
			    (inst.GetOpcode() == ValueOpcode::ReadLane ||
			     inst.GetOpcode() == ValueOpcode::ReadFirstLane) &&
			    draw_uniform.Prove(inst.Arg(0))) {
				inst.ReplaceUsesWith(inst.Arg(0).Resolve());
				stats.rewritten_reads++;
				continue;
			}
			if (const auto reduction_info = WaveReduction(inst.GetOpcode()); reduction_info) {
				const auto seed = WaveReductionMatcher(block, inst.GetOpcode(), reduction_info->neutral, wave_size).Match(inst);
				if (!seed.IsEmpty()) {
					const auto position = std::find_if(block->begin(), block->end(),
					                                  [&](const Inst& candidate) { return &candidate == &inst; });
					auto& reduction = *block->PrependNewInst(position, reduction_info->opcode, {seed});
					inst.ReplaceUsesWith(Value(&reduction));
					stats.rewritten_reductions++;
				}
				continue;
			}
			if (inst.GetOpcode() != ValueOpcode::ReadLane) {
				continue;
			}
			const auto selector = inst.Arg(1).Resolve();
			if (!selector.IsImmediate() || selector.GetType() != Type::U32) {
				continue;
			}

			const auto lane  = selector.U32() % wave_size;
			const auto chain = SearchChain(inst.Arg(0), lane, wave_size);
			if (chain.write != nullptr) {
				inst.ReplaceUsesWith(chain.write->Arg(1));
				stats.rewritten_reads++;
				continue;
			}
			auto* producer = chain.value.TryInstruction();
			if (producer == nullptr || producer->GetOpcode() != ValueOpcode::Phi ||
			    !IsPossibleToEliminate(chain.value, lane, wave_size)) {
				continue;
			}

			PhiMap phi_map;
			inst.ReplaceUsesWith(GetRealValue(phi_map, chain.value, lane, wave_size));
			stats.rewritten_reads++;
		}
	}
	// Whole-wave replacements above must win over the individual row reads.
	// Unused reads are ignored; the subsequent DCE removes their scans.
	if (program.stage == ShaderType::Pixel && wave_size == 32u) {
		for (auto* block: program.blocks) {
			for (auto& inst: *block) {
				if (inst.GetOpcode() != ValueOpcode::ReadLane || !inst.HasUses()) continue;
				const auto selector = inst.Arg(1).Resolve();
				if (!selector.IsImmediate() || selector.GetType() != Type::U32) continue;
				for (const auto operation: {ValueOpcode::UMin32, ValueOpcode::UMax32,
				                            ValueOpcode::SMin32, ValueOpcode::SMax32,
				                            ValueOpcode::IAdd32, ValueOpcode::BitwiseOr32,
				                            ValueOpcode::BitwiseAnd32, ValueOpcode::BitwiseXor32}) {
					const auto info = WaveReduction(operation);
					const auto seed = WaveReductionMatcher(block, operation, info->neutral, wave_size).MatchRowRead(inst);
					if (seed.IsEmpty()) continue;
					const auto position = std::find_if(block->begin(), block->end(),
					                                  [&](const Inst& candidate) { return &candidate == &inst; });
					auto& reduction = *block->PrependNewInst(position, ValueOpcode::SubgroupRowReduceU32,
					    {seed, Value((selector.U32() & 31u) >> 4u), Value(static_cast<uint32_t>(info->opcode))});
					inst.ReplaceUsesWith(Value(&reduction));
					stats.rewritten_reductions++;
					break;
				}
			}
		}
	}
	return stats;
}

} // namespace Libs::Graphics::ShaderRecompiler::IR
