#include "inst_census.h"
#include "utils.h"
#include "exchange_packet.h"
#include <iomanip>
#include <sstream>

const std::vector<InstCensus_c::Watch_s> &InstCensus_c::GetWatchList() {
	// Value and mask are the first parcel in octal; free fields are 0 in the value and the mask
	static const std::vector<Watch_s> WatchList = {
		{ "0016j1", 0001601, 0177707, "IVC: invalidate the cache (SV1)" },
		{ "0034jk", 0003400, 0177700, "test-and-set (invalidates the cache when ECI is set)" },
		{ "002703", 0002703, 0177777, "ETSI: set ECI (SV1e)" },
		{ "002704", 0002704, 0177777, "CPA (SV1e)" },
		{ "002705", 0002705, 0177777, "CPR (SV1e)" },
		{ "002706", 0002706, 0177777, "CPW (SV1e)" },
		{ "002707", 0002707, 0177777, "DTSI: clear ECI (SV1e)" },
		{ "002210", 0002210, 0177777, "CBL (SV1)" },
		{ "1740j4", 0174004, 0177707, "BMM Vj: load the bit matrix (SV1)" },
		{ "070ij6", 0070006, 0177007, "Si Sj*BT: bit-matrix multiply (SV1)" },
		{ "174ij6", 0174006, 0177007, "Vi Vj*BT: bit-matrix multiply (SV1)" },
		{ "0017j2", 0001702, 0177707, "undocumented (C90 mode: BP,k Aj covers k = 0, 1 only)" },
		{ "0017j3", 0001703, 0177707, "undocumented" },
		{ "0017j4", 0001704, 0177707, "undocumented" },
		{ "0017j6", 0001706, 0177707, "undocumented" },
		{ "0015j0", 0001500, 0177707, "select performance counter group" },
		{ "0015j1", 0001501, 0177707, "maintenance mode" },
		{ "073i01", 0073001, 0177077, "Si SR0: read the status register" },
		{ "073i11", 0073011, 0177077, "read performance counters" },
		{ "073i21", 0073021, 0177077, "advance performance counter" },
		{ "073i31", 0073031, 0177077, "clear performance counter pointer" },
		{ "073i61", 0073061, 0177077, "increment performance counter" },
	};
	return WatchList;
}

InstCensus_c::InstCensus_c() {
	for (auto &Counts : mCounts) Counts.resize(65536, 0);
	mSamples.resize(65536, Sample_s{0, 0});
	mWatchIdx.resize(65536, 0);
	const auto &WatchList = GetWatchList();
	CRAY_ASSERT(WatchList.size() < 255);
	mWatchAddrs.resize(WatchList.size());
	for (size_t Parcel = 0; Parcel < 65536; ++Parcel) {
		for (size_t Idx = 0; Idx < WatchList.size(); ++Idx) {
			if ((Parcel & WatchList[Idx].Mask) == WatchList[Idx].Value) { mWatchIdx[Parcel] = uint8_t(Idx + 1); break; }
		}
	}
}

void InstCensus_c::RecordWatched(size_t aWatchIdx, CAddr_t aIba, CProgramAddr_t aP) {
	auto &Addrs = mWatchAddrs[aWatchIdx];
	if (Addrs.size() >= cMaxAddrPerWatch) return;
	for (auto &Addr : Addrs) if (Addr.Iba == aIba && Addr.P == aP) return;
	Addrs.push_back(WatchAddr_s{aIba, aP});
}

void InstCensus_c::RecordExchange(uint16_t aFlags, uint16_t aNewMode, uint8_t aNewCluster, bool aNewEci) {
	++mExchangeCnt;
	for (size_t Bit = 0; Bit < 16; ++Bit) {
		if ((aFlags >> Bit) & 1) ++mFlagCounts[Bit];
		if ((aNewMode >> Bit) & 1) ++mModeCounts[Bit];
	}
	++mClusterCounts[aNewCluster];
	if (aNewEci) ++mEciCount;
}

static std::string OctStr(uint64_t aValue, int aDigits) {
	std::stringstream Str;
	Str << std::oct << std::setw(aDigits) << std::setfill('0') << aValue;
	return Str.str();
}

static std::string FlagName(size_t aBit) {
	Flags_c Flag(uint16_t(1 << aBit));
	if (Flag.IsInterruptFromInternalCpu()) return "interprocessor interrupt";
	if (Flag.IsDeadlock()) return "deadlock";
	if (Flag.IsProgrammableClockInterrupt()) return "programmable clock";
	if (Flag.IsMcuInterrupt()) return "MCU interrupt";
	if (Flag.IsFloatingPointError()) return "floating-point error";
	if (Flag.IsOperandRangeError()) return "operand range error";
	if (Flag.IsProgramRangeError()) return "program range error";
	if (Flag.IsMemoryError()) return "memory error";
	if (Flag.IsIoInterrupt()) return "I/O interrupt";
	if (Flag.IsErrorExit()) return "error exit";
	if (Flag.IsNormalExit()) return "normal exit";
	return "flag bit " + std::to_string(aBit);
}

static std::string ModeName(size_t aBit) {
	switch (1 << aBit) {
		case 0x1000: return "WS (waiting for semaphore)";
		case 0x0800: return "ESL (second vector logical)";
		case 0x0400: return "PS (J90) / BML (SV1)";
		case 0x0200: return "FPS (floating-point error status)";
		case 0x0100: return "BDM (bidirectional memory)";
		case 0x0080: return "IOR (operand range error mode)";
		case 0x0040: return "IFP (floating-point error mode)";
		case 0x0020: return "IUM (uncorrectable memory error mode)";
		case 0x0010: return "ICM (correctable memory error mode)";
		case 0x0008: return "EAM (enhanced addressing)";
		case 0x0004: return "SEI (selected for external interrupts)";
		case 0x0002: return "IMM (interrupt monitor mode)";
		case 0x0001: return "MM (monitor mode)";
		default: return "mode bit " + std::to_string(aBit);
	}
}

void InstCensus_c::Report(std::ostream &aStream, const std::function<std::string(uint64_t aInstData, size_t aInstSize)> &aDisassemble) const {
	uint64_t Total[2] = {0, 0};
	size_t Distinct = 0;
	for (size_t Parcel = 0; Parcel < 65536; ++Parcel) {
		Total[0] += mCounts[0][Parcel];
		Total[1] += mCounts[1][Parcel];
		if (mCounts[0][Parcel] + mCounts[1][Parcel] != 0) ++Distinct;
	}
	aStream << "Instructions: " << Total[0] + Total[1] << " (monitor mode " << Total[1] << ", user mode " << Total[0] << "), " << Distinct << " distinct first parcels" << std::endl;
	aStream << std::endl;

	aStream << "Watch list (monitor / user counts; first addresses as word:parcel, with IBA when not 0):" << std::endl;
	const auto &WatchList = GetWatchList();
	for (size_t Idx = 0; Idx < WatchList.size(); ++Idx) {
		uint64_t Count[2] = {0, 0};
		for (size_t Parcel = 0; Parcel < 65536; ++Parcel) {
			if ((Parcel & WatchList[Idx].Mask) != WatchList[Idx].Value) continue;
			if (mWatchIdx[Parcel] != Idx + 1) continue;
			Count[0] += mCounts[0][Parcel];
			Count[1] += mCounts[1][Parcel];
		}
		aStream << "  " << WatchList[Idx].Pattern << "  " << std::setw(12) << Count[1] << " / " << std::setw(12) << Count[0] << "  " << WatchList[Idx].Why;
		if (Count[0] + Count[1] == 0) aStream << "  -- not issued";
		aStream << std::endl;
		const auto &Addrs = mWatchAddrs[Idx];
		if (!Addrs.empty()) {
			aStream << "           at";
			for (auto &Addr : Addrs) {
				aStream << " " << HexPrinter(Addr.P / 4, 8) << ":p" << (Addr.P % 4);
				if (Addr.Iba != 0) aStream << "(IBA " << HexPrinter(Addr.Iba, 8) << ")";
			}
			if (Addrs.size() >= cMaxAddrPerWatch) aStream << " ...";
			aStream << std::endl;
		}
	}
	aStream << std::endl;

	aStream << "Exchanges: " << mExchangeCnt << std::endl;
	if (mExchangeCnt != 0) {
		aStream << "  caused by (outgoing flags):" << std::endl;
		for (size_t Bit = 0; Bit < 16; ++Bit) {
			if (mFlagCounts[Bit] != 0) aStream << "    " << std::setw(12) << mFlagCounts[Bit] << "  " << FlagName(Bit) << std::endl;
		}
		aStream << "  packages loaded with each mode bit set:" << std::endl;
		for (size_t Bit = 0; Bit < 16; ++Bit) {
			if (mModeCounts[Bit] != 0) aStream << "    " << std::setw(12) << mModeCounts[Bit] << "  " << ModeName(Bit) << std::endl;
		}
		aStream << "    " << std::setw(12) << mEciCount << "  ECI (cache invalidate on test-and-set)" << std::endl;
		aStream << "  cluster numbers loaded:";
		for (size_t Cln = 0; Cln < mClusterCounts.size(); ++Cln) {
			if (mClusterCounts[Cln] != 0) aStream << " CLN " << Cln << ": " << mClusterCounts[Cln];
		}
		aStream << std::endl;
	}
	aStream << std::endl;

	aStream << "All instructions by first parcel (octal), monitor / user counts, with the disassembly of the first one seen:" << std::endl;
	for (size_t Parcel = 0; Parcel < 65536; ++Parcel) {
		if (mCounts[0][Parcel] + mCounts[1][Parcel] == 0) continue;
		aStream << "  " << OctStr(Parcel, 6) << "  " << std::setw(12) << mCounts[1][Parcel] << " / " << std::setw(12) << mCounts[0][Parcel] << "  " << aDisassemble(mSamples[Parcel].Data, mSamples[Parcel].Size) << std::endl;
	}
}
