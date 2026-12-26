#ifndef EMULATOR_SRC_LIBS_AV_PICTURE_HOLD_H_
#define EMULATOR_SRC_LIBS_AV_PICTURE_HOLD_H_

#include <cstdint>

namespace Libs::Audio::AvPlayer {

// KYTY_AVPLAYER_HOLD_AUDIO (issue #44): decides when a movie's sound must wait for its picture.
//
// The game fetches audio on a thread of its own, so while the first draw of the movie waits for its
// pipeline (2 to 4 s in the reports) the sound plays on over a frozen screen. The hold covers
//   - the start: until a guest flip follows the first delivered video frame;
//   - later stalls: when no guest flip came for StallMs, until the next one.
// It is bounded: MaxMs in all, MaxBuildMs while a shader or pipeline build runs. After a hold that
// ran out, the next one needs a flip first, so a game that plays a movie without flipping loses that
// much once. Pure arithmetic on times in milliseconds; the player freezes its clock while Holding().
class PictureHold {
public:
	static constexpr uint64_t StallMs    = 500;
	static constexpr uint64_t MaxMs      = 1000;
	static constexpr uint64_t MaxBuildMs = 5000;

	void Start(uint64_t now, uint64_t flips) {
		*this         = {};
		m_flips       = flips;
		m_flip_ms     = now;
		m_first       = true;
	}
	void Stop() { *this = {}; }
	// The picture's stall time does not include a pause.
	void Resume(uint64_t now) { m_flip_ms = now; }

	void VideoDelivered(uint64_t flips) {
		if (!m_delivered) {
			m_delivered       = true;
			m_delivered_flips = flips;
		}
	}

	// Returns whether the sound waits now.
	bool Step(uint64_t now, uint64_t flips, bool building) {
		if (flips != m_flips) {
			m_flips   = flips;
			m_flip_ms = now;
			m_spent   = false;
		}
		if (m_first && m_delivered && flips != m_delivered_flips) {
			m_first = false;
		}
		const bool want = !m_spent && (m_first || now - m_flip_ms >= StallMs);
		if (!want) {
			m_holding = false;
			return false;
		}
		if (!m_holding) {
			m_holding = true;
			m_hold_ms = now;
		}
		if (now - m_hold_ms >= (building ? MaxBuildMs : MaxMs)) {
			m_holding = false;
			m_first   = false;
			m_spent   = true;
		}
		return m_holding;
	}

	[[nodiscard]] bool     Holding() const { return m_holding; }
	[[nodiscard]] bool     Delivered() const { return m_delivered; }
	[[nodiscard]] bool     Spent() const { return m_spent; }
	[[nodiscard]] uint64_t HoldBegin() const { return m_hold_ms; }

private:
	uint64_t m_flips           = 0;
	uint64_t m_flip_ms         = 0;
	uint64_t m_hold_ms         = 0;
	uint64_t m_delivered_flips = 0;
	bool     m_first           = false;
	bool     m_delivered       = false;
	bool     m_holding         = false;
	bool     m_spent           = false;
};

} // namespace Libs::Audio::AvPlayer

#endif /* EMULATOR_SRC_LIBS_AV_PICTURE_HOLD_H_ */
