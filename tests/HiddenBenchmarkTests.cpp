#include "graphics/presentation/window/hiddenBenchmark.h"

#include <cstdio>
#include <cstdlib>

using Libs::Graphics::HiddenBenchmark;
using Phase = HiddenBenchmark::Phase;

static void Check(bool ok) {
	if (!ok) std::abort();
}

int main() {
	HiddenBenchmark stalled(100);
	Check(stalled.Observe({120099, 5, 0, 2}) == Phase::Waiting);
	Check(stalled.Observe({120100, 5, 0, 2}) == Phase::Timeout);

	HiddenBenchmark blank(0);
	Check(blank.Observe({1000, 1, 1, 0}) == Phase::Warmup);
	Check(blank.Observe({31000, 10, 5, 0}) == Phase::Measuring);
	Check(blank.Observe({91000, 12, 5, 1}) == Phase::NoFrames);

	HiddenBenchmark run(0);
	Check(run.Observe({10000, 15, 4, 1}) == Phase::Warmup);
	Check(run.Observe({39999, 100, 80, 10}) == Phase::Warmup);
	Check(run.Observe({40001, 110, 85, 15}) == Phase::Measuring);
	Check(run.Observe({99000, 110, 85, 15}) == Phase::Measuring);
	Check(run.Observe({100005, 190, 135, 35}) == Phase::Complete);
	const auto result = run.Result();
	Check(result.ms == 60004 && result.native == 50 && result.presented == 80 && result.generated == 20);
	std::puts("HiddenBenchmarkTests: all cases passed");
}
