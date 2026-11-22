// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_pad tests: synthetic button sequences, mode switches, rumble, multitap slots.
#include "rt_pad/pad.h"
#include "rt_test.h"

#include <vector>

using namespace rt::pad;

namespace {

alignas(64) uint8_t g_buf[kPorts][kSlots][kDmaBufferSize];

uint32_t get32(const uint8_t *p) {
	return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

uint16_t buttons_of(const uint8_t *d) { return static_cast<uint16_t>(0xffff ^ (d[2] | d[3] << 8)); }

void open_stable(Pad &pad, int port = 0) {
	pad.Init(0);
	RT_CHECK_EQ(pad.PortOpen(port, 0, g_buf[port][0]), 1);
	RT_CHECK_EQ(pad.GetState(port, 0), kStateFindPad);
	pad.Vsync();
	RT_CHECK_EQ(pad.GetState(port, 0), kStateStable);
}

struct Rumble {
	int calls = 0, port = -1, slot = -1;
	uint8_t small = 0, large = 0;
};

void on_rumble(void *user, int port, int slot, uint8_t s, uint8_t l) {
	auto *r = static_cast<Rumble *>(user);
	++r->calls;
	r->port = port;
	r->slot = slot;
	r->small = s;
	r->large = l;
}

} // namespace

RT_TEST(open_requires_init) {
	Pad pad;
	RT_CHECK_EQ(pad.PortOpen(0, 0, g_buf[0][0]), 0);
	pad.Init(0);
	RT_CHECK_EQ(pad.PortOpen(0, 0, nullptr), 0);
	RT_CHECK_EQ(pad.PortOpen(2, 0, g_buf[0][0]), 0);
	RT_CHECK_EQ(pad.PortOpen(0, 4, g_buf[0][0]), 0);
	RT_CHECK_EQ(pad.PortOpen(0, 0, g_buf[0][0]), 1);
	RT_CHECK_EQ(pad.PortOpen(0, 0, g_buf[0][0]), 0); // already open
	RT_CHECK_EQ(pad.PortClose(0, 0), 1);
	RT_CHECK_EQ(pad.PortClose(0, 0), 0);
}

RT_TEST(digital_button_sequence) {
	Pad pad;
	open_stable(pad);
	uint8_t d[kDataSize];
	const uint16_t seq[] = {0, kCross, kCross | kUp, kStart, kSelect | kL1 | kR2 | kSquare, 0xffff, 0};
	for (uint16_t b : seq) {
		HostInput in;
		in.buttons = b;
		pad.SetInput(0, in);
		pad.Vsync();
		RT_CHECK_EQ(pad.Read(0, 0, d), 4);
		RT_CHECK_EQ(d[0], 0);
		RT_CHECK_EQ(d[1], kModeDigital);
		RT_CHECK_EQ(buttons_of(d), b);
		RT_CHECK_EQ(d[4], 0); // no stick bytes in digital mode
		// The DMA buffer mirrors scePadRead's data and carries the state and frame.
		RT_CHECK(std::memcmp(g_buf[0][0], d, kDataSize) == 0);
		RT_CHECK_EQ(g_buf[0][0][dma::kState], kStateStable);
		RT_CHECK_EQ(get32(g_buf[0][0] + dma::kFrame), pad.frame());
		RT_CHECK_EQ(get32(g_buf[0][0] + dma::kHalf + dma::kLength), 4);
	}
}

// Refresh() puts new input into the DMA buffer between VBLANKs without moving the frame count;
// during a pending command it leaves the buffer alone.
RT_TEST(refresh_between_vsyncs) {
	Pad pad;
	open_stable(pad);
	const uint32_t frame = pad.frame();
	HostInput in;
	in.buttons = kCircle;
	pad.SetInput(0, in);
	RT_CHECK_EQ(buttons_of(g_buf[0][0]), 0);
	pad.Refresh();
	RT_CHECK_EQ(buttons_of(g_buf[0][0]), kCircle);
	RT_CHECK_EQ(buttons_of(g_buf[0][0] + dma::kHalf), kCircle);
	RT_CHECK_EQ(pad.frame(), frame);
	RT_CHECK_EQ(get32(g_buf[0][0] + dma::kFrame), frame);
	RT_CHECK_EQ(pad.SetMainMode(0, 0, 1, 3), 1);
	in.buttons = kCross;
	pad.SetInput(0, in);
	pad.Refresh();
	RT_CHECK_EQ(buttons_of(g_buf[0][0]), kCircle);  // the mode switch is still pending
	pad.Vsync();
	RT_CHECK_EQ(buttons_of(g_buf[0][0]), kCross);
}

RT_TEST(analog_mode_switch) {
	Pad pad;
	open_stable(pad);
	RT_CHECK_EQ(pad.InfoMode(0, 0, kModeCurId, 0), kTypeDigital);
	RT_CHECK_EQ(pad.InfoMode(0, 0, kModeTable, -1), 2);
	RT_CHECK_EQ(pad.InfoMode(0, 0, kModeTable, 1), kTypeDualShock);
	RT_CHECK_EQ(pad.SetMainMode(0, 0, 2, 3), 0); // bad offset
	RT_CHECK_EQ(pad.SetMainMode(0, 0, 1, 3), 1);
	RT_CHECK_EQ(pad.GetState(0, 0), kStateExecCmd);
	RT_CHECK_EQ(pad.GetReqState(0, 0), kReqBusy);
	RT_CHECK_EQ(pad.SetMainMode(0, 0, 1, 3), 0); // busy
	pad.Vsync();
	RT_CHECK_EQ(pad.GetState(0, 0), kStateStable);
	RT_CHECK_EQ(pad.GetReqState(0, 0), kReqComplete);
	RT_CHECK_EQ(pad.InfoMode(0, 0, kModeCurId, 0), kTypeDualShock);
	RT_CHECK_EQ(pad.InfoMode(0, 0, kModeCurOffs, 0), 1);
	HostInput in;
	in.rx = 0x10; in.ry = 0x20; in.lx = 0xf0; in.ly = 0x00;
	in.buttons = kCircle;
	pad.SetInput(0, in);
	pad.Vsync();
	uint8_t d[kDataSize];
	RT_CHECK_EQ(pad.Read(0, 0, d), 8);
	RT_CHECK_EQ(d[1], kModeAnalog);
	RT_CHECK_EQ(d[4], 0x10);
	RT_CHECK_EQ(d[5], 0x20);
	RT_CHECK_EQ(d[6], 0xf0);
	RT_CHECK_EQ(d[7], 0x00);
	RT_CHECK_EQ(d[8], 0); // no pressure bytes in plain analog mode
	RT_CHECK_EQ(buttons_of(d), kCircle);
	// Back to digital.
	RT_CHECK_EQ(pad.SetMainMode(0, 0, 0, 0), 1);
	pad.Vsync();
	RT_CHECK_EQ(pad.Read(0, 0, d), 4);
	RT_CHECK_EQ(d[1], kModeDigital);
}

RT_TEST(pressure_mode) {
	Pad pad;
	open_stable(pad);
	RT_CHECK_EQ(pad.InfoPressMode(0, 0), 1);
	RT_CHECK_EQ(pad.EnterPressMode(0, 0), 0); // digital: refused
	pad.SetMainMode(0, 0, 1, 3);
	pad.Vsync();
	RT_CHECK_EQ(pad.EnterPressMode(0, 0), 1);
	RT_CHECK_EQ(pad.GetReqState(0, 0), kReqBusy);
	pad.Vsync();
	HostInput in;
	in.buttons = kCross | kR2 | kUp;
	in.pressure[kPrCross] = 0x40;
	in.pressure[kPrSquare] = 0x77; // not pressed: reported 0
	in.pressure[kPrUp] = 0;        // pressed with no analog value: full
	pad.SetInput(0, in);
	pad.Vsync();
	uint8_t d[kDataSize];
	RT_CHECK_EQ(pad.Read(0, 0, d), 20);
	RT_CHECK_EQ(d[1], kModeDualShock2);
	RT_CHECK_EQ(d[8 + kPrCross], 0x40);
	RT_CHECK_EQ(d[8 + kPrSquare], 0);
	RT_CHECK_EQ(d[8 + kPrUp], 0xff);
	RT_CHECK_EQ(d[8 + kPrR2], 0xff);
	RT_CHECK_EQ(d[8 + kPrL2], 0);
	RT_CHECK_EQ(pad.InfoMode(0, 0, kModeCurId, 0), kTypeDualShock);
	RT_CHECK_EQ(pad.ExitPressMode(0, 0), 1);
	pad.Vsync();
	RT_CHECK_EQ(pad.Read(0, 0, d), 8);
	RT_CHECK_EQ(d[1], kModeAnalog);
}

RT_TEST(rumble_callback) {
	Pad pad;
	Rumble r;
	pad.SetRumbleCallback(&on_rumble, &r);
	open_stable(pad, 1);
	RT_CHECK_EQ(pad.InfoAct(1, 0, -1, 0), 2);
	RT_CHECK_EQ(pad.InfoAct(1, 0, 1, kActSize), 1);
	const uint8_t align[6] = {0, 1, 0xff, 0xff, 0xff, 0xff};
	RT_CHECK_EQ(pad.SetActAlign(1, 0, align), 1);
	RT_CHECK_EQ(pad.GetState(1, 0), kStateExecCmd);
	pad.Vsync();
	RT_CHECK_EQ(pad.GetState(1, 0), kStateStable);
	const uint8_t on[6] = {1, 0x80, 0, 0, 0, 0};
	RT_CHECK_EQ(pad.SetActDirect(1, 0, on), 1);
	RT_CHECK_EQ(r.calls, 1);
	RT_CHECK_EQ(r.port, 1);
	RT_CHECK_EQ(r.small, 0xff);
	RT_CHECK_EQ(r.large, 0x80);
	pad.SetActDirect(1, 0, on); // unchanged: no call
	RT_CHECK_EQ(r.calls, 1);
	pad.PortClose(1, 0); // closing stops the motors
	RT_CHECK_EQ(r.calls, 2);
	RT_CHECK_EQ(r.small, 0);
	RT_CHECK_EQ(r.large, 0);
}

RT_TEST(multitap_slots) {
	// The open sequence a real game uses: every open must succeed.
	Pad pad;
	pad.Init(0);
	RT_CHECK_EQ(pad.MtapInit(), 1);
	RT_CHECK_EQ(pad.MtapPortOpen(0), 1);
	RT_CHECK_EQ(pad.MtapGetConnection(0), 0);
	RT_CHECK_EQ(pad.GetSlotMax(0), 1);
	const int order[][2] = {{0, 0}, {1, 0}, {0, 1}, {0, 2}, {0, 3}};
	for (auto &ps : order) RT_CHECK_EQ(pad.PortOpen(ps[0], ps[1], g_buf[ps[0]][ps[1]]), 1);
	pad.Vsync();
	RT_CHECK_EQ(pad.GetState(0, 0), kStateStable);
	RT_CHECK_EQ(pad.GetState(1, 0), kStateStable);
	uint8_t d[kDataSize];
	for (int s = 1; s < kSlots; ++s) {
		RT_CHECK_EQ(pad.GetState(0, s), kStateDisconnected);
		RT_CHECK_EQ(pad.Read(0, s, d), 0);
		RT_CHECK_EQ(pad.InfoMode(0, s, kModeCurId, 0), 0);
		RT_CHECK_EQ(g_buf[0][s][dma::kOk], 0);
		RT_CHECK_EQ(pad.SetMainMode(0, s, 1, 3), 0);
	}
	RT_CHECK_EQ(pad.MtapPortClose(0), 1);
	RT_CHECK_EQ(pad.End(), 1);
	RT_CHECK_EQ(pad.GetState(0, 0), kStateDisconnected);
}

RT_TEST(hotplug) {
	Pad pad;
	open_stable(pad);
	HostInput in;
	in.connected = false;
	pad.SetInput(0, in);
	pad.Vsync();
	RT_CHECK_EQ(pad.GetState(0, 0), kStateDisconnected);
	uint8_t d[kDataSize];
	RT_CHECK_EQ(pad.Read(0, 0, d), 0);
	in.connected = true;
	pad.SetInput(0, in);
	pad.Vsync();
	RT_CHECK_EQ(pad.GetState(0, 0), kStateFindPad);
	pad.Vsync();
	RT_CHECK_EQ(pad.GetState(0, 0), kStateStable);
	RT_CHECK_EQ(pad.Read(0, 0, d), 4);
}

RT_TEST_MAIN()
