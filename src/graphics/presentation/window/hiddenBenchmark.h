#pragma once

#include <cstdint>

namespace Libs::Graphics {

// Sample the same monotonic counters as the title bar. Start timing after
// the first real main-layer frame, retaining stalls in the timed interval.
class HiddenBenchmark {
public:
	struct Sample {
		uint64_t ms;
		uint64_t presented;
		uint64_t native;
		uint64_t generated;
	};

	enum class Phase { Waiting, Warmup, Measuring, Complete, Timeout, NoFrames };

	explicit HiddenBenchmark(uint64_t start_ms): m_start(start_ms) {}

	Phase Observe(const Sample& sample) {
		if (m_phase == Phase::Waiting) {
			if (sample.native == 0) {
				if (sample.ms - m_start >= 120000) m_phase = Phase::Timeout;
				return m_phase;
			}
			m_start = sample.ms;
			m_phase = Phase::Warmup;
		}
		if (m_phase == Phase::Warmup && sample.ms - m_start >= 30000) {
			m_base  = sample;
			m_phase = Phase::Measuring;
		}
		if (m_phase == Phase::Measuring && sample.ms - m_base.ms >= 60000) {
			m_result = {sample.ms - m_base.ms, sample.presented - m_base.presented,
			            sample.native - m_base.native, sample.generated - m_base.generated};
			m_phase = m_result.native == 0 ? Phase::NoFrames : Phase::Complete;
		}
		return m_phase;
	}

	[[nodiscard]] Sample Result() const { return m_result; }

private:
	uint64_t m_start;
	Phase    m_phase = Phase::Waiting;
	Sample   m_base {};
	Sample   m_result {};
};

} // namespace Libs::Graphics
