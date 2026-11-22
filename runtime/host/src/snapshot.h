// SPDX-License-Identifier: GPL-3.0-or-later
//
// The in-process machine snapshot's contents (O3d; host.cpp save_state/load_state), shared with
// the snapshot file's walk (O3g; snap_file.cpp).
#pragma once

#include <map>
#include <memory>

#include "rt_host/host.h"

namespace rt::host {

struct Host::Snapshot {
	const Host* owner = nullptr;
	std::unique_ptr<RtMem, void (*)(RtMem*)> mem{nullptr, rt_mem_destroy};
	std::unique_ptr<RtDmac, void (*)(RtDmac*)> dmac{nullptr, rt_dmac_destroy};
	std::unique_ptr<RtIpu, void (*)(RtIpu*)> ipu{nullptr, rt_ipu_destroy};
	rt::time::TimeModel time;
	CountingSink sink;
	std::unique_ptr<rt::gif::GsPrivRegs> gs;
	std::unique_ptr<rt::gif::GifUnit> gif;
	std::unique_ptr<rt::vif::Vif> vif0, vif1;
	std::unique_ptr<rt::vu::Vu1> vu1, vu0;
	RcVu1Aot vu0s{};
	std::unique_ptr<rt::kernel::Kernel> kernel;
	std::unique_ptr<rt::sif::Transport> sif;
	std::unique_ptr<rt::sif::IopSifCmd> iop;
	std::unique_ptr<rt::cdvd::Drive> cd;
	std::unique_ptr<rt::pad::Pad> pad;
	std::unique_ptr<rt::mc::Mc> mc;
	std::unique_ptr<rt::iop::IopHle> hle;
	RcEe c{};
	std::map<uint32_t, uint32_t> sif_sreg;
	uint32_t sif_dma_id = 0;
	bool ipu_kick = false;
	int64_t last_budget = 0;
	int ended_thread = 0;
	// O5b: a snapshot of the incremental ring (Host::save_state_ring): main RAM is the ring's (this
	// id there), not mem's. 0: a whole snapshot.
	uint64_t ring_id = 0;
};

}  // namespace rt::host
