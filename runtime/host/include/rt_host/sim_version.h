// SPDX-License-Identifier: GPL-3.0-or-later
//
// The simulation's version table. Two builds can play each other online
// (lockstep, rollback) and replay each other's recordings only when their simulations are
// bit-identical; the simulation profile (runtime/host/tools/sim_profile.h) is the fingerprint the
// peers compare at HELLO and the broker filters rooms by. The files a run loads (the ELF, the game
// module, the VU AOT modules) enter it by their identities; the code compiled into rt-boot that
// changes guest state enters it through this table: one version per component, raised by hand
// whenever the component's guest-visible behaviour changes.
//
// The maintainers' guard (tools/sim_lock.py, not in the public source) keeps the table honest:
// runtime/sim-lock.txt records a hash of each component's sources; a source change fails the
// check until it is either recorded as simulation-neutral (a disc run shows the same state
// hashes) or declared as a new simulation (a version raised here, kSimCompat raised, a row in
// the project's simulation changelog). rt_host's sim_golden test (CI, no disc) checks synthetic
// programs' state hashes against runtime/host/tests/sim_golden.txt under the same table.
//
// Profile keys: a component at its baseline (1) adds nothing, and kSimCompat 1 adds nothing, so
// the profile ids of the builds before this table stay as they were; a raised component adds
// "sim.KEY=VERSION", a raised kSimCompat adds "sim=N". kLegacyKeys are the keys that were in the
// profile before the table (ipu=d102) and stay as they are.
//
// Host-only code (the lobby, the renderer, the window, audio output, input mapping, pacing, the
// net transport) is not listed: a change there never changes the profile.
#pragma once

#include <cstdint>
#include <string>

namespace rt::host::sim {

struct Component {
	const char* key;
	int version;
};

// tools/sim_lock.py reads the lines between the two markers (one entry per line).
// sim-table-begin
inline constexpr int kSimCompat = 2;
inline constexpr Component kComponents[] = {
    {"helpers", 1},  // recomp/include (compiled into the game module and the VU modules), module_flags.txt
    {"mem", 1},      // runtime/mem
    {"dmac", 1},     // runtime/dmac
    {"gif", 1},      // runtime/gif (GIF paths, GS privileged registers)
    {"time", 1},     // runtime/time (the clock, video timing, EE timers)
    {"vif", 1},      // runtime/vif
    {"kernel", 1},   // runtime/kernel
    {"host", 1},     // runtime/host/src, include (scheduling, checkpoints, snapshots)
    {"cdvd", 1},     // runtime/cdvd
    {"sif", 1},      // runtime/sif
    {"vu", 1},       // runtime/vu (the VU interpreters, VU0 direct, AOT glue)
    {"pad", 1},      // runtime/pad
    {"mc", 1},       // runtime/mc
    {"ipu", 1},      // runtime/ipu (on top of the legacy key ipu=d102)
    {"iop", 1},      // runtime/iop
    {"rspu2", 1},    // runtime/rspu2 (the sound driver HLE)
    {"spu2", 1},     // runtime/limbs/spu2
    {"softgs", 1},   // runtime/limbs/gs (--gs soft)
    {"native", 1},   // runtime/native, rt-boot's native_* (the native characters, stage, VU1, HUD)
    {"boot", 1},     // rt-boot's guest-side helpers (sim_skip, online rules, autopilot, override slots)
    {"hash", 1},     // the state hash the peers exchange (state_hash.h)
};
// sim-table-end

inline constexpr int kBaseline = 1;

struct LegacyKey {
	const char* key;
	const char* value;
};
inline constexpr LegacyKey kLegacyKeys[] = {
    {"ipu", "d102"},  // rt_ipu's IDCT (the clean-room IPU)
};

// Calls set(key, value) for every profile key the table adds (see above).
template <class Set>
void profile_keys(Set&& set) {
	for (const LegacyKey& k : kLegacyKeys) set(std::string(k.key), std::string(k.value));
	for (const Component& c : kComponents)
		if (c.version != kBaseline) set(std::string("sim.") + c.key, std::to_string(c.version));
	if (kSimCompat != kBaseline) set(std::string("sim"), std::to_string(kSimCompat));
}

// The release-visible compatibility number ("1.3 / sim 2", COMPAT.md section 4).
inline std::string label() { return "sim " + std::to_string(kSimCompat); }

// The table as text ("sim=1;helpers=1;mem=1;...") and its FNV-1a 64 (tools/sim_lock.py computes
// the same): the key of the CI golden file (runtime/host/tests/sim_golden.txt).
inline std::string table_text() {
	std::string t = "sim=" + std::to_string(kSimCompat);
	for (const Component& c : kComponents) t += std::string(";") + c.key + "=" + std::to_string(c.version);
	return t;
}
inline uint64_t table_fingerprint() {
	uint64_t h = 0xcbf29ce484222325ull;
	for (const char ch : table_text()) h = (h ^ uint8_t(ch)) * 0x100000001b3ull;
	return h;
}

}  // namespace rt::host::sim
