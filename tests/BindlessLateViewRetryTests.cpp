#include "graphics/host_gpu/renderer/pipeline/bindlessLateViewRetry.h"

#include <array>
#include <cstdio>
#include <cstdlib>

namespace {
void Check(bool ok, const char* reason) {
	if (ok) return;
	std::fprintf(stderr, "BindlessLateViewRetryTests: %s\n", reason);
	std::exit(1);
}
}

int main() {
	using namespace Libs::Graphics::BindlessLateViewRetry;
	Check(!AlreadyResolved(true, true, true, false),
	      "an unchanged direct T# sampling a placeholder must get another attempt");
	Check(AlreadyResolved(true, true, true, true), "do not retry a working direct slot");
	Check(AlreadyResolved(true, true, false, false), "preserve existing record heap behavior");
	Check(!AlreadyResolved(false, true, true, true), "consider guest descriptor rewrites");
	constexpr std::array<uint64_t, 5> expected {4, 8, 16, 32, 64};
	for (uint32_t attempt = 0; attempt < Attempts; ++attempt) {
		Check(CanQueue(true, attempt, 0) && DelayFrames(attempt) == expected[attempt],
		      "retry bounded frame backoff");
	}
	Check(!CanQueue(true, Attempts, 0), "stop after five attempts");
	Check(!CanQueue(true, 0, MaxQueueForDirectRetry), "bound pending direct requests");
	Check(CanQueue(false, 0, MaxQueueForDirectRetry), "leave the existing record queue unchanged");
	std::puts("BindlessLateViewRetryTests passed");
}
