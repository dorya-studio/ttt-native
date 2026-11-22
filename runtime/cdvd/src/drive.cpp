// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_cdvd HLE drive: libcdvd's EE calls over an Image (README.md has the semantics and their
// evidence). Written for this runtime, not a port.
#include "rt_cdvd/cdvd.h"

#include <cstring>

namespace rt::cdvd {

int Drive::sceCdInit(int mode) {
	if (mode == k::InitExit) {
		inited_ = false;
		pending_ = 0;
		return 1;
	}
	inited_ = true;
	error_ = k::ErNo;
	if (mode == k::InitInit) {
		// SCECdINIT waits for the drive to settle [T]; nothing to wait for here.
	}
	return 1;
}

int Drive::sceCdMmode(int media) {
	if (media != k::MmodeCd && media != k::MmodeDvd) return 0;
	media_ = media;
	return 1;
}

int Drive::sceCdDiskReady(int mode) {
	if (!ready()) return k::NotReady;
	if (mode == 0) {
		while (busy()) service();
		return k::Complete;
	}
	return busy() ? k::NotReady : k::Complete;
}

int Drive::sceCdGetDiskType() const {
	if (!ready()) return k::DiskNoDisc;
	// A CD-sized volume (<= 360000 sectors, 80 minutes [T]) is a PS2 CD; raw sector images are
	// CDs too.
	if (img_->format() != SectorFormat::Iso2048) return k::DiskPs2Cd;
	return img_->sector_count() <= 360000 ? k::DiskPs2Cd : k::DiskPs2Dvd;
}

int Drive::sceCdSearchFile(CdlFile *out, std::string_view name) {
	if (!out) return 0;
	if (!ready()) {
		error_ = tray_open_ ? k::ErTrmOpn : k::ErNoDisc;
		return 0;
	}
	bool dir = false;
	CdlFile f;
	if (!search_file(*img_, name, f, &dir) || dir) return 0;
	*out = f;
	return 1;
}

int Drive::sceCdRead(uint32_t lsn, uint32_t sectors, uint32_t ee_buf, const ReadMode &mode) {
	if (busy()) return 0;  // one command at a time: the caller retries [T]
	if (!ready()) {
		error_ = tray_open_ ? k::ErTrmOpn : k::ErNoDisc;
		if (cb_) cb_(k::FuncRead);
		return 1;  // accepted, ends at once with the error (sceCdSync then sees it) [I]
	}
	uint32_t unit = kSector;
	if (mode.datapattern == k::Pattern2328) unit = 2328;
	else if (mode.datapattern == k::Pattern2340) unit = 2340;
	else if (mode.datapattern != k::Pattern2048) {
		error_ = k::ErPrm;
		return 0;
	}
	if (unit != kSector && img_->format() != SectorFormat::Raw2352Mode2 && img_->format() != SectorFormat::Raw2352Mode1) {
		error_ = k::ErPrm;  // no raw bytes behind a 2048-byte image [I]
		return 0;
	}
	error_ = k::ErNo;
	lsn_ = lsn;
	pending_ = sectors;
	addr_ = ee_buf;
	unit_ = unit;
	if (sectors == 0) finish(k::ErNo);
	return 1;
}

void Drive::finish(int err) {
	pending_ = 0;
	error_ = err;
	if (cb_) cb_(k::FuncRead);
}

void Drive::service() {
	if (!busy()) return;
	if (!ready()) {
		finish(tray_open_ ? k::ErTrmOpn : k::ErNoDisc);
		return;
	}
	uint8_t buf[kRaw];
	for (uint32_t i = 0; i < per_service_ && pending_ > 0; ++i) {
		if (lsn_ >= img_->sector_count()) {
			finish(k::ErEom);
			return;
		}
		bool ok;
		if (unit_ == kSector) ok = img_->read_user(lsn_, buf);
		else ok = img_->read_raw_tail(lsn_, unit_ == 2340 ? 12 : 24, buf, unit_);
		if (!ok || !sink_ || !sink_(addr_, std::span<const uint8_t>(buf, unit_))) {
			finish(k::ErRead);
			return;
		}
		++lsn_;
		addr_ += unit_;
		--pending_;
	}
	if (pending_ == 0) finish(k::ErNo);
}

int Drive::sceCdSync(int mode) {
	if (mode == 0) {
		while (busy()) service();
		return 0;
	}
	return busy() ? 1 : 0;
}

int Drive::sceCdStatus() const {
	if (tray_open_) return k::StatShellOpen;
	if (!img_) return k::StatStop;
	if (busy()) return k::StatRead;
	return k::StatPause;  // spun up and idle after init [I]
}

int Drive::sceCdTrayReq(int param, uint32_t *traychk) {
	switch (param) {
	case k::TrayOpen:
		if (!tray_open_) tray_changed_ = true;
		tray_open_ = true;
		if (busy()) finish(k::ErTrmOpn);
		return 1;
	case k::TrayClose:
		if (tray_open_) tray_changed_ = true;
		tray_open_ = false;
		return 1;
	case k::TrayCheck:
		if (traychk) *traychk = tray_changed_ ? 1u : 0u;
		tray_changed_ = false;
		return 1;
	default:
		error_ = k::ErPrm;
		return 0;
	}
}

Callback Drive::sceCdCallback(Callback cb) {
	Callback old = std::move(cb_);
	cb_ = std::move(cb);
	return old;
}

} // namespace rt::cdvd
