// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot's host BGM player and device mix (bgm_host.h).

#include "bgm_host.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <span>

namespace rt::boot {

namespace {

int16_t clamp16(int32_t v) { return static_cast<int16_t>(std::clamp<int32_t>(v, -0x8000, 0x7FFF)); }

}  // namespace

// ---- BgmHost ----

BgmHost::BgmHost(ReadFn read, bool threaded) : read_(std::move(read)), threaded_(threaded) {
	if (threaded_) th_ = std::thread([this] { worker(); });
}

BgmHost::~BgmHost() {
	if (th_.joinable()) {
		{
			std::lock_guard<std::mutex> l(m_);
			quit_ = true;
		}
		cv_.notify_all();
		th_.join();
	}
}

void BgmHost::worker() {
	for (;;) {
		{
			std::unique_lock<std::mutex> l(m_);
			cv_.wait_for(l, std::chrono::milliseconds(5), [this] { return quit_; });
			if (quit_) return;
		}
		while (pump()) {
		}
	}
}

BgmHost::Stats BgmHost::stats() const {
	std::lock_guard<std::mutex> l(m_);
	return st_;
}

uint64_t BgmHost::epoch() const {
	std::lock_guard<std::mutex> l(m_);
	return mode_ == Mode::Idle ? 0 : epoch_;
}

uint64_t BgmHost::position() const {
	std::lock_guard<std::mutex> l(m_);
	if (mode_ == Mode::Idle || mode_ == Mode::Cued) return 0;
	return type_ == 1 ? play_.stats().stream_frames - frames0_ : st_.rendered - rendered0_;
}

bool BgmHost::playing() const {
	std::lock_guard<std::mutex> l(m_);
	return mode_ == Mode::Playing || mode_ == Mode::Ending || mode_ == Mode::Stopping;
}

void BgmHost::apply_volume_locked(const BgmState &s) {
	// As the IRX's FUN_000012f0 (rt_rspu2 apply_stream_volume, resident_voices): stereo plays the left
	// half on the left only and the right on the right; mono both on both sides at 65 %.
	if (type_ == 1) {
		const int16_t vol = s.v.vol;
		if (s.v.stereo) play_.stream_set(rt::spu2::kPitch441, vol, vol, 0x400, false);
		else play_.stream_set(rt::spu2::kPitch441, static_cast<int16_t>(vol * 0x41 / 100), 0, 0x400, true);
	} else if (type_ == 2) {
		for (uint32_t k = 0; k < 2; ++k) {
			rt::spu2::VoiceAttr a;
			a.voice = 1u << (22 + k);
			a.mask = rt::spu2::attr::VolL | rt::spu2::attr::VolR;
			a.vol_l = s.voice[k].vol_l;
			a.vol_r = s.voice[k].vol_r;
			play_.set_voice_attr(0, a);
		}
	}
}

void BgmHost::start_locked(const BgmState &s, const uint8_t *guest_ram) {
	++gen_;
	++st_.starts;
	type_ = s.v.type;
	ramp_left_ = 0;
	play_.stream_clear();
	play_.key_off(0, rt::rspu2::kBgmVoices);
	frames0_ = play_.stats().stream_frames;
	rendered0_ = st_.rendered;
	if (type_ == 1) {
		lsn_ = s.v.first_lsn;
		left_ = s.v.sectors;
		loop_lsn_ = s.v.loop_lsn;
		loop_left_ = s.v.loop_sectors;
		loop_ = s.v.loop;
		mode_ = Mode::Playing;
		apply_volume_locked(s);
		return;
	}
	// Type 2: the two halves the EE uploaded to SPU2 RAM, on the same voices with the same registers.
	if (guest_ram) play_.write_ram(0, std::span<const uint8_t>(guest_ram, rt::spu2::kRamBytes));
	for (uint32_t k = 0; k < 2; ++k) {
		rt::spu2::VoiceAttr a;
		a.voice = 1u << (22 + k);
		a.mask = rt::spu2::attr::VolL | rt::spu2::attr::VolR | rt::spu2::attr::Pitch | rt::spu2::attr::Wdsa |
		         rt::spu2::attr::Adsr1 | rt::spu2::attr::Adsr2;
		a.vol_l = s.voice[k].vol_l;
		a.vol_r = s.voice[k].vol_r;
		a.pitch = s.voice[k].pitch;
		a.addr = s.voice[k].ssa;
		a.adsr1 = s.voice[k].r1;
		a.adsr2 = s.voice[k].r2;
		play_.set_voice_attr(0, a);
	}
	play_.key_on(0, rt::rspu2::kBgmVoices);
	mode_ = Mode::Playing;
}

void BgmHost::stop_locked() {
	++gen_;
	if (mode_ == Mode::Cued) {
		mode_ = Mode::Idle;
		return;
	}
	if (mode_ == Mode::Idle || mode_ == Mode::Stopping) return;
	++st_.stops;
	if (type_ == 2) {
		// The IRX keys the voices off (FUN_0000181c state 4): their release envelope ends them.
		play_.key_off(0, rt::rspu2::kBgmVoices);
		mode_ = Mode::Ending;
		return;
	}
	// The IRX cuts the stream at once; the host fades it out over 5 ms (no click).
	left_ = 0;
	loop_ = false;
	mode_ = Mode::Stopping;
	ramp_left_ = kRampFrames;
}

void BgmHost::follow(const BgmState &s, const uint8_t *guest_ram) {
	bool read_now = false;
	{
		std::lock_guard<std::mutex> l(m_);
		const auto &v = s.v;
		const bool kind = v.type == 1 || v.type == 2;
		const bool sounding = mode_ == Mode::Playing || mode_ == Mode::Ending || mode_ == Mode::Stopping;
		if (v.epoch != epoch_) {
			// A new start in the guest: there the old track ends at once (bgm_stop) and the new one begins
			// (or waits, cued); the host does the same.
			epoch_ = v.epoch;
			if (s.own && v.active && kind && !v.movie) {
				if (sounding) ++st_.switches;
				if (v.held) {
					++gen_;
					play_.stream_clear();
					play_.key_off(0, rt::rspu2::kBgmVoices);
					mode_ = Mode::Cued;
					type_ = v.type;
				} else {
					start_locked(s, guest_ram);
					read_now = type_ == 1;
				}
			} else if (sounding || mode_ == Mode::Cued) {
				stop_locked();
			}
		} else if (mode_ == Mode::Cued) {
			if (!v.active || !s.own) mode_ = Mode::Idle;
			else if (!v.held) {
				start_locked(s, guest_ram);
				read_now = type_ == 1;
			}
		} else if (mode_ == Mode::Playing && (!v.active || !s.own || (type_ == 1 && v.movie))) {
			// Stopped in the guest. A type-1 track that ran to its last sector (not looping) ends by itself:
			// the host plays its own copy to the end. Anything else is a stop by command (or a fade).
			if (!v.active && type_ == 1 && !v.loop && v.left == 0 && !v.movie && s.own) {
				mode_ = Mode::Ending;
				++st_.ends;
			} else {
				stop_locked();
			}
		}
		if (mode_ == Mode::Playing || mode_ == Mode::Ending) apply_volume_locked(s);
	}
	// The track's first chunk at once (as the guest reads it in its own tick), the rest by the worker.
	if (read_now)
		while (pump()) {
		}
	if (threaded_) cv_.notify_all();
}

bool BgmHost::pump() {
	uint32_t lsn = 0, n = 0;
	uint64_t g = 0;
	{
		std::lock_guard<std::mutex> l(m_);
		if (type_ != 1 || (mode_ != Mode::Playing && mode_ != Mode::Ending) || reading_) return false;
		if (play_.stream_queued() >= kAhead) return false;
		if (left_ == 0) {
			// As the guest's refill: back to the loop point (a looping row), else the track's data ends.
			if (mode_ != Mode::Playing || !loop_ || loop_left_ == 0) return false;
			lsn_ = loop_lsn_;
			left_ = loop_left_;
			++st_.loops;
		}
		n = std::min<uint32_t>(left_, 0x40u);
		lsn = lsn_;
		g = gen_;
		reading_ = true;
	}
	std::vector<uint8_t> b(size_t(n) * 2048u);
	const bool ok = read_ && read_(lsn, n, b.data());
	std::lock_guard<std::mutex> l(m_);
	reading_ = false;
	if (g != gen_) return false;
	if (!ok) {
		++st_.read_errors;
		left_ = 0;
		loop_ = false;
		if (mode_ == Mode::Playing) mode_ = Mode::Ending;
		return false;
	}
	play_.stream_push(b);
	lsn_ += n;
	left_ -= n;
	st_.sectors += n;
	return true;
}

void BgmHost::render(int16_t *out, size_t frames) {
	std::lock_guard<std::mutex> l(m_);
	if (mode_ == Mode::Idle || mode_ == Mode::Cued) {
		std::memset(out, 0, frames * 4);
		return;
	}
	if (type_ == 1 && mode_ == Mode::Playing && !play_.stream_playing()) st_.underruns += frames;
	const uint64_t u0 = play_.stats().stream_underruns;
	play_.render(out, frames);
	if (type_ == 1) st_.underruns += play_.stats().stream_underruns - u0;
	st_.rendered += frames;
	if (mode_ == Mode::Stopping) {
		for (size_t i = 0; i < frames; ++i) {
			const int32_t g = static_cast<int32_t>(ramp_left_);
			for (int c = 0; c < 2; ++c) out[2 * i + c] = static_cast<int16_t>(out[2 * i + c] * g / int32_t(kRampFrames));
			if (ramp_left_) --ramp_left_;
		}
		if (!ramp_left_) {
			play_.stream_clear();
			mode_ = Mode::Idle;
		}
	} else if (mode_ == Mode::Ending) {
		const bool done = type_ == 1 ? (!play_.stream_playing() && left_ == 0)
		                             : (play_.active_mask(0) & rt::rspu2::kBgmVoices) == 0;
		if (done) mode_ = Mode::Idle;
	}
}

// ---- AudioMix ----

AudioMix::AudioMix(size_t cap_frames) : ring_(2 * cap_frames, 0), cap_(cap_frames) {}

size_t AudioMix::queued() const {
	std::lock_guard<std::mutex> l(m_);
	return size_;
}

AudioMix::Stats AudioMix::stats() const {
	std::lock_guard<std::mutex> l(m_);
	return st_;
}

void AudioMix::set_bgm_muted(bool m) {
	std::lock_guard<std::mutex> l(m_);
	bgm_muted_ = m;
}

void AudioMix::push(const int16_t *lr, size_t frames) {
	std::lock_guard<std::mutex> l(m_);
	const size_t room = cap_ - size_;
	if (frames > room) {
		st_.dropped += frames - room;
		frames = room;
	}
	for (size_t i = 0; i < frames; ++i) {
		const size_t at = (head_ + size_ + i) % cap_;
		ring_[2 * at] = lr[2 * i];
		ring_[2 * at + 1] = lr[2 * i + 1];
	}
	size_ += frames;
	wpos_ += frames;
}

void AudioMix::pad(size_t frames) {
	std::lock_guard<std::mutex> l(m_);
	// The queued tail fades to silence (it would otherwise step to the padding's zeros).
	const size_t f = std::min<size_t>(kFade, size_);
	for (size_t i = 0; i < f; ++i) {
		const size_t at = (head_ + size_ - f + i) % cap_;
		const float g = float(f - i - 1) / float(f);
		ring_[2 * at] = static_cast<int16_t>(float(ring_[2 * at]) * g);
		ring_[2 * at + 1] = static_cast<int16_t>(float(ring_[2 * at + 1]) * g);
	}
	frames = std::min(frames, cap_ - size_);
	for (size_t i = 0; i < frames; ++i) {
		const size_t at = (head_ + size_ + i) % cap_;
		ring_[2 * at] = ring_[2 * at + 1] = 0;
	}
	size_ += frames;
	wpos_ += frames;
	fade_at_.push_back(wpos_);
	++st_.pads;
	st_.pad_frames += frames;
}

void AudioMix::pull(int16_t *out, size_t frames) {
	bool muted = false;
	BgmHost *bgm = nullptr;
	{
		std::lock_guard<std::mutex> l(m_);
		for (size_t i = 0; i < frames; ++i) {
			if (size_) {
				while (!fade_at_.empty() && fade_at_.front() <= rpos_) {
					if (fade_at_.front() == rpos_) fade_left_ = kFade;
					fade_at_.pop_front();
				}
				if (gap_) {
					gap_ = false;
					fade_left_ = kFade;
					++st_.fades_in;
				}
				int32_t s[2] = {ring_[2 * head_], ring_[2 * head_ + 1]};
				head_ = (head_ + 1) % cap_;
				--size_;
				++rpos_;
				if (fade_left_) {
					const int32_t g = int32_t(kFade - fade_left_ + 1);
					s[0] = s[0] * g / int32_t(kFade);
					s[1] = s[1] * g / int32_t(kFade);
					--fade_left_;
				}
				out[2 * i] = static_cast<int16_t>(s[0]);
				out[2 * i + 1] = static_cast<int16_t>(s[1]);
				tail_[0] = float(s[0]);
				tail_[1] = float(s[1]);
			} else {
				// Ran dry: the last sample decays to silence over about 2 ms instead of stepping.
				if (!gap_) {
					gap_ = true;
					++st_.underruns;
				}
				++st_.underrun_frames;
				tail_[0] *= 0.95f;
				tail_[1] *= 0.95f;
				out[2 * i] = static_cast<int16_t>(tail_[0]);
				out[2 * i + 1] = static_cast<int16_t>(tail_[1]);
			}
		}
		st_.pulled += frames;
		muted = bgm_muted_;
		bgm = bgm_;
	}
	if (!bgm) return;
	if (bgm_buf_.size() < 2 * frames) bgm_buf_.resize(2 * frames);
	bgm->render(bgm_buf_.data(), frames);  // (it advances while muted: the music goes on behind the cover)
	if (muted) return;
	for (size_t i = 0; i < 2 * frames; ++i) out[i] = clamp16(int32_t(out[i]) + int32_t(bgm_buf_[i]));
}

}  // namespace rt::boot
