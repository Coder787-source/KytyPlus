#include "graphics/shader/vertexRawBounds.h"

#include <cstdio>
#include <cstdint>
#include <string_view>

using namespace Libs::Graphics::VertexRawBounds;

static_assert(!ByteExtent(false, 3, false));
static_assert(ByteExtent(true, 3, false));
static_assert(!ByteExtent(true, 3, true));
static_assert(!ByteExtent(true, 0, false));
static_assert(!ByteExtent(true, 1, false));
static_assert(!ByteExtent(true, 2, false));
static_assert(CanShareBinding(false, false));
static_assert(!CanShareBinding(false, true));
static_assert(!CanShareBinding(true, false));
static_assert(!CanShareBinding(true, true));

// Two interleaved raw attributes at bases 0x1000 and 0x1008 have distinct
// ends; one Vulkan binding size cannot preserve both of their guest bounds.
constexpr auto raw_bytes = Size(32, 256, ByteExtent(true, 3, false));
static_assert(raw_bytes == 256);
static_assert(0x1000 + raw_bytes == 0x1100 && 0x1008 + raw_bytes == 0x1108);
static_assert(Size(32, 256, ByteExtent(true, 3, true)) == 8192);
static_assert(Size(32, 256, ByteExtent(false, 3, false)) == 8192);
static_assert(Size(0, 256, true) == 256);
static_assert(Size(32, 0, true) == 0);
static_assert(Size(0x3fff, UINT32_MAX, false) == 0x3ffeffffc001ULL);

int main(int argc, char** argv) {
	const bool expected = argc > 1 && std::string_view(argv[1]) == "on";
	if (Enabled() != expected) {
		std::fputs("Unexpected vertex raw bounds switch state\n", stderr);
		return 1;
	}
	std::puts("Vertex raw bounds tests passed");
}
