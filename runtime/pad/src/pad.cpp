// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_pad: libpad / libmtap HLE (runtime/pad/README.md has the behaviour and its evidence).
#include "rt_pad/pad.h"

#include <cstring>

namespace rt::pad {

namespace {

constexpr uint16_t kPressureButton[kPressureCount] = {
	kRight, kLeft, kUp, kDown, kTriangle, kCircle, kCross, kSquare, kL1, kR1, kL2, kR2,
};

void put32(uint8_t *p, uint32_t v) {
	p[0] = static_cast<uint8_t>(v);
	p[1] = static_cast<uint8_t>(v >> 8);
	p[2] = static_cast<uint8_t>(v >> 16);
	p[3] = static_cast<uint8_t>(v >> 24);
}

void put16(uint8_t *p, uint16_t v) {
	p[0] = static_cast<uint8_t>(v);
	p[1] = static_cast<uint8_t>(v >> 8);
}

int data_length(uint8_t mode) { return 2 + 2 * (mode & 0x0f); } // 4, 8 or 20 bytes

} // namespace

Pad::Pad() = default;

Pad::Slot *Pad::slot_at(int port, int slot) {
	if (port < 0 || port >= kPorts || slot < 0 || slot >= kSlots) return nullptr;
	return &slots_[static_cast<size_t>(port)][static_cast<size_t>(slot)];
}

const Pad::Slot *Pad::slot_at(int port, int slot) const {
	return const_cast<Pad *>(this)->slot_at(port, slot);
}

bool Pad::has_pad(int port, int slot) const {
	// No multitap is ever connected, so only slot 0 of a port can hold a pad.
	return slot == 0 && input_[static_cast<size_t>(port)].connected;
}

int Pad::Init(int /*mode*/) {
	inited_ = true;
	return 1;
}

int Pad::End() {
	for (int p = 0; p < kPorts; ++p)
		for (int s = 0; s < kSlots; ++s) PortClose(p, s);
	inited_ = false;
	return 1;
}

int Pad::PortOpen(int port, int slot, uint8_t *dma_buffer) {
	Slot *s = slot_at(port, slot);
	if (!inited_ || !s || !dma_buffer || s->open) return 0;
	*s = Slot{};
	s->open = true;
	s->dma = dma_buffer;
	std::memset(dma_buffer, 0, kDmaBufferSize);
	s->state = kStateFindPad;
	s->pending = Pending::Open;
	write_dma(port, slot, *s);
	return 1;
}

int Pad::PortClose(int port, int slot) {
	Slot *s = slot_at(port, slot);
	if (!s || !s->open) return 0;
	set_motors(port, slot, *s, 0, 0);
	*s = Slot{};
	return 1;
}

int Pad::GetState(int port, int slot) const {
	const Slot *s = slot_at(port, slot);
	return (s && s->open) ? s->state : kStateDisconnected;
}

int Pad::GetReqState(int port, int slot) const {
	const Slot *s = slot_at(port, slot);
	return (s && s->open) ? s->req : kReqComplete;
}

int Pad::SetReqState(int port, int slot, int state) {
	Slot *s = slot_at(port, slot);
	if (!s || !s->open) return 0;
	s->req = state;
	return 1;
}

void Pad::build_data(int port, const Slot &s, uint8_t *out) const {
	std::memset(out, 0, kDataSize);
	const HostInput &in = input_[static_cast<size_t>(port)];
	const uint16_t raw = static_cast<uint16_t>(~in.buttons);
	out[0] = 0; // transfer ok
	out[1] = s.mode;
	out[2] = static_cast<uint8_t>(raw);
	out[3] = static_cast<uint8_t>(raw >> 8);
	if (s.mode == kModeDigital) return;
	out[4] = in.rx;
	out[5] = in.ry;
	out[6] = in.lx;
	out[7] = in.ly;
	if (s.mode != kModeDualShock2) return;
	for (int i = 0; i < kPressureCount; ++i) {
		const bool pressed = (in.buttons & kPressureButton[i]) != 0;
		const uint8_t v = in.pressure[static_cast<size_t>(i)];
		out[8 + i] = pressed ? (v ? v : 0xff) : 0;
	}
}

int Pad::Read(int port, int slot, uint8_t *out) const {
	const Slot *s = slot_at(port, slot);
	if (!out) return 0;
	std::memset(out, 0, kDataSize);
	if (!s || !s->open || !has_pad(port, slot)) return 0;
	if (s->state != kStateStable && s->state != kStateExecCmd) return 0;
	build_data(port, *s, out);
	return data_length(s->mode);
}

int Pad::InfoMode(int port, int slot, int term, int offs) const {
	const Slot *s = slot_at(port, slot);
	if (!s || !s->open || !has_pad(port, slot) || s->state == kStateFindPad ||
	    s->state == kStateDisconnected)
		return 0;
	const bool digital = s->mode == kModeDigital;
	switch (term) {
	case kModeCurId: return s->mode >> 4;
	case kModeCurExId: return digital ? kTypeDigital : kTypeDualShock;
	case kModeCurOffs: return digital ? 0 : 1;
	case kModeTable:
		if (offs == -1) return 2;
		if (offs == 0) return kTypeDigital;
		if (offs == 1) return kTypeDualShock;
		return 0;
	default: return 0;
	}
}

int Pad::SetMainMode(int port, int slot, int offs, int lock) {
	Slot *s = slot_at(port, slot);
	if (!s || !s->open || s->state != kStateStable || (offs != 0 && offs != 1)) return 0;
	s->want_mode = offs ? kModeAnalog : kModeDigital;
	s->locked = lock == 3;
	s->state = kStateExecCmd;
	s->req = kReqBusy;
	s->pending = Pending::Mode;
	return 1;
}

int Pad::InfoAct(int port, int slot, int actno, int term) const {
	const Slot *s = slot_at(port, slot);
	if (!s || !s->open || !has_pad(port, slot) || s->state != kStateStable) return 0;
	if (actno < 0) return 2; // DualShock 2: small and large motor
	if (actno > 1) return -1;
	switch (term) {
	case kActFunc: return 1;
	case kActSub: return actno; // 0 small, 1 large
	case kActSize: return actno; // 0 = on/off, 1 = one byte of speed
	case kActCurr: return actno ? 20 : 10;
	default: return -1;
	}
}

int Pad::SetActAlign(int port, int slot, const uint8_t *align6) {
	Slot *s = slot_at(port, slot);
	if (!s || !s->open || !align6 || s->state != kStateStable) return 0;
	std::memcpy(s->align.data(), align6, 6);
	s->state = kStateExecCmd;
	s->req = kReqBusy;
	s->pending = Pending::Align;
	return 1;
}

void Pad::set_motors(int port, int slot, Slot &s, uint8_t small_motor, uint8_t large_motor) {
	if (s.small == small_motor && s.large == large_motor) return;
	s.small = small_motor;
	s.large = large_motor;
	if (rumble_) rumble_(rumble_user_, port, slot, small_motor, large_motor);
}

int Pad::SetActDirect(int port, int slot, const uint8_t *data6) {
	Slot *s = slot_at(port, slot);
	if (!s || !s->open || !data6 || !has_pad(port, slot)) return 0;
	uint8_t small_motor = 0, large_motor = 0;
	for (size_t i = 0; i < 6; ++i) {
		if (s->align[i] == 0) small_motor = data6[i] ? 0xff : 0;
		else if (s->align[i] == 1) large_motor = data6[i];
	}
	set_motors(port, slot, *s, small_motor, large_motor);
	return 1;
}

int Pad::InfoPressMode(int port, int slot) const {
	const Slot *s = slot_at(port, slot);
	return (s && s->open && has_pad(port, slot) && s->state == kStateStable) ? 1 : 0;
}

int Pad::EnterPressMode(int port, int slot) {
	Slot *s = slot_at(port, slot);
	if (!s || !s->open || s->state != kStateStable || s->mode == kModeDigital) return 0;
	s->want_mode = kModeDualShock2;
	s->state = kStateExecCmd;
	s->req = kReqBusy;
	s->pending = Pending::Press;
	return 1;
}

int Pad::ExitPressMode(int port, int slot) {
	Slot *s = slot_at(port, slot);
	if (!s || !s->open || s->state != kStateStable || s->mode == kModeDigital) return 0;
	s->want_mode = kModeAnalog;
	s->state = kStateExecCmd;
	s->req = kReqBusy;
	s->pending = Pending::Press;
	return 1;
}

int Pad::GetSlotMax(int port) const { return (port >= 0 && port < kPorts) ? 1 : 0; }

int Pad::MtapInit() { return 1; }

int Pad::MtapPortOpen(int port) {
	if (port < 0 || port >= kPorts) return 0;
	mtap_open_[static_cast<size_t>(port)] = true;
	return 1;
}

int Pad::MtapPortClose(int port) {
	if (port < 0 || port >= kPorts) return 0;
	mtap_open_[static_cast<size_t>(port)] = false;
	return 1;
}

int Pad::MtapGetConnection(int /*port*/) const { return 0; }

void Pad::SetInput(int port, const HostInput &input) {
	if (port < 0 || port >= kPorts) return;
	input_[static_cast<size_t>(port)] = input;
}

void Pad::write_dma(int port, int slot, Slot &s) {
	if (!s.dma) return;
	uint8_t data[kDataSize];
	const bool live = has_pad(port, slot) &&
	                  (s.state == kStateStable || s.state == kStateExecCmd);
	if (live) build_data(port, s, data);
	else std::memset(data, 0, sizeof data);
	for (size_t h = 0; h < 2; ++h) {
		uint8_t *b = s.dma + h * dma::kHalf;
		std::memcpy(b + dma::kData, data, kDataSize);
		put16(b + dma::kModeTable + 0, kTypeDigital);
		put16(b + dma::kModeTable + 2, kTypeDualShock);
		put32(b + dma::kFrame, frame_);
		put32(b + dma::kLength, live ? static_cast<uint32_t>(data_length(s.mode)) : 0);
		b[dma::kModeOk] = live ? 1 : 0;
		b[dma::kModeCurId] = live ? s.mode : 0;
		b[dma::kNrOfModes] = 2;
		b[dma::kModeCurOffset] = (s.mode == kModeDigital) ? 0 : 1;
		b[dma::kState] = static_cast<uint8_t>(s.state);
		b[dma::kReqState] = static_cast<uint8_t>(s.req);
		b[dma::kOk] = live ? 1 : 0;
	}
}

void Pad::Refresh() {
	for (int p = 0; p < kPorts; ++p)
		for (int sl = 0; sl < kSlots; ++sl) {
			Slot &s = slots_[static_cast<size_t>(p)][static_cast<size_t>(sl)];
			if (s.open && s.pending == Pending::None && s.state == kStateStable) write_dma(p, sl, s);
		}
}

void Pad::Vsync() {
	++frame_;
	for (int p = 0; p < kPorts; ++p) {
		for (int sl = 0; sl < kSlots; ++sl) {
			Slot &s = slots_[static_cast<size_t>(p)][static_cast<size_t>(sl)];
			if (!s.open) continue;
			const bool pad = has_pad(p, sl);
			switch (s.pending) {
			case Pending::Open:
				s.state = pad ? kStateStable : kStateDisconnected;
				s.mode = kModeDigital; // a DualShock 2 powers up digital
				s.req = kReqComplete;
				break;
			case Pending::Mode:
			case Pending::Press:
			case Pending::Align:
				if (pad) {
					s.mode = (s.pending == Pending::Align) ? s.mode : s.want_mode;
					s.state = kStateStable;
					s.req = kReqComplete;
				} else {
					s.state = kStateDisconnected;
					s.req = kReqFailed;
				}
				break;
			case Pending::None:
				if (!pad && s.state != kStateDisconnected) {
					s.state = kStateDisconnected;
					set_motors(p, sl, s, 0, 0);
				} else if (pad && s.state == kStateDisconnected) {
					s.state = kStateFindPad; // re-plugged: found again on the next vsync
					s.pending = Pending::Open;
					write_dma(p, sl, s);
					continue;
				}
				break;
			}
			s.pending = Pending::None;
			write_dma(p, sl, s);
		}
	}
}

} // namespace rt::pad
