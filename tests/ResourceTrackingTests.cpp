#include "graphics/guest_gpu/gpu_defs.h"
#include "graphics/shader/recompiler/CodegenOptions.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"
#include "graphics/shader/recompiler/ir/passes/BindingLayout.h"
#include "graphics/shader/recompiler/ir/passes/ConstantPropagation.h"
#include "graphics/shader/recompiler/ir/passes/DeadCodeElimination.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/recompiler/ir/passes/ResourceTracking.h"
#include "graphics/shader/recompiler/ir/passes/ShaderInfoCollection.h"
#include "graphics/shader/recompiler/ir/passes/SrtWalker.h"
#include "graphics/shader/recompiler/ir/passes/WriteRangeAnalysis.h"

#include <array>
#include <bit>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace Libs::Graphics::ShaderRecompiler::IR;
using Libs::Graphics::ShaderComputeInputInfo;
using Libs::Graphics::ShaderType;
namespace Decoder = Libs::Graphics::ShaderRecompiler::Decoder;

void Check(bool condition, const char *message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

template <typename F>
void CheckFatal(F &&function, std::string_view expected, const char *message) {
  try {
    function();
  } catch (const std::runtime_error &error) {
    Check(std::string_view(error.what()).find(expected) !=
              std::string_view::npos,
          message);
    return;
  }
  Check(false, message);
}

struct Fixture {
  Program program;
  Block *block = nullptr;

  explicit Fixture(ShaderType stage = ShaderType::Compute) {
    program.stage = stage;
    program.user_data_count = 64;
    block = AddBlock();
  }

  Block *AddBlock() {
    auto storage = std::make_unique<Block>();
    auto *result = storage.get();
    program.block_storage.push_back(std::move(storage));
    program.blocks.push_back(result);
    program.block_info.push_back(
        {.id = static_cast<uint32_t>(program.block_info.size())});
    return result;
  }

  Value Emit(ValueOpcode opcode, std::initializer_list<Value> args = {},
             uint64_t flags = 0, Block *destination = nullptr) {
    if (NumArgsOf(opcode) != std::numeric_limits<size_t>::max() &&
        NumArgsOf(opcode) != args.size()) {
      throw std::runtime_error(std::string(ValueOpcodeName(opcode)) +
                               " argument count");
    }
    auto &inst = (destination != nullptr ? destination : block)
                     ->AppendNewInst(opcode, args, flags);
    return Value(&inst);
  }

  template <typename T>
  Value Emit(ValueOpcode opcode, std::initializer_list<Value> args, T flags,
             Block *destination = nullptr) {
    uint64_t bits = 0;
    std::memcpy(&bits, &flags, sizeof(flags));
    return Emit(opcode, args, bits, destination);
  }

  Value UserData(uint32_t index) {
    return Emit(ValueOpcode::GetUserData,
                {Value(static_cast<ScalarReg>(index))});
  }

  MemoryFlags AddMemory(MemoryInfo memory, uint32_t pc) {
    const auto index = static_cast<uint32_t>(program.memory_info.size());
    program.memory_info.push_back(memory);
    return {index, pc};
  }

  Value Buffer(std::array<Value, 4> dwords, uint32_t pc = 0) {
    return Emit(ValueOpcode::GetBufferResource,
                {dwords[0], dwords[1], dwords[2], dwords[3]},
                MemoryFlags{0, pc});
  }

  Value Address(Value low, Value high, uint32_t pc = 0) {
    return Emit(ValueOpcode::GetAddressResource, {low, high},
                MemoryFlags{0, pc});
  }

  Value Image(std::array<Value, 8> dwords, uint32_t pc = 0) {
    return Emit(ValueOpcode::GetImageResource,
                {dwords[0], dwords[1], dwords[2], dwords[3], dwords[4],
                 dwords[5], dwords[6], dwords[7]},
                MemoryFlags{0, pc});
  }

  Value Sampler(std::array<Value, 4> dwords, uint32_t pc = 0) {
    return Emit(ValueOpcode::GetSamplerResource,
                {dwords[0], dwords[1], dwords[2], dwords[3]},
                MemoryFlags{0, pc});
  }

  Value ImageAddress() {
    return Emit(ValueOpcode::MakeImageAddress,
                {Value(0u), Value(0u), Value(0u), Value(0u), Value(0u),
                 Value(0u), Value(0u), Value(0u), Value(0u), Value(0u),
                 Value(0u), Value(0u), Value(0u)});
  }

  void PlanAndTrack() {
    BuildSrtPlan(program);
    TrackResources(program);
  }
};

struct TestMemory {
  uint64_t base = 0x1000;
  std::array<uint32_t, 8> words{};
  uint32_t reads = 0;
  uint32_t fail_after = UINT32_MAX;
};

bool ReadTestMemory(void *userdata, uint64_t address, std::span<uint32_t> values) {
  auto *memory = static_cast<TestMemory *>(userdata);
  if (memory == nullptr || address < memory->base ||
      values.size_bytes() > memory->words.size() * sizeof(uint32_t) ||
      address - memory->base > memory->words.size() * sizeof(uint32_t) - values.size_bytes() ||
      memory->reads >= memory->fail_after) {
    return false;
  }
  std::copy_n(memory->words.begin() + (address - memory->base) / sizeof(uint32_t),
               values.size(), values.begin());
  memory->reads++;
  return true;
}

struct LinearTestMemory {
  uint64_t base = 0x1000;
  std::vector<uint32_t> words = std::vector<uint32_t>(0x2200 / 4);
  uint64_t fail_address = UINT64_MAX;
  uint64_t watched_address = UINT64_MAX;
  uint32_t watched_reads = 0;
  size_t watched_dwords = 0;
  uint32_t reads = 0;
  uint32_t descriptor_reads = 0;
};

bool ReadLinearTestMemory(void *userdata, uint64_t address, std::span<uint32_t> values) {
  auto *memory = static_cast<LinearTestMemory *>(userdata);
  if (memory == nullptr || address < memory->base ||
      values.size_bytes() > memory->words.size() * sizeof(uint32_t) ||
      address - memory->base > memory->words.size() * sizeof(uint32_t) - values.size_bytes() ||
      (address & 3u) != 0u ||
      (memory->fail_address >= address && memory->fail_address - address < values.size_bytes())) {
    return false;
  }
  std::copy_n(memory->words.begin() + (address - memory->base) / sizeof(uint32_t),
               values.size(), values.begin());
  ++memory->reads;
  if (values.size() == 8u) ++memory->descriptor_reads;
  if (memory->watched_address >= address &&
      memory->watched_address - address < values.size_bytes()) {
    ++memory->watched_reads;
    memory->watched_dwords = values.size();
  }
  return true;
}

std::unique_ptr<Fixture>
MakeIndirectImageFixture(bool malformed, uint32_t material_immediate = 0,
                         bool memory_backed_material = false,
                         bool load = false) {
  auto fixture = std::make_unique<Fixture>();
  std::array<Value, 4> material_words;
  std::array<Value, 4> heap_words;
  for (uint32_t dword = 0; dword < 4; dword++) {
    material_words[dword] = fixture->UserData(dword);
    heap_words[dword] = fixture->UserData(dword + 4u);
  }
  if (memory_backed_material) {
    const auto pointer_address =
        fixture->Address(fixture->UserData(9), fixture->UserData(10), 0x10b0);
    MemoryInfo pointer_word;
    pointer_word.kind = ResourceKind::ScalarAddress;
    const auto pointer =
        fixture->Emit(ValueOpcode::LoadAddressU32,
                      {pointer_address, Value(0u), Value(0u), Value(true)},
                      fixture->AddMemory(pointer_word, 0x10b0));
    const auto address = fixture->Address(pointer, Value(0u), 0x10c0);
    MemoryInfo descriptor_word;
    descriptor_word.kind = ResourceKind::ScalarAddress;
    material_words[0] =
        fixture->Emit(ValueOpcode::LoadAddressU32,
                      {address, Value(0u), Value(0u), Value(true)},
                      fixture->AddMemory(descriptor_word, 0x10c0));
  }
  const auto material = fixture->Buffer(material_words, 0x10d8);
  const auto heap = fixture->Buffer(heap_words, 0x10d8);
  if (memory_backed_material) {
    MemoryInfo shared_buffer;
    shared_buffer.kind = ResourceKind::Buffer;
    const auto load =
        fixture->Emit(ValueOpcode::LoadBufferU32,
                      {material, Value(0u), Value(0u), Value(0u), Value(true)},
                      fixture->AddMemory(shared_buffer, 0x10d8));
    fixture->Emit(ValueOpcode::ReferenceU32, {load});
  }
  const auto invocation = fixture->Emit(
      ValueOpcode::GetBuiltin,
      {Value(static_cast<uint32_t>(StageInputKind::GlobalInvocationId)), Value(0u)});
  const auto selector = fixture->Emit(ValueOpcode::ReadFirstLane,
                                      {invocation, Value(true)});
  const auto record =
      fixture->Emit(ValueOpcode::IMul32, {selector, Value(224u)});
  const auto member = fixture->Emit(ValueOpcode::IAdd32, {record, Value(4u)});
  fixture->Emit(ValueOpcode::ReferenceU32, {record});
  fixture->Emit(ValueOpcode::ReferenceU32, {member});
  MemoryInfo material_scalar;
  material_scalar.kind = ResourceKind::ScalarBuffer;
  material_scalar.offset = material_immediate;
  const auto key =
      fixture->Emit(ValueOpcode::ReadConstBuffer, {material, member},
                    fixture->AddMemory(material_scalar, 0x10d8));
  const auto heap_offset =
      fixture->Emit(ValueOpcode::ShiftLeftLogical32, {key, Value(5u)});
  std::array<Value, 8> image_words;
  MemoryInfo heap_scalar;
  heap_scalar.kind = ResourceKind::ScalarBuffer;
  for (uint32_t dword = 0; dword < image_words.size(); dword++) {
    auto component = heap_scalar;
    component.offset = dword * sizeof(uint32_t);
    if (malformed && dword == image_words.size() - 1u) {
      component.offset += sizeof(uint32_t);
    }
    image_words[dword] =
        fixture->Emit(ValueOpcode::ReadConstBuffer, {heap, heap_offset},
                      fixture->AddMemory(component, 0x10d8));
  }
  const auto image = fixture->Image(image_words, 0x10f0);
  const auto sampler =
      fixture->Sampler({Value(0u), Value(0u), Value(0u), Value(0u)}, 0x10f0);
  MemoryInfo sample;
  sample.kind = ResourceKind::Image;
  sample.image_dimension = Decoder::ImageDimension::Dim2D;
  if (load) {
    // IMAGE_LOAD through the GPU-selected table (KYTY_SAMPLED_TABLE_READS).
    sample.image_address_components = 2;
    sample.dmask = 0xf;
    const auto loaded = fixture->Emit(
        ValueOpcode::ImageRead, {image, fixture->ImageAddress(), Value(true)},
        fixture->AddMemory(sample, 0x10f0));
    const auto loaded_x =
        fixture->Emit(ValueOpcode::CompositeExtractU32x4, {loaded, Value(0u)});
    fixture->Emit(ValueOpcode::ReferenceU32, {loaded_x});
    return fixture;
  }
  const auto sampled = fixture->Emit(ValueOpcode::ImageSampleRaw,
                                     {image, sampler, fixture->ImageAddress()},
                                     fixture->AddMemory(sample, 0x10f0));
  const auto sampled_x =
      fixture->Emit(ValueOpcode::CompositeExtractU32x4, {sampled, Value(0u)});
  fixture->Emit(ValueOpcode::ReferenceU32, {sampled_x});
  return fixture;
}

// KYTY_SAMPLED_TABLE_READS (Ghost of Yotei "Update Oct Maps", CS e8e383355f93ab53): an IMAGE_LOAD
// through a sampled T# table the GPU indexes, whose candidates are a 2D and a 3D texture. Without
// the switch the table fails ("incompatible candidates"); with it each candidate keeps its own
// dimension and the load stays a per-candidate access of the table root.
void TestSampledTableReads() {
  namespace RC = Libs::Graphics::ShaderRecompiler;
  const auto saved = RC::GetCodegenOptions();
  struct Restore {
    RC::CodegenOptions saved;
    ~Restore() { RC::SetCodegenOptions(saved); }
  } restore{saved};
  const auto run = [&](bool enabled, bool volume, bool sample) {
    auto options = saved;
    options.sampled_table_reads = enabled;
    RC::SetCodegenOptions(options);
    auto fixture = MakeIndirectImageFixture(false, 0u, false, !sample);
    fixture->PlanAndTrack();
    auto plan = ExtractResourcePlan(fixture->program);
    EliminateDeadCode(fixture->program.blocks);
    ValidateProgram(fixture->program, true);
    std::array<uint32_t, 9> user_data{0x1000u,    224u << 16u, 2u, 0u, 0x2000u,
                                      16u << 16u, 4u,          0u, 7u};
    LinearTestMemory memory;
    std::array<uint32_t, 8> descriptor{};
    descriptor[0] = 0x20u;
    descriptor[1] = static_cast<uint32_t>(
                        Libs::Graphics::Prospero::BufferFormat::k32_32_32_32Float)
                    << 20u;
    descriptor[2] = 3u | (3u << 14u);
    descriptor[3] =
        Libs::Graphics::DstSel(4, 5, 6, 7) |
        (static_cast<uint32_t>(Libs::Graphics::Prospero::ImageType::kColor2D) << 28u);
    for (uint32_t dword = 0; dword < descriptor.size(); dword++) {
      memory.words[(0x2000u - memory.base) / 4u + dword] = descriptor[dword];
      memory.words[(0x2020u - memory.base) / 4u + dword] = descriptor[dword];
    }
    memory.words[(0x2020u - memory.base) / 4u] ^= 1u;
    if (volume) {
      memory.words[(0x2020u - memory.base) / 4u + 3u] =
          Libs::Graphics::DstSel(4, 5, 6, 7) |
          (static_cast<uint32_t>(Libs::Graphics::Prospero::ImageType::kColor3D) << 28u);
      memory.words[(0x2020u - memory.base) / 4u + 4u] = 3u;
    }
    memory.words[(0x1000u - memory.base + 36u) / 4u] = 1u;
    SrtRuntime runtime{.user_data = user_data,
                       .userdata = &memory,
                       .read_specialization_memory = ReadLinearTestMemory};
    ResourceSnapshot snapshot;
    ResourceSpecialization specialization;
    const bool ok = MaterializeResources(plan, runtime, snapshot, specialization);
    struct Result {
      bool ok;
      uint32_t access;
      ResourceSpecialization specialization;
      std::unique_ptr<Fixture> fixture;
    };
    return Result{ok, fixture->program.info.images.empty()
                          ? 0u
                          : fixture->program.info.images[0].table_access,
                  specialization, std::move(fixture)};
  };

  auto off = run(false, true, false);
  Check(!off.ok && off.access == 0u,
        "a load table with 2D and 3D candidates materialized without KYTY_SAMPLED_TABLE_READS");

  auto on = run(true, true, false);
  Check(on.access == RC::IR::ImageTableAccessRead,
        "the table's load was not recorded as its only access");
  Check(on.ok && on.specialization.images.size() == 2 &&
            on.specialization.images[0].dimension == Decoder::ImageDimension::Dim2D &&
            on.specialization.images[1].dimension == Decoder::ImageDimension::Dim3D,
        "a load table with 2D and 3D candidates did not keep each candidate's dimension");
  // The compile path's precheck accepts what ApplyResourceSpecialization accepts: int22 skipped
  // e8e3's permutation here ("read other than by a sample") although the switch was on.
  Check(RC::IR::UnsupportedResourceSpecialization(on.fixture->program, on.specialization) == nullptr,
        "the precheck rejects a table load KYTY_SAMPLED_TABLE_READS supports");
  {
    auto options = saved;
    options.sampled_table_reads = false;
    RC::SetCodegenOptions(options);
    Check(RC::IR::UnsupportedResourceSpecialization(on.fixture->program, on.specialization) != nullptr,
          "the precheck accepts a table load without KYTY_SAMPLED_TABLE_READS");
    options.sampled_table_reads = true;
    RC::SetCodegenOptions(options);
  }
  ApplyResourceSpecialization(on.fixture->program, on.specialization);
  const auto &images = on.fixture->program.info.images;
  Check(images.size() == 2 && images[0].indirect_root == 0 &&
            images[0].indirect_resources.size() == 2 &&
            images[1].dimension == Decoder::ImageDimension::Dim3D,
        "the specialized load table lost its 3D candidate");
  const auto load = std::ranges::find_if(*on.fixture->block, [](const Inst &inst) {
    return inst.GetOpcode() == ValueOpcode::ImageRead;
  });
  Check(load != on.fixture->block->end() &&
            on.fixture->program.memory_info[load->Flags<MemoryFlags>().index].resource == 0u,
        "the table load does not address the table root");

  auto same = run(true, false, false);
  Check(same.ok && same.specialization.images.size() == 2,
        "a load table with matching candidates did not materialize");

  // A sample without LOD or gradients takes each candidate's coordinates too.
  auto sampled = run(true, true, true);
  Check(sampled.access == RC::IR::ImageTableAccessSample && sampled.ok,
        "a coordinates-only sample table with 2D and 3D candidates was rejected");
}
void TestInvariantIndirectImageMaterialization() {
  auto fixture = MakeIndirectImageFixture(false);
  fixture->PlanAndTrack();
  auto resource_plan = ExtractResourcePlan(fixture->program);
  EliminateDeadCode(fixture->program.blocks);
  ValidateProgram(fixture->program, true);

  Check(fixture->program.info.buffers.size() == 1 &&
            fixture->program.info.images.size() == 1 &&
            fixture->program.dynamic_reads.size() == 1,
        "indirect image key was not retained as a scalar-buffer read");
  const auto source = fixture->program.info.images[0].source;
  Check(source < fixture->program.descriptor_sources.size() &&
            fixture->program.descriptor_sources[source]
                .indirect_descriptor.has_value(),
        "indirect image source was not retained for runtime proof");
  const auto image_handle =
      std::ranges::find_if(*fixture->block, [](const Inst &inst) {
        return inst.GetOpcode() == ValueOpcode::GetImageResource;
      });
  Check(image_handle != fixture->block->end() &&
            image_handle->Arg(0).ResolveInstruction() != nullptr &&
            image_handle->Arg(0).ResolveInstruction()->GetOpcode() ==
                ValueOpcode::ReadConstBuffer,
        "indirect image handle discarded the live material key");

  std::array<uint32_t, 9> user_data{0x1000u,    224u << 16u, 2u, 0u, 0x2000u,
                                    16u << 16u, 4u,          0u, 7u};
  LinearTestMemory memory;
  std::array<uint32_t, 8> image_descriptor{};
  image_descriptor[0] = 0x20u;
  image_descriptor[1] =
      static_cast<uint32_t>(
          Libs::Graphics::Prospero::BufferFormat::k32_32_32_32Float)
      << 20u;
  image_descriptor[2] = 3u | (3u << 14u);
  image_descriptor[3] =
      Libs::Graphics::DstSel(4, 5, 6, 7) |
      (static_cast<uint32_t>(Libs::Graphics::Prospero::ImageType::kColor2D)
       << 28u);
  for (uint32_t dword = 0; dword < image_descriptor.size(); dword++) {
    memory.words[(0x2000u - memory.base) / 4u + dword] =
        image_descriptor[dword];
    memory.words[(0x2020u - memory.base) / 4u + dword] =
        image_descriptor[dword];
  }
  memory.words[(0x2020u - memory.base) / 4u] ^= 1u;

  SrtRuntime runtime{.user_data = user_data,
                     .userdata = &memory,
                     .read_specialization_memory = ReadLinearTestMemory};
  ResourceSnapshot snapshot;
  ResourceSpecialization specialization;
  Check(MaterializeResources(resource_plan, runtime, snapshot, specialization) &&
            snapshot.images.size() == 1 &&
            std::equal(image_descriptor.begin(), image_descriptor.end(),
                       snapshot.images[0].dwords.begin()),
        "invariant indirect image table did not materialize");

  user_data[5] = 0u;
  user_data[6] = 19u;
  memory.fail_address = 0x2010u;
  memory.watched_address = 0x2000u;
  Check(MaterializeResources(resource_plan, runtime, snapshot, specialization) &&
            memory.watched_dwords == 4u &&
            std::equal(image_descriptor.begin(), image_descriptor.end(),
                       snapshot.images[0].dwords.begin()),
        "partial scalar-buffer descriptor read crossed bounds instead of zeroing its tail");
  memory.fail_address = 0x2008u;
  Check(!MaterializeResources(resource_plan, runtime, snapshot, specialization),
        "unreadable memory inside the descriptor prefix was accepted");
  user_data[5] = 16u << 16u;
  user_data[6] = 4u;
  memory.watched_address = UINT64_MAX;

  memory.fail_address = 0x1004u;
  Check(!MaterializeResources(resource_plan, runtime, snapshot,
                              specialization),
        "unreadable material-table selector was accepted");
  memory.fail_address = UINT64_MAX;

  memory.words[(0x1000u - memory.base + 36u) / 4u] = 1u;
  for (uint32_t dword = 0; dword < image_descriptor.size(); dword++) {
    memory.words[(0x2000u - memory.base) / 4u + dword] = 0u;
    memory.words[(0x2020u - memory.base) / 4u + dword] = 0u;
  }
  memory.words[(0x2000u - memory.base) / 4u + 1u] = image_descriptor[1];
  memory.words[(0x2000u - memory.base) / 4u + 3u] = image_descriptor[3];
  memory.words[(0x2020u - memory.base) / 4u + 1u] = image_descriptor[1];
  memory.words[(0x2020u - memory.base) / 4u + 3u] =
      image_descriptor[3] ^ (1u << 28u);
  ResourceSnapshot null_snapshot;
  ResourceSpecialization null_specialization;
  Check(MaterializeResources(resource_plan, runtime, null_snapshot,
                             null_specialization) &&
            std::ranges::all_of(null_snapshot.images[0].dwords,
                                [](uint32_t dword) { return dword == 0u; }),
        "stale typed null image descriptors were not canonicalized");

  for (uint32_t dword = 0; dword < image_descriptor.size(); dword++) {
    memory.words[(0x2000u - memory.base) / 4u + dword] =
        image_descriptor[dword];
    memory.words[(0x2020u - memory.base) / 4u + dword] =
        image_descriptor[dword];
  }
  memory.words[(0x2020u - memory.base) / 4u] ^= 1u;
  memory.words[(0x1000u - memory.base + 36u) / 4u] = 1u;
  ResourceSnapshot dynamic_snapshot;
  ResourceSpecialization dynamic_specialization;
  Check(MaterializeResources(resource_plan, runtime, dynamic_snapshot,
                             dynamic_specialization) &&
            dynamic_snapshot.images.size() == 2 &&
            dynamic_specialization.images.size() == 2,
        "dynamic indirect image table did not materialize");
  const auto second_image = (0x2020u - memory.base) / 4u;
  memory.words[second_image + 1u] |= 3u << 30u;
  memory.words[second_image + 2u] = 3u << 14u;
  memory.words[second_image + 3u] =
      Libs::Graphics::DstSel(4, 5, 6, 7) |
      (static_cast<uint32_t>(Libs::Graphics::Prospero::ImageType::kCube) << 28u);
  memory.words[second_image + 4u] = 11u;
  ResourceSnapshot mixed_snapshot;
  ResourceSpecialization mixed_specialization;
  Check(MaterializeResources(resource_plan, runtime, mixed_snapshot,
                             mixed_specialization) &&
            mixed_snapshot.images.size() == 2 &&
            mixed_specialization.images.size() == 2 &&
            mixed_specialization.images[0].dimension ==
                Decoder::ImageDimension::Dim2D &&
            !mixed_specialization.images[0].cube &&
            mixed_specialization.images[1].dimension ==
                Decoder::ImageDimension::Dim2DArray &&
            mixed_specialization.images[1].cube &&
            std::equal(mixed_snapshot.images[1].dwords.begin(),
                       mixed_snapshot.images[1].dwords.end(),
                       memory.words.begin() + second_image),
        "mixed 2D and cube candidates were rejected or discarded");
  memory.words[second_image + 1u] =
      static_cast<uint32_t>(
          Libs::Graphics::Prospero::BufferFormat::k32_32_32_32UInt)
          << 20u |
      (3u << 30u);
  Check(!MaterializeResources(resource_plan, runtime, mixed_snapshot,
                              mixed_specialization),
        "indirect images with different numeric classes were accepted");
  for (const auto dword : {1u, 2u, 3u, 4u}) {
    memory.words[second_image + dword] = image_descriptor[dword];
  }
  ApplyResourceSpecialization(fixture->program, dynamic_specialization);
  Check(fixture->program.info.images.size() == 2 &&
            fixture->program.info.images[0].indirect_root == 0 &&
            fixture->program.info.images[0].indirect_search_iterations != 0 &&
            fixture->program.info.images[0].indirect_resources.size() == 2 &&
            dynamic_snapshot.images.size() == 2,
        "dynamic indirect image table was not specialized transactionally");
  const auto &mapping = dynamic_specialization.images[0];
  const auto key_count = dynamic_snapshot.flattened_srt[mapping.indirect_mapping_offset];
  Check(mapping.indirect_search_iterations == std::bit_width(key_count) &&
            mapping.indirect_mapping_offset + 1u + key_count * 2u ==
                dynamic_snapshot.flattened_srt.size(),
        "indirect image mapping retained worst-case padding");

  for (uint32_t dword = 0; dword < image_descriptor.size(); dword++) {
    memory.words[(0x2000u - memory.base) / 4u + dword] =
        image_descriptor[dword];
    memory.words[(0x2020u - memory.base) / 4u + dword] =
        image_descriptor[dword];
  }
  memory.words[(0x2000u - memory.base) / 4u] += 0x100u;
  memory.words[(0x2020u - memory.base) / 4u] += 0x101u;
  ResourceSnapshot rebound_snapshot;
  ResourceSpecialization rebound_specialization;
  Check(MaterializeResources(resource_plan, runtime, rebound_snapshot,
                             rebound_specialization) &&
            rebound_specialization == dynamic_specialization,
        "stable indirect key mapping did not accept changed image addresses");
  memory.words[(0x2020u - memory.base) / 4u] =
      memory.words[(0x2000u - memory.base) / 4u];
  Check(MaterializeResources(resource_plan, runtime, rebound_snapshot,
                             rebound_specialization) &&
            rebound_specialization != dynamic_specialization,
        "collapsed indirect candidates did not select a new specialization");
  const auto collapsed_specialization = rebound_specialization;
  ResourceSnapshot capacity_snapshot;
  ResourceSpecialization capacity_specialization;
  for (const uint32_t records : {1u, 3u}) {
    user_data[2] = records;
    Check(MaterializeResources(resource_plan, runtime, capacity_snapshot,
                               capacity_specialization),
          "runtime indirect key mapping rejected a valid material-table size");
  }
  user_data[2] = 2u;
  memory.words[(0x2020u - memory.base) / 4u] =
      memory.words[(0x2000u - memory.base) / 4u] + 1u;
  memory.words[(0x2040u - memory.base) / 4u] =
      memory.words[(0x2000u - memory.base) / 4u] + 2u;
  for (uint32_t dword = 1; dword < image_descriptor.size(); dword++) {
    memory.words[(0x2040u - memory.base) / 4u + dword] =
        image_descriptor[dword];
  }
  memory.words[(0x1000u - memory.base + 68u) / 4u] = 2u;
  Check(MaterializeResources(resource_plan, runtime, rebound_snapshot,
                             rebound_specialization) &&
            rebound_specialization != collapsed_specialization,
        "larger indirect candidate topology reused the old specialization");

  auto memory_backed = MakeIndirectImageFixture(false, 0u, true);
  memory_backed->PlanAndTrack();
  auto memory_backed_plan = ExtractResourcePlan(memory_backed->program);
  EliminateDeadCode(memory_backed->program.blocks);
  std::array<uint32_t, 11> memory_backed_user_data{0x1000u, 224u << 16u, 2u, 0u,
                                                   0x2000u, 16u << 16u,  4u, 0u,
                                                   7u,      0x3100u,     0u};
  memory.words[(0x3100u - memory.base) / 4u] = 0x3000u;
  memory.words[(0x3000u - memory.base) / 4u] = 0x1000u;
  memory.fail_address = 0x3100u;
  SrtRuntime memory_backed_runtime{.user_data = memory_backed_user_data,
                                   .userdata = &memory,
                                   .read_specialization_memory =
                                       ReadLinearTestMemory};
  Check(!MaterializeResources(memory_backed_plan, memory_backed_runtime,
                              snapshot, specialization),
        "unreadable indirect table descriptor was accepted");
  memory.fail_address = UINT64_MAX;

  memory.watched_address = 0x3100u;
  memory.watched_reads = 0;
  Check(MaterializeResources(memory_backed_plan, memory_backed_runtime,
                             snapshot, specialization) && memory.watched_reads == 1u,
        "descriptor, flattened SRT and indirect-table roots repeated a clean pointer read");
  const auto* buffer_storage = snapshot.buffers.data();
  const auto* image_storage = snapshot.images.data();
  const auto* flat_storage = snapshot.flattened_srt.data();
  const auto* user_data_storage = snapshot.user_data.data();
  const auto* buffer_specialization_storage = specialization.buffers.data();
  const auto* image_specialization_storage = specialization.images.data();
  const auto old_address = snapshot.images[0].dwords[0];
  memory.words[(0x2000u - memory.base) / 4u] += 0x100u;
  memory.watched_reads = 0;
  Check(MaterializeResources(memory_backed_plan, memory_backed_runtime,
                             snapshot, specialization) && memory.watched_reads == 1u &&
            snapshot.images[0].dwords[0] == old_address + 0x100u,
        "cache refresh reused stale table contents or repeated its clean pointer read");
  Check(snapshot.buffers.data() == buffer_storage && snapshot.images.data() == image_storage &&
            snapshot.flattened_srt.data() == flat_storage &&
            snapshot.user_data.data() == user_data_storage &&
            specialization.buffers.data() == buffer_specialization_storage &&
            specialization.images.data() == image_specialization_storage,
        "a same-shape refresh discarded the runtime output storage");

  auto malformed = MakeIndirectImageFixture(true);
  BuildSrtPlan(malformed->program);
  CheckFatal([&] { TrackResources(malformed->program); }, "not a valid runtime value",
             "malformed indirect image pattern was accepted");
  Check(!malformed->program.resource_tracking_complete &&
            malformed->program.info.images.empty() &&
            malformed->program.descriptor_sources.empty(),
        "malformed indirect image pattern was partially accepted");

  // A record read's own immediate offset (S_BUFFER_LOAD offset=4 with a register soffset) adds to
  // the selector offset when it is dword aligned; an unaligned one stays outside the proof.
  auto unaligned_immediate = MakeIndirectImageFixture(false, 3u);
  BuildSrtPlan(unaligned_immediate->program);
  CheckFatal([&] { TrackResources(unaligned_immediate->program); },
             "not a valid runtime value",
             "unaligned scalar immediate entered the invariant image proof");
  Check(!unaligned_immediate->program.resource_tracking_complete,
        "unaligned scalar immediate entered the invariant image proof");

  auto record_immediate = MakeIndirectImageFixture(false, 4u);
  record_immediate->PlanAndTrack();
  Check(record_immediate->program.resource_tracking_complete &&
            record_immediate->program.info.images.size() == 1u,
        "an aligned record immediate was rejected");
  const auto record_source = record_immediate->program.info.images[0].source;
  Check(record_source < record_immediate->program.descriptor_sources.size() &&
            record_immediate->program.descriptor_sources[record_source]
                .indirect_descriptor.has_value() &&
            record_immediate->program.descriptor_sources[record_source]
                    .indirect_descriptor->selector->offset == 8u &&
            record_immediate->program.descriptor_sources[record_source]
                    .indirect_descriptor->selector->stride == 224u,
        "the record immediate was not folded into the selector offset");
}

void TestGuardedDirectImageTable() {
  namespace CFG = Libs::Graphics::ShaderRecompiler::CFG;
  enum class Guard { Nonzero, Zero, Unrelated, Bypass };
  const auto make_plan = [](Guard guard) {
    Fixture fixture(ShaderType::Pixel);
    auto *entry = fixture.block;
    auto *middle = fixture.AddBlock();
    auto *before_sample = fixture.AddBlock();
    auto *sample = fixture.AddBlock();
    auto *exit = fixture.AddBlock();
    entry->AddBranch(middle);
    entry->AddBranch(exit);
    middle->AddBranch(before_sample);
    before_sample->AddBranch(sample);
    sample->AddBranch(exit);
    if (guard == Guard::Bypass) exit->AddBranch(sample);
    const auto mask = fixture.Emit(ValueOpcode::ReadFirstLane,
        {fixture.Emit(ValueOpcode::GetAttribute, {Value(0u), Value(0u)}), Value(true)});
    const auto nonzero = fixture.Emit(
        ValueOpcode::INotEqual32,
        {Value(0u), guard == Guard::Unrelated ? fixture.UserData(2) : mask});
    fixture.program.block_info[0].condition =
        fixture.Emit(ValueOpcode::LogicalNot, {nonzero});
    fixture.program.block_info[0].terminator = {
        .kind = CFG::TerminatorKind::ConditionalBranch,
        .true_block = guard == Guard::Zero ? 1u : 4u,
        .false_block = guard == Guard::Zero ? 4u : 1u};
    for (uint32_t block = 1; block < 4; ++block) {
      fixture.program.block_info[block].terminator = {
          .kind = CFG::TerminatorKind::Branch, .true_block = block + 1u};
    }
    fixture.program.block_info[4].terminator = {
        .kind = guard == Guard::Bypass ? CFG::TerminatorKind::Branch
                                      : CFG::TerminatorKind::Return,
        .true_block = 3u};
    const auto srt = fixture.Address(fixture.UserData(0), fixture.UserData(1));
    std::array<Value, 2> pointer;
    for (uint32_t word = 0; word < pointer.size(); ++word) {
      MemoryInfo memory;
      memory.kind = ResourceKind::ScalarAddress;
      memory.offset = word * 4u;
      pointer[word] = fixture.Emit(
          ValueOpcode::LoadAddressU32, {srt, Value(0u), Value(0u), Value(true)},
          fixture.AddMemory(memory, 0x20));
    }
    fixture.block = sample;
    const auto key = fixture.Emit(ValueOpcode::FindILsb32, {mask});
    const auto offset = fixture.Emit(ValueOpcode::IAdd32,
        {fixture.Emit(ValueOpcode::ShiftLeftLogical32, {key, Value(5u)}),
         Value(344u)});
    std::array<Value, 8> words;
    for (uint32_t group = 0; group < 2u; ++group) {
      // Separate equivalent pointer handles mirror the two scalar x4 loads.
      const auto table = fixture.Address(pointer[0], pointer[1]);
      const auto group_offset = group == 0u ? offset : fixture.Emit(
          ValueOpcode::IAdd32, {offset, Value(16u)});
      for (uint32_t word = 0; word < 4u; ++word) {
        MemoryInfo memory;
        memory.kind = ResourceKind::ScalarAddress;
        memory.offset = word * 4u;
        words[group * 4u + word] = fixture.Emit(
            ValueOpcode::LoadAddressU32,
            {table, group_offset, Value(0u), Value(true)},
            fixture.AddMemory(memory, 0x100 + group * 8u));
      }
    }
    const auto image = fixture.Image(words, 0x128);
    const auto sampler = fixture.Sampler({Value(0u), Value(0u), Value(0u), Value(0u)});
    MemoryInfo memory;
    memory.kind = ResourceKind::Image;
    memory.image_dimension = Decoder::ImageDimension::Dim2D;
    fixture.Emit(ValueOpcode::ImageSampleRaw, {image, sampler, fixture.ImageAddress()},
                 fixture.AddMemory(memory, 0x128));
    fixture.PlanAndTrack();
    const auto source = fixture.program.info.images[0].source;
    const auto &indirect = fixture.program.descriptor_sources[source].indirect_descriptor;
    Check(indirect && !indirect->selector.has_value() &&
              indirect->table_offset == 344u &&
              indirect->key_count.Resolve().IsImmediate() &&
              indirect->key_count.Resolve().U32() == 32u &&
              fixture.program.descriptor_sources[indirect->table_source].dword_count == 2u,
          "guarded direct image table lost its pointer or proven selector range");
    return ExtractResourcePlan(fixture.program);
  };

  auto plan = make_plan(Guard::Nonzero);
  for (const auto guard : {Guard::Zero, Guard::Unrelated, Guard::Bypass}) {
    CheckFatal([&] { make_plan(guard); }, "not a valid runtime value",
               "direct table accepted a selector without a dominating nonzero guard");
  }
  LinearTestMemory memory;
  constexpr uint64_t table = 0x1800u + 344u;
  memory.words[0] = 0x1800u;
  const auto fill_table = [](LinearTestMemory &memory, uint64_t base) {
    for (uint32_t key = 0; key < 32u; ++key) {
      const auto word = (base - memory.base) / 4u + key * 8u;
      memory.words[word] = 0x100u + key;
      memory.words[word + 1u] = static_cast<uint32_t>(
          Libs::Graphics::Prospero::BufferFormat::k32_32_32_32Float) << 20u;
      memory.words[word + 3u] = Libs::Graphics::DstSel(4, 5, 6, 7) |
          (static_cast<uint32_t>(Libs::Graphics::Prospero::ImageType::kColor2D) << 28u);
    }
  };
  fill_table(memory, table);
  std::array<uint32_t, 2> user_data{0x1000u, 0u};
  SrtRuntime runtime{.user_data = user_data, .read_memory = ReadLinearTestMemory,
                     .userdata = &memory,
                     .read_specialization_memory = ReadLinearTestMemory};
  ResourceSnapshot snapshot;
  ResourceSpecialization specialization;
  Check(MaterializeResources(plan, runtime, snapshot, specialization) &&
            snapshot.images.size() == 32u && specialization.images.size() == 32u &&
            snapshot.flattened_srt[specialization.images[0].indirect_mapping_offset] == 32u &&
            memory.reads == 34u && memory.descriptor_reads == 32u,
        "direct table did not retain all 32 reachable descriptors");
  const auto captured_word = (table - memory.base) / 4u + 16u * 8u;
  const auto original_descriptor = snapshot.images[16].dwords;
  const std::array<uint32_t, 8> captured_invalid{
      0x101f0000u, 0xcb500000u, 0x001fc01fu, 0xd0970facu,
      0x86000000u, 0x00500003u, 0x00000400u, 0x00005204u};
  std::copy(captured_invalid.begin(), captured_invalid.end(),
             memory.words.begin() + captured_word);
  Check(MaterializeResources(plan, runtime, snapshot, specialization) &&
            snapshot.images.size() == 32u &&
            snapshot.flattened_srt[specialization.images[0].indirect_mapping_offset] == 32u &&
            std::ranges::all_of(snapshot.images[16].dwords,
                                [](uint32_t word) { return word == 0u; }),
        "captured non-descriptor record became a host image or lost its key mapping");
  std::copy(original_descriptor.begin(), original_descriptor.end(),
             memory.words.begin() + captured_word);
  memory.words[(table - memory.base) / 4u + 31u * 8u] = 0x987u;
  Check(MaterializeResources(plan, runtime, snapshot, specialization) &&
            snapshot.images[31].dwords[0] == 0x987u,
        "direct table refresh reused stale descriptor contents");
  memory.fail_address = table + 31u * 32u + 28u;
  Check(!MaterializeResources(plan, runtime, snapshot, specialization),
        "direct table accepted an unreadable final descriptor word");

  LinearTestMemory wrapping;
  wrapping.base = 0u;
  wrapping.words[0x1000u / 4u] = 0xffffff00u;
  wrapping.words[0x1000u / 4u + 1u] = 0xffffu;
  wrapping.watched_address = 88u;
  fill_table(wrapping, 88u);
  runtime.userdata = &wrapping;
  Check(!MaterializeResources(plan, runtime, snapshot, specialization) &&
            wrapping.watched_reads == 0u,
        "direct table wrapped its descriptor address at the 48-bit boundary");

  LinearTestMemory endpoint;
  endpoint.base = (uint64_t{1} << 48u) - 0x1000u;
  const auto crossing = (uint64_t{1} << 48u) - 16u;
  endpoint.words[0] = static_cast<uint32_t>(crossing - 344u);
  endpoint.words[1] = static_cast<uint32_t>((crossing - 344u) >> 32u);
  fill_table(endpoint, crossing);
  endpoint.watched_address = crossing;
  user_data = {static_cast<uint32_t>(endpoint.base),
               static_cast<uint32_t>(endpoint.base >> 32u)};
  runtime.userdata = &endpoint;
  Check(!MaterializeResources(plan, runtime, snapshot, specialization) &&
            endpoint.watched_reads == 0u,
        "batched descriptor read crossed the 48-bit endpoint");
}

// KYTY_TABLE_KEY_BOUNDS (upstream dfcf1c0b0, 20bb268a4, a3ac6d0d3): an address-table image key
// bounded by truncated clamped float arithmetic, a signed clamp, or an inclusive guard enumerates
// keys 0..maximum.
void TestTableKeyBounds() {
  namespace CFG = Libs::Graphics::ShaderRecompiler::CFG;
  namespace SR = Libs::Graphics::ShaderRecompiler;
  enum class Variant { Float, Clamp, Guard, Unbounded };
  // The key_count the plan proves, 0 when tracking rejects the key.
  const auto plan = [](Variant variant, bool enabled) -> uint32_t {
    const auto saved = SR::GetCodegenOptions();
    auto options = saved;
    options.table_key_bounds = enabled;
    SR::SetCodegenOptions(options);
    uint32_t count = 0;
    try {
      Fixture fixture(ShaderType::Pixel);
      auto *entry = fixture.block;
      auto *sample = fixture.AddBlock();
      auto *exit = fixture.AddBlock();
      entry->AddBranch(sample);
      entry->AddBranch(exit);
      sample->AddBranch(exit);
      const auto lane = fixture.Emit(ValueOpcode::GetAttribute, {Value(0u), Value(0u)});
      Value key;
      switch (variant) {
        case Variant::Float: {
          const auto unit = fixture.Emit(ValueOpcode::FPSaturate32,
              {fixture.Emit(ValueOpcode::BitCastF32U32, {lane})});
          const auto scaled = fixture.Emit(ValueOpcode::FPMad32,
              {unit, Value::F32(15.0f),
               Value::F32(0.0f)});
          key = fixture.Emit(ValueOpcode::ReadFirstLane,
              {fixture.Emit(ValueOpcode::ConvertS32F32, {scaled}), Value(true)});
          break;
        }
        case Variant::Clamp:
          key = fixture.Emit(ValueOpcode::SMin32,
              {fixture.Emit(ValueOpcode::ReadFirstLane, {lane, Value(true)}), Value(7u)});
          break;
        case Variant::Guard:
        case Variant::Unbounded:
          key = fixture.Emit(ValueOpcode::ReadFirstLane, {lane, Value(true)});
          break;
      }
      fixture.program.block_info[0].condition =
          variant == Variant::Guard ? fixture.Emit(ValueOpcode::ULessThanEqual32, {key, Value(9u)})
                                    : fixture.Emit(ValueOpcode::INotEqual32,
                                                   {fixture.UserData(2), Value(0u)});
      fixture.program.block_info[0].terminator = {
          .kind = CFG::TerminatorKind::ConditionalBranch, .true_block = 1u, .false_block = 2u};
      fixture.program.block_info[1].terminator = {.kind = CFG::TerminatorKind::Branch,
                                                  .true_block = 2u};
      fixture.program.block_info[2].terminator = {.kind = CFG::TerminatorKind::Return};
      const auto srt = fixture.Address(fixture.UserData(0), fixture.UserData(1));
      std::array<Value, 2> pointer;
      for (uint32_t word = 0; word < pointer.size(); ++word) {
        MemoryInfo memory;
        memory.kind = ResourceKind::ScalarAddress;
        memory.offset = word * 4u;
        pointer[word] = fixture.Emit(ValueOpcode::LoadAddressU32,
                                     {srt, Value(0u), Value(0u), Value(true)},
                                     fixture.AddMemory(memory, 0x20));
      }
      fixture.block = sample;
      const auto offset = fixture.Emit(ValueOpcode::IAdd32,
          {fixture.Emit(ValueOpcode::ShiftLeftLogical32, {key, Value(5u)}), Value(64u)});
      std::array<Value, 8> words;
      const auto table = fixture.Address(pointer[0], pointer[1]);
      for (uint32_t group = 0; group < 2u; ++group) {
        const auto group_offset =
            group == 0u ? offset : fixture.Emit(ValueOpcode::IAdd32, {offset, Value(16u)});
        for (uint32_t word = 0; word < 4u; ++word) {
          MemoryInfo memory;
          memory.kind = ResourceKind::ScalarAddress;
          memory.offset = word * 4u;
          words[group * 4u + word] = fixture.Emit(ValueOpcode::LoadAddressU32,
                                                  {table, group_offset, Value(0u), Value(true)},
                                                  fixture.AddMemory(memory, 0x100 + group * 8u));
        }
      }
      const auto image = fixture.Image(words, 0x128);
      const auto sampler = fixture.Sampler({Value(0u), Value(0u), Value(0u), Value(0u)});
      MemoryInfo memory;
      memory.kind = ResourceKind::Image;
      memory.image_dimension = Decoder::ImageDimension::Dim2D;
      fixture.Emit(ValueOpcode::ImageSampleRaw, {image, sampler, fixture.ImageAddress()},
                   fixture.AddMemory(memory, 0x128));
      fixture.PlanAndTrack();
      if (fixture.program.resource_tracking_complete && fixture.program.info.images.size() == 1u) {
        const auto source = fixture.program.info.images[0].source;
        const auto &indirect = fixture.program.descriptor_sources[source].indirect_descriptor;
        if (indirect && !indirect->bindless && indirect->table_offset == 64u &&
            indirect->key_count.Resolve().IsImmediate()) {
          count = indirect->key_count.Resolve().U32();
        }
      }
    } catch (const std::runtime_error &) {
      count = 0;
    }
    SR::SetCodegenOptions(saved);
    return count;
  };
  Check(plan(Variant::Float, true) == 16u,
        "a key truncated from saturate * 15 did not enumerate 16 keys");
  Check(plan(Variant::Clamp, true) == 8u, "a key clamped by SMin32(key, 7) did not enumerate 8 keys");
  Check(plan(Variant::Guard, true) == 10u,
        "a key guarded by key <= 9 did not enumerate 10 keys");
  Check(plan(Variant::Unbounded, true) == 0u, "an unbounded key was enumerated");
  for (const auto variant : {Variant::Float, Variant::Clamp, Variant::Guard}) {
    Check(plan(variant, false) == 0u, "KYTY_TABLE_KEY_BOUNDS off still bounded a table key");
  }
}

void TestBoundedComputeImageLoop() {
  namespace CFG = Libs::Graphics::ShaderRecompiler::CFG;
  enum class Variant {
    Bounded, WrongGuard, EntryBypass, ExitBypass, GuardBlock, WrongStep
  };
  const auto make_plan = [](Variant variant) {
    Fixture fixture;
    auto *entry = fixture.block;
    auto *header = fixture.AddBlock();
    auto *body = fixture.AddBlock();
    auto *latch = fixture.AddBlock();
    auto *exit = fixture.AddBlock();
    entry->AddBranch(header);
    header->AddBranch(exit);
    header->AddBranch(body);
    body->AddBranch(latch);
    latch->AddBranch(header);
    if (variant == Variant::EntryBypass) entry->AddBranch(body);
    if (variant == Variant::ExitBypass) exit->AddBranch(body);
    fixture.program.block_info[0].terminator = {
        .kind = variant == Variant::EntryBypass ? CFG::TerminatorKind::ConditionalBranch
                                               : CFG::TerminatorKind::Branch,
        .true_block = 1u, .false_block = 2u};
    fixture.program.block_info[1].terminator = {
        .kind = CFG::TerminatorKind::ConditionalBranch,
        .true_block = 4u, .false_block = 2u};
    fixture.program.block_info[2].terminator = {
        .kind = CFG::TerminatorKind::Branch, .true_block = 3u};
    fixture.program.block_info[3].terminator = {
        .kind = CFG::TerminatorKind::Branch, .true_block = 1u};
    fixture.program.block_info[4].terminator = {
        .kind = variant == Variant::ExitBypass ? CFG::TerminatorKind::Branch
                                              : CFG::TerminatorKind::Return,
        .true_block = 2u};

    auto &phi = header->AppendNewInst(ValueOpcode::Phi, {},
                                      static_cast<uint64_t>(Type::U32));
    const auto key = Value(&phi);
    const auto count = fixture.UserData(2);
    const auto in_range = fixture.Emit(ValueOpcode::SLessThan32,
                                       {variant == Variant::WrongGuard
                                            ? Value(0u) : key,
                                        count}, 0, header);
    const auto allowed = fixture.Emit(ValueOpcode::LogicalAnd,
                                      {in_range, Value(true)}, 0, header);
    fixture.program.block_info[1].condition =
        fixture.Emit(ValueOpcode::LogicalNot, {allowed}, 0, header);
    const auto step = fixture.Emit(ValueOpcode::IAdd32,
                                   {key, Value(variant == Variant::WrongStep ? 2u : 1u)},
                                   0, latch);
    phi.AddPhiOperand(entry, Value(0u));
    phi.AddPhiOperand(latch, step);

    fixture.block = variant == Variant::GuardBlock ? header : body;
    const auto table = fixture.Address(fixture.UserData(0), fixture.UserData(1));
    const auto offset = fixture.Emit(ValueOpcode::IAdd32,
        {fixture.Emit(ValueOpcode::ShiftLeftLogical32, {key, Value(5u)}),
         Value(0x6b0u)});
    std::array<Value, 8> words;
    for (uint32_t word = 0; word < words.size(); ++word) {
      MemoryInfo memory;
      memory.kind = ResourceKind::ScalarAddress;
      memory.offset = word * sizeof(uint32_t);
      words[word] = fixture.Emit(
          ValueOpcode::LoadAddressU32,
          {table, offset, Value(0u), Value(true)},
          fixture.AddMemory(memory, 0x29c));
    }
    const auto image = fixture.Image(words, 0x29c);
    const auto sampler = fixture.Sampler({Value(0u), Value(0u), Value(0u), Value(0u)});
    MemoryInfo sample;
    sample.kind = ResourceKind::Image;
    sample.image_dimension = Decoder::ImageDimension::Dim2D;
    fixture.Emit(ValueOpcode::ImageSampleRaw,
                 {image, sampler, fixture.ImageAddress()},
                 fixture.AddMemory(sample, 0x29c));
    fixture.PlanAndTrack();
    const auto source = fixture.program.info.images[0].source;
    const auto &indirect = fixture.program.descriptor_sources[source].indirect_descriptor;
    Check(indirect && !indirect->selector.has_value() &&
              indirect->table_offset == 0x6b0u &&
              indirect->key_count.Resolve() == count.Resolve(),
          "bounded compute loop lost its runtime image count");
    return ExtractResourcePlan(fixture.program);
  };

  auto plan = make_plan(Variant::Bounded);
  CheckFatal([&] { make_plan(Variant::WrongGuard); },
             "not a valid runtime value",
             "compute image loop accepted an unrelated guard");
  CheckFatal([&] { make_plan(Variant::EntryBypass); },
             "not a valid runtime value",
             "compute image loop accepted an entry bypass");
  CheckFatal([&] { make_plan(Variant::ExitBypass); },
             "not a valid runtime value",
             "compute image loop accepted an exit bypass");
  CheckFatal([&] { make_plan(Variant::GuardBlock); },
             "not a valid runtime value",
             "compute image loop accepted a descriptor read before the guard");
  CheckFatal([&] { make_plan(Variant::WrongStep); },
             "not a valid runtime value",
             "compute image loop accepted a two-step induction");

  LinearTestMemory memory;
  const auto table = 0x1800u + 0x6b0u;
  for (uint32_t key = 0; key < 3u; ++key) {
    const auto word = (table - memory.base) / 4u + key * 8u;
    memory.words[word] = 0x100u + key;
    memory.words[word + 1u] = static_cast<uint32_t>(
        Libs::Graphics::Prospero::BufferFormat::k32_32_32_32Float) << 20u;
    memory.words[word + 3u] = Libs::Graphics::DstSel(4, 5, 6, 7) |
        (static_cast<uint32_t>(Libs::Graphics::Prospero::ImageType::kColor2D) << 28u);
  }
  std::array<uint32_t, 3> user_data{0x1800u, 0u, 2u};
  SrtRuntime runtime{.user_data = user_data,
                     .read_memory = ReadLinearTestMemory,
                     .userdata = &memory,
                     .read_specialization_memory = ReadLinearTestMemory};
  ResourceSnapshot snapshot;
  ResourceSpecialization specialization;
  for (const uint32_t count : {2u, 3u, 2u}) {
    user_data[2] = count;
    Check(MaterializeResources(plan, runtime, snapshot, specialization) &&
              snapshot.images.size() == count &&
              specialization.images.size() == count &&
              snapshot.flattened_srt[
                  specialization.images[0].indirect_mapping_offset] == count &&
              snapshot.images.back().dwords[0] == 0x100u + count - 1u,
          "compute image table did not refresh for a changed loop bound");
  }
  for (const uint32_t count : {0u, UINT32_MAX}) {
    user_data[2] = count;
    Check(MaterializeResources(plan, runtime, snapshot, specialization) &&
              snapshot.images.size() == 1u &&
              specialization.images.size() == 1u &&
              std::ranges::all_of(snapshot.images[0].dwords,
                                  [](uint32_t word) { return word == 0u; }) &&
              specialization.images[0].indirect_root ==
                  ImageResource::NoIndirectImage &&
              specialization.images[0].indirect_search_iterations == 0u,
          "empty compute loop bound retained unreachable image candidates");
  }
  user_data[2] = 65537u;
  Check(!MaterializeResources(plan, runtime, snapshot, specialization),
        "oversized compute loop bound was accepted for image enumeration");
}

void TestUniformizedMaterialImageKeys() {
  namespace CFG = Libs::Graphics::ShaderRecompiler::CFG;
  const auto make_plan = [](bool wrong_update, bool wrong_equality) {
    Fixture fixture;
    auto *entry = fixture.block;
    auto *header = fixture.AddBlock();
    auto *inactive = fixture.AddBlock();
    auto *sentinel = fixture.AddBlock();
    auto *bit = fixture.AddBlock();
    auto *merge = fixture.AddBlock();
    auto *choose = fixture.AddBlock();
    auto *sample = fixture.AddBlock();
    auto *done = fixture.AddBlock();
    entry->AddBranch(header);
    header->AddBranch(inactive);
    inactive->AddBranch(merge);
    inactive->AddBranch(sentinel);
    sentinel->AddBranch(merge);
    sentinel->AddBranch(bit);
    bit->AddBranch(header);
    bit->AddBranch(merge);
    merge->AddBranch(choose);
    choose->AddBranch(sample);
    choose->AddBranch(done);
    sample->AddBranch(done);
    fixture.program.block_info[0].terminator = {
        .kind = CFG::TerminatorKind::Branch, .true_block = 1u};
    fixture.program.block_info[1].terminator = {
        .kind = CFG::TerminatorKind::Branch, .true_block = 2u};
    const auto active_on_entry = fixture.Emit(
        ValueOpcode::INotEqual32, {fixture.UserData(5u), Value(0u)}, 0, entry);
    auto &active_phi = header->AppendNewInst(
        ValueOpcode::Phi, {}, static_cast<uint64_t>(Type::U1));
    auto &mask_phi = header->AppendNewInst(
        ValueOpcode::Phi, {}, static_cast<uint64_t>(Type::U32));
    const auto mask = Value(&mask_phi);
    const auto active = Value(&active_phi);
    fixture.program.block_info[2].condition = fixture.Emit(
        ValueOpcode::LogicalNot, {active}, 0, inactive);
    fixture.program.block_info[2].terminator = {
        .kind = CFG::TerminatorKind::ConditionalBranch,
        .true_block = 5u, .false_block = 3u};
    const auto nonzero = fixture.Emit(
        ValueOpcode::INotEqual32, {Value(0u), mask}, 0, sentinel);
    const auto bit_guard = fixture.Emit(
        ValueOpcode::LogicalAnd, {active, nonzero}, 0, sentinel);
    fixture.program.block_info[3].condition = fixture.Emit(
        ValueOpcode::LogicalNot, {bit_guard}, 0, sentinel);
    fixture.program.block_info[3].terminator = {
        .kind = CFG::TerminatorKind::ConditionalBranch,
        .true_block = 5u, .false_block = 4u};
    const auto first = fixture.Emit(ValueOpcode::FindILsb32, {mask}, 0, bit);
    const auto position = fixture.Emit(
        ValueOpcode::BitwiseAnd32, {first, Value(31u)}, 0, bit);
    const auto one_bit = fixture.Emit(
        ValueOpcode::ShiftLeftLogical32, {Value(1u), position}, 0, bit);
    const auto cleared = fixture.Emit(
        wrong_update ? ValueOpcode::BitwiseOr32 : ValueOpcode::BitwiseXor32,
        {mask, one_bit}, 0, bit);
    const auto continuation = fixture.Emit(
        ValueOpcode::LogicalAnd, {bit_guard, active_on_entry}, 0, bit);
    fixture.program.block_info[4].condition = continuation;
    fixture.program.block_info[4].terminator = {
        .kind = CFG::TerminatorKind::ConditionalBranch,
        .true_block = 1u, .false_block = 5u};
    active_phi.AddPhiOperand(entry, active_on_entry);
    active_phi.AddPhiOperand(bit, continuation);
    mask_phi.AddPhiOperand(entry, fixture.UserData(4u));
    mask_phi.AddPhiOperand(bit, cleared);
    const auto arbitrary = fixture.UserData(6u);
    const auto sentinel_index = fixture.Emit(
        ValueOpcode::SelectU32, {active, Value(32u), arbitrary}, 0, sentinel);
    const auto bit_index = fixture.Emit(
        ValueOpcode::SelectU32, {bit_guard, first, sentinel_index}, 0, bit);
    auto &index_phi = merge->AppendNewInst(
        ValueOpcode::Phi, {}, static_cast<uint64_t>(Type::U32));
    index_phi.AddPhiOperand(inactive, arbitrary);
    index_phi.AddPhiOperand(sentinel, sentinel_index);
    index_phi.AddPhiOperand(bit, bit_index);
    const auto index = Value(&index_phi);
    const auto below = fixture.Emit(
        ValueOpcode::SGreaterThan32, {Value(32u), index}, 0, merge);
    const auto material_guard = fixture.Emit(
        ValueOpcode::LogicalAnd, {active_on_entry, below}, 0, merge);
    fixture.program.block_info[5].terminator = {
        .kind = CFG::TerminatorKind::Branch, .true_block = 6u};
    const auto scaled = fixture.Emit(
        ValueOpcode::ShiftLeftLogical32, {index, Value(4u)}, 0, choose);
    const auto selected_scale = fixture.Emit(
        ValueOpcode::SelectU32, {material_guard, scaled, Value(0u)}, 0, choose);
    const auto times_eight = fixture.Emit(
        ValueOpcode::ShiftLeftLogical32, {selected_scale, Value(3u)}, 0, choose);
    const auto times_nine = fixture.Emit(
        ValueOpcode::IAdd32, {times_eight, selected_scale}, 0, choose);
    const auto material_offset = fixture.Emit(
        ValueOpcode::SelectU32,
        {material_guard,
         fixture.Emit(ValueOpcode::IAdd32,
                      {times_nine, Value(0xc00u)}, 0, choose),
         times_nine}, 0, choose);
    const auto base = fixture.Address(fixture.UserData(0u), fixture.UserData(1u));
    MemoryInfo material_memory;
    material_memory.kind = ResourceKind::Global;
    const auto loaded = fixture.Emit(
        ValueOpcode::LoadAddressU32,
        {base, material_offset, Value(0u), material_guard},
        fixture.AddMemory(material_memory, 0x1a88u), choose);
    const auto local = fixture.Emit(
        ValueOpcode::SelectU32, {material_guard, loaded, arbitrary}, 0, choose);
    const auto key = fixture.Emit(
        ValueOpcode::ReadLane, {local, Value(0u)}, 0, choose);
    const auto compared = fixture.Emit(
        ValueOpcode::IEqual32,
        {key, wrong_equality ? arbitrary : local}, 0, choose);
    const auto sample_guard = fixture.Emit(
        ValueOpcode::LogicalAnd, {material_guard, compared}, 0, choose);
    fixture.program.block_info[6].condition = fixture.Emit(
        ValueOpcode::LogicalNot, {sample_guard}, 0, choose);
    fixture.program.block_info[6].terminator = {
        .kind = CFG::TerminatorKind::ConditionalBranch,
        .true_block = 8u, .false_block = 7u};
    const auto table_offset = fixture.Emit(
        ValueOpcode::IAdd32,
        {fixture.Emit(ValueOpcode::ShiftLeftLogical32,
                      {key, Value(5u)}, 0, sample), Value(0x20e0u)}, 0, sample);
    std::array<Value, 8> words;
    for (uint32_t word = 0; word < words.size(); ++word) {
      MemoryInfo memory;
      memory.kind = ResourceKind::ScalarAddress;
      memory.offset = word * 4u;
      words[word] = fixture.Emit(
          ValueOpcode::LoadAddressU32,
          {base, table_offset, Value(0u), Value(true)},
          fixture.AddMemory(memory, 0x1accu), sample);
    }
    const auto image = fixture.Emit(
        ValueOpcode::GetImageResource,
        {words[0], words[1], words[2], words[3],
         words[4], words[5], words[6], words[7]}, 0, sample);
    const auto sampler = fixture.Emit(
        ValueOpcode::GetSamplerResource,
        {Value(0u), Value(0u), Value(0u), Value(0u)}, 0, sample);
    const auto address = fixture.Emit(
        ValueOpcode::MakeImageAddress,
        {Value(0u), Value(0u), Value(0u), Value(0u), Value(0u), Value(0u),
         Value(0u), Value(0u), Value(0u), Value(0u), Value(0u), Value(0u),
         Value(0u)}, 0, sample);
    MemoryInfo image_memory;
    image_memory.kind = ResourceKind::Image;
    image_memory.image_dimension = Decoder::ImageDimension::Dim2D;
    fixture.Emit(ValueOpcode::ImageSampleRaw, {image, sampler, address},
                 fixture.AddMemory(image_memory, 0x1aecu), sample);
    fixture.program.block_info[7].terminator = {
        .kind = CFG::TerminatorKind::Branch, .true_block = 8u};
    fixture.program.block_info[8].terminator.kind = CFG::TerminatorKind::Return;
    const auto output = fixture.Emit(
        ValueOpcode::GetBufferResource,
        {fixture.UserData(8u), fixture.UserData(9u),
         fixture.UserData(10u), fixture.UserData(11u)}, 0, done);
    MemoryInfo output_memory;
    output_memory.kind = ResourceKind::Buffer;
    fixture.Emit(ValueOpcode::StoreBufferU32,
                 {output, Value(0u), Value(0u), Value(0u),
                  Value(1u), Value(true)},
                 fixture.AddMemory(output_memory, 0x1b00u), done);
    fixture.PlanAndTrack();
    const auto source = fixture.program.info.images[0].source;
    const auto &indirect = fixture.program.descriptor_sources[source].indirect_descriptor;
    Check(indirect && indirect->selector && indirect->selector->stride == 0x90u &&
              indirect->selector->offset == 0xc00u &&
              indirect->table_offset == 0x20e0u &&
              !indirect->selector_mask.IsEmpty() &&
              indirect->key_count.Resolve().IsImmediate() &&
              indirect->key_count.Resolve().U32() == 32u,
          "uniformized image key lost its finite material range");
    return ExtractResourcePlan(fixture.program);
  };
  auto plan = make_plan(false, false);
  Check(plan.requires_specialization_memory &&
            plan.descriptor_sources[plan.info.images[0].source]
                .indirect_descriptor->selector_mask.Resolve().TryInstruction() != nullptr,
        "uniformized image mask did not survive extraction");
  LinearTestMemory memory;
  memory.words.resize(0x23000u / 4u);
  constexpr uint64_t base = 0x1000u;
  constexpr uint64_t first_material = base + 0xc00u + 2u * 0x90u;
  constexpr uint64_t second_material = base + 0xc00u + 29u * 0x90u;
  constexpr uint64_t first_table = base + 0x20e0u + 7u * 32u;
  constexpr uint64_t second_table = base + 0x20e0u + 4096u * 32u;
  memory.words[(first_material - base) / 4u] = 7u;
  memory.words[(second_material - base) / 4u] = 4096u;
  const auto set_descriptor = [&](uint64_t address, uint32_t color) {
    const auto word = (address - base) / 4u;
    memory.words[word] = color;
    memory.words[word + 1u] = static_cast<uint32_t>(
        Libs::Graphics::Prospero::BufferFormat::k32_32_32_32Float) << 20u;
    memory.words[word + 3u] = Libs::Graphics::DstSel(4, 5, 6, 7) |
        (static_cast<uint32_t>(Libs::Graphics::Prospero::ImageType::kColor2D) << 28u);
  };
  set_descriptor(first_table, 0x200u);
  set_descriptor(second_table, 0x400u);
  std::array<uint32_t, 12> user_data{};
  user_data[0] = base;
  user_data[4] = (1u << 2u) | (1u << 29u);
  user_data[5] = 1u;
  user_data[8] = 0x400000u;
  user_data[9] = 16u << 16u;
  user_data[10] = 1u;
  memory.fail_address = base + 0xc00u + 3u * 0x90u;
  const SrtRuntime runtime{
      .user_data = user_data, .read_memory = ReadLinearTestMemory,
      .userdata = &memory,
      .read_specialization_memory = ReadLinearTestMemory};
  ResourceSnapshot snapshot;
  ResourceSpecialization specialization;
  Check(MaterializeResources(plan, runtime, snapshot, specialization) &&
            snapshot.images.size() == 2u &&
            memory.reads == 4u && memory.descriptor_reads == 2u &&
            snapshot.flattened_srt[
                specialization.images[0].indirect_mapping_offset] == 2u &&
            snapshot.flattened_srt[
                specialization.images[0].indirect_mapping_offset + 1u] == 7u &&
            snapshot.flattened_srt[
                specialization.images[0].indirect_mapping_offset + 3u] == 4096u,
        "material mask did not limit sparse descriptor reads");
  user_data[8] = first_material;
  Check(!MaterializeResources(plan, runtime, snapshot, specialization),
        "written buffer alias with a material key was accepted");
  user_data[8] = first_table;
  Check(!MaterializeResources(plan, runtime, snapshot, specialization),
        "written buffer alias with an image record was accepted");
  CheckFatal([&] { make_plan(true, false); }, "not a valid runtime value",
             "non-clearing material mask was accepted");
  CheckFatal([&] { make_plan(false, true); }, "not a valid runtime value",
             "unrelated ReadLane key was accepted");
}

// KYTY_SELECTOR_* switches for one test scope.
struct SelectorKeysScope {
  Libs::Graphics::ShaderRecompiler::CodegenOptions saved =
      Libs::Graphics::ShaderRecompiler::GetCodegenOptions();
  explicit SelectorKeysScope(uint8_t bits) {
    auto options = saved;
    options.selector_keys = bits;
    Libs::Graphics::ShaderRecompiler::SetCodegenOptions(options);
  }
  ~SelectorKeysScope() { Libs::Graphics::ShaderRecompiler::SetCodegenOptions(saved); }
};

void FillTestImageDescriptor(LinearTestMemory &memory, uint64_t address, uint32_t tag) {
  const auto word = (address - memory.base) / 4u;
  memory.words[word] = tag;
  memory.words[word + 1u] = static_cast<uint32_t>(
      Libs::Graphics::Prospero::BufferFormat::k32_32_32_32Float) << 20u;
  memory.words[word + 3u] = Libs::Graphics::DstSel(4, 5, 6, 7) |
      (static_cast<uint32_t>(Libs::Graphics::Prospero::ImageType::kColor2D) << 28u);
}

// The keys of a materialized indirect image mapping (one key: no mapping, the image itself).
std::vector<uint32_t> MappedKeys(const ResourceSnapshot &snapshot,
                                 const ResourceSpecialization &specialization) {
  std::vector<uint32_t> keys;
  const auto &root = specialization.images[0];
  if (root.indirect_root == ImageResource::NoIndirectImage) return keys;
  const auto count = snapshot.flattened_srt[root.indirect_mapping_offset];
  for (uint32_t entry = 0; entry < count; ++entry)
    keys.push_back(snapshot.flattened_srt[root.indirect_mapping_offset + 1u + entry * 2u]);
  return keys;
}

// KYTY_SELECTOR_BITSCAN / _EXCLUDED / _MASK_RANKS (upstream f297c0bfe, 99f4eba22): a material
// record selected by FindILsb of a nonzero scalar mask load reads records 0..31 (or only the ranks
// the mask buffer's words set), and a key a guard rules out is left out.
void TestSelectorBitscanKeys() {
  namespace CFG = Libs::Graphics::ShaderRecompiler::CFG;
  namespace SR = Libs::Graphics::ShaderRecompiler;
  const auto make_plan = [](int bits, bool guard_nonzero = true) {
    SelectorKeysScope scope(static_cast<uint8_t>(bits));
    Fixture fixture(ShaderType::Pixel);
    auto *entry = fixture.block;
    auto *select = fixture.AddBlock();
    auto *sample = fixture.AddBlock();
    auto *exit = fixture.AddBlock();
    entry->AddBranch(select);
    entry->AddBranch(exit);
    select->AddBranch(sample);
    select->AddBranch(exit);
    sample->AddBranch(exit);
    const auto material = fixture.Buffer({fixture.UserData(0), fixture.UserData(1),
                                          fixture.UserData(2), fixture.UserData(3)});
    const auto heap = fixture.Buffer({fixture.UserData(4), fixture.UserData(5),
                                      fixture.UserData(6), fixture.UserData(7)});
    const auto masks = fixture.Buffer({fixture.UserData(8), fixture.UserData(9),
                                       fixture.UserData(10), fixture.UserData(11)});
    MemoryInfo scalar;
    scalar.kind = ResourceKind::ScalarBuffer;
    // A lane selects the mask word (a dynamic address: the SRT walk does not flatten it).
    const auto word_address = fixture.Emit(ValueOpcode::ShiftLeftLogical32,
        {fixture.Emit(ValueOpcode::ReadFirstLane,
             {fixture.Emit(ValueOpcode::GetAttribute, {Value(0u), Value(0u)}), Value(true)}),
         Value(2u)});
    const auto mask = fixture.Emit(ValueOpcode::ReadConstBuffer, {masks, word_address},
                                   fixture.AddMemory(scalar, 0x10));
    fixture.program.block_info[0].condition = fixture.Emit(
        ValueOpcode::INotEqual32, {mask, guard_nonzero ? Value(0u) : Value(7u)});
    fixture.program.block_info[0].terminator = {
        .kind = CFG::TerminatorKind::ConditionalBranch, .true_block = 1u, .false_block = 3u};
    fixture.block = select;
    const auto index = fixture.Emit(ValueOpcode::FindILsb32, {mask});
    const auto member = fixture.Emit(ValueOpcode::IAdd32,
        {fixture.Emit(ValueOpcode::ShiftLeftLogical32, {index, Value(4u)}), Value(4u)});
    const auto key = fixture.Emit(ValueOpcode::ReadConstBuffer, {material, member},
                                  fixture.AddMemory(scalar, 0x20));
    fixture.program.block_info[1].condition =
        fixture.Emit(ValueOpcode::INotEqual32, {key, Value(5u)});
    fixture.program.block_info[1].terminator = {
        .kind = CFG::TerminatorKind::ConditionalBranch, .true_block = 2u, .false_block = 3u};
    fixture.program.block_info[2].terminator = {.kind = CFG::TerminatorKind::Branch,
                                                .true_block = 3u};
    fixture.program.block_info[3].terminator = {.kind = CFG::TerminatorKind::Return};
    fixture.block = sample;
    const auto heap_offset = fixture.Emit(ValueOpcode::ShiftLeftLogical32, {key, Value(5u)});
    std::array<Value, 8> words;
    for (uint32_t word = 0; word < words.size(); ++word) {
      auto component = scalar;
      component.offset = word * 4u;
      words[word] = fixture.Emit(ValueOpcode::ReadConstBuffer, {heap, heap_offset},
                                 fixture.AddMemory(component, 0x30));
    }
    MemoryInfo sample_memory;
    sample_memory.kind = ResourceKind::Image;
    sample_memory.image_dimension = Decoder::ImageDimension::Dim2D;
    fixture.Emit(ValueOpcode::ImageSampleRaw,
                 {fixture.Image(words, 0x40),
                  fixture.Sampler({Value(0u), Value(0u), Value(0u), Value(0u)}, 0x40),
                  fixture.ImageAddress()},
                 fixture.AddMemory(sample_memory, 0x40));
    fixture.PlanAndTrack();
    const auto &indirect = fixture.program.descriptor_sources[
        fixture.program.info.images[0].source].indirect_descriptor;
    Check(indirect && indirect->selector && indirect->selector->stride == 16u &&
              indirect->selector->offset == 4u &&
              indirect->key_count.Resolve().IsImmediate() &&
              indirect->key_count.Resolve().U32() == 32u &&
              indirect->selector->excluded.has_value() ==
                  ((bits & SR::SelectorKeysExcluded) != 0u) &&
              (!indirect->selector->excluded || *indirect->selector->excluded == 5u) &&
              indirect->selector->ranks.has_value() ==
                  ((bits & SR::SelectorKeysMaskRanks) != 0u),
          "bit-scan material selector lost its record bound, excluded key or mask ranks");
    if (indirect->selector->ranks)
      Check(indirect->selector->ranks->stride == 4u && indirect->selector->ranks->offset == 0u,
            "bit-scan mask ranks did not cover every mask word");
    return ExtractResourcePlan(fixture.program);
  };
  CheckFatal([&] { make_plan(0u, true); }, "not a valid runtime value",
             "a bit-scan material selector was planned with the switches off");
  CheckFatal([&] { make_plan(SR::SelectorKeysBitscan, false); }, "not a valid runtime value",
             "a bit scan without a nonzero guard was bounded");
  auto counted = make_plan(SR::SelectorKeysBitscan | SR::SelectorKeysExcluded);
  auto ranked = make_plan(SR::SelectorKeysBitscan | SR::SelectorKeysExcluded |
                          SR::SelectorKeysMaskRanks, true);

  LinearTestMemory memory;
  // Material records (16 bytes, key at +4): 1, 2, 5, 3; T#s at 0x1200 + 32 * key.
  const std::array<uint32_t, 4> record_keys{1u, 2u, 5u, 3u};
  for (uint32_t record = 0; record < record_keys.size(); ++record)
    memory.words[(0x1000u - memory.base) / 4u + record * 4u + 1u] = record_keys[record];
  for (uint32_t key = 0; key < 8u; ++key) FillTestImageDescriptor(memory, 0x1200u + key * 32u, 0x100u + key);
  memory.words[(0x1100u - memory.base) / 4u] = 0b0110u;
  memory.words[(0x1100u - memory.base) / 4u + 1u] = 0b1000u;
  std::array<uint32_t, 12> user_data{0x1000u, 16u << 16u, 4u, 0u, 0x1200u, 0u, 0x400u, 0u,
                                     0x1100u, 0u, 8u, 0u};
  SrtRuntime runtime{.user_data = user_data, .userdata = &memory,
                     .read_specialization_memory = ReadLinearTestMemory};
  ResourceSnapshot snapshot;
  ResourceSpecialization specialization;
  Check(MaterializeResources(counted, runtime, snapshot, specialization) &&
            MappedKeys(snapshot, specialization) == std::vector<uint32_t>{0u, 1u, 2u, 3u},
        "counted bit-scan records (out of bounds read as zero) lost a key or kept the excluded one");
  Check(MaterializeResources(ranked, runtime, snapshot, specialization) &&
            MappedKeys(snapshot, specialization) == std::vector<uint32_t>{2u, 3u},
        "mask ranks read a record no mask word sets or kept the excluded key");
  user_data[10] = 4u; // only the first mask word: ranks 1 and 2 -> keys 2 and (excluded) 5
  Check(MaterializeResources(ranked, runtime, snapshot, specialization) &&
            specialization.images[0].indirect_root == ImageResource::NoIndirectImage &&
            snapshot.images[0].dwords[0] == 0x102u,
        "a single remaining rank did not become the image itself");
}

// KYTY_SELECTOR_BITSET (upstream 49ebbfd62 part, 145578ac0, 914a3bb4b): key = base - the
// V_READFIRSTLANE of a rank built in a descending loop over a light bitmap record's words is a
// reversed range; a rank proven a set bit of a four- or eight-word bitmap reads only set ranks.
void TestSelectorBitsetRange() {
  namespace CFG = Libs::Graphics::ShaderRecompiler::CFG;
  namespace SR = Libs::Graphics::ShaderRecompiler;
  enum class Variant { Valid, WrongStep, MissingNonzero, Bitmap, BitmapAddsBit, Bitmap8,
                       Bitmap8OtherBuffer };
  const auto make_plan = [](Variant variant, bool enabled = true) {
    SelectorKeysScope scope(enabled ? SR::SelectorKeysBitset : 0u);
    Fixture fixture;
    const bool bitmap = variant >= Variant::Bitmap;
    const uint32_t bitmap_words = variant >= Variant::Bitmap8 ? 8u : 4u;
    auto *entry = fixture.block;
    auto *header = fixture.AddBlock();
    auto *guard = fixture.AddBlock();
    auto *body = fixture.AddBlock();
    auto *latch = fixture.AddBlock();
    auto *exit = fixture.AddBlock();
    const auto id = [&](Block *block) {
      return static_cast<uint32_t>(std::ranges::find(fixture.program.blocks, block) -
                                   fixture.program.blocks.begin());
    };
    const auto branch = [&](Block *from, Block *to) {
      from->AddBranch(to);
      fixture.program.block_info[id(from)].terminator = {.kind = CFG::TerminatorKind::Branch,
                                                         .true_block = id(to)};
    };
    const auto choose = [&](Block *from, Block *yes, Block *no, Value condition) {
      from->AddBranch(yes);
      from->AddBranch(no);
      fixture.program.block_info[id(from)].condition = condition;
      fixture.program.block_info[id(from)].terminator = {
          .kind = CFG::TerminatorKind::ConditionalBranch, .true_block = id(yes),
          .false_block = id(no)};
    };
    branch(entry, header);
    branch(body, bitmap ? guard : latch);
    branch(latch, header);
    fixture.program.block_info[id(exit)].terminator = {.kind = CFG::TerminatorKind::Return};
    auto &induction = header->AppendNewInst(ValueOpcode::Phi, {}, uint64_t(Type::U32));
    std::array<Inst *, 8> outer_words{}, remaining_words{};
    if (bitmap)
      for (uint32_t word = 0; word < bitmap_words; ++word)
        outer_words[word] = &header->AppendNewInst(ValueOpcode::Phi, {}, uint64_t(Type::U32));
    const auto bound = fixture.Emit(ValueOpcode::SGreaterThanEqual32,
        {Value(&induction), Value(0u)}, 0, header);
    choose(header, guard, exit, bound);
    Value mask;
    Value load_active(true);
    if (bitmap) {
      fixture.block = entry;
      const auto lane = fixture.Emit(ValueOpcode::LaneId);
      load_active = fixture.Emit(ValueOpcode::ULessThan32, {lane, Value(32u)});
      const auto buffer = fixture.Buffer({fixture.UserData(4), fixture.UserData(5),
                                          fixture.UserData(6), fixture.UserData(7)});
      MemoryInfo read;
      read.kind = ResourceKind::Buffer;
      read.idxen = true;
      read.data_dwords = 4u;
      std::array<Value, 2> packed;
      for (uint32_t part = 0; part < bitmap_words / 4u; ++part) {
        read.offset = part * 16u;
        const auto source = variant == Variant::Bitmap8OtherBuffer && part != 0u
            ? fixture.Buffer({fixture.UserData(8), fixture.UserData(9), fixture.UserData(10),
                              fixture.UserData(11)}) : buffer;
        packed[part] = fixture.Emit(ValueOpcode::LoadBufferU32x4,
            {source, lane, Value(0u), Value(0u), load_active}, fixture.AddMemory(read, 0x10 + part * 8u));
      }
      for (uint32_t word = 0; word < bitmap_words; ++word) {
        auto component = fixture.Emit(ValueOpcode::CompositeExtractU32x4,
            {packed[word / 4u], Value(word % 4u)}, 0, entry);
        component = fixture.Emit(ValueOpcode::SelectU32,
            {load_active, component, fixture.Emit(ValueOpcode::UndefU32)});
        outer_words[word]->AddPhiOperand(entry, component);
        remaining_words[word] = &guard->AppendNewInst(ValueOpcode::Phi, {}, uint64_t(Type::U32));
        remaining_words[word]->AddPhiOperand(header, Value(outer_words[word]));
      }
      auto selected = fixture.Emit(ValueOpcode::UndefU32, {}, 0, guard);
      for (uint32_t word = 0; word < bitmap_words; ++word) {
        selected = fixture.Emit(ValueOpcode::SelectU32,
            {fixture.Emit(ValueOpcode::IEqual32, {Value(&induction), Value(word)}, 0, guard),
             Value(remaining_words[word]), selected}, 0, guard);
      }
      mask = selected;
    } else {
      MemoryInfo lds;
      lds.kind = ResourceKind::Lds;
      mask = fixture.Emit(ValueOpcode::LoadSharedU32, {Value(0u), Value(true)},
                          fixture.AddMemory(lds, 0x10), guard);
    }
    auto active = bound;
    if (variant != Variant::MissingNonzero)
      active = fixture.Emit(ValueOpcode::LogicalAnd,
          {bound, fixture.Emit(ValueOpcode::ULessThan32, {Value(0u), mask}, 0, guard)}, 0, guard);
    if (bitmap) active = fixture.Emit(ValueOpcode::LogicalAnd, {load_active, active}, 0, guard);
    choose(guard, body, latch, active);
    fixture.block = body;
    const auto stale = fixture.UserData(3);
    const auto leading = fixture.Emit(ValueOpcode::SelectU32,
        {fixture.Emit(ValueOpcode::INotEqual32, {mask, Value(0u)}),
         fixture.Emit(ValueOpcode::ISub32, {Value(31u), fixture.Emit(ValueOpcode::FindUMsb32, {mask})}),
         Value(UINT32_MAX)});
    const auto predicated = fixture.Emit(ValueOpcode::SelectU32, {active, leading, stale});
    auto bit = fixture.Emit(ValueOpcode::SelectU32,
        {fixture.Emit(ValueOpcode::LogicalAnd,
             {active, fixture.Emit(ValueOpcode::IEqual32, {predicated, Value(UINT32_MAX)})}),
         Value(UINT32_MAX), fixture.Emit(ValueOpcode::SelectU32,
             {active, fixture.Emit(ValueOpcode::ISub32, {Value(31u), predicated}), stale})});
    // A relative register write the bounded loop index can never reach (M0 & 0xff == 26).
    const auto overwritten = fixture.Emit(ValueOpcode::LogicalAnd,
        {active, fixture.Emit(ValueOpcode::IEqual32,
             {fixture.Emit(ValueOpcode::BitwiseAnd32, {Value(&induction), Value(255u)}), Value(26u)})});
    const auto relative_write = fixture.Emit(ValueOpcode::SelectU32, {overwritten, mask, bit});
    const auto ordinal = fixture.Emit(ValueOpcode::IAdd32,
        {fixture.Emit(ValueOpcode::ShiftLeftLogical32, {Value(&induction), Value(5u)}), relative_write});
    const auto selected = fixture.Emit(ValueOpcode::ReadFirstLane,
        {fixture.Emit(ValueOpcode::SelectU32, {active, ordinal, stale}), active});
    const auto key = fixture.Emit(ValueOpcode::ISub32, {fixture.UserData(2), selected});
    const auto offset = fixture.Emit(ValueOpcode::IAdd32,
        {fixture.Emit(ValueOpcode::ShiftLeftLogical32, {key, Value(5u)}), Value(0x1000u)});
    const auto table = fixture.Address(fixture.UserData(0), fixture.UserData(1));
    std::array<Value, 8> words;
    for (uint32_t word = 0; word < words.size(); ++word) {
      MemoryInfo memory;
      memory.kind = ResourceKind::ScalarAddress;
      memory.offset = word * 4u;
      words[word] = fixture.Emit(ValueOpcode::LoadAddressU32,
          {table, offset, Value(0u), Value(true)}, fixture.AddMemory(memory, 0x20));
    }
    MemoryInfo sample;
    sample.kind = ResourceKind::Image;
    sample.image_dimension = Decoder::ImageDimension::Dim2D;
    fixture.Emit(ValueOpcode::ImageSampleRaw,
        {fixture.Image(words), fixture.Sampler({Value(0u), Value(0u), Value(0u), Value(0u)}),
         fixture.ImageAddress()}, fixture.AddMemory(sample, 0x30));
    if (bitmap) {
      auto next = fixture.Emit(ValueOpcode::BitwiseAnd32,
          {mask, fixture.Emit(ValueOpcode::BitwiseNot32,
              {fixture.Emit(ValueOpcode::ShiftLeftLogical32, {Value(1u), bit})})});
      if (variant == Variant::BitmapAddsBit)
        next = fixture.Emit(ValueOpcode::BitwiseOr32, {next, Value(1u << 21u)});
      for (uint32_t word = 0; word < bitmap_words; ++word) {
        const auto index = bitmap_words == 4u ? Value(&induction)
            : fixture.Emit(ValueOpcode::BitwiseAnd32, {Value(&induction), Value(255u)});
        const auto selected_word = fixture.Emit(ValueOpcode::LogicalAnd,
            {active, fixture.Emit(ValueOpcode::IEqual32, {index, Value(word)})});
        remaining_words[word]->AddPhiOperand(body, fixture.Emit(ValueOpcode::SelectU32,
            {selected_word, next, Value(remaining_words[word])}));
        outer_words[word]->AddPhiOperand(latch, Value(remaining_words[word]));
      }
    }
    const auto step = fixture.Emit(ValueOpcode::IAdd32,
        {Value(&induction), Value(variant == Variant::WrongStep ? UINT32_MAX - 1u : UINT32_MAX)}, 0, latch);
    induction.AddPhiOperand(entry, Value(bitmap_words - 1u));
    induction.AddPhiOperand(latch, step);
    fixture.PlanAndTrack();
    const auto &indirect = fixture.program.descriptor_sources[
        fixture.program.info.images[0].source].indirect_descriptor;
    const bool selects = variant == Variant::Bitmap || variant == Variant::Bitmap8;
    Check(indirect && indirect->selector.has_value() == selects &&
              (!indirect->selector || (indirect->selector->bitset &&
                                       indirect->selector->stride == bitmap_words * 4u)) &&
              indirect->key_count.Resolve().IsImmediate() &&
              indirect->key_count.Resolve().U32() == bitmap_words * 32u &&
              !indirect->selector_first.IsEmpty(),
          "descending bit-scan range lost its bound or accepted an unproved bitmap subset");
    return ExtractResourcePlan(fixture.program);
  };
  CheckFatal([&] { make_plan(Variant::Valid, false); }, "not a valid runtime value",
             "a reversed image range was planned with KYTY_SELECTOR_BITSET off");
  for (const auto variant : {Variant::WrongStep, Variant::MissingNonzero})
    CheckFatal([&] { make_plan(variant); }, "not a valid runtime value",
               "a descending range accepted an unproved update or zero bit scan");
  auto plan = make_plan(Variant::Valid);
  make_plan(Variant::BitmapAddsBit);
  make_plan(Variant::Bitmap8OtherBuffer);
  auto bitmap_plan = make_plan(Variant::Bitmap);
  auto wide_plan = make_plan(Variant::Bitmap8);

  LinearTestMemory memory;
  memory.words.resize(0x4000u / 4u, 0u);
  // T# k at 0x1000 (table) + 0x1000 (offset) + 32 k, tagged 0x100 + k.
  for (uint32_t key = 0; key < 260u; ++key) FillTestImageDescriptor(memory, 0x2000u + key * 32u, 0x100u + key);
  std::array<uint32_t, 8> user_data{0x1000u, 0u, 130u, 0u, 0x1100u, 16u << 16u, 3u, 0x5204u};
  SrtRuntime runtime{.user_data = user_data, .userdata = &memory,
                     .read_specialization_memory = ReadLinearTestMemory};
  ResourceSnapshot snapshot;
  ResourceSpecialization specialization;
  Check(MaterializeResources(plan, runtime, snapshot, specialization) &&
            MappedKeys(snapshot, specialization).size() == 128u &&
            MappedKeys(snapshot, specialization).front() == 3u &&
            MappedKeys(snapshot, specialization).back() == 130u,
        "reversed range did not enumerate base - 127 .. base");
  user_data[2] = 2u;
  Check(MaterializeResources(plan, runtime, snapshot, specialization) &&
            MappedKeys(snapshot, specialization) == std::vector<uint32_t>{0u, 1u, 2u},
        "a reversed range below its maximum kept negative keys");
  user_data[2] = 130u;
  const auto bitmap_word = (0x1100u - memory.base) / 4u;
  memory.words[bitmap_word] = 1u;                  // record 0 word 0 bit 0: rank 0
  memory.words[bitmap_word + 4u + 1u] = 1u << 3u;  // record 1 word 1 bit 3: rank 35
  memory.words[bitmap_word + 8u] = 1u;             // duplicate rank 0 in record 2
  memory.words[bitmap_word + 8u + 3u] = 1u << 31u; // record 2 word 3 bit 31: rank 127
  Check(MaterializeResources(bitmap_plan, runtime, snapshot, specialization) &&
            MappedKeys(snapshot, specialization) == std::vector<uint32_t>{3u, 95u, 130u},
        "four-word bitmap selector read an unset rank or lost a set one");
  user_data[2] = 2u;
  Check(MaterializeResources(bitmap_plan, runtime, snapshot, specialization) &&
            specialization.images[0].indirect_root == ImageResource::NoIndirectImage &&
            snapshot.images[0].dwords[0] == 0x102u,
        "a bitmap range below its maximum kept a negative key");
  // Eight words per record: ranks 0, 5 * 32 + 2 = 162 and 255.
  std::fill(memory.words.begin() + bitmap_word, memory.words.begin() + bitmap_word + 16u, 0u);
  memory.words[bitmap_word] = 1u;
  memory.words[bitmap_word + 5u] = 1u << 2u;
  memory.words[bitmap_word + 8u + 7u] = 1u << 31u;
  user_data = {0x1000u, 0u, 259u, 0u, 0x1100u, 32u << 16u, 2u, 0x5204u};
  Check(MaterializeResources(wide_plan, runtime, snapshot, specialization) &&
            MappedKeys(snapshot, specialization) == std::vector<uint32_t>{4u, 97u, 259u},
        "eight-word bitmap selector read an unset rank or lost a set one");
}

// KYTY_SELECTOR_SHARED_LIST (upstream 0e9c77b0a, ffb6ad6ca): a material record index read from a
// one-wave LDS append list (candidates appended below their loop bound, counters initialized by
// the zero local invocation) reads only records below the producers' bound.
void TestSelectorSharedList() {
  namespace CFG = Libs::Graphics::ShaderRecompiler::CFG;
  namespace SR = Libs::Graphics::ShaderRecompiler;
  enum class Variant { Valid, MissingInit, Multiwave, WrongConsumerBound, OuterReentry, Lane,
                       LaneUnimpliedRead, LaneCounterMask, LaneOtherBypass };
  // The key_count the plan proves (0: none), or UINT32_MAX when tracking rejects the program.
  const auto make_plan = [](Variant variant, bool enabled, ResourcePlan *out) -> uint32_t {
    SelectorKeysScope scope(enabled ? SR::SelectorKeysSharedList : 0u);
    Fixture fixture;
    ShaderComputeInputInfo compute;
    compute.threads_num[0] = 8u;
    compute.threads_num[1] = variant == Variant::Multiwave ? 16u : 8u;
    compute.threads_num[2] = 1u;
    compute.lds_size_dwords = 640u;
    fixture.program.wave_size = 64u;
    const auto id = [&](Block *block) {
      return static_cast<uint32_t>(std::ranges::find(fixture.program.blocks, block) -
                                   fixture.program.blocks.begin());
    };
    const auto branch = [&](Block *from, Block *to) {
      from->AddBranch(to);
      fixture.program.block_info[id(from)].terminator = {.kind = CFG::TerminatorKind::Branch,
                                                         .true_block = id(to)};
    };
    // lanes: an EXEC/VCC branch (AnyLane of the per-lane condition); else a uniform SCC branch.
    const auto choose = [&](Block *from, Block *yes, Block *no, Value condition, bool lanes) {
      from->AddBranch(yes);
      from->AddBranch(no);
      fixture.program.block_info[id(from)].condition =
          lanes ? fixture.Emit(ValueOpcode::AnyLane, {condition}, 0, from) : condition;
      fixture.program.block_info[id(from)].terminator = {
          .kind = CFG::TerminatorKind::ConditionalBranch, .true_block = id(yes),
          .false_block = id(no)};
    };
    const auto shared = [&](uint32_t offset) {
      MemoryInfo memory;
      memory.kind = ResourceKind::Lds;
      memory.offset = offset;
      return fixture.AddMemory(memory, 0x10u);
    };
    auto *entry = fixture.block;
    auto *initialize = fixture.AddBlock();
    auto *initialized = fixture.AddBlock();
    const bool lane = variant >= Variant::Lane;
    const auto material = fixture.Buffer({fixture.UserData(0), fixture.UserData(1),
                                          fixture.UserData(2), fixture.UserData(3)});
    const auto heap = fixture.Buffer({fixture.UserData(4), fixture.UserData(5),
                                      fixture.UserData(6), fixture.UserData(7)});
    const auto counts = fixture.Address(fixture.UserData(8), fixture.UserData(9));
    std::array<Value, 2> count;
    for (uint32_t index = 0; index < count.size(); ++index) {
      MemoryInfo memory;
      memory.kind = ResourceKind::ScalarAddress;
      memory.offset = index * 4u;
      count[index] = fixture.Emit(ValueOpcode::LoadAddressU32,
          {counts, Value(0u), Value(0u), Value(true)}, fixture.AddMemory(memory, 0x20u));
    }
    const auto x = fixture.Emit(ValueOpcode::GetBuiltin,
        {Value(static_cast<uint32_t>(StageInputKind::LocalInvocationId)), Value(0u)});
    const auto y = fixture.Emit(ValueOpcode::GetBuiltin,
        {Value(static_cast<uint32_t>(StageInputKind::LocalInvocationId)), Value(1u)});
    const auto local = fixture.Emit(ValueOpcode::IAdd32,
        {x, fixture.Emit(ValueOpcode::ShiftLeftLogical32, {y, Value(3u)})});
    // ffb6ad6ca: the negated form skips the initializer only when every lane is nonzero.
    const auto local_is = [&](uint32_t value) {
      return fixture.Emit(ValueOpcode::LogicalNot,
          {fixture.Emit(ValueOpcode::INotEqual32, {local, Value(value)})});
    };
    const auto zero_lane = lane ? local_is(0u) : fixture.Emit(ValueOpcode::IEqual32, {local, Value(0u)});
    choose(entry, initialize, initialized,
           variant == Variant::LaneOtherBypass ? local_is(1u) : zero_lane, true);
    if (variant != Variant::MissingInit)
      fixture.Emit(ValueOpcode::WriteSharedU32x2, {Value(0u), Value(0u), Value(0u), zero_lane},
                   shared(0u), initialize);
    branch(initialize, initialized);
    auto *previous = initialized;
    for (uint32_t list = 0; list < 2u; ++list) {
      auto *header = fixture.AddBlock();
      auto *cull = fixture.AddBlock();
      auto *append = fixture.AddBlock();
      auto *latch = fixture.AddBlock();
      auto *exit = fixture.AddBlock();
      branch(previous, header);
      auto &batch = header->AppendNewInst(ValueOpcode::Phi, {}, uint64_t(Type::U32));
      const auto batch_valid = fixture.Emit(ValueOpcode::ULessThan32, {Value(&batch), count[list]}, 0, header);
      choose(header, cull, exit, batch_valid, false);
      const auto candidate = fixture.Emit(ValueOpcode::IAdd32, {Value(&batch), local}, 0, cull);
      const auto even = fixture.Emit(ValueOpcode::IEqual32,
          {fixture.Emit(ValueOpcode::BitwiseAnd32, {candidate, Value(1u)}, 0, cull), Value(0u)}, 0, cull);
      const auto candidate_valid = list == 0u
          ? fixture.Emit(ValueOpcode::LogicalNot,
                {fixture.Emit(ValueOpcode::ULessThanEqual32, {count[list], candidate}, 0, cull)}, 0, cull)
          : fixture.Emit(ValueOpcode::ULessThan32, {candidate, count[list]}, 0, cull);
      const auto active = fixture.Emit(ValueOpcode::LogicalAnd, {candidate_valid, even}, 0, cull);
      choose(cull, append, latch, active, true);
      const auto ordinal = fixture.Emit(ValueOpcode::SharedAtomicIAdd32,
          {Value(0u), Value(1u), active}, shared(list == 0u ? 4u : 0u), append);
      const auto address = fixture.Emit(ValueOpcode::ShiftLeftLogical32,
          {fixture.Emit(ValueOpcode::SelectU32, {active, ordinal, Value(UINT32_MAX)}, 0, append), Value(2u)},
          0, append);
      const auto payload = fixture.Emit(ValueOpcode::SelectU32, {active, candidate, Value(UINT32_MAX)}, 0, append);
      fixture.Emit(ValueOpcode::WriteSharedU32, {address, payload, active},
                   shared(list == 0u ? 1032u : 8u), append);
      branch(append, latch);
      const auto step = fixture.Emit(ValueOpcode::IAdd32, {Value(&batch), Value(64u)}, 0, latch);
      branch(latch, header);
      batch.AddPhiOperand(previous, Value(0u));
      batch.AddPhiOperand(latch, step);
      previous = exit;
    }
    Value lanes(true), other;
    if (lane) {
      lanes = fixture.Emit(ValueOpcode::ULessThan32, {y, fixture.UserData(10)}, 0, previous);
      other = fixture.Emit(ValueOpcode::ULessThan32, {x, fixture.UserData(10)}, 0, previous);
    }
    auto *guarded = lane ? fixture.AddBlock() : previous;
    auto *header = fixture.AddBlock();
    auto *body = fixture.AddBlock();
    auto *latch = fixture.AddBlock();
    auto *exit = fixture.AddBlock();
    fixture.program.block_info[id(exit)].terminator = {.kind = CFG::TerminatorKind::Return};
    if (lane) choose(previous, guarded, exit, lanes, true);
    previous = guarded;
    auto final_counter = fixture.Emit(ValueOpcode::LoadSharedU32, {Value(0u), lanes}, shared(0u), previous);
    if (lane)
      final_counter = fixture.Emit(ValueOpcode::ReadFirstLane,
          {final_counter, variant == Variant::LaneCounterMask ? other : lanes}, 0, previous);
    branch(previous, header);
    auto &index = header->AppendNewInst(ValueOpcode::Phi, {}, uint64_t(Type::U32));
    const auto in_list = fixture.Emit(ValueOpcode::ULessThan32,
        {Value(&index), variant == Variant::WrongConsumerBound ? count[1] : final_counter}, 0, header);
    choose(header, body, exit, in_list, true);
    fixture.block = body;
    const auto selected = fixture.Emit(ValueOpcode::LoadSharedU32,
        {fixture.Emit(ValueOpcode::ShiftLeftLogical32, {Value(&index), Value(2u)}),
         variant == Variant::LaneUnimpliedRead ? other : lanes}, shared(8u));
    Value offset;
    if (lane) {
      // The record is selected from one lane and scaled on the scalar side.
      offset = fixture.Emit(ValueOpcode::IMul32,
          {fixture.Emit(ValueOpcode::ReadFirstLane, {selected, lanes}), Value(160u)});
    } else {
      const auto offset32 = fixture.Emit(ValueOpcode::ShiftLeftLogical32, {selected, Value(5u)});
      offset = fixture.Emit(ValueOpcode::ReadFirstLane,
          {fixture.Emit(ValueOpcode::IAdd32,
               {fixture.Emit(ValueOpcode::ShiftLeftLogical32, {offset32, Value(2u)}), offset32}),
           Value(true)});
    }
    MemoryInfo scalar;
    scalar.kind = ResourceKind::ScalarBuffer;
    scalar.offset = 144u;
    const auto key = fixture.Emit(ValueOpcode::ReadConstBuffer, {material, offset},
                                  fixture.AddMemory(scalar, 0x30u));
    const auto record = fixture.Emit(ValueOpcode::ShiftLeftLogical32, {key, Value(5u)});
    std::array<Value, 8> words;
    for (uint32_t word = 0; word < words.size(); ++word) {
      scalar.offset = word * 4u;
      words[word] = fixture.Emit(ValueOpcode::ReadConstBuffer, {heap, record},
                                 fixture.AddMemory(scalar, 0x40u));
    }
    MemoryInfo sample;
    sample.kind = ResourceKind::Image;
    sample.image_dimension = Decoder::ImageDimension::Dim2D;
    fixture.Emit(ValueOpcode::ImageSampleRaw,
        {fixture.Image(words, 0x50u), fixture.Sampler({Value(0u), Value(0u), Value(0u), Value(0u)}, 0x50u),
         fixture.ImageAddress()}, fixture.AddMemory(sample, 0x50u));
    branch(body, latch);
    const auto next = fixture.Emit(ValueOpcode::IAdd32, {Value(&index), Value(1u)}, 0, latch);
    branch(latch, header);
    index.AddPhiOperand(previous, Value(0u));
    index.AddPhiOperand(latch, next);
    if (variant == Variant::OuterReentry) {
      exit->AddBranch(initialized);
      fixture.program.block_info[id(exit)].terminator = {.kind = CFG::TerminatorKind::Branch,
                                                         .true_block = id(initialized)};
    }
    try {
      BuildSrtPlan(fixture.program);
      TrackResources(fixture.program, false, false, &compute);
    } catch (const std::runtime_error &) {
      return UINT32_MAX;
    }
    const auto &indirect = fixture.program.descriptor_sources[
        fixture.program.info.images[0].source].indirect_descriptor;
    Check(indirect && indirect->selector && indirect->selector->offset == 144u &&
              indirect->selector->stride == 160u,
          "shared append material selector lost its record layout");
    if (out != nullptr) *out = ExtractResourcePlan(fixture.program);
    return indirect->key_count.IsEmpty() ? 0u : 1u;
  };
  ResourcePlan plan, lane_plan;
  Check(make_plan(Variant::Valid, false, nullptr) == UINT32_MAX,
        "a lane-selected record offset was planned with KYTY_SELECTOR_SHARED_LIST off");
  Check(make_plan(Variant::Valid, true, &plan) == 1u,
        "shared append provenance did not bound the material record domain");
  Check(make_plan(Variant::Lane, true, &lane_plan) == 1u,
        "a lane-selected shared append record (ffb6ad6ca) was not bounded");
  for (const auto variant : {Variant::MissingInit, Variant::Multiwave, Variant::WrongConsumerBound,
                             Variant::OuterReentry})
    Check(make_plan(variant, true, nullptr) == UINT32_MAX,
          "shared append provenance accepted an unproved initialization, bound or ordering");
  for (const auto variant : {Variant::LaneUnimpliedRead, Variant::LaneCounterMask,
                             Variant::LaneOtherBypass})
    Check(make_plan(variant, true, nullptr) == 0u,
          "shared append provenance accepted an unimplied lane mask or initializer bypass");
  Check(make_plan(Variant::Lane, false, nullptr) == 0u,
        "KYTY_SELECTOR_SHARED_LIST off changed the lane-selected record plan");

  LinearTestMemory memory;
  for (uint32_t index = 0; index < 8u; ++index)
    memory.words[(144u + 160u * index) / 4u] = index + 1u;
  for (uint32_t key = 0; key <= 8u; ++key) FillTestImageDescriptor(memory, 0x1800u + key * 32u, 0x100u + key);
  // counts[0] (the other list, 256 dwords apart: no overlap below 256) and counts[1].
  memory.words[(0x1600u - memory.base) / 4u] = 7u;
  memory.words[(0x1600u - memory.base) / 4u + 1u] = 3u;
  std::array<uint32_t, 11> user_data{0x1000u, 160u << 16u, 8u, 0u, 0x1800u, 0u, 0x400u, 0u,
                                     0x1600u, 0u, 8u};
  SrtRuntime runtime{.user_data = user_data, .userdata = &memory,
                     .read_specialization_memory = ReadLinearTestMemory};
  ResourceSnapshot snapshot;
  ResourceSpecialization specialization;
  for (auto *checked : {&plan, &lane_plan}) {
    Check(MaterializeResources(*checked, runtime, snapshot, specialization) &&
              MappedKeys(snapshot, specialization) == std::vector<uint32_t>{1u, 2u, 3u},
          "shared append bound read records beyond the consumed list");
  }
}

void TestImageDescriptorFields() {
  constexpr std::array<std::pair<uint32_t, uint32_t>, 5> reserved{
      {{1u, 0x20000000u}, {2u, 0x70003000u}, {4u, 0xe000e000u},
       {5u, 0xf9000000u}, {6u, 0x00007b00u}}};
  for (const bool r128 : {false, true}) {
    Fixture fixture;
    std::array<Value, 8> words;
    for (uint32_t word = 0; word < words.size(); ++word) {
      words[word] = fixture.UserData(word);
    }
    const auto image = fixture.Image(words);
    const auto sampler = fixture.Sampler({Value(0u), Value(0u), Value(0u), Value(0u)});
    MemoryInfo memory;
    memory.kind = ResourceKind::Image;
    memory.image_dimension = Decoder::ImageDimension::Dim2D;
    memory.image_r128 = r128;
    fixture.Emit(ValueOpcode::ImageSampleRaw, {image, sampler, fixture.ImageAddress()},
                 fixture.AddMemory(memory, 0x80));
    fixture.PlanAndTrack();
    auto plan = ExtractResourcePlan(fixture.program);
    std::array<uint32_t, 8> user_data{};
    user_data[0] = 0x100u;
    user_data[1] = static_cast<uint32_t>(
        Libs::Graphics::Prospero::BufferFormat::k32_32_32_32Float) << 20u;
    user_data[3] = Libs::Graphics::DstSel(4, 5, 6, 7) |
        (static_cast<uint32_t>(Libs::Graphics::Prospero::ImageType::kColor2D) << 28u);
    const SrtRuntime runtime{.user_data = user_data};
    ResourceSnapshot snapshot;
    ResourceSpecialization specialization;
    const auto is_null = [&] {
      return std::ranges::all_of(snapshot.images[0].dwords,
                                 [](uint32_t word) { return word == 0u; });
    };
    Check(MaterializeResources(plan, runtime, snapshot, specialization) &&
              snapshot.images[0].dwords == user_data,
          "valid texture descriptor was rejected");
    const auto valid_descriptor = user_data;
    // Keep RESOURCE_LEVEL set in this valid texture descriptor.
    user_data = {0x0208a200u, 0xca900000u, 0x800fc00fu, 0x90960facu,
                 0u, 0x60u, 0u, 0u};
    Check(MaterializeResources(plan, runtime, snapshot, specialization) &&
              snapshot.images[0].dwords == user_data,
          "instruction-ready texture descriptor lost RESOURCE_LEVEL or became null");
    user_data = valid_descriptor;
    for (const auto [word, mask] : reserved) {
      for (uint32_t bits = mask; bits != 0u; bits &= bits - 1u) {
        const auto bit = bits & (0u - bits);
        user_data[word] |= bit;
        Check(MaterializeResources(plan, runtime, snapshot, specialization) &&
                  (r128 && word >= 4u ? snapshot.images[0].dwords == user_data : is_null()),
              "reserved descriptor bits or ignored R128 upper words were misclassified");
        user_data[word] &= ~bit;
      }
    }
    user_data[5] = 0x06800000u;
    user_data[6] = 0x010880ffu;
    user_data[7] = 0x1234u;
    Check(MaterializeResources(plan, runtime, snapshot, specialization) &&
              snapshot.images[0].dwords == user_data,
          "defined mip-statistics, PRT, or metadata fields were treated as reserved");
    user_data[3] |= 3u << 16u;
    Check(MaterializeResources(plan, runtime, snapshot, specialization) &&
              snapshot.images[0].dwords == user_data,
          "view LAST_LEVEL above physical MAX_MIP was rejected");
    if (!r128) {
      user_data[3] = (user_data[3] & 0x0fffffffu) |
          (static_cast<uint32_t>(Libs::Graphics::Prospero::ImageType::kColor2DArray) << 28u);
      user_data[4] = 3u | (4u << 16u);
      Check(MaterializeResources(plan, runtime, snapshot, specialization) && is_null(),
            "array view starting after its last slice was accepted");
      for (const auto base : {1u, 3u}) {
        user_data[4] = 3u | (base << 16u);
        Check(MaterializeResources(plan, runtime, snapshot, specialization) &&
                  snapshot.images[0].dwords == user_data,
              "valid array view with a nonzero base slice was rejected");
      }
    }
  }
}

void TestUniformScalarBufferImage() {
  Fixture fixture(ShaderType::Pixel);
  std::array<Value, 4> material_words;
  std::array<Value, 4> heap_words;
  for (uint32_t dword = 0; dword < 4; dword++) {
    material_words[dword] = fixture.UserData(dword);
    heap_words[dword] = fixture.UserData(dword + 4u);
  }
  const auto material = fixture.Buffer(material_words);
  const auto heap = fixture.Buffer(heap_words);
  const auto selector = fixture.Emit(ValueOpcode::ShiftLeftLogical32,
                                     {fixture.UserData(8), Value(2u)});
  MemoryInfo scalar;
  scalar.kind = ResourceKind::ScalarBuffer;
  scalar.offset = 0x40u;
  const auto key = fixture.Emit(ValueOpcode::ReadConstBuffer,
                                {material, selector}, fixture.AddMemory(scalar, 0x100));
  const auto record = fixture.Emit(ValueOpcode::IMul32, {key, Value(48u)});
  std::array<Value, 8> image_words;
  for (uint32_t dword = 0; dword < image_words.size(); dword++) {
    scalar.offset = 0x10u + dword * sizeof(uint32_t);
    image_words[dword] = fixture.Emit(ValueOpcode::ReadConstBuffer,
                                      {heap, record}, fixture.AddMemory(scalar, 0x200));
  }
  const auto image = fixture.Image(image_words);
  const auto sampler = fixture.Sampler({Value(0u), Value(0u), Value(0u), Value(0u)});
  MemoryInfo sample;
  sample.kind = ResourceKind::Image;
  sample.image_dimension = Decoder::ImageDimension::Dim2D;
  fixture.Emit(ValueOpcode::ImageSampleRaw,
                {image, sampler, fixture.ImageAddress()}, fixture.AddMemory(sample, 0x228));
  fixture.PlanAndTrack();
  const auto plan = ExtractResourcePlan(fixture.program);

  std::array<uint32_t, 9> user_data{0x1000u, 0u, 0x100u, 0u,
                                    0x2000u, 0u, 0x100u, 0u, 0u};
  LinearTestMemory memory;
  memory.words[0x44u / 4u] = 1u;
  std::array<uint32_t, 8> descriptor{};
  descriptor[0] = 0x20u;
  descriptor[1] = static_cast<uint32_t>(
                      Libs::Graphics::Prospero::BufferFormat::k32_32_32_32Float)
                  << 20u;
  descriptor[2] = 3u | (3u << 14u);
  descriptor[3] = Libs::Graphics::DstSel(4, 5, 6, 7) |
                  (static_cast<uint32_t>(Libs::Graphics::Prospero::ImageType::kColor2D)
                   << 28u);
  for (uint32_t index = 0; index < 2; index++) {
    std::copy(descriptor.begin(), descriptor.end(),
              memory.words.begin() + (0x1010u + index * 48u) / 4u);
    memory.words[(0x1010u + index * 48u) / 4u] += index;
  }
  SrtRuntime runtime{.user_data = user_data,
                     .read_memory = ReadLinearTestMemory,
                     .userdata = &memory,
                     .read_specialization_memory = ReadLinearTestMemory};
  ResourceSnapshot snapshot;
  ResourceSpecialization specialization;
  const auto materializes = [&](uint32_t address) {
    return MaterializeResources(plan, runtime, snapshot, specialization) &&
           snapshot.images.size() == 1 && snapshot.images[0].dwords[0] == address;
  };
  Check(materializes(0x20u), "nested draw-uniform image descriptor did not materialize");
  user_data[8] = 1u;
  Check(materializes(0x21u), "changed draw selector reused the previous image descriptor");
  memory.words[0x44u / 4u] = 0u;
  memory.words[0x1010u / 4u] = 0x30u;
  Check(materializes(0x30u), "changed scalar table memory reused the previous image descriptor");
  memory.fail_address = 0x1044u;
  Check(!MaterializeResources(plan, runtime, snapshot, specialization),
        "unavailable nested image table was accepted");
}

void TestComputeBufferFill() {
  struct Options {
    bool scalar = false;
    bool conditional = false;
    bool shifted = false;
    bool extra_store = false;
    bool clean = false;
    bool branch = false;
  };
  const auto Run = [](Options options) {
    Fixture fixture;
    fixture.program.block_info[0].terminator.kind =
        Libs::Graphics::ShaderRecompiler::CFG::TerminatorKind::Return;
    if (options.branch) {
      fixture.program.block_info[0].terminator.kind = Libs::Graphics::
          ShaderRecompiler::CFG::TerminatorKind::ConditionalBranch;
    }
    const auto buffer =
        fixture.Buffer({fixture.UserData(0), fixture.UserData(1),
                        fixture.UserData(2), fixture.UserData(3)});
    const auto local = fixture.Emit(
        ValueOpcode::GetBuiltin,
        {Value(static_cast<uint32_t>(StageInputKind::LocalInvocationId)),
         Value(0u)});
    const auto group = fixture.Emit(
        ValueOpcode::GetBuiltin,
        {Value(static_cast<uint32_t>(StageInputKind::WorkgroupId)), Value(0u)});
    auto index =
        fixture.Emit(ValueOpcode::IAdd32,
                     {local, fixture.Emit(ValueOpcode::ShiftLeftLogical32,
                                          {group, Value(6u)})});
    if (options.shifted)
      index = fixture.Emit(ValueOpcode::IAdd32, {index, Value(1u)});
    Value value(0u);
    TestMemory memory;
    memory.words[0] = 0x40404040u;
    if (options.scalar) {
      const auto input =
          fixture.Buffer({Value(static_cast<uint32_t>(memory.base)),
                          Value(4u << 16), Value(1u), Value(0x14204u)});
      MemoryInfo load;
      load.kind = ResourceKind::ScalarBuffer;
      value = fixture.Emit(ValueOpcode::ReadConstBuffer, {input, Value(0u)},
                           fixture.AddMemory(load, 8));
    }
    MemoryInfo store;
    store.kind = ResourceKind::Buffer;
    store.formatted = true;
    store.idxen = true;
    const auto flags = fixture.AddMemory(store, 16);
    const auto predicate =
        options.conditional
            ? fixture.Emit(ValueOpcode::ULessThan32, {local, Value(32u)})
            : Value(true);
    const auto EmitStore = [&] {
      fixture.Emit(ValueOpcode::StoreBufferU32,
                   {buffer, index, Value(0u), Value(0u), value, predicate},
                   flags);
    };
    EmitStore();
    if (options.extra_store)
      EmitStore();
    fixture.PlanAndTrack();
    auto plan = ExtractResourcePlan(fixture.program);
    std::array<uint32_t, 4> userdata{0x200000u, 4u << 16, 0x4000u, 0x14204u};
    ResourceSnapshot snapshot;
    ResourceSpecialization specialization;
    const auto Read = +[](void *data, uint64_t address, std::span<uint32_t> words) {
      auto &memory = *static_cast<TestMemory *>(data);
      if (address != memory.base || words.size() != 1u)
        return false;
      ++memory.reads;
      words[0] = memory.words[0];
      return true;
    };
    Check(MaterializeResources(
              plan,
              {.user_data = userdata,
               .read_memory = Read,
               .userdata = &memory,
               .read_specialization_memory = options.clean ? Read : nullptr},
              snapshot, specialization),
          "fill fixture did not materialize");
    const bool expected = !options.conditional && !options.shifted &&
                          !options.extra_store && !options.branch &&
                          (!options.scalar || options.clean);
    Check((snapshot.uniform_fill.words != 0) == expected,
          "fill proof accepted an unsafe store or missed the real GTA3 clear");
    if (expected) {
      Check(snapshot.uniform_fill.words == 1 &&
                snapshot.uniform_fill.group_stride[0] == 64 &&
                snapshot.uniform_fill.value ==
                    (options.scalar ? 0x40404040u : 0u),
            "fill proof lost address coverage or the actual stored scalar");
      if (options.scalar && options.clean) {
        Check(MaterializeResources(plan,
                  {.user_data = userdata, .read_memory = Read, .userdata = &memory},
                  snapshot, specialization) && snapshot.uniform_fill.words == 0,
              "an unavailable clean value retained a previous uniform fill");
      }
    }
  };
  Run({});
  Run({.scalar = true, .clean = true});
  Run({.scalar = true});
  Run({.conditional = true, .clean = true});
  Run({.shifted = true, .clean = true});
  Run({.extra_store = true, .clean = true});
  Run({.clean = true, .branch = true});
}

void TestDenseBufferTracking() {
  Fixture fixture;
  std::array<Value, 8> userdata;
  for (uint32_t index = 0; index < userdata.size(); index++) {
    userdata[index] = fixture.UserData(index);
  }
  const auto first =
      fixture.Buffer({userdata[0], userdata[1], userdata[2], userdata[3]}, 4);
  const auto second =
      fixture.Buffer({userdata[4], userdata[5], userdata[6], userdata[7]}, 28);

  MemoryInfo load_info;
  load_info.kind = ResourceKind::Buffer;
  load_info.offset = 4;
  load_info.formatted = true;
  const auto load_flags = fixture.AddMemory(load_info, 4);
  fixture.Emit(ValueOpcode::LoadBufferU32,
               {first, Value(0u), Value(0u), Value(0u), Value(true)},
               load_flags);

  auto store_info = load_info;
  store_info.offset = 12;
  const auto store_flags = fixture.AddMemory(store_info, 8);
  fixture.Emit(ValueOpcode::StoreBufferU32,
               {first, Value(0u), Value(0u), Value(0u), Value(7u), Value(true)},
               store_flags);

  auto atomic_info = load_info;
  atomic_info.offset = 0;
  const auto atomic_flags = fixture.AddMemory(atomic_info, 12);
  fixture.Emit(ValueOpcode::BufferAtomicIAdd32,
               {first, Value(0u), Value(0u), Value(1u), Value(0u), Value(true)},
               atomic_flags);

  const auto other_flags = fixture.AddMemory(load_info, 28);
  fixture.Emit(ValueOpcode::LoadBufferU32,
               {second, Value(0u), Value(0u), Value(0u), Value(true)},
               other_flags);
  fixture.PlanAndTrack();

  Check(fixture.program.info.buffers.size() == 2,
        "typed buffer sources were not densely interned");
  Check(fixture.program.descriptor_sources.size() == 2,
        "descriptor source table did not match dense topology");
  const auto &resource = fixture.program.info.buffers[0];
  Check(resource.read && resource.written && resource.atomic &&
            resource.formatted && resource.max_byte_extent == 16 &&
            resource.first_use_pc == 4,
        "buffer access facts were not merged");
  Check(first.Instruction()->Flags<uint32_t>() == 0 &&
            second.Instruction()->Flags<uint32_t>() == 1,
        "typed handles were not assigned dense indices");
  Check(fixture.program.memory_info[load_flags.index].resource == 0 &&
            fixture.program.memory_info[store_flags.index].resource == 0 &&
            fixture.program.memory_info[other_flags.index].resource == 1,
        "typed memory metadata was not patched to dense indices");

  CheckFatal([&] { TrackResources(fixture.program); }, "already tracked",
             "resource tracking allowed a second mutation pass");
}

void TestScalarAndVectorBufferAlias() {
  Fixture fixture;
  const auto d0 = fixture.UserData(0);
  const auto d1 = fixture.UserData(1);
  const auto d2 = fixture.UserData(2);
  const auto d3 = fixture.UserData(3);
  const auto descriptor = fixture.Buffer({d0, d1, d2, d3}, 4);

  MemoryInfo scalar;
  scalar.kind = ResourceKind::ScalarBuffer;
  const auto scalar_flags = fixture.AddMemory(scalar, 4);
  fixture.Emit(ValueOpcode::ReadConstBuffer, {descriptor, fixture.UserData(4)},
               scalar_flags);
  MemoryInfo vector;
  vector.kind = ResourceKind::Buffer;
  const auto vector_flags = fixture.AddMemory(vector, 8);
  fixture.Emit(ValueOpcode::LoadBufferU32,
               {descriptor, Value(0u), Value(0u), Value(0u), Value(true)},
               vector_flags);
  fixture.PlanAndTrack();

  Check(fixture.program.info.buffers.size() == 1 &&
            fixture.program.info.buffers[0].scalar,
        "typed scalar and vector uses of one descriptor were split");
  Check(fixture.program.memory_info[scalar_flags.index].resource == 0 &&
            fixture.program.memory_info[vector_flags.index].resource == 0,
        "scalar/vector alias did not share a dense index");
}

void TestRuntimeUnsignedMinDescriptor() {
  Fixture fixture;
  const auto word3 =
      fixture.Emit(ValueOpcode::UMin32, {fixture.UserData(0), Value(0x100u)});
  const auto descriptor =
      fixture.Buffer({Value(0u), Value(0u), Value(64u), word3}, 0x330);
  MemoryInfo memory;
  memory.kind = ResourceKind::Buffer;
  fixture.Emit(ValueOpcode::LoadBufferU32,
               {descriptor, Value(0u), Value(0u), Value(0u), Value(true)},
               fixture.AddMemory(memory, 0x330));
  fixture.PlanAndTrack();

  std::array<uint32_t, 1> user_data{0xffffffffu};
  SrtRuntime runtime{.user_data = user_data};
  DescriptorValue value;
  const auto source = fixture.program.info.buffers[0].source;
  Check(SrtWalker(fixture.program, runtime).EvaluateDescriptor(source, value) &&
            value.dwords[3] == 0x100u,
        "runtime descriptor unsigned minimum did not clamp its first operand");
  user_data[0] = 0x80u;
  Check(
      SrtWalker(fixture.program, runtime).EvaluateDescriptor(source, value) &&
          value.dwords[3] == 0x80u,
      "runtime descriptor unsigned minimum did not preserve its first operand");
}

void TestImagesSamplersAndAliases() {
  Fixture fixture;
  std::array<Value, 8> image_words;
  for (uint32_t index = 0; index < image_words.size(); index++) {
    image_words[index] = fixture.UserData(index);
  }
  const auto image_address = fixture.ImageAddress();
  const std::array<Value, 4> sampler0{Value(0u), Value(1u), Value(2u),
                                      Value(0x1111u)};
  const std::array<Value, 4> sampler1{Value(0u), Value(1u), Value(2u),
                                      Value(0x2222u)};

  auto AddSample = [&](uint32_t pc, uint32_t sample_flags,
                       const auto &sampler_words) {
    const auto image = fixture.Image(image_words, pc);
    const auto sampler = fixture.Sampler(sampler_words, pc);
    MemoryInfo memory;
    memory.kind = ResourceKind::Image;
    memory.image_dimension = Decoder::ImageDimension::Dim2D;
    memory.image_sample_flags = sample_flags;
    fixture.Emit(ValueOpcode::ImageSampleRaw, {image, sampler, image_address},
                 fixture.AddMemory(memory, pc));
    return std::pair{image, sampler};
  };
  const auto normal = AddSample(4, 0, sampler0);
  const auto repeated = AddSample(8, 0, sampler1);
  const auto compare = AddSample(12, Decoder::ImageSampleFlagCompare, sampler0);

  const auto storage = fixture.Image(image_words, 16);
  MemoryInfo storage_memory;
  storage_memory.kind = ResourceKind::Image;
  storage_memory.image_dimension = Decoder::ImageDimension::Dim2D;
  fixture.Emit(ValueOpcode::ImageAtomicIAdd32,
               {storage, image_address, Value(1u), Value(true)},
               fixture.AddMemory(storage_memory, 16));

  const auto buffer = fixture.Buffer(
      {image_words[0], image_words[1], image_words[2], image_words[3]}, 20);
  MemoryInfo buffer_memory;
  buffer_memory.kind = ResourceKind::Buffer;
  fixture.Emit(ValueOpcode::LoadBufferU32,
               {buffer, Value(0u), Value(0u), Value(0u), Value(true)},
               fixture.AddMemory(buffer_memory, 20));
  fixture.PlanAndTrack();

  Check(fixture.program.info.images.size() == 3 &&
            fixture.program.info.samplers.size() == 1 &&
            fixture.program.info.sampled_pairs.size() == 2,
        "typed image view classes or samplers were deduplicated incorrectly");
  Check(normal.first.Instruction()->Flags<uint32_t>() ==
                repeated.first.Instruction()->Flags<uint32_t>() &&
            compare.first.Instruction()->Flags<uint32_t>() !=
                normal.first.Instruction()->Flags<uint32_t>(),
        "image handles did not receive view-class indices");
  Check(normal.second.Instruction()->Flags<uint32_t>() == 0 &&
            repeated.second.Instruction()->Flags<uint32_t>() == 0,
        "unused sampler border colors prevented source interning");
  const auto sampler_source = fixture.program.info.samplers[0].source;
  Check(fixture.program.descriptor_sources[sampler_source].dwords[3].U32() == 0,
        "unused sampler border color was not canonicalized");
  Check(fixture.program.info.buffers[0].image_alias == 0,
        "buffer/image descriptor alias was not linked");
}

void TestIndependentImageSamplerPairs() {
  Fixture fixture(ShaderType::Pixel);
  const auto address = fixture.ImageAddress();
  MemoryInfo memory;
  memory.kind = ResourceKind::Image;
  memory.image_dimension = Decoder::ImageDimension::Dim2D;
  for (uint32_t use = 0; use < 144; ++use) {
    const auto pair = use % 72;
    const auto pc = use * 4;
    const auto image = fixture.Image(
        {Value(pair / 8), Value(0u), Value(0u), Value(0u), Value(0u),
         Value(0u), Value(0u), Value(0u)}, pc);
    const auto sampler = fixture.Sampler(
        {Value(pair % 8), Value(0u), Value(0u), Value(0u)}, pc);
    fixture.Emit(ValueOpcode::ImageSampleRaw,
                 {image, sampler, address},
                 fixture.AddMemory(memory, pc));
  }
  fixture.PlanAndTrack();

  Check(fixture.program.info.images.size() == 9 &&
            fixture.program.info.samplers.size() == 8 &&
            fixture.program.info.sampled_pairs.size() == 72,
        "distinct image/sampler combinations were limited or duplicated");
  for (uint32_t index = 0; index < 72; ++index) {
    const auto &pair = fixture.program.info.sampled_pairs[index];
    Check(pair.image == index / 8 && pair.sampler == index % 8 &&
              pair.first_use_pc == index * 4,
          "sampled pair lost its independent resources or first use");
  }
}

void TestSampleAdjustSamplerScratch() {
  Fixture fixture(ShaderType::Pixel);
  const auto active = fixture.Emit(
      ValueOpcode::IEqual32, {fixture.Emit(ValueOpcode::LaneId), Value(0u)});
  const auto lane =
      fixture.Emit(ValueOpcode::SelectU32, {active, Value(1u), Value(0u)});
  const auto low =
      fixture.Emit(ValueOpcode::BitwiseAnd32, {lane, Value(0xffu)});
  const auto high =
      fixture.Emit(ValueOpcode::BitwiseAnd32, {lane, Value(0xffu)});
  const auto quads = fixture.Emit(
      ValueOpcode::BitwiseOr32,
      {low, fixture.Emit(ValueOpcode::ShiftLeftLogical32, {high, Value(8u)})});
  const auto scratch =
      fixture.Emit(ValueOpcode::ShiftLeftLogical32, {quads, Value(12u)});
  const auto word3 =
      fixture.Emit(ValueOpcode::BitwiseOr32, {fixture.UserData(3), scratch});
  const auto image = fixture.Image({Value(0u), Value(0u), Value(0u), Value(0u),
                                    Value(0u), Value(0u), Value(0u), Value(0u)},
                                   0x1ec);
  const auto sampler = fixture.Sampler(
      {fixture.UserData(0), fixture.UserData(1), fixture.UserData(2), word3},
      0x1ec);
  MemoryInfo memory;
  memory.kind = ResourceKind::Image;
  memory.image_dimension = Decoder::ImageDimension::Dim2D;
  memory.image_sample_flags = Decoder::ImageSampleFlagAdjust;
  fixture.Emit(ValueOpcode::ImageSampleRaw,
               {image, sampler, fixture.ImageAddress()},
               fixture.AddMemory(memory, 0x1ec));
  // PPSA24156's zero border payload leaves the reserved scratch shift as
  // the entire DWORD after the frontend folds its OR with zero.
  const auto shift_sampler = fixture.Sampler(
      {Value(0x36u), Value(0xfff000u), Value(0x02500000u), scratch}, 0x200);
  fixture.Emit(ValueOpcode::ImageSampleRaw,
               {image, shift_sampler, fixture.ImageAddress()},
               fixture.AddMemory(memory, 0x200));
  fixture.PlanAndTrack();

  const auto source = fixture.program.info.samplers[0].source;
  const auto stored = fixture.program.descriptor_sources[source]
                          .dwords[3]
                          .Resolve()
                          .TryInstruction();
  Check(stored != nullptr && stored->GetOpcode() == ValueOpcode::GetUserData,
        "SampleAdjust reserved scratch remained in sampler identity");
  std::array<uint32_t, 4> user_data{4u, 1u, 2u, 0x80000abcu};
  SrtRuntime runtime{.user_data = user_data};
  DescriptorValue descriptor;
  Check(SrtWalker(fixture.program, runtime).EvaluateDescriptor(source, descriptor) &&
            descriptor.dwords[3] == 0x80000abcu,
        "SampleAdjust canonicalization lost sampler border fields");
  const auto shift_source = fixture.program.info.samplers[
      shift_sampler.Instruction()->Flags<uint32_t>()].source;
  Check(SrtWalker(fixture.program, runtime).EvaluateDescriptor(shift_source, descriptor) &&
            std::ranges::equal(std::span(descriptor.dwords).first(4),
                               std::array{0x36u, 0xfff000u, 0x02500000u, 0u}),
        "SampleAdjust shift-only scratch was not reduced to its zero border payload");

  const auto CheckRejected = [](uint32_t flags, uint32_t shift,
                                const char *message) {
    Fixture rejected(ShaderType::Pixel);
    const auto condition = rejected.Emit(
        ValueOpcode::IEqual32, {rejected.Emit(ValueOpcode::LaneId), Value(0u)});
    const auto bit = rejected.Emit(ValueOpcode::SelectU32,
                                   {condition, Value(1u), Value(0u)});
    const auto dynamic =
        rejected.Emit(ValueOpcode::ShiftLeftLogical32, {bit, Value(shift)});
    const auto dynamic_word3 = rejected.Emit(ValueOpcode::BitwiseOr32,
                                             {rejected.UserData(3), dynamic});
    const auto rejected_image =
        rejected.Image({Value(0u), Value(0u), Value(0u), Value(0u), Value(0u),
                        Value(0u), Value(0u), Value(0u)},
                       0x200);
    const auto rejected_sampler =
        rejected.Sampler({rejected.UserData(0), rejected.UserData(1),
                          rejected.UserData(2), dynamic_word3},
                         0x200);
    MemoryInfo rejected_memory;
    rejected_memory.kind = ResourceKind::Image;
    rejected_memory.image_dimension = Decoder::ImageDimension::Dim2D;
    rejected_memory.image_sample_flags = flags;
    rejected.Emit(ValueOpcode::ImageSampleRaw,
                  {rejected_image, rejected_sampler, rejected.ImageAddress()},
                  rejected.AddMemory(rejected_memory, 0x200));
    BuildSrtPlan(rejected.program);
    CheckFatal([&] { TrackResources(rejected.program); },
               "not a valid runtime value", message);
  };
  CheckRejected(0u, 12u,
                "ordinary sampling accepted SampleAdjust reserved scratch");
  CheckRejected(Decoder::ImageSampleFlagAdjust, 30u,
                "SampleAdjust canonicalization discarded border-mode bits");
}

// format_word: image descriptor dword 1 (format in bits 20..28); expected: the low FMASK word.
void TestFmaskLoadSpecializationFor(uint32_t format_word, uint32_t expected) {
  namespace Prospero = Libs::Graphics::Prospero;
  Fixture fixture;
  std::array<Value, 8> words;
  for (uint32_t i = 0; i < words.size(); i++) {
    words[i] = fixture.UserData(i);
  }
  const auto fmask = fixture.Image(words, 4);
  const auto active = fixture.Emit(ValueOpcode::IEqual32,
                                    {fixture.UserData(8), Value(0u)});
  MemoryInfo load;
  load.kind = ResourceKind::Image;
  load.image_dimension = Decoder::ImageDimension::Dim2D;
  load.image_address_components = 2;
  load.dmask = 1;
  const auto mapping = fixture.Emit(
      ValueOpcode::ImageRead, {fmask, fixture.ImageAddress(), active},
      fixture.AddMemory(load, 4));
  const auto ordinary = fixture.Image(
      {Value(0x2000u),
       Value(static_cast<uint32_t>(Prospero::BufferFormat::k8UInt) << 20u),
       Value(3u | (3u << 14u)),
       Value(Libs::Graphics::DstSel(4, 5, 6, 7) |
             (static_cast<uint32_t>(Prospero::ImageType::kColor2D) << 28u)),
       Value(0u), Value(0u), Value(0u), Value(0u)}, 8);
  const auto ordinary_flags = fixture.AddMemory(load, 8);
  const auto color = fixture.Emit(
      ValueOpcode::ImageRead, {ordinary, fixture.ImageAddress(), Value(true)},
      ordinary_flags);
  const auto output = fixture.Buffer(
      {Value(0x3000u), Value(0u), Value(12u), Value(0u)}, 12);
  MemoryInfo store;
  store.kind = ResourceKind::Buffer;
  Value result;
  for (uint32_t i = 0; i < 2; i++) {
    const auto value = fixture.Emit(
        ValueOpcode::CompositeExtractU32x4,
        {i == 0 ? mapping : color, Value(0u)});
    fixture.Emit(ValueOpcode::StoreBufferU32,
                 {output, Value(0u), Value(i * 4u), Value(0u), value, Value(true)},
                 fixture.AddMemory(store, 12 + i * 4u));
    if (i == 0) result = value;
  }
  fixture.PlanAndTrack();
  const auto plan = ExtractResourcePlan(fixture.program);
  std::array<uint32_t, 9> user_data{
      0x303ac300u, format_word, 0x021bc3bfu, 0x91800004u,
      0u, 0x00700000u, 0u, 0u};
  ResourceSnapshot snapshot;
  ResourceSpecialization specialization;
  Check(MaterializeResources(plan, {.user_data = user_data}, snapshot,
                             specialization),
        "FMASK resources did not materialize");
  ApplyResourceSpecialization(fixture.program, specialization);
  RemoveIdentities(fixture.program.blocks);
  EliminateDeadCode(fixture.program.blocks);
  Check(fixture.program.info.images.size() == 1 && snapshot.images.size() == 1 &&
            snapshot.images[0].dwords[0] == 0x2000u &&
            ordinary.Instruction()->Flags<uint32_t>() == 0 &&
            fixture.program.memory_info[ordinary_flags.index].resource == 0,
        "FMASK removal did not preserve the remaining image and runtime descriptor");
  const auto *vector = result.Instruction()->Arg(0).Resolve().TryInstruction();
  Check(vector != nullptr &&
            vector->GetOpcode() == ValueOpcode::CompositeConstructU32x4,
        "FMASK load did not lower to a value vector");
  result = vector->Arg(0);
  uint32_t value = 0;
  Check(SrtWalker(fixture.program, {.user_data = user_data}).Evaluate(result, value) &&
            value == expected,
        "FMASK load did not return the native sample-to-fragment mapping");
  user_data[8] = 1;
  Check(SrtWalker(fixture.program, {.user_data = user_data}).Evaluate(result, value) &&
            value == 0u,
        "inactive FMASK load did not preserve the execution mask");
  ShaderComputeInputInfo compute{};
  CollectShaderInfo(fixture.program, {.compute = &compute});
  AllocateBindings(fixture.program);
  const auto kind = DescriptorBindingForImage(fixture.program.info.images[0]);
  Check(kind.has_value() &&
            FindBinding(fixture.program.bindings, *kind)->resources ==
                std::vector<uint32_t>{0},
        "FMASK allocated an ordinary image descriptor");
  user_data[8] = 0;
  user_data[1] = static_cast<uint32_t>(Prospero::BufferFormat::k8UInt) << 20u;
  ResourceSpecialization rebound;
  Check(MaterializeResources(plan, {.user_data = user_data}, snapshot, rebound) &&
            rebound != specialization && snapshot.images.size() == 2,
        "rebinding FMASK as a texture reused the metadata specialization");
}

void TestFmaskLoadSpecialization() {
  // kFmask8_S4_F4: one fragment per sample, identity mapping.
  TestFmaskLoadSpecializationFor(0xca100000u, 0x76543210u);
  // kFmask8_S4_F2 (EQAA 4 samples / 2 fragments) without KYTY_EQAA_MIXED: the identity, as before.
  TestFmaskLoadSpecializationFor(0xca000000u, 0x76543210u);
  // With KYTY_EQAA_MIXED (usa-ratt/KytyPS5-GT7 18979e65b): sample i reads host sample i mod 2.
  Libs::Graphics::ShaderRecompiler::IR::SetEqaaFmaskMapForTesting(true);
  TestFmaskLoadSpecializationFor(0xca000000u, 0x10101010u);
  TestFmaskLoadSpecializationFor(0xca100000u, 0x76543210u);
  Libs::Graphics::ShaderRecompiler::IR::SetEqaaFmaskMapForTesting(false);
}

void TestGatherLodSamplerValidation() {
  for (const bool explicit_lod : {false, true}) {
    for (const bool reverse : {false, true}) {
      Fixture fixture;
      std::array<Value, 8> image_words;
      std::array<Value, 4> sampler_words;
      for (uint32_t i = 0; i < image_words.size(); i++)
        image_words[i] = fixture.UserData(i);
      for (uint32_t i = 0; i < sampler_words.size(); i++)
        sampler_words[i] = fixture.UserData(i + 8);
      for (uint32_t i = 0; i < 2; i++) {
        const bool lod = explicit_lod && i == (reverse ? 0u : 1u);
        MemoryInfo memory;
        memory.kind = ResourceKind::Image;
        memory.image_dimension = Decoder::ImageDimension::Dim2D;
        memory.image_sample_flags = lod ? Decoder::ImageSampleFlagLod
                                        : Decoder::ImageSampleFlagLevelZero;
        fixture.Emit(ValueOpcode::ImageGatherRaw,
                     {fixture.Image(image_words), fixture.Sampler(sampler_words),
                      fixture.ImageAddress(), image_words[1], image_words[3],
                      sampler_words[1], sampler_words[2]},
                     fixture.AddMemory(memory, i * 4));
      }
      fixture.PlanAndTrack();
      auto plan = ExtractResourcePlan(fixture.program);
      Check(plan.info.samplers.size() == 1 &&
                plan.info.samplers[0].gather_lod == explicit_lod,
            "shared sampler lost explicit gather validation or restricted LZ gather");
      std::array<uint32_t, 12> user_data{};
      user_data[0] = 0x1000u;
      user_data[1] = static_cast<uint32_t>(
          Libs::Graphics::Prospero::BufferFormat::k32Float) << 20u;
      user_data[3] = Libs::Graphics::DstSel(4, 5, 6, 7) |
          (static_cast<uint32_t>(Libs::Graphics::Prospero::ImageType::kColor2D) << 28u);
      user_data[9] = 0xfff000u;
      constexpr std::array sampler_controls{
          0u, 0x4001u, 1u << 26u, (1u << 26u) | 256u,
          (1u << 26u) | (1u << 14u), 2u << 26u, 3u << 26u};
      for (const auto control : sampler_controls) {
        user_data[10] = control;
        ResourceSnapshot snapshot;
        ResourceSpecialization specialization;
        // Linear mip filtering and LOD biases read the nearest mip instead of rejecting the
        // stage (upstream rejects them; that drops draws).
        Check(MaterializeResources(plan, {.user_data = user_data}, snapshot, specialization),
              "explicit gather rejected a sampler");
      }
    }
  }
}

void TestDynamicStorageMipTracking() {
  Fixture fixture;
  std::array<Value, 8> image_words;
  for (uint32_t index = 0; index < image_words.size(); index++) {
    image_words[index] = fixture.UserData(index);
  }
  const auto data = fixture.Emit(ValueOpcode::CompositeConstructU32x4,
                                 {Value(1u), Value(2u), Value(3u), Value(4u)});
  const auto AddStore = [&](uint32_t pc, bool has_mip, Value lod) {
    const auto handle = fixture.Image(image_words, pc);
    const auto address = fixture.Emit(
        ValueOpcode::MakeImageAddress,
        {Value(0u), Value(0u), lod, Value(0u), Value(0u), Value(0u), Value(0u),
         Value(0u), Value(0u), Value(0u), Value(0u), Value(0u), Value(0u)});
    MemoryInfo memory;
    memory.kind = ResourceKind::Image;
    memory.image_dimension = Decoder::ImageDimension::Dim2D;
    memory.image_address_components = has_mip ? 3u : 2u;
    memory.image_has_mip = has_mip;
    const auto flags = fixture.AddMemory(memory, pc);
    fixture.Emit(ValueOpcode::ImageWrite, {handle, address, data, Value(true)},
                 flags);
    return std::pair{handle, flags.index};
  };

  const auto plain = AddStore(4, false, Value(0u));
  const auto mip1 = AddStore(8, true, Value(1u));
  const auto mip2 = AddStore(12, true, Value(2u));
  const auto dynamic = AddStore(16, true, fixture.UserData(8));
  fixture.PlanAndTrack();
  auto resource_plan = ExtractResourcePlan(fixture.program);

  const auto &images = fixture.program.info.images;
  Check(images.size() == 2 && images[0].mip_mode == ImageMipMode::None &&
            images[0].mip_count == 1 &&
            images[1].mip_mode == ImageMipMode::Dynamic &&
            images[1].mip_count == 1,
        "storage mip writes did not share one dynamic logical resource");
  Check(plain.first.Instruction()->Flags<uint32_t>() == 0 &&
            mip1.first.Instruction()->Flags<uint32_t>() == 1 &&
            mip2.first.Instruction()->Flags<uint32_t>() == 1 &&
            dynamic.first.Instruction()->Flags<uint32_t>() == 1 &&
            fixture.program.memory_info[plain.second].resource == 0 &&
            fixture.program.memory_info[mip1.second].resource == 1 &&
            fixture.program.memory_info[mip2.second].resource == 1 &&
            fixture.program.memory_info[dynamic.second].resource == 1,
        "dynamic storage mip handles and memory metadata were not patched");

  DescriptorValue descriptor{};
  descriptor.dwords[0] = 0x1000u;
  descriptor.dwords[1] =
      static_cast<uint32_t>(
          Libs::Graphics::Prospero::BufferFormat::k32_32_32_32Float)
      << 20u;
  descriptor.dwords[2] = 3u | (3u << 14u);
  descriptor.dwords[3] =
      Libs::Graphics::DstSel(4, 5, 6, 7) | (1u << 12u) | (3u << 16u) |
      (static_cast<uint32_t>(Libs::Graphics::Prospero::ImageType::kColor2D)
       << 28u);
  descriptor.dwords[5] = 3u << 4u;
  descriptor.dword_count = 8;
  std::array<uint32_t, 9> user_data{};
  std::copy(descriptor.dwords.begin(), descriptor.dwords.end(),
            user_data.begin());
  user_data[8] = 2u;
  SrtRuntime runtime{.user_data = user_data};
  ResourceSnapshot snapshot;
  ResourceSpecialization specialization;
  Check(MaterializeResources(resource_plan, runtime, snapshot,
                             specialization),
        "dynamic storage resources did not materialize");
  ApplyResourceSpecialization(fixture.program, specialization);
  Check(fixture.program.info.images[1].mip_count == 3 &&
            snapshot.images.size() == fixture.program.info.images.size(),
        "base-1 through last-3 dynamic storage range was not specialized");
  ShaderComputeInputInfo compute{};
  CollectShaderInfo(fixture.program, {.compute = &compute});
  AllocateBindings(fixture.program);
  const auto storage_kind = DescriptorBindingForImage(images[0]);
  Check(storage_kind.has_value(), "storage image has no descriptor binding");
  const auto *storage_binding =
      FindBinding(fixture.program.bindings, *storage_kind);
  Check(storage_binding != nullptr &&
            storage_binding->resources == std::vector<uint32_t>({0, 1, 1, 1}),
        "dynamic storage mip descriptors were not expanded consecutively");

  Fixture null_fixture;
  const auto null_handle = null_fixture.Image(
      {Value(0u), Value(0u), Value(0u), Value(0u), Value(0u), Value(0u),
       Value(0u), Value(0u)});
  const auto null_address = null_fixture.Emit(
      ValueOpcode::MakeImageAddress,
      {Value(0u), Value(0u), null_fixture.UserData(0), Value(0u), Value(0u),
       Value(0u), Value(0u), Value(0u), Value(0u), Value(0u), Value(0u),
       Value(0u), Value(0u)});
  MemoryInfo null_memory;
  null_memory.kind = ResourceKind::Image;
  null_memory.image_dimension = Decoder::ImageDimension::Dim2D;
  null_memory.image_address_components = 3u;
  null_memory.image_has_mip = true;
  const auto null_data = null_fixture.Emit(
      ValueOpcode::CompositeConstructU32x4,
      {Value(1u), Value(2u), Value(3u), Value(4u)});
  null_fixture.Emit(ValueOpcode::ImageWrite,
                    {null_handle, null_address, null_data, Value(true)},
                    null_fixture.AddMemory(null_memory, 4));
  null_fixture.PlanAndTrack();
  auto null_plan = ExtractResourcePlan(null_fixture.program);
  ResourceSnapshot null_snapshot;
  ResourceSpecialization null_specialization;
  const std::array<uint32_t, 1> null_user_data{0u};
  Check(MaterializeResources(null_plan, {.user_data = null_user_data},
                             null_snapshot, null_specialization),
        "canonical null dynamic storage image did not materialize");
  ApplyResourceSpecialization(null_fixture.program, null_specialization);
  Check(null_fixture.program.info.images[0].mip_count == 1 &&
            null_snapshot.images.size() == 1,
        "canonical null dynamic storage image did not retain one descriptor");

  auto changed_user_data = user_data;
  changed_user_data[3] =
      (changed_user_data[3] & ~(0xfu << 16u)) | (2u << 16u);
  ResourceSnapshot changed_snapshot;
  ResourceSpecialization changed_specialization;
  Check(MaterializeResources(resource_plan, {.user_data = changed_user_data},
                             changed_snapshot, changed_specialization) &&
            changed_specialization != specialization,
        "a changed dynamic storage mip count reused the specialization key");
  changed_user_data[3] =
      (changed_user_data[3] & ~((0xfu << 12u) | (0xfu << 16u))) |
      (4u << 12u) | (3u << 16u);
  // Upstream bcf13e101: an inverted mip range is not a valid descriptor; it binds as null.
  Check(MaterializeResources(resource_plan, {.user_data = changed_user_data},
                             changed_snapshot, changed_specialization) &&
            !changed_snapshot.images.empty() &&
            std::ranges::all_of(changed_snapshot.images, [](const auto& image) {
              return std::ranges::all_of(image.dwords, [](uint32_t word) { return word == 0u; });
            }) &&
            std::ranges::all_of(changed_specialization.images,
                                [](const auto& image) { return image.mip_count == 1u; }) &&
            changed_specialization != specialization,
        "an inverted mip range was not normalized to a null image");
}

void TestSrtFlatteningAndRuntimeMemoization() {
  Fixture fixture;
  const auto base =
      fixture.Address(fixture.UserData(0), fixture.UserData(1), 4);
  MemoryInfo scalar;
  scalar.kind = ResourceKind::ScalarAddress;
  scalar.offset = 4;
  const auto read0 = fixture.Emit(ValueOpcode::LoadAddressU32,
                                  {base, Value(0u), Value(0u), Value(true)},
                                  fixture.AddMemory(scalar, 4));
  const auto descriptor0 =
      fixture.Buffer({read0, Value(0u), Value(64u), Value(0u)}, 12);
  const auto descriptor1 =
      fixture.Buffer({read0, Value(0u), Value(64u), Value(0u)}, 16);
  MemoryInfo buffer;
  buffer.kind = ResourceKind::Buffer;
  fixture.Emit(ValueOpcode::LoadBufferU32,
               {descriptor0, Value(0u), Value(0u), Value(0u), Value(true)},
               fixture.AddMemory(buffer, 12));
  fixture.Emit(ValueOpcode::LoadBufferU32,
               {descriptor1, Value(0u), Value(0u), Value(0u), Value(true)},
               fixture.AddMemory(buffer, 16));
  fixture.PlanAndTrack();

  Check(fixture.program.srt_reads.size() == 1,
        "shared typed scalar read did not receive one flat SRT slot");
  Check(fixture.program.info.buffers.size() == 1 &&
            !fixture.program.info.uses_dma,
        "planning-only scalar reads leaked into resource topology");
  Check(fixture.program.memory_info[0].planning_only,
        "canonical runtime scalar read was not marked planning-only");

  std::array<uint32_t, 2> user_data{0x1000u, 0u};
  TestMemory memory;
  memory.words[1] = 0xdeadbeefu;
  SrtRuntime runtime{.user_data = user_data,
                     .read_memory = ReadTestMemory,
                     .userdata = &memory};
  DescriptorValue descriptor;
  std::vector<uint32_t> flat;
  const uint32_t request = fixture.program.info.buffers[0].source;
  const auto refresh = [&](const ResourcePlan& plan) {
    SrtWalker walker(plan, runtime);
    return walker.EvaluateDescriptor(request, descriptor) && walker.RefreshFlatBuffer(flat);
  };
  Check(refresh(fixture.program), "typed runtime source evaluation failed");
  Check(descriptor.dwords[0] == 0xdeadbeefu &&
            flat == std::vector<uint32_t>{0xdeadbeefu} && memory.reads == 1,
        "descriptor and flat SRT evaluation did not share one memoized read");

  memory.reads = 0;
  memory.words[1] = 0x12345678u;
  Check(refresh(fixture.program) && descriptor.dwords[0] == 0x12345678u &&
            flat == std::vector<uint32_t>{0x12345678u} && memory.reads == 1,
        "repeated runtime evaluation reused stale scalar memory");

  memory.reads = 0;
  memory.fail_after = 0;
  Check(!refresh(fixture.program), "unavailable scalar memory was accepted");
  memory.fail_after = UINT32_MAX;
  Check(refresh(fixture.program) && descriptor.dwords[0] == 0x12345678u && memory.reads == 1,
        "failed runtime evaluation left a value marked as visiting");

  auto detached = ExtractResourcePlan(fixture.program);
  Check(refresh(detached), "detached resource plan did not evaluate");
  auto moved = std::move(detached);
  memory.reads = 0;
  memory.words[1] = 0x87654321u;
  Check(refresh(moved) && descriptor.dwords[0] == 0x87654321u && memory.reads == 1,
        "moving a cached resource plan lost its evaluation state");

  ShaderComputeInputInfo compute{};
  CollectShaderInfo(fixture.program, {.compute = &compute});
  AllocateBindings(fixture.program);
  Check(FindBinding(fixture.program.bindings,
                    DescriptorBindingKind::FlattenedSrt) != nullptr,
        "flattened typed SRT reads did not receive a binding");
}

void TestDynamicSrtReadRemainsExplicit() {
  Fixture fixture;
  const auto base =
      fixture.Address(fixture.UserData(0), fixture.UserData(1), 4);
  MemoryInfo scalar;
  scalar.kind = ResourceKind::ScalarAddress;
  const auto read =
      fixture.Emit(ValueOpcode::LoadAddressU32,
                   {base, fixture.UserData(2), Value(0u), Value(true)},
                   fixture.AddMemory(scalar, 4));
  const auto descriptor =
      fixture.Buffer({read, Value(0u), Value(64u), Value(0u)}, 8);
  MemoryInfo buffer;
  buffer.kind = ResourceKind::Buffer;
  fixture.Emit(ValueOpcode::LoadBufferU32,
               {descriptor, Value(0u), Value(0u), Value(0u), Value(true)},
               fixture.AddMemory(buffer, 8));
  fixture.PlanAndTrack();

  Check(fixture.program.srt_reads.empty() &&
            fixture.program.dynamic_reads.size() == 1 &&
            fixture.program.info.uses_dma,
        "dynamic scalar read was incorrectly flattened or lost");
  std::array<uint32_t, 3> user_data{0x1000u, 0u, 4u};
  TestMemory memory;
  memory.words[1] = 0xabcdef01u;
  SrtRuntime runtime{.user_data = user_data,
                     .read_memory = ReadTestMemory,
                     .userdata = &memory};
  DescriptorValue value;
  Check(SrtWalker(fixture.program, runtime).EvaluateDescriptor(fixture.program.info.buffers[0].source, value) &&
            value.dwords[0] == 0xabcdef01u && memory.reads == 1,
        "dynamic typed scalar descriptor source was not evaluated");

  ShaderComputeInputInfo compute{};
  CollectShaderInfo(fixture.program, {.compute = &compute});
  AllocateBindings(fixture.program);
  Check(FindBinding(fixture.program.bindings,
                    DescriptorBindingKind::FlattenedSrt) == nullptr &&
            FindBinding(fixture.program.bindings,
                        DescriptorBindingKind::BdaPagetable) != nullptr &&
            FindBinding(fixture.program.bindings,
                        DescriptorBindingKind::FaultBuffer) != nullptr,
        "dynamic scalar read received the wrong resource bindings");
  Check(fixture.program.bindings.memory_offset_dword ==
                fixture.program.bindings.user_data_registers.size() &&
            fixture.program.bindings.memory_offset_count == 1u &&
            fixture.program.bindings.ShaderDataDwords() ==
                fixture.program.bindings.memory_offset_dword + 1u,
        "unified memory-offset layout is inconsistent");
}

void TestPhiValidation() {
  Fixture fixture;
  auto *left = fixture.block;
  auto *right = fixture.AddBlock();
  auto *merge = fixture.AddBlock();
  left->AddBranch(merge);
  right->AddBranch(merge);
  auto &phi = merge->AppendNewInst(ValueOpcode::Phi, {},
                                   static_cast<uint64_t>(Type::U32));
  phi.AddPhiOperand(left, Value(1u));
  phi.AddPhiOperand(right, Value(2u));
  const auto word3 =
      fixture.Emit(ValueOpcode::UMin32, {Value(&phi), Value(0x100u)}, 0, merge);
  const auto handle = fixture.Emit(ValueOpcode::GetBufferResource,
                                   {Value(0u), Value(0u), Value(0u), word3},
                                   MemoryFlags{0, 20}, merge);
  MemoryInfo memory;
  memory.kind = ResourceKind::Buffer;
  fixture.Emit(ValueOpcode::LoadBufferU32,
               {handle, Value(0u), Value(0u), Value(0u), Value(true)},
               fixture.AddMemory(memory, 20), merge);

  BuildSrtPlan(fixture.program);
  CheckFatal([&] { TrackResources(fixture.program); }, "not a valid runtime value",
             "control-dependent descriptor phi was accepted");
  Check(!fixture.program.resource_tracking_complete &&
            fixture.program.info.buffers.empty() &&
            fixture.program.descriptor_sources.empty(),
        "control-dependent descriptor phi was not rejected transactionally");
}

ResourcePlan ConditionalSamplerPlan(bool diamond, bool reverse, bool reverse_phi,
                                    bool nonuniform = false,
                                    bool writable = false) {
  namespace CFG = Libs::Graphics::ShaderRecompiler::CFG;
  Fixture fixture(ShaderType::Pixel);
  auto *entry = fixture.block;
  auto *initial = diamond ? fixture.AddBlock() : entry;
  auto *alternate = fixture.AddBlock();
  auto *merge = fixture.AddBlock();
  const uint32_t alternate_id = diamond ? 2u : 1u;
  const uint32_t merge_id = alternate_id + 1;
  const uint32_t initial_target = diamond ? 1u : merge_id;
  entry->AddBranch(alternate);
  entry->AddBranch(diamond ? initial : merge);
  alternate->AddBranch(merge);
  if (diamond) {
    initial->AddBranch(merge);
    fixture.program.block_info[1].terminator = {
        .kind = CFG::TerminatorKind::Branch, .true_block = merge_id};
  }
  fixture.program.block_info[0].terminator = {
      .kind = CFG::TerminatorKind::ConditionalBranch,
      .true_block = reverse ? alternate_id : initial_target,
      .false_block = reverse ? initial_target : alternate_id};
  fixture.program.block_info[alternate_id].terminator = {
      .kind = CFG::TerminatorKind::Branch, .true_block = merge_id};
  fixture.program.block_info[merge_id].terminator.kind =
      CFG::TerminatorKind::Return;
  const auto control =
      fixture.Buffer({Value(0x2000u), Value(0u), Value(200u), Value(0u)});
  MemoryInfo scalar;
  scalar.kind = ResourceKind::ScalarBuffer;
  auto flag = fixture.Emit(ValueOpcode::ReadConstBuffer, {control, Value(196u)},
                           fixture.AddMemory(scalar, 0x498));
  if (nonuniform) {
    flag = fixture.Emit(ValueOpcode::LaneId);
  }
  fixture.program.block_info[0].condition =
      fixture.Emit(ValueOpcode::SGreaterThanEqual32, {flag, Value(0u)});
  if (writable) {
    MemoryInfo memory;
    memory.kind = ResourceKind::Buffer;
    fixture.Emit(
        ValueOpcode::StoreBufferU32,
        {control, Value(0u), Value(0u), Value(0u), Value(1u), Value(true)},
        fixture.AddMemory(memory, 0x170));
  }

  std::array<Value, 4> sampler_words;
  for (uint32_t word = 0; word < sampler_words.size(); ++word) {
    const auto read = [&](Block *block, uint32_t address, uint32_t pc) {
      const auto handle = fixture.Emit(ValueOpcode::GetAddressResource,
                                       {Value(address), Value(0u)}, 0, block);
      MemoryInfo memory;
      memory.kind = ResourceKind::ScalarAddress;
      memory.offset = word * 4;
      return fixture.Emit(ValueOpcode::LoadAddressU32,
                          {handle, Value(0u), Value(0u), Value(true)},
                          fixture.AddMemory(memory, pc), block);
    };
    // PS 2190adcc312b2e6e selects SRT+448 or SRT+480 before its sample at
    // 0x4d4.
    const auto first = read(initial, 0x1000 + 448, 0x4c8);
    const auto second = read(alternate, 0x1000 + 480, 0x4bc);
    auto &phi = merge->AppendNewInst(ValueOpcode::Phi, {},
                                     static_cast<uint64_t>(Type::U32));
    if (reverse_phi) {
      phi.AddPhiOperand(alternate, second);
      phi.AddPhiOperand(initial, first);
    } else {
      phi.AddPhiOperand(initial, first);
      phi.AddPhiOperand(alternate, second);
    }
    sampler_words[word] = Value(&phi);
  }
  fixture.block = merge;
  const auto image =
      fixture.Image({Value(0u), Value(0u), Value(0u), Value(0u), Value(0u),
                     Value(0u), Value(0u), Value(0u)});
  const auto address = fixture.ImageAddress();
  for (uint32_t use = 0; use < 2; ++use) {
    const auto sampler = fixture.Sampler(sampler_words);
    MemoryInfo sample;
    sample.kind = ResourceKind::Image;
    sample.image_dimension = Decoder::ImageDimension::Dim2D;
    const auto result =
        fixture.Emit(ValueOpcode::ImageSampleRaw, {image, sampler, address},
                     fixture.AddMemory(sample, 0x4d4));
    fixture.Emit(ValueOpcode::ReferenceU32,
                 {fixture.Emit(ValueOpcode::CompositeExtractU32x4,
                               {result, Value(0u)})});
  }
  fixture.PlanAndTrack();
  Check(fixture.program.value_storage.size() == 4,
        "repeated sampler uses retained duplicate planning selections");
  Check(sampler_words[0].ResolveInstruction()->GetOpcode() == ValueOpcode::Phi,
        "host descriptor selection changed the GPU Phi");
  EliminateDeadCode(fixture.program.blocks);
  ValidateProgram(fixture.program, true);
  return ExtractResourcePlan(fixture.program);
}

void TestConditionalSamplerPhi() {
  for (const bool diamond : {false, true}) {
    for (const bool reverse : {false, true}) {
      for (const bool reverse_phi : {false, true}) {
        auto plan = ConditionalSamplerPlan(diamond, reverse, reverse_phi);
        const auto source = plan.info.samplers[0].source;
        LinearTestMemory memory;
        for (uint32_t word = 448 / 4; word < (480 + 16) / 4; ++word) {
          memory.words[word] = 0x400u + word;
        }
        const SrtRuntime runtime{.read_memory = ReadLinearTestMemory,
                                 .userdata = &memory,
                                 .read_specialization_memory =
                                     ReadLinearTestMemory};
        // Sampler selection compares a signed value against zero.
        for (const auto flag : {-1, 0, 1, INT32_MIN, INT32_MAX}) {
          memory.words[(0x1000 + 196) / 4] = std::bit_cast<uint32_t>(flag);
          const uint32_t first = (flag < 0) != reverse ? 480 / 4 : 448 / 4;
          memory.fail_address = 0x1000 + (first == 448 / 4 ? 480u : 448u);
          DescriptorValue selected;
          SrtWalker clean(plan, CleanRuntime(runtime));
          Check(SrtWalker(plan, runtime, {}, &clean).EvaluateDescriptor(source, selected),
                "conditional sampler did not survive detached plan lifetime");
          for (uint32_t word = 0; word < 4; ++word) {
            Check(selected.dwords[word] == memory.words[first + word],
                  "conditional sampler chose the wrong incoming descriptor");
          }
        }
        DescriptorValue selected;
        auto no_clean_reader = runtime;
        no_clean_reader.read_specialization_memory = nullptr;
        {
          SrtWalker clean(plan, CleanRuntime(no_clean_reader));
          Check(!SrtWalker(plan, no_clean_reader, {}, &clean).EvaluateDescriptor(source, selected),
                "conditional sampler used unchecked memory for its predicate");
        }
        memory.fail_address = 0x2000 + 196;
        {
          SrtWalker clean(plan, CleanRuntime(runtime));
          Check(!SrtWalker(plan, runtime, {}, &clean).EvaluateDescriptor(source, selected),
                "conditional sampler ignored unavailable coherent predicate memory");
        }
      }
    }
    CheckFatal([&] { ConditionalSamplerPlan(diamond, false, false, true); },
               "not a valid runtime value",
               "nonuniform sampler selection was accepted");
    CheckFatal(
        [&] { ConditionalSamplerPlan(diamond, false, false, false, true); },
        "not a valid runtime value",
        "shader-written sampler predicate was accepted");
  }
}

void TestGuardedSamplerPhi() {
  namespace CFG = Libs::Graphics::ShaderRecompiler::CFG;
  const auto make_plan = [](bool take_true, bool reverse_phi, bool bypass,
                            bool mismatched, bool ambiguous) {
    Fixture fixture(ShaderType::Pixel);
    auto *entry = fixture.block;
    auto *loaded = fixture.AddBlock();
    auto *merge = fixture.AddBlock();
    auto *sample = fixture.AddBlock();
    auto *exit = fixture.AddBlock();
    entry->AddBranch(loaded);
    entry->AddBranch(merge);
    loaded->AddBranch(merge);
    merge->AddBranch(sample);
    merge->AddBranch(exit);
    sample->AddBranch(exit);
    if (bypass) exit->AddBranch(sample);
    const auto lane = fixture.Emit(ValueOpcode::LaneId);
    const auto predicate = fixture.Emit(ValueOpcode::IEqual32, {lane, Value(0u)});
    fixture.program.block_info[0].condition = predicate;
    fixture.program.block_info[0].terminator = {
        .kind = CFG::TerminatorKind::ConditionalBranch,
        .true_block = 1u, .false_block = 2u};
    fixture.program.block_info[1].terminator = {
        .kind = CFG::TerminatorKind::Branch, .true_block = 2u};
    auto &guard = merge->AppendNewInst(ValueOpcode::Phi, {},
                                       static_cast<uint64_t>(Type::U1));
    guard.AddPhiOperand(entry, ambiguous ? predicate : Value(!take_true));
    guard.AddPhiOperand(mismatched ? sample : loaded, predicate);
    fixture.program.block_info[2].condition = Value(&guard);
    fixture.program.block_info[2].terminator = {
        .kind = CFG::TerminatorKind::ConditionalBranch,
        .true_block = take_true ? 3u : 4u,
        .false_block = take_true ? 4u : 3u};
    fixture.program.block_info[3].terminator = {
        .kind = CFG::TerminatorKind::Branch, .true_block = 4u};
    fixture.program.block_info[4].terminator = {
        .kind = bypass ? CFG::TerminatorKind::Branch : CFG::TerminatorKind::Return,
        .true_block = 3u};
    std::array<Value, 4> words;
    for (uint32_t word = 0; word < words.size(); ++word) {
      // An arbitrary excluded value proves this is control-flow reasoning, not null filtering.
      const auto first = Value(0xbad000u + word);
      const auto second = fixture.UserData(word);
      auto &phi = merge->AppendNewInst(ValueOpcode::Phi, {},
                                       static_cast<uint64_t>(Type::U32));
      phi.AddPhiOperand(reverse_phi ? loaded : entry, reverse_phi ? second : first);
      phi.AddPhiOperand(reverse_phi ? entry : loaded, reverse_phi ? first : second);
      words[word] = Value(&phi);
    }
    fixture.block = sample;
    const auto image = fixture.Image({Value(0u), Value(0u), Value(0u), Value(0u),
                                      Value(0u), Value(0u), Value(0u), Value(0u)});
    const auto sampler = fixture.Sampler(words);
    MemoryInfo memory;
    memory.kind = ResourceKind::Image;
    memory.image_dimension = Decoder::ImageDimension::Dim2D;
    fixture.Emit(ValueOpcode::ImageSampleRaw,
                  {image, sampler, fixture.ImageAddress()},
                  fixture.AddMemory(memory, 0x2a0));
    fixture.PlanAndTrack();
    Check(words[0].ResolveInstruction()->GetOpcode() == ValueOpcode::Phi,
          "guarded host descriptor selection rewrote the GPU Phi");
    return ExtractResourcePlan(fixture.program);
  };
  for (const bool take_true : {false, true}) {
    for (const bool reverse_phi : {false, true}) {
      auto plan = make_plan(take_true, reverse_phi, false, false, false);
      const std::array<uint32_t, 4> user_data{0x444u, 0x555u, 0x666u, 0x777u};
      DescriptorValue selected;
      Check(SrtWalker(plan, {.user_data = user_data}).EvaluateDescriptor(
                plan.info.samplers[0].source, selected) &&
                std::equal(user_data.begin(), user_data.end(), selected.dwords.begin()),
            "guarded sampler did not match descriptor and predicate predecessors");
    }
  }
  CheckFatal([&] { make_plan(true, false, true, false, false); },
              "not a valid runtime value", "sampler guard accepted an unguarded path");
  CheckFatal([&] { make_plan(true, false, false, true, false); },
              "not a valid runtime value", "sampler guard ignored predecessor identity");
  CheckFatal([&] { make_plan(true, false, false, false, true); },
              "not a valid runtime value", "sampler guard discarded a reachable alternative");
}

void TestLoopCycleEnteredThroughRuntimeValue() {
  Fixture fixture;
  auto *entry = fixture.block;
  auto *loop = fixture.AddBlock();
  const auto initial = fixture.UserData(0);
  entry->AddBranch(loop);
  loop->AddBranch(loop);
  auto &phi = loop->AppendNewInst(ValueOpcode::Phi, {},
                                  static_cast<uint64_t>(Type::U32));
  const auto carried = fixture.Emit(ValueOpcode::BitwiseAnd32,
                                    {Value(&phi), Value(0xffffffffu)}, 0, loop);
  phi.AddPhiOperand(entry, initial);
  phi.AddPhiOperand(loop, carried);
  fixture.Emit(ValueOpcode::GetBufferResource,
               {carried, Value(0u), Value(0u), Value(0u)}, MemoryFlags{0, 12},
               loop);

  BuildSrtPlan(fixture.program);
}

// A loop walks linked records, as a BVH traversal walks instance records: the record pointer is
// loop-carried, and an S_BUFFER_LOAD reads through a V# stored in the current record.
// KYTY_SRT_VARIANT_READS (variant_reads) must keep the record reads out of the flat SRT buffer,
// which is evaluated before the dispatch, and read that V# through BDA.
std::unique_ptr<Fixture> MakeLoopVariantRecordFixture(bool variant_reads) {
  namespace CFG = Libs::Graphics::ShaderRecompiler::CFG;
  auto fixture = std::make_unique<Fixture>();
  auto *entry = fixture->block;
  auto *loop = fixture->AddBlock();
  auto *exit = fixture->AddBlock();
  entry->AddBranch(loop);
  loop->AddBranch(loop);
  loop->AddBranch(exit);
  fixture->program.block_info[0].terminator = {.kind = CFG::TerminatorKind::Branch,
                                               .true_block = 1u};
  fixture->program.block_info[1].terminator = {
      .kind = CFG::TerminatorKind::ConditionalBranch, .true_block = 1u, .false_block = 2u};
  fixture->program.block_info[2].terminator = {.kind = CFG::TerminatorKind::Return};

  const auto root_low = fixture->UserData(0);
  const auto root_high = fixture->UserData(1);
  auto &low = loop->AppendNewInst(ValueOpcode::Phi, {}, static_cast<uint64_t>(Type::U32));
  auto &high = loop->AppendNewInst(ValueOpcode::Phi, {}, static_cast<uint64_t>(Type::U32));
  fixture->block = loop;
  const auto record = fixture->Address(Value(&low), Value(&high), 0x10);
  const auto read = [&](uint32_t offset, uint32_t pc) {
    MemoryInfo scalar;
    scalar.kind = ResourceKind::ScalarAddress;
    scalar.offset = offset;
    return fixture->Emit(ValueOpcode::LoadAddressU32,
                         {record, Value(0u), Value(0u), Value(true)},
                         fixture->AddMemory(scalar, pc));
  };
  const auto next_low = read(0u, 0x10);
  const auto next_high = read(4u, 0x10);
  const auto handle = fixture->Buffer(
      {read(16u, 0x14), read(20u, 0x14), read(24u, 0x14), read(28u, 0x14)}, 0x18);
  MemoryInfo scalar_buffer;
  scalar_buffer.kind = ResourceKind::ScalarBuffer;
  scalar_buffer.offset = 8u;
  fixture->Emit(ValueOpcode::ReadConstBuffer, {handle, Value(0u)},
                fixture->AddMemory(scalar_buffer, 0x18));
  fixture->program.block_info[1].condition =
      fixture->Emit(ValueOpcode::INotEqual32, {fixture->UserData(2), Value(0u)});
  low.AddPhiOperand(entry, root_low);
  low.AddPhiOperand(loop, next_low);
  high.AddPhiOperand(entry, root_high);
  high.AddPhiOperand(loop, next_high);
  BuildSrtPlan(fixture->program, variant_reads);
  return fixture;
}

void TestLoopVariantRecordReads() {
  std::array<uint32_t, 3> user_data{0x1000u, 0u, 4u};
  TestMemory memory;
  SrtRuntime runtime{.user_data = user_data,
                     .read_memory = ReadTestMemory,
                     .userdata = &memory,
                     .read_specialization_memory = ReadTestMemory};

  // Default: the record reads get flat slots, whose evaluation before the dispatch cannot follow
  // the loop, so the dispatch's resources never materialize (and it is dropped).
  {
    auto fixture = MakeLoopVariantRecordFixture(false);
    Check(fixture->program.srt_reads.size() == 6u && fixture->program.dynamic_reads.empty(),
          "loop-carried record reads were not flattened by default");
    TrackResources(fixture->program);
    Check(fixture->program.info.buffers.size() == 1u,
          "flattened record V# was not a bound buffer by default");
    const auto plan = ExtractResourcePlan(fixture->program);
    ResourceSnapshot snapshot;
    ResourceSpecialization specialization;
    Check(!MaterializeResources(plan, runtime, snapshot, specialization),
          "a flat slot behind a loop-variant pointer materialized");
  }

  // Variant reads: no flat slot depends on the loop, the S_BUFFER_LOAD needs a runtime V#, and
  // tracking without indirect scalar buffers rejects it as before.
  {
    auto fixture = MakeLoopVariantRecordFixture(true);
    Check(fixture->program.srt_reads.empty() && fixture->program.dynamic_reads.size() == 6u,
          "loop-carried record reads were flattened with variant reads");
    CheckFatal([&] { TrackResources(fixture->program); }, "not a valid runtime value",
               "a runtime S_BUFFER_LOAD V# was accepted without indirect scalar buffers");
  }
  {
    auto fixture = MakeLoopVariantRecordFixture(true);
    Check(TrackResources(fixture->program, true) == UINT32_MAX,
          "a runtime S_BUFFER_LOAD V# was reported unresolved");
    const auto read = std::ranges::find_if(fixture->program.memory_info, [](const MemoryInfo &m) {
      return m.offset == 8u && m.data_bits == 32u && m.kind == ResourceKind::IndirectBuffer;
    });
    Check(read != fixture->program.memory_info.end() && fixture->program.info.buffers.empty() &&
              fixture->program.descriptor_sources.empty() && fixture->program.info.uses_dma,
          "runtime S_BUFFER_LOAD V# did not become a BDA read");
    const auto plan = ExtractResourcePlan(fixture->program);
    ResourceSnapshot snapshot;
    ResourceSpecialization specialization;
    memory.reads = 0u;
    Check(MaterializeResources(plan, runtime, snapshot, specialization) && memory.reads == 0u,
          "loop-variant record reads were evaluated before the dispatch");
    ShaderComputeInputInfo compute{};
    CollectShaderInfo(fixture->program, {.compute = &compute});
    AllocateBindings(fixture->program);
    Check(FindBinding(fixture->program.bindings, DescriptorBindingKind::FlattenedSrt) == nullptr &&
              FindBinding(fixture->program.bindings, DescriptorBindingKind::BdaPagetable) !=
                  nullptr,
          "runtime record reads received the wrong resource bindings");
  }
}

// Variant reads with a T# read from a loop-carried record: images have no BDA path, so tracking
// reports the first such use and the program is dropped (as its failing flat slots dropped it
// before), instead of failing.
void TestLoopVariantImageIsDropped() {
  auto fixture = MakeLoopVariantRecordFixture(true);
  auto &loop = *fixture->program.blocks[1];
  fixture->block = &loop;
  const auto *record =
      fixture->program.dynamic_reads.front().ResolveInstruction()->Arg(0).ResolveInstruction();
  std::array<Value, 8> words;
  for (uint32_t word = 0; word < words.size(); ++word) {
    MemoryInfo scalar;
    scalar.kind = ResourceKind::ScalarAddress;
    scalar.offset = 32u + word * sizeof(uint32_t);
    words[word] = fixture->Emit(ValueOpcode::LoadAddressU32,
                                {Value(const_cast<Inst *>(record)), Value(0u), Value(0u), Value(true)},
                                fixture->AddMemory(scalar, 0x40));
  }
  MemoryInfo load;
  load.kind = ResourceKind::Image;
  load.image_dimension = Decoder::ImageDimension::Dim2D;
  fixture->Emit(ValueOpcode::ImageRead,
                {fixture->Image(words, 0x44), fixture->ImageAddress(), Value(true)},
                fixture->AddMemory(load, 0x44));
  // Plan again with the image in place (the fixture planned before it existed; with variant
  // reads that plan patched nothing).
  BuildSrtPlan(fixture->program, true);
  Check(TrackResources(fixture->program, true) == 0x44u,
        "a loop-variant T# was not reported for dropping");
}

// Variant reads leave loop-invariant pointers alone: a phi that only carries its entry value is
// still evaluated before the dispatch through a flat slot.
void TestLoopInvariantReadsStayFlat() {
  Fixture fixture;
  auto *entry = fixture.block;
  auto *loop = fixture.AddBlock();
  entry->AddBranch(loop);
  loop->AddBranch(loop);
  auto &low = loop->AppendNewInst(ValueOpcode::Phi, {}, static_cast<uint64_t>(Type::U32));
  low.AddPhiOperand(entry, fixture.UserData(0));
  low.AddPhiOperand(loop, Value(&low));
  fixture.block = loop;
  const auto table = fixture.Address(Value(&low), fixture.UserData(1), 4);
  MemoryInfo scalar;
  scalar.kind = ResourceKind::ScalarAddress;
  const auto word = fixture.Emit(ValueOpcode::LoadAddressU32,
                                 {table, Value(0u), Value(0u), Value(true)},
                                 fixture.AddMemory(scalar, 4));
  const auto handle = fixture.Buffer({word, Value(0u), Value(64u), Value(0u)}, 8);
  MemoryInfo buffer;
  buffer.kind = ResourceKind::Buffer;
  fixture.Emit(ValueOpcode::LoadBufferU32,
               {handle, Value(0u), Value(0u), Value(0u), Value(true)},
               fixture.AddMemory(buffer, 8));
  BuildSrtPlan(fixture.program, true);
  TrackResources(fixture.program, true);
  Check(fixture.program.srt_reads.size() == 1u && fixture.program.dynamic_reads.empty() &&
            fixture.program.info.buffers.size() == 1u,
        "a loop-invariant pointer read lost its flat slot with variant reads");
}

void TestInvariantLoopPhi() {
  Fixture fixture;
  auto *entry = fixture.block;
  auto *loop = fixture.AddBlock();
  entry->AddBranch(loop);
  loop->AddBranch(loop);
  const auto invariant = fixture.UserData(0);
  auto &phi = loop->AppendNewInst(ValueOpcode::Phi, {},
                                  static_cast<uint64_t>(Type::U32));
  phi.AddPhiOperand(entry, invariant);
  phi.AddPhiOperand(loop, Value(&phi));
  const auto handle = fixture.Emit(
      ValueOpcode::GetBufferResource,
      {Value(&phi), Value(0u), Value(0u), Value(0u)}, MemoryFlags{0, 4}, loop);
  MemoryInfo memory;
  memory.kind = ResourceKind::Buffer;
  fixture.Emit(ValueOpcode::LoadBufferU32,
               {handle, Value(0u), Value(0u), Value(0u), Value(true)},
               fixture.AddMemory(memory, 4), loop);
  fixture.PlanAndTrack();

  std::array<uint32_t, 1> user_data{0x12345678u};
  SrtRuntime runtime{.user_data = user_data};
  DescriptorValue descriptor;
  Check(SrtWalker(fixture.program, runtime).EvaluateDescriptor(fixture.program.info.buffers[0].source, descriptor) &&
            descriptor.dwords[0] == user_data[0],
        "loop-invariant descriptor phi was not evaluated through typed SSA");
}

void TestBufferStoreUsesItsOwnActiveValue() {
  Fixture fixture;
  const auto lane = fixture.Emit(ValueOpcode::GetBuiltin,
      {Value(static_cast<uint32_t>(StageInputKind::LocalInvocationId)), Value(0u)});
  const auto guard = fixture.Emit(ValueOpcode::ULessThan32, {lane, Value(16u)});
  const auto other_guard = fixture.Emit(ValueOpcode::ULessThan32, {lane, Value(32u)});
  const auto inner = fixture.Emit(ValueOpcode::SelectU32, {guard, Value(9u), lane});
  const auto data = fixture.Emit(ValueOpcode::SelectU32, {guard, inner, lane});
  const auto handle = fixture.Buffer({Value(0x1000u), Value(4u << 16u),
                                       Value(64u), Value(0x16204u)});
  MemoryInfo memory;
  memory.kind = ResourceKind::Buffer;
  const auto store = [&](Value active) {
    return fixture.Emit(ValueOpcode::StoreBufferU32,
        {handle, Value(0u), Value(0u), Value(0u), data, active},
        fixture.AddMemory(memory, 0));
  };
  const auto matching = store(guard);
  const auto different = store(other_guard);
  ConstantPropagationPass(fixture.program.blocks);
  Check(matching.Instruction()->Arg(4).Resolve() == Value(9u),
        "buffer store retained data from its inactive lanes");
  Check(different.Instruction()->Arg(4).Resolve() == data.Resolve() &&
            data.Resolve().Instruction()->GetOpcode() == ValueOpcode::SelectU32,
        "buffer store changed a shared value outside its own EXEC mask");
}

void TestDmaAddressMaterialization() {
  Fixture fixture;
  const auto based =
      fixture.Address(fixture.UserData(0), fixture.UserData(1), 4);
  MemoryInfo global;
  global.kind = ResourceKind::Global;
  global.offset = static_cast<uint32_t>(-8);
  fixture.Emit(ValueOpcode::LoadAddressU32,
               {based, Value(0u), Value(0u), Value(true)},
               fixture.AddMemory(global, 4));

  const auto undef = fixture.Emit(ValueOpcode::UndefU32);
  const auto unbased = fixture.Address(undef, undef, 8);
  MemoryInfo flat;
  flat.kind = ResourceKind::Flat;
  flat.address_is_full = true;
  fixture.Emit(ValueOpcode::StoreAddressU32,
               {unbased, Value(0u), Value(0u), Value(9u), Value(true)},
               fixture.AddMemory(flat, 8));
  fixture.PlanAndTrack();
  auto resource_plan = ExtractResourcePlan(fixture.program);

  Check(fixture.program.info.uses_dma,
        "typed address operations did not enable DMA");
  std::array<uint32_t, 2> user_data{0x2008u, 0u};
  SrtRuntime runtime{.user_data = user_data};
  ResourceSnapshot snapshot;
  ResourceSpecialization specialization;
  Check(MaterializeResources(resource_plan, runtime, snapshot,
                             specialization),
        "DMA shader resources did not materialize");
  ApplyResourceSpecialization(fixture.program, specialization);
}

void TestWritableFlatAddressOwnership() {
  for (const auto kind : {ResourceKind::Flat, ResourceKind::Global}) {
    for (const bool enabled : {false, true}) {
      Fixture fixture;
      const auto address = fixture.Address(fixture.UserData(0), fixture.UserData(1), 4);
      MemoryInfo memory;
      memory.kind = kind;
      memory.address_is_full = kind == ResourceKind::Flat;
      fixture.Emit(ValueOpcode::StoreAddressU32,
                   {address, Value(0u), Value(0u), Value(0x12345678u), Value(true)},
                   fixture.AddMemory(memory, 4));
      BuildSrtPlan(fixture.program);
      TrackResources(fixture.program, false, enabled);
      Check(fixture.program.info.uses_dma && fixture.program.has_address_writes &&
                fixture.program.info.bda_writes == enabled,
            "address stores did not honor BDA write ownership");
    }
  }
}

void TestDynamicFlatAddressesUseDma() {
  Fixture fixture;
  const auto low_root = fixture.UserData(0);
  const auto high_root = fixture.UserData(1);
  const auto active =
      fixture.Emit(ValueOpcode::INotEqual32, {fixture.UserData(2), Value(0u)});
  const auto inactive_low = fixture.Emit(ValueOpcode::UndefU32);
  const auto inactive_high = fixture.Emit(ValueOpcode::UndefU32);
  const auto low =
      fixture.Emit(ValueOpcode::SelectU32, {active, low_root, inactive_low});
  const auto high =
      fixture.Emit(ValueOpcode::SelectU32, {active, high_root, inactive_high});
  const auto address = fixture.Address(low, high, 0xa4);
  MemoryInfo flat;
  flat.kind = ResourceKind::Flat;
  flat.address_is_full = true;
  fixture.Emit(ValueOpcode::LoadAddressU8, {address, low, high, active},
               fixture.AddMemory(flat, 0xa4));
  fixture.PlanAndTrack();
  auto resource_plan = ExtractResourcePlan(fixture.program);

  Check(fixture.program.info.uses_dma,
        "exec-masked FLAT address did not enable DMA");
  std::array<uint32_t, 3> user_data{0x23456780u, 1u, 1u};
  SrtRuntime runtime{.user_data = user_data};
  ResourceSnapshot snapshot;
  ResourceSpecialization specialization;
  Check(MaterializeResources(resource_plan, runtime, snapshot,
                             specialization),
        "exec-masked FLAT shader resources did not materialize");

  Fixture mismatch;
  const auto mismatch_active = mismatch.Emit(ValueOpcode::INotEqual32,
                                             {mismatch.UserData(2), Value(0u)});
  const auto other_active =
      mismatch.Emit(ValueOpcode::LogicalNot, {mismatch_active});
  const auto mismatch_low = mismatch.Emit(
      ValueOpcode::SelectU32, {mismatch_active, mismatch.UserData(0),
                               mismatch.Emit(ValueOpcode::UndefU32)});
  const auto mismatch_high = mismatch.Emit(
      ValueOpcode::SelectU32, {mismatch_active, mismatch.UserData(1),
                               mismatch.Emit(ValueOpcode::UndefU32)});
  const auto mismatch_address =
      mismatch.Address(mismatch_low, mismatch_high, 0xa4);
  mismatch.Emit(ValueOpcode::LoadAddressU8,
                {mismatch_address, mismatch_low, mismatch_high, other_active},
                mismatch.AddMemory(flat, 0xa4));
  mismatch.PlanAndTrack();
  Check(mismatch.program.info.uses_dma,
        "dynamic FLAT address did not enable DMA");
}

void TestBufferSwizzleSpecialization() {
  Fixture fixture;
  const auto handle = fixture.Buffer({fixture.UserData(0), fixture.UserData(1),
                                      fixture.UserData(2), fixture.UserData(3)},
                                     4);
  MemoryInfo memory;
  memory.kind = ResourceKind::Buffer;
  memory.formatted = true;
  fixture.Emit(ValueOpcode::LoadBufferU32,
               {handle, Value(0u), Value(0u), Value(0u), Value(true)},
               fixture.AddMemory(memory, 4));
  fixture.PlanAndTrack();
  auto resource_plan = ExtractResourcePlan(fixture.program);

  constexpr auto swizzle = Libs::Graphics::DstSel(4, 5, 0, 1);
  std::array<uint32_t, 4> user_data{
      0, 16u << 16u, 1,
      swizzle |
          (static_cast<uint32_t>(
               Libs::Graphics::Prospero::BufferFormat::k32_32Float)
           << 12u) |
          (1u << 24u)};
  SrtRuntime runtime{.user_data = user_data};
  ResourceSnapshot snapshot;
  ResourceSpecialization specialization;
  Check(MaterializeResources(resource_plan, runtime, snapshot,
                             specialization),
        "buffer resources did not materialize");
  ApplyResourceSpecialization(fixture.program, specialization);
  Check(fixture.program.info.buffers[0].descriptor_swizzle == swizzle &&
            specialization.buffers[0].descriptor_swizzle == swizzle,
        "buffer destination selectors were not specialized");

  user_data[3] ^= 1u << 9u;
  ResourceSnapshot changed_snapshot;
  ResourceSpecialization changed_specialization;
  Check(MaterializeResources(resource_plan, runtime, changed_snapshot,
                             changed_specialization) &&
            changed_specialization != specialization,
        "buffer swizzle change did not select a new specialization key");
}

enum class ConditionalBufferUse { Optional, Shared, Loop, Writable };

ResourcePlan ConditionalBufferPlan(ConditionalBufferUse use) {
  namespace CFG = Libs::Graphics::ShaderRecompiler::CFG;
  Fixture fixture;
  auto *entry = fixture.block;
  auto *optional = fixture.AddBlock();
  auto *done = fixture.AddBlock();
  auto *condition_block = entry;
  uint32_t condition_index = 0;
  fixture.program.block_info[0].id = 11;
  fixture.program.block_info[1].id = 27;
  fixture.program.block_info[2].id = 42;
  if (use == ConditionalBufferUse::Loop) {
    condition_block = fixture.AddBlock();
    condition_index = 3;
    fixture.program.block_info[3].id = 55;
    fixture.program.block_info[0].terminator = {
        .kind = CFG::TerminatorKind::Branch, .true_block = 55};
    entry->AddBranch(condition_block);
  }
  condition_block->AddBranch(optional);
  condition_block->AddBranch(done);
  optional->AddBranch(use == ConditionalBufferUse::Loop ? condition_block : done);
  fixture.program.block_info[condition_index].terminator = {
      .kind = CFG::TerminatorKind::ConditionalBranch,
      .true_block = 27, .false_block = 42};
  fixture.program.block_info[1].terminator = {
      .kind = CFG::TerminatorKind::Branch,
      .true_block = use == ConditionalBufferUse::Loop ? 55u : 42u};

  const auto control = fixture.Buffer(
      {fixture.UserData(0), fixture.UserData(1), fixture.UserData(2),
       fixture.UserData(3)}, 4);
  MemoryInfo scalar;
  scalar.kind = ResourceKind::ScalarBuffer;
  auto flag = fixture.Emit(ValueOpcode::ReadConstBuffer,
                           {control, Value(0u)}, fixture.AddMemory(scalar, 4));
  if (use == ConditionalBufferUse::Loop) {
    auto &phi = condition_block->AppendNewInst(ValueOpcode::Phi, {},
                                               static_cast<uint64_t>(Type::U32));
    phi.AddPhiOperand(entry, flag);
    phi.AddPhiOperand(optional, Value(1u));
    flag = Value(&phi);
  }
  fixture.program.block_info[condition_index].condition =
      fixture.Emit(ValueOpcode::INotEqual32, {flag, Value(0u)}, 0, condition_block);

  const auto payload = fixture.Buffer(
      {fixture.UserData(4), fixture.UserData(5), fixture.UserData(6),
       fixture.UserData(7)}, 8);
  MemoryInfo vector;
  vector.kind = ResourceKind::Buffer;
  const auto load = [&](Block *block) {
    fixture.Emit(ValueOpcode::LoadBufferU32,
                 {payload, Value(0u), Value(0u), Value(0u), Value(true)},
                 fixture.AddMemory(vector, 8), block);
  };
  load(optional);
  if (use == ConditionalBufferUse::Shared) {
    load(done);
  }
  if (use == ConditionalBufferUse::Writable) {
    fixture.Emit(ValueOpcode::StoreBufferU32,
                 {control, Value(0u), Value(0u), Value(0u), Value(1u),
                  Value(true)}, fixture.AddMemory(vector, 12));
  }
  fixture.PlanAndTrack();
  return ExtractResourcePlan(fixture.program);
}

void TestConditionalBufferMaterialization() {
  auto plan = ConditionalBufferPlan(ConditionalBufferUse::Optional);
  // GTA III leaves packet words in s[12:15] when its scalar control word is zero.
  std::array<uint32_t, 8> user_data{
      0x1000, 16u << 16u, 1, 0x4dfac,
      0xc0107600, 0x8c, 0x97730000, 0x100020};
  TestMemory memory;
  SrtRuntime runtime{.user_data = user_data, .userdata = &memory,
                     .read_specialization_memory = ReadTestMemory};
  ResourceSnapshot snapshot;
  ResourceSpecialization specialization;
  Check(MaterializeResources(plan, runtime, snapshot, specialization) &&
            snapshot.buffers.size() == 2 &&
            snapshot.buffers[1].dword_count == 4 &&
            snapshot.buffers[1].dwords == std::array<uint32_t, 8>{},
        "untaken scalar branch materialized stale buffer words");
  Check(snapshot.user_data == std::vector<uint32_t>(user_data.begin(), user_data.end()),
        "resource reachability changed native shader user data");

  runtime.user_data = std::span(user_data).first(4);
  Check(MaterializeResources(plan, runtime, snapshot, specialization),
        "untaken branch evaluated its unavailable descriptor");
  memory.words[0] = 1;
  Check(!MaterializeResources(plan, runtime, snapshot, specialization),
        "taken branch accepted an unavailable descriptor");

  runtime.user_data = user_data;
  const auto CheckActive = [&] {
    Check(MaterializeResources(plan, runtime, snapshot, specialization) &&
              snapshot.buffers.size() == 2 &&
              std::equal(user_data.begin() + 4, user_data.end(),
                         snapshot.buffers[1].dwords.begin()),
          "potentially executed buffer descriptor was discarded");
  };
  CheckActive();
  memory.words[0] = 0;
  memory.fail_after = memory.reads;
  CheckActive();
  runtime.read_specialization_memory = nullptr;
  CheckActive();
}

void TestConservativeBufferReachability() {
  std::array<uint32_t, 8> user_data{
      0x1000, 16u << 16u, 1, 0x4dfac,
      0x2000, 16u << 16u, 1, 0x4dfac};
  TestMemory memory;
  const SrtRuntime runtime{.user_data = user_data, .userdata = &memory,
                           .read_specialization_memory = ReadTestMemory};
  for (const auto use : {ConditionalBufferUse::Shared, ConditionalBufferUse::Loop,
                         ConditionalBufferUse::Writable}) {
    auto plan = ConditionalBufferPlan(use);
    ResourceSnapshot snapshot;
    ResourceSpecialization specialization;
    Check(MaterializeResources(plan, runtime, snapshot, specialization) &&
              snapshot.buffers.size() == 2 &&
              std::equal(user_data.begin() + 4, user_data.end(),
                         snapshot.buffers[1].dwords.begin()),
          "shared, loop-dependent, or writable-alias resource was pruned");
  }
}

void TestConditionalIndirectImageMaterialization() {
  namespace CFG = Libs::Graphics::ShaderRecompiler::CFG;
  auto fixture = MakeIndirectImageFixture(false);
  auto *body = fixture->block;
  auto *entry = fixture->AddBlock();
  auto *done = fixture->AddBlock();
  entry->AddBranch(body);
  entry->AddBranch(done);
  body->AddBranch(done);
  const auto flag = fixture->Emit(ValueOpcode::GetUserData,
                                  {Value(static_cast<ScalarReg>(8))}, 0, entry);
  fixture->program.block_info[1].condition = fixture->Emit(
      ValueOpcode::INotEqual32, {flag, Value(0u)}, 0, entry);
  fixture->program.block_info[1].terminator = {
      .kind = CFG::TerminatorKind::ConditionalBranch,
      .true_block = 0, .false_block = 2};
  fixture->program.block_info[0].terminator = {
      .kind = CFG::TerminatorKind::Branch, .true_block = 2};
  std::swap(fixture->program.blocks[0], fixture->program.blocks[1]);
  std::swap(fixture->program.block_info[0], fixture->program.block_info[1]);
  fixture->PlanAndTrack();
  auto plan = ExtractResourcePlan(fixture->program);
  std::array<uint32_t, 9> user_data{
      0x1000, 224u << 16u, 2, 0, 0x2000, 16u << 16u, 4, 0, 0};
  uint32_t reads = 0;
  const SrtRuntime runtime{
      .user_data = user_data, .userdata = &reads,
      .read_specialization_memory = [](void *data, uint64_t, std::span<uint32_t>) {
        ++*static_cast<uint32_t *>(data);
        return false;
      }};
  ResourceSnapshot snapshot;
  ResourceSpecialization specialization;
  Check(MaterializeResources(plan, runtime, snapshot, specialization) &&
            reads == 0 && snapshot.images.size() == 1 &&
            snapshot.images[0].dwords == std::array<uint32_t, 8>{},
        "untaken indirect image branch probed its descriptor table");
  user_data[8] = 1;
  Check(!MaterializeResources(plan, runtime, snapshot, specialization) && reads != 0,
        "taken indirect image branch did not require its descriptor table");
}

void TestShaderInfoAndBindingLayout() {
  Fixture fixture;
  const auto handle = fixture.Buffer(
      {fixture.UserData(3), fixture.UserData(4), Value(64u), Value(0u)}, 4);
  MemoryInfo buffer;
  buffer.kind = ResourceKind::Buffer;
  fixture.Emit(ValueOpcode::LoadBufferU32,
               {handle, Value(0u), Value(0u), Value(0u), Value(true)},
               fixture.AddMemory(buffer, 4));
  fixture.Emit(
      ValueOpcode::GetBuiltin,
      {Value(static_cast<uint32_t>(StageInputKind::GlobalInvocationId)),
       Value(2u)});
  fixture.Emit(ValueOpcode::BitwiseXor32, {Value(1u), Value(2u)});
  MemoryInfo gds;
  gds.kind = ResourceKind::Gds;
  fixture.Emit(ValueOpcode::WriteSharedU32, {Value(0u), Value(1u), Value(true)},
               fixture.AddMemory(gds, 8));
  fixture.PlanAndTrack();

  ShaderComputeInputInfo compute{};
  compute.dispatch_thread_dimensions = true;
  CollectShaderInfo(fixture.program, {.compute = &compute});
  Check(fixture.program.info.has_bitwise_xor &&
            !fixture.program.info.inputs.empty() &&
            fixture.program.info.inputs[0].kind ==
                StageInputKind::GlobalInvocationId,
        "typed shader values were not reflected in shader info");

  AllocateBindings(fixture.program);
  Check(FindBinding(fixture.program.bindings, DescriptorBindingKind::Buffers) !=
                nullptr &&
            FindBinding(fixture.program.bindings, DescriptorBindingKind::Gds) !=
                nullptr &&
            FindBinding(fixture.program.bindings,
                        DescriptorBindingKind::ShaderData) == nullptr &&
	        fixture.program.bindings.UsesPushData(),
        "typed resources were not assigned native bindings");
  Check(NativeBinding(ShaderType::Compute, DescriptorBindingKind::Buffers) ==
                static_cast<uint32_t>(DescriptorBindingKind::Buffers) &&
            NativeBinding(ShaderType::Vertex, DescriptorBindingKind::Buffers) ==
                static_cast<uint32_t>(DescriptorBindingKind::Buffers) &&
            NativeBinding(ShaderType::Pixel, DescriptorBindingKind::Buffers) ==
                static_cast<uint32_t>(DescriptorBindingKind::Count) +
                    static_cast<uint32_t>(DescriptorBindingKind::Buffers),
        "fixed stage binding ranges are inconsistent");
  Check(fixture.program.bindings.user_data_registers ==
            std::vector<uint32_t>({3u, 4u}),
        "binding layout did not collect live typed user-data values");
}

// KYTY_TEXTURE_LAYER_BOUND (ResourceTracking ArrayIndexBound): a 2D array sample whose layer
// coordinate is a constant 5.0 is bound at layer 5; a layer from user data gets no bound; with the
// switch off nothing is bound.
void TestArrayLayerBound() {
  const auto sample = [](Value layer, bool on) {
    SetLayerBoundForTest(on ? 1 : 0);
    Fixture fixture;
    std::array<Value, 8> words;
    for (uint32_t word = 0; word < words.size(); ++word) {
      words[word] = fixture.UserData(word);
    }
    const auto image = fixture.Image(words, 0x40);
    const auto sampler = fixture.Sampler(
        {fixture.UserData(8u), fixture.UserData(9u), fixture.UserData(10u), fixture.UserData(11u)});
    const auto address = fixture.Emit(
        ValueOpcode::MakeImageAddress,
        {Value(0u), Value(0u), layer, Value(0u), Value(0u), Value(0u), Value(0u),
         Value(0u), Value(0u), Value(0u), Value(0u), Value(0u), Value(0u)});
    MemoryInfo memory;
    memory.kind = ResourceKind::Image;
    memory.image_dimension = Decoder::ImageDimension::Dim2DArray;
    fixture.Emit(ValueOpcode::ImageSampleRaw, {image, sampler, address},
                 fixture.AddMemory(memory, 0x40));
    fixture.PlanAndTrack();
    SetLayerBoundForTest(-1);
    Check(fixture.program.info.images.size() == 1u, "array sample lost its image");
    return fixture.program.info.images[0].max_array_index;
  };
  Check(sample(Value(0x40a00000u), true) == 5u, "a constant layer 5.0 was not bound at 5");
  Check(sample(Value(0x40a00000u), false) == ImageResource::NoArrayIndexBound,
        "the layer bound was computed with the switch off");


  {
    SetLayerBoundForTest(1);
    Fixture fixture;
    std::array<Value, 8> words;
    for (uint32_t word = 0; word < words.size(); ++word) {
      words[word] = fixture.UserData(word);
    }
    const auto image = fixture.Image(words, 0x40);
    const auto sampler = fixture.Sampler(
        {fixture.UserData(8u), fixture.UserData(9u), fixture.UserData(10u), fixture.UserData(11u)});
    const auto address = fixture.Emit(
        ValueOpcode::MakeImageAddress,
        {Value(0u), Value(0u), fixture.UserData(20u), Value(0u), Value(0u), Value(0u), Value(0u),
         Value(0u), Value(0u), Value(0u), Value(0u), Value(0u), Value(0u)});
    MemoryInfo memory;
    memory.kind = ResourceKind::Image;
    memory.image_dimension = Decoder::ImageDimension::Dim2DArray;
    fixture.Emit(ValueOpcode::ImageSampleRaw, {image, sampler, address},
                 fixture.AddMemory(memory, 0x40));
    fixture.PlanAndTrack();
    SetLayerBoundForTest(-1);
    Check(fixture.program.info.images.size() == 1u &&
              fixture.program.info.images[0].max_array_index == ImageResource::NoArrayIndexBound,
          "a layer from user data was bounded");
  }
}

void TestImageBindingAbi() {
  using NumericClass = Libs::Graphics::Prospero::TextureNumericClass;

  Check(ImageBindingCount == 48u &&
            static_cast<uint32_t>(DescriptorBindingKind::Buffers) == 0u &&
            static_cast<uint32_t>(DescriptorBindingKind::Samplers) == 49u &&
            static_cast<uint32_t>(DescriptorBindingKind::Gds) == 50u &&
            static_cast<uint32_t>(DescriptorBindingKind::BdaPagetable) == 51u &&
            static_cast<uint32_t>(DescriptorBindingKind::FaultBuffer) == 52u &&
            static_cast<uint32_t>(DescriptorBindingKind::FlattenedSrt) == 53u &&
            static_cast<uint32_t>(DescriptorBindingKind::ShaderData) == 54u &&
            static_cast<uint32_t>(DescriptorBindingKind::MipStats) == 55u &&
            static_cast<uint32_t>(DescriptorBindingKind::SharedMemory) == 56u &&
            static_cast<uint32_t>(DescriptorBindingKind::UniformBuffers) == 57u &&
            static_cast<uint32_t>(DescriptorBindingKind::Count) == 58u,
        "native descriptor binding anchors changed");

  const std::array sampled_dimensions{
      Decoder::ImageDimension::Dim1D,
      Decoder::ImageDimension::Dim1DArray,
      Decoder::ImageDimension::Dim2D,
      Decoder::ImageDimension::Dim2DArray,
      Decoder::ImageDimension::Dim2DMsaa,
      Decoder::ImageDimension::Dim2DMsaaArray,
      Decoder::ImageDimension::Dim3D,
  };
  const std::array storage_dimensions{
      Decoder::ImageDimension::Dim1D, Decoder::ImageDimension::Dim1DArray,
      Decoder::ImageDimension::Dim2D, Decoder::ImageDimension::Dim2DArray,
      Decoder::ImageDimension::Dim3D,
  };
  const std::array sampled_classes{NumericClass::Float, NumericClass::Uint,
                                   NumericClass::Sint};
  const std::array storage_classes{NumericClass::Float, NumericClass::Uint};
  uint32_t index = 0;
  const auto CheckBinding =
      [&](ImageResourceClass resource_class, NumericClass numeric_class,
          Decoder::ImageDimension dimension, bool atomic, bool comparison = false, bool atomic64 = false) {
        ImageResource image;
        image.resource_class = resource_class;
        image.numeric_class = numeric_class;
        image.dimension = dimension;
        image.atomic = atomic;
        image.atomic64 = atomic64;
        image.depth_compare = comparison;
        const auto kind = DescriptorBindingForImage(image);
        Check(kind.has_value() &&
                  static_cast<uint32_t>(*kind) == FirstImageBinding + index &&
                  ImageBindingIndex(*kind) == index &&
                  ImageBindingResourceClass(*kind) == resource_class &&
                  NativeBinding(ShaderType::Compute, *kind) ==
                      FirstImageBinding + index &&
                  NativeBinding(ShaderType::Pixel, *kind) ==
                      static_cast<uint32_t>(DescriptorBindingKind::Count) +
                          FirstImageBinding + index,
              "generated image descriptor binding changed ABI");
        index++;
      };
  for (const auto numeric_class : sampled_classes) {
    for (const auto dimension : sampled_dimensions) {
      CheckBinding(ImageResourceClass::Sampled, numeric_class, dimension,
                   false);
    }
  }
  for (const auto dimension : sampled_dimensions) {
    CheckBinding(ImageResourceClass::Sampled, NumericClass::Float, dimension,
                 false, true);
  }
  for (const auto numeric_class : storage_classes) {
    for (const auto dimension : storage_dimensions) {
      CheckBinding(ImageResourceClass::Storage, numeric_class, dimension,
                   false);
    }
  }
  for (const auto dimension : storage_dimensions) {
    CheckBinding(ImageResourceClass::Storage, NumericClass::Uint, dimension,
                 true);
  }
  for (const auto dimension : storage_dimensions) {
    CheckBinding(ImageResourceClass::Storage, NumericClass::Uint, dimension,
                 true, false, true);
  }
  Check(index == ImageBindingCount, "image descriptor ABI case count changed");

  const auto Invalid = [](ImageResource image) {
    return !DescriptorBindingForImage(image).has_value();
  };
  ImageResource image;
  Check(Invalid(image), "untyped image received a descriptor binding");
  image.resource_class = ImageResourceClass::Sampled;
  image.numeric_class = NumericClass::Float;
  image.dimension = Decoder::ImageDimension::Unknown;
  Check(Invalid(image),
        "unknown sampled dimension received a descriptor binding");
  image.dimension = Decoder::ImageDimension::Dim2D;
  image.numeric_class = NumericClass::Unsupported;
  Check(Invalid(image),
        "unsupported sampled class received a descriptor binding");
  image.numeric_class = NumericClass::Uint;
  image.depth_compare = true;
  Check(Invalid(image), "integer comparison image received a descriptor binding");
  image.depth_compare = false;
  image.numeric_class = static_cast<NumericClass>(UINT32_MAX);
  Check(Invalid(image), "invalid sampled class received a descriptor binding");
  image.numeric_class = NumericClass::Float;
  image.dimension = static_cast<Decoder::ImageDimension>(UINT32_MAX);
  Check(Invalid(image),
        "invalid sampled dimension received a descriptor binding");
  image.dimension = Decoder::ImageDimension::Dim2D;
  image.atomic = true;
  Check(Invalid(image), "atomic sampled image received a descriptor binding");
  image.resource_class = ImageResourceClass::Storage;
  image.atomic = false;
  image.numeric_class = NumericClass::Sint;
  Check(Invalid(image), "signed storage image received a descriptor binding");
  image.numeric_class = NumericClass::Float;
  image.dimension = Decoder::ImageDimension::Dim2DMsaa;
  Check(Invalid(image),
        "multisampled storage image received a descriptor binding");
  image.dimension = Decoder::ImageDimension::Dim2D;
  image.atomic = true;
  Check(Invalid(image), "float atomic image received a descriptor binding");
}

void TestGraphicsPushConstantLayout() {
  const auto AddUserData = [](Fixture &fixture, uint32_t count) {
    for (uint32_t index = 0; index < count; index++) {
      fixture.Emit(ValueOpcode::ReferenceU32, {fixture.UserData(index)});
    }
    fixture.program.shader_info_complete = true;
  };
  uint32_t cursor = 0;
  Fixture pixel(ShaderType::Pixel);
  AddUserData(pixel, 4);
  AllocateBindings(pixel.program, cursor);
  Check(
      pixel.program.bindings.UsesPushData() &&
          pixel.program.bindings.push_data_start_dword == 0 &&
          FindBinding(pixel.program.bindings,
                      DescriptorBindingKind::ShaderData) == nullptr,
      "pixel shader did not start the shared push-data block");
  pixel.program.bindings.AdvancePushData(cursor);

  Fixture vertex(ShaderType::Vertex);
  AddUserData(vertex, 9);
  AllocateBindings(vertex.program, cursor);
  Check(vertex.program.bindings.UsesPushData() &&
            vertex.program.bindings.push_data_start_dword == 4,
        "vertex shader did not follow pixel data in the shared push-data block");
  vertex.program.bindings.AdvancePushData(cursor);
  Check(cursor == 13, "graphics push-data cursor advanced incorrectly");

  Fixture edge(ShaderType::Pixel);
  AddUserData(edge, NativePushConstantSize / sizeof(uint32_t));
  AllocateBindings(edge.program);
  Check(edge.program.bindings.UsesPushData() &&
            FindBinding(edge.program.bindings,
                        DescriptorBindingKind::ShaderData) == nullptr,
        "the full shared push-data block did not fit");

  Fixture spill(ShaderType::Pixel);
  AddUserData(spill, 20);
  AllocateBindings(spill.program, cursor);
  Check(
      !spill.program.bindings.UsesPushData() &&
          spill.program.bindings.push_data_start_dword == PushData::NoStart &&
          FindBinding(spill.program.bindings,
                      DescriptorBindingKind::ShaderData) != nullptr,
      "a stage that exceeded the remaining shared push data did not spill to storage");
  const auto spill_layout = spill.program.bindings;
  spill.program.bindings.AdvancePushData(cursor);
  Check(cursor == 13, "a spilled stage consumed shared push-data space");

  Fixture repeated_spill(ShaderType::Pixel);
  AddUserData(repeated_spill, 20);
  AllocateBindings(repeated_spill.program, 20);
  Check(repeated_spill.program.bindings == spill_layout,
        "storage fallback retained an irrelevant attempted push-data position");
}

void TestResourceLimitIsTransactional() {
  Fixture accepted;
  MemoryInfo accepted_memory;
  accepted_memory.kind = ResourceKind::Buffer;
  for (uint32_t index = 0; index < ShaderInfo::MaxBuffers; index++) {
    const auto handle = accepted.Buffer(
        {Value(index), Value(index + 1u), Value(index + 2u), Value(index + 3u)},
        index * 4u);
    accepted.Emit(ValueOpcode::LoadBufferU32,
                  {handle, Value(0u), Value(0u), Value(0u), Value(true)},
                  accepted.AddMemory(accepted_memory, index * 4u));
  }
  accepted.PlanAndTrack();
  Check(accepted.program.info.buffers.size() == ShaderInfo::MaxBuffers &&
            accepted.program.descriptor_sources.size() == ShaderInfo::MaxBuffers &&
            accepted.program.memory_info.back().resource == ShaderInfo::MaxBuffers - 1u,
        "compute shader did not retain all ShaderInfo::MaxBuffers distinct buffers");
  ShaderComputeInputInfo compute{};
  CollectShaderInfo(accepted.program, {.compute = &compute});
  AllocateBindings(accepted.program);
  const auto *binding = FindBinding(accepted.program.bindings,
                                    DescriptorBindingKind::Buffers);
  Check(binding != nullptr && binding->resources.size() == ShaderInfo::MaxBuffers &&
            accepted.program.bindings.memory_offset_count == ShaderInfo::MaxBuffers,
        "compute shader binding layout truncated the buffers");

  Fixture fixture;
  MemoryInfo memory;
  memory.kind = ResourceKind::Buffer;
  for (uint32_t index = 0; index <= ShaderInfo::MaxBuffers; index++) {
    const auto handle = fixture.Buffer(
        {Value(index), Value(index + 1u), Value(index + 2u), Value(index + 3u)},
        index * 4u);
    fixture.Emit(ValueOpcode::LoadBufferU32,
                 {handle, Value(0u), Value(0u), Value(0u), Value(true)},
                 fixture.AddMemory(memory, index * 4u));
  }
  BuildSrtPlan(fixture.program);
  CheckFatal([&] { TrackResources(fixture.program); },
             "buffer resource limit exceeded",
             "resource-limit failure was not reported");
  Check(!fixture.program.resource_tracking_complete &&
            fixture.program.info.buffers.empty() &&
            fixture.program.descriptor_sources.empty(),
        "resource-limit failure partially mutated typed resource state");
}

void TestMalformedMemoryKindsRejected() {
  {
    Fixture fixture;
    const auto address = fixture.Address(Value(0u), Value(0u), 4);
    MemoryInfo memory;
    memory.kind = ResourceKind::Buffer;
    fixture.Emit(ValueOpcode::StoreAddressU32,
                 {address, Value(0u), Value(0u), Value(1u), Value(true)},
                 fixture.AddMemory(memory, 4));
    BuildSrtPlan(fixture.program);
    CheckFatal(
        [&] { TrackResources(fixture.program); },
        "address operation has invalid resource kind",
        "resource tracking accepted an address opcode with buffer metadata");
  }
  {
    Fixture fixture;
    const auto image =
        fixture.Image({Value(0u), Value(0u), Value(0u), Value(0u), Value(0u),
                       Value(0u), Value(0u), Value(0u)},
                      8);
    MemoryInfo memory;
    memory.kind = ResourceKind::Flat;
    fixture.Emit(ValueOpcode::ImageRead,
                 {image, fixture.ImageAddress(), Value(true)},
                 fixture.AddMemory(memory, 8));
    BuildSrtPlan(fixture.program);
    CheckFatal(
        [&] { TrackResources(fixture.program); },
        "image operation has invalid resource kind",
        "resource tracking accepted an image opcode with address metadata");
  }
}

void TestBufferWriteRanges() {
  ShaderComputeInputInfo compute;
  compute.threads_num[0] = 64;
  compute.threads_num[1] = 1;
  compute.threads_num[2] = 1;
  Libs::Graphics::ShaderStageInputInfo input;
  input.compute = &compute;

  struct Options {
    bool soffset_user_data = false;
    bool loaded_offset = false;
    bool counter = false;
    bool atomic64 = false;
  };
  struct Result {
    bool bounded = false;
    std::vector<WriteRangeSpan> spans;
    std::string description;
  };
  const auto Run = [&](Options options, WriteRangeInputs inputs,
                       uint32_t packed_stride = 16u) {
    Fixture fixture;
    const auto buffer =
        fixture.Buffer({fixture.UserData(0), fixture.UserData(1),
                        fixture.UserData(2), fixture.UserData(3)});
    const auto local = fixture.Emit(
        ValueOpcode::GetBuiltin,
        {Value(static_cast<uint32_t>(StageInputKind::LocalInvocationId)),
         Value(0u)});
    const auto group = fixture.Emit(
        ValueOpcode::GetBuiltin,
        {Value(static_cast<uint32_t>(StageInputKind::WorkgroupId)), Value(0u)});
    const auto index = fixture.Emit(
        ValueOpcode::IAdd32,
        {local, fixture.Emit(ValueOpcode::ShiftLeftLogical32, {group, Value(6u)})});
    Value offset(0u);
    if (options.loaded_offset) {
      MemoryInfo load;
      load.kind = ResourceKind::Buffer;
      load.idxen = true;
      offset = fixture.Emit(ValueOpcode::LoadBufferU32,
                            {buffer, index, Value(0u), Value(0u), Value(true)},
                            fixture.AddMemory(load, 4));
    }
    const Value soffset = options.soffset_user_data ? fixture.UserData(4) : Value(0u);
    MemoryInfo store;
    store.kind = ResourceKind::Buffer;
    store.idxen = true;
    store.offset = 4;
    if (options.atomic64) {
      store.data_dwords = 2;
      fixture.Emit(ValueOpcode::BufferAtomicIAdd64,
                   {buffer, index, offset, soffset, Value(uint64_t{1}), Value(true)},
                   fixture.AddMemory(store, 8));
    } else {
      fixture.Emit(ValueOpcode::StoreBufferU32x2,
                   {buffer, index, offset, soffset,
                    fixture.Emit(ValueOpcode::CompositeConstructU32x2,
                                 {Value(1u), Value(2u)}),
                    Value(true)},
                   fixture.AddMemory(store, 8));
    }
    if (options.counter) {
      MemoryInfo counter;
      counter.kind = ResourceKind::Buffer;
      counter.offset = 0x100000;
      fixture.Emit(ValueOpcode::BufferAtomicIAdd32,
                   {buffer, Value(0u), Value(0u), Value(0u), Value(1u), Value(true)},
                   fixture.AddMemory(counter, 12));
    }
    fixture.PlanAndTrack();
    Check(fixture.program.info.buffers.size() == 1 &&
              fixture.program.info.buffers[0].written,
          "write-range fixture did not track one written buffer");
    fixture.program.info.buffers[0].packed_stride = packed_stride;
    AnalyzeBufferWriteRanges(fixture.program, input);
    WriteRangeEvaluator evaluator;
    evaluator.Evaluate(fixture.program.write_ranges, inputs);
    Result result;
    result.bounded = evaluator.Spans(fixture.program.write_ranges, 0, 0x400000,
                                     result.spans);
    result.description = evaluator.Describe(fixture.program.write_ranges, 0);
    return result;
  };
  std::array<uint32_t, 8> user_data{0x200000u, 0u, 0x40000u, 0x14204u,
                                    0x10000u, 0u, 0u, 0u};
  const WriteRangeInputs dispatch{
      .user_data = user_data, .groups = {10u, 1u, 1u}, .has_groups = true};

  // Thread-id addressing: 640 records of 16 bytes, 8 bytes stored at +4.
  auto result = Run({}, dispatch);
  Check(result.bounded && result.spans.size() == 1 &&
            result.spans[0] == WriteRangeSpan{0u, 639u * 16u + 8u + 12u},
        "thread-id store range was not bounded by the dispatch size");

  // A user-data SOFFSET moves the range.
  result = Run({.soffset_user_data = true}, dispatch);
  Check(result.bounded && result.spans.size() == 1 &&
            result.spans[0] ==
                WriteRangeSpan{0x10000u + 4u - 8u, 0x10000u + 639u * 16u + 8u + 12u},
        "user-data SOFFSET was not applied to the write range");

  // An address that depends on loaded memory is unbounded.
  result = Run({.loaded_offset = true}, dispatch);
  Check(!result.bounded && result.spans.empty() &&
            result.description.find("LoadBufferU32") != std::string::npos,
        "a memory-dependent store offset was treated as bounded");

  // Workgroup ids are unknown without a direct dispatch size.
  result = Run({}, WriteRangeInputs{.user_data = user_data});
  Check(!result.bounded, "workgroup ids were bounded without a dispatch size");

  // A SOFFSET that can wrap the 32-bit address is unbounded.
  user_data[4] = 0xfffff000u;
  result = Run({.soffset_user_data = true}, dispatch);
  Check(!result.bounded, "a wrapping store address was treated as bounded");
  user_data[4] = 0x10000u;

  // Far-apart accesses keep separate spans; spans past the binding are clipped.
  result = Run({.counter = true}, dispatch);
  Check(result.bounded && result.spans.size() == 2 &&
            result.spans[1] == WriteRangeSpan{0x100000u - 8u, 0x100000u + 12u},
        "a constant-offset counter was not kept as its own span");

  // Swizzled layouts (8 records per swizzle group here) are bounded from the operand upper
  // bounds: (79 * 16 + 8) * 8 + 7 * 4 + 3 is the largest start address.
  result = Run({}, dispatch, 16u | (1u << 14u));
  Check(result.bounded && result.spans.size() == 1 &&
            result.spans[0] == WriteRangeSpan{0u, (79u * 16u + 8u) * 8u + 7u * 4u + 3u + 12u},
        "a swizzled store range was not bounded");

  // 64-bit atomics cover their possibly misaligned element.
  result = Run({.atomic64 = true}, dispatch);
  Check(result.bounded && result.spans.size() == 1 &&
            result.spans[0] == WriteRangeSpan{0u, 639u * 16u + 8u + 12u},
        "a 64-bit atomic range was not bounded");

  // ADD_TID adds the lane to the index.
  result = Run({}, dispatch, 16u | (1u << 20u));
  Check(result.bounded && result.spans.size() == 1 &&
            result.spans[0].end == (639u + 63u) * 16u + 8u + 12u,
        "ADD_TID lanes were not added to the store index");
}


// KYTY_BOUNDED_KEY_IMAGES: a T# at key << 5 in a scalar-address table whose key is a 5-bit field
// enumerates 32 keys; without the switch such a key is not a valid runtime value.
void TestBoundedKeyAddressTable() {
  namespace RC = Libs::Graphics::ShaderRecompiler;
  const auto make = [](bool bounded) {
    auto options = RC::GetCodegenOptions();
    const auto saved = options;
    options.bounded_key_images = bounded;
    RC::SetCodegenOptions(options);
    struct Restore {
      RC::CodegenOptions saved;
      ~Restore() { RC::SetCodegenOptions(saved); }
    } restore{saved};
    Fixture fixture(ShaderType::Pixel);
    const auto srt = fixture.Address(fixture.UserData(0), fixture.UserData(1));
    std::array<Value, 2> pointer;
    for (uint32_t word = 0; word < pointer.size(); ++word) {
      MemoryInfo memory;
      memory.kind = ResourceKind::ScalarAddress;
      memory.offset = word * 4u;
      pointer[word] = fixture.Emit(
          ValueOpcode::LoadAddressU32, {srt, Value(0u), Value(0u), Value(true)},
          fixture.AddMemory(memory, 0x20));
    }
    const auto record = fixture.Emit(ValueOpcode::ReadFirstLane,
        {fixture.Emit(ValueOpcode::GetAttribute, {Value(0u), Value(0u)}), Value(true)});
    const auto key = fixture.Emit(ValueOpcode::BitFieldUExtract, {record, Value(16u), Value(5u)});
    const auto offset = fixture.Emit(ValueOpcode::IAdd32,
        {fixture.Emit(ValueOpcode::ShiftLeftLogical32, {key, Value(5u)}), Value(16u)});
    std::array<Value, 8> words;
    for (uint32_t group = 0; group < 2u; ++group) {
      const auto table = fixture.Address(pointer[0], pointer[1]);
      const auto group_offset = group == 0u ? offset : fixture.Emit(
          ValueOpcode::IAdd32, {offset, Value(16u)});
      for (uint32_t word = 0; word < 4u; ++word) {
        MemoryInfo memory;
        memory.kind = ResourceKind::ScalarAddress;
        memory.offset = word * 4u;
        words[group * 4u + word] = fixture.Emit(
            ValueOpcode::LoadAddressU32, {table, group_offset, Value(0u), Value(true)},
            fixture.AddMemory(memory, 0x100 + group * 8u));
      }
    }
    const auto image = fixture.Image(words, 0x128);
    const auto sampler = fixture.Sampler({Value(0u), Value(0u), Value(0u), Value(0u)});
    MemoryInfo memory;
    memory.kind = ResourceKind::Image;
    memory.image_dimension = Decoder::ImageDimension::Dim2D;
    fixture.Emit(ValueOpcode::ImageSampleRaw, {image, sampler, fixture.ImageAddress()},
                 fixture.AddMemory(memory, 0x128));
    fixture.PlanAndTrack();
    const auto source = fixture.program.info.images[0].source;
    const auto &indirect = fixture.program.descriptor_sources[source].indirect_descriptor;
    Check(indirect && !indirect->selector.has_value() && indirect->table_offset == 16u &&
              indirect->key_count.Resolve().IsImmediate() &&
              indirect->key_count.Resolve().U32() == 32u,
          "a 5-bit field key did not enumerate 32 table records");
  };
  make(true);
  CheckFatal([&] { make(false); }, "not a valid runtime value",
             "a field key enumerated without KYTY_BOUNDED_KEY_IMAGES");
}

// KYTY_R128_TABLE_IMAGES: a 128-bit T# (R128=1) whose four words come from a keyed table plans
// those four words; the upper four are constants. Without the switch the handle has no plan.
void TestR128TableImage() {
  namespace RC = Libs::Graphics::ShaderRecompiler;
  const auto make = [](bool r128) {
    auto options = RC::GetCodegenOptions();
    const auto saved = options;
    options.bounded_key_images = true;
    options.r128_table_images = r128;
    RC::SetCodegenOptions(options);
    struct Restore {
      RC::CodegenOptions saved;
      ~Restore() { RC::SetCodegenOptions(saved); }
    } restore{saved};
    Fixture fixture(ShaderType::Pixel);
    const auto srt = fixture.Address(fixture.UserData(0), fixture.UserData(1));
    std::array<Value, 2> pointer;
    for (uint32_t word = 0; word < pointer.size(); ++word) {
      MemoryInfo memory;
      memory.kind = ResourceKind::ScalarAddress;
      memory.offset = word * 4u;
      pointer[word] = fixture.Emit(
          ValueOpcode::LoadAddressU32, {srt, Value(0u), Value(0u), Value(true)},
          fixture.AddMemory(memory, 0x20));
    }
    const auto record = fixture.Emit(ValueOpcode::ReadFirstLane,
        {fixture.Emit(ValueOpcode::GetAttribute, {Value(0u), Value(0u)}), Value(true)});
    const auto key = fixture.Emit(ValueOpcode::BitFieldUExtract, {record, Value(16u), Value(5u)});
    const auto offset = fixture.Emit(ValueOpcode::ShiftLeftLogical32, {key, Value(5u)});
    std::array<Value, 8> words;
    const auto table = fixture.Address(pointer[0], pointer[1]);
    for (uint32_t word = 0; word < 4u; ++word) {
      MemoryInfo memory;
      memory.kind = ResourceKind::ScalarAddress;
      memory.offset = word * 4u;
      words[word] = fixture.Emit(
          ValueOpcode::LoadAddressU32, {table, offset, Value(0u), Value(true)},
          fixture.AddMemory(memory, 0x100));
    }
    for (uint32_t word = 4u; word < 8u; ++word) {
      words[word] = Value(0u);
    }
    const auto image = fixture.Image(words, 0x128);
    const auto sampler = fixture.Sampler({Value(0u), Value(0u), Value(0u), Value(0u)});
    MemoryInfo memory;
    memory.kind = ResourceKind::Image;
    memory.image_dimension = Decoder::ImageDimension::Dim2D;
    memory.image_r128 = true;
    fixture.Emit(ValueOpcode::ImageSampleRaw, {image, sampler, fixture.ImageAddress()},
                 fixture.AddMemory(memory, 0x128));
    fixture.PlanAndTrack();
    const auto source = fixture.program.info.images[0].source;
    const auto &indirect = fixture.program.descriptor_sources[source].indirect_descriptor;
    Check(fixture.program.info.images[0].r128 && indirect && !indirect->selector.has_value() &&
              indirect->table_offset == 0u && indirect->key_count.Resolve().IsImmediate() &&
              indirect->key_count.Resolve().U32() == 32u,
          "a keyed 128-bit T# did not enumerate its table records");
  };
  make(true);
  CheckFatal([&] { make(false); }, "not a valid runtime value",
             "a keyed 128-bit T# planned without KYTY_R128_TABLE_IMAGES");
}

// KYTY_GRAPHICS_BDA_WRITES: a hull-stage byte store through a V# the shader loaded from memory
// writes through BDA (an indirect buffer, program.info.bda_writes); without the switch the
// program has an unresolved access (its draws are skipped).
void TestGraphicsBdaWrite() {
  namespace RC = Libs::Graphics::ShaderRecompiler;
  const auto make = [](bool graphics) {
    auto options = RC::GetCodegenOptions();
    const auto saved = options;
    options.graphics_bda_writes = graphics;
    options.bda_writes = true;
    RC::SetCodegenOptions(options);
    struct Restore {
      RC::CodegenOptions saved;
      ~Restore() { RC::SetCodegenOptions(saved); }
    } restore{saved};
    auto fixture = std::make_unique<Fixture>(ShaderType::TessellationControl);
    auto &f = *fixture;
    const auto bound = f.Buffer({f.UserData(0), f.UserData(1), f.UserData(2), f.UserData(3)});
    MemoryInfo load;
    load.kind = ResourceKind::Buffer;
    const auto loaded = f.Emit(ValueOpcode::LoadBufferU32,
                               {bound, Value(0u), Value(0u), Value(0u), Value(true)},
                               f.AddMemory(load, 4));
    const auto computed = f.Buffer({loaded, f.UserData(5), f.UserData(6), f.UserData(7)}, 8);
    MemoryInfo store;
    store.kind = ResourceKind::Buffer;
    store.data_bits = 8;
    f.Emit(ValueOpcode::StoreBufferU8,
           {computed, Value(0u), Value(0u), Value(0u), Value(1u), Value(true)},
           f.AddMemory(store, 12));
    BuildSrtPlan(f.program);
    const auto unresolved = TrackResources(f.program, true, true);
    return std::make_pair(std::move(fixture), unresolved);
  };
  {
    auto [fixture, unresolved] = make(true);
    Check(unresolved == UINT32_MAX && fixture->program.info.bda_writes &&
              fixture->program.memory_info[1].kind == ResourceKind::IndirectBuffer,
          "a hull-stage store through a computed V# did not take the BDA path");
  }
  {
    auto [fixture, unresolved] = make(false);
    Check(unresolved != UINT32_MAX && !fixture->program.info.bda_writes,
          "a hull-stage store through a computed V# was accepted without KYTY_GRAPHICS_BDA_WRITES");
  }
}

} // namespace

int main() {
  try {
    const auto Run = [](const char *name, auto test) {
      try {
        test();
      } catch (const std::exception &exception) {
        throw std::runtime_error(std::string(name) + ": " + exception.what());
      }
    };
    Run("dense buffers", TestDenseBufferTracking);
    Run("R128 table image", TestR128TableImage);
    Run("graphics BDA write", TestGraphicsBdaWrite);
    Run("compute buffer fill", TestComputeBufferFill);
    Run("scalar/vector alias", TestScalarAndVectorBufferAlias);
    Run("runtime unsigned min", TestRuntimeUnsignedMinDescriptor);
    Run("images and samplers", TestImagesSamplersAndAliases);
    Run("independent image/sampler pairs", TestIndependentImageSamplerPairs);
    Run("SampleAdjust sampler scratch", TestSampleAdjustSamplerScratch);
    Run("FMASK load specialization", TestFmaskLoadSpecialization);
    Run("gather LOD sampler validation", TestGatherLodSamplerValidation);
    Run("dynamic storage mips", TestDynamicStorageMipTracking);
    Run("invariant indirect images", TestInvariantIndirectImageMaterialization);
  Run("sampled table reads", TestSampledTableReads);
    Run("guarded direct image table", TestGuardedDirectImageTable);
    Run("bounded key address table", TestBoundedKeyAddressTable);
    Run("bounded compute image loop", TestBoundedComputeImageLoop);
    Run("table key bounds", TestTableKeyBounds);
    Run("selector bit-scan keys", TestSelectorBitscanKeys);
    Run("selector bitmap ranges", TestSelectorBitsetRange);
    Run("selector shared append lists", TestSelectorSharedList);
    Run("uniformized material image keys", TestUniformizedMaterialImageKeys);
    Run("image descriptor fields", TestImageDescriptorFields);
    Run("draw-uniform scalar image", TestUniformScalarBufferImage);
    Run("SRT runtime", TestSrtFlatteningAndRuntimeMemoization);
    Run("dynamic SRT", TestDynamicSrtReadRemainsExplicit);
    Run("phi validation", TestPhiValidation);
    Run("conditional sampler phi", TestConditionalSamplerPhi);
    Run("guarded sampler phi", TestGuardedSamplerPhi);
    Run("runtime-rooted loop", TestLoopCycleEnteredThroughRuntimeValue);
    Run("invariant loop phi", TestInvariantLoopPhi);
    Run("loop-variant record reads", TestLoopVariantRecordReads);
    Run("loop-variant image dropped", TestLoopVariantImageIsDropped);
    Run("loop-invariant reads stay flat", TestLoopInvariantReadsStayFlat);
    Run("buffer store active value", TestBufferStoreUsesItsOwnActiveValue);
    Run("DMA address materialization", TestDmaAddressMaterialization);
    Run("dynamic FLAT address", TestDynamicFlatAddressesUseDma);
    Run("writable FLAT/GLOBAL ownership", TestWritableFlatAddressOwnership);
    Run("buffer swizzle specialization", TestBufferSwizzleSpecialization);
    Run("conditional buffer materialization", TestConditionalBufferMaterialization);
    Run("conservative buffer reachability", TestConservativeBufferReachability);
    Run("conditional indirect image", TestConditionalIndirectImageMaterialization);
    Run("shader info and bindings", TestShaderInfoAndBindingLayout);
    Run("image binding ABI", TestImageBindingAbi);
    Run("array layer bound", TestArrayLayerBound);
    Run("graphics push constants", TestGraphicsPushConstantLayout);
    Run("resource limit", TestResourceLimitIsTransactional);
    Run("malformed memory kinds", TestMalformedMemoryKindsRejected);
    Run("buffer write ranges", TestBufferWriteRanges);
  } catch (const std::exception &exception) {
    std::cerr << "resource tracking test failed: " << exception.what() << '\n';
    return 1;
  }
  std::cout << "resource tracking tests passed\n";
  return 0;
}

// The full emulator supplies these assertion hooks through common. This focused
// target links only fmt; keep assertion failures observable without widening
// its focused build manifest.
namespace Common {
void DbgExitHandler(const char *, int, std::string_view text) {
  throw std::runtime_error(std::string(text));
}

void DbgExitIfHandler(const char *expression, const char *file, int line) {
  throw std::runtime_error(std::string("typed IR assertion: ") + expression +
                           " at " + file + ':' + std::to_string(line));
}

void DbgNotImplementedHandler(const char *expression, const char *file,
                              int line) {
  throw std::runtime_error(std::string("typed IR not implemented: ") +
                           expression + " at " + file + ':' +
                           std::to_string(line));
}
} // namespace Common

// Keep this focused standalone target self-contained by amalgamating its small
// typed-IR implementation set.
#include "graphics/shader/recompiler/ir/Block.cpp"
#include "graphics/shader/recompiler/ir/Program.cpp"
#include "graphics/shader/recompiler/ir/Type.cpp"
#include "graphics/shader/recompiler/ir/Value.cpp"
#include "graphics/shader/recompiler/ir/opcodes/ValueOpcodes.cpp"
#include "graphics/shader/recompiler/ir/passes/DeadCodeElimination.cpp"
#include "graphics/shader/recompiler/ir/passes/ConstantPropagation.cpp"
