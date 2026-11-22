// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_pad: high-level emulation (HLE) of the EE libpad and libmtap API (runtime/pad/README.md).
//
// The translated game calls scePad* and sceMtap*; the runtime's stubs forward those calls to a
// Pad object here instead of running libpad's SIF RPC to padman on the IOP. The model keeps
// the libpad state machine (port state, request state, mode, pressure mode, actuators), writes
// the per-port DMA buffer the game handed to scePadPortOpen in the layout libpad uses, takes
// host input through HostInput, and sends rumble out through a callback.
//
// Timing: commands that take frames on hardware (open, mode switch, actuator alignment,
// pressure mode) complete at the next Vsync() call; the shell calls Vsync() once per guest
// vertical blank.
//
// Thread rule RT3: one guest thread owns a Pad; nothing here locks. SetInput() is called on
// that same thread (the shell copies host input in at the vsync checkpoint).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace rt::host {
struct SnapAccess;
}

namespace rt::pad {

inline constexpr int kPorts = 2;
inline constexpr int kSlots = 4;           // slot 0 plus the three multitap slots
inline constexpr std::size_t kDmaBufferSize = 256; // scePadPortOpen's buffer, 64-byte aligned
inline constexpr std::size_t kDataSize = 32;       // scePadRead's output

// scePadGetState values [T libpad.h PAD_STATE_*; Play! Iop_PadMan.cpp writes 6 = stable].
enum State : int {
	kStateDisconnected = 0,
	kStateFindPad = 1,
	kStateFindCtp1 = 2,
	kStateExecCmd = 5,
	kStateStable = 6,
	kStateError = 7,
};

// scePadGetReqState values [T libpad.h PAD_RSTAT_*].
enum ReqState : int { kReqComplete = 0, kReqFailed = 1, kReqBusy = 2 };

// scePadInfoMode terms [T libpad.h PAD_MODE*].
enum ModeTerm : int { kModeCurId = 1, kModeCurExId = 2, kModeCurOffs = 3, kModeTable = 4 };

// scePadInfoAct terms [T libpad.h PAD_ACT*].
enum ActTerm : int { kActFunc = 1, kActSub = 2, kActSize = 3, kActCurr = 4 };

// Controller type ids (the high nibble of the mode byte) [T libpad.h PAD_TYPE_*].
inline constexpr int kTypeDigital = 4;
inline constexpr int kTypeDualShock = 7;

// The mode byte in data[1] [V pcsx2/SIO/Pad/PadTypes.h:35-39].
inline constexpr uint8_t kModeDigital = 0x41;
inline constexpr uint8_t kModeAnalog = 0x73;
inline constexpr uint8_t kModeDualShock2 = 0x79; // analog with pressure bytes

// Button masks as the game sees them after inverting data[2] | data[3] << 8 [T libpad.h].
enum Button : uint16_t {
	kSelect = 0x0001, kL3 = 0x0002, kR3 = 0x0004, kStart = 0x0008,
	kUp = 0x0010, kRight = 0x0020, kDown = 0x0040, kLeft = 0x0080,
	kL2 = 0x0100, kR2 = 0x0200, kL1 = 0x0400, kR1 = 0x0800,
	kTriangle = 0x1000, kCircle = 0x2000, kCross = 0x4000, kSquare = 0x8000,
};

// Pressure byte order, data[8 + i] [V pcsx2/SIO/Pad/PadDualshock2.cpp:279-302].
enum PressureIndex : int {
	kPrRight = 0, kPrLeft, kPrUp, kPrDown, kPrTriangle, kPrCircle, kPrCross, kPrSquare,
	kPrL1, kPrR1, kPrL2, kPrR2, kPressureCount
};

// Host input for one pad. buttons: pressed = 1 (Button masks). Sticks: 0x00-0xFF, 0x80 centre.
struct HostInput {
	bool connected = true;
	uint16_t buttons = 0;
	uint8_t rx = 0x80, ry = 0x80, lx = 0x80, ly = 0x80;
	// 0 = not pressed, 0xFF = full. A pressed button with pressure 0 reports 0xFF.
	std::array<uint8_t, kPressureCount> pressure{};
};

// Rumble out: small motor is on/off (0 or 0xFF), large motor 0-255.
using RumbleFn = void (*)(void *user, int port, int slot, uint8_t small_motor, uint8_t large_motor);

class Pad {
	// The snapshot file (rt_snap.hpp) reads and writes the state.
	friend struct rt::host::SnapAccess;

public:
	Pad();

	// libpad.
	int Init(int mode);
	int End();
	int PortOpen(int port, int slot, uint8_t *dma_buffer); // dma_buffer: kDmaBufferSize bytes
	int PortClose(int port, int slot);
	int GetState(int port, int slot) const;
	int GetReqState(int port, int slot) const;
	int SetReqState(int port, int slot, int state);
	int Read(int port, int slot, uint8_t *out) const; // out: kDataSize bytes; returns bytes valid
	int InfoMode(int port, int slot, int term, int offs) const;
	int SetMainMode(int port, int slot, int offs, int lock);
	int InfoAct(int port, int slot, int actno, int term) const;
	int SetActAlign(int port, int slot, const uint8_t *align6);
	int SetActDirect(int port, int slot, const uint8_t *data6);
	int InfoPressMode(int port, int slot) const;
	int EnterPressMode(int port, int slot);
	int ExitPressMode(int port, int slot);
	int GetPortMax() const { return kPorts; }
	int GetSlotMax(int port) const;

	// libmtap. No multitap is ever connected; slots 1-3 open but report no pad.
	int MtapInit();
	int MtapPortOpen(int port);
	int MtapPortClose(int port);
	int MtapGetConnection(int port) const;

	// Host side.
	void SetInput(int port, const HostInput &input);
	void SetRumbleCallback(RumbleFn fn, void *user) { rumble_ = fn; rumble_user_ = user; }
	void Vsync();
	// Between two Vsync() calls: rewrite the DMA buffers of the open, stable slots with the
	// current input (SetInput), nothing else changed (no frame count, no pending command). The
	// shell calls it right before the game reads the buffer, so input that came after the
	// VBLANK still reaches this read (rt-boot --input-poll read).
	void Refresh();
	uint32_t frame() const { return frame_; }

private:
	enum class Pending : uint8_t { None, Open, Mode, Align, Press };
	struct Slot {
		bool open = false;
		uint8_t *dma = nullptr;
		int state = kStateDisconnected;
		int req = kReqComplete;
		Pending pending = Pending::None;
		uint8_t mode = kModeDigital;     // current mode byte
		uint8_t want_mode = kModeDigital; // mode after the pending command
		bool locked = false;
		std::array<uint8_t, 6> align{0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
		uint8_t small = 0, large = 0;
	};

	Slot *slot_at(int port, int slot);
	const Slot *slot_at(int port, int slot) const;
	bool has_pad(int port, int slot) const;
	void build_data(int port, const Slot &s, uint8_t *out) const;
	void write_dma(int port, int slot, Slot &s);
	void set_motors(int port, int slot, Slot &s, uint8_t small_motor, uint8_t large_motor);

	bool inited_ = false;
	uint32_t frame_ = 0;
	std::array<std::array<Slot, kSlots>, kPorts> slots_{};
	std::array<HostInput, kPorts> input_{};
	std::array<bool, kPorts> mtap_open_{};
	RumbleFn rumble_ = nullptr;
	void *rumble_user_ = nullptr;
};

// Byte offsets inside each 128-byte half of the DMA buffer, the libpad 2.x ("EX") layout
// [V Play! Source/iop/Iop_PadMan.h:72-95 (PADDATAEX), read 2026-10-31 at commit 1f272327].
namespace dma {
inline constexpr std::size_t kHalf = 0x80;
inline constexpr std::size_t kData = 0x00;      // 32 bytes, as scePadRead returns them
inline constexpr std::size_t kModeTable = 0x50; // 4 x u16
inline constexpr std::size_t kFrame = 0x58;     // u32
inline constexpr std::size_t kLength = 0x60;    // u32
inline constexpr std::size_t kModeOk = 0x64;
inline constexpr std::size_t kModeCurId = 0x65;
inline constexpr std::size_t kNrOfModes = 0x68;
inline constexpr std::size_t kModeCurOffset = 0x69;
inline constexpr std::size_t kState = 0x70;
inline constexpr std::size_t kReqState = 0x71;
inline constexpr std::size_t kOk = 0x72;
} // namespace dma

} // namespace rt::pad
