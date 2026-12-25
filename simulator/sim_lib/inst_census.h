#pragma once

// Instruction census: counts every executed instruction by its first parcel, split by monitor
// and user mode, records the first addresses at which a watch list of instructions ran, and
// summarizes the exchange packages loaded (mode bits, ECI, cluster numbers, interrupt causes).
//
// It answers the machine-identity questions for the FPGA J90 (cray-ng doc/cray-sim-todo.md,
// "Machine type"): which SV1-only and cache-related instructions a UNICOS boot issues, where the
// undocumented 0017x instructions run, and which clusters and modes the OS uses.
//
// Enabled by 'CensusFileName' in the mainframe configuration: the report is written there when
// the simulator exits, and on demand with the 'census' console command.

#include "cray_types.h"
#include <array>
#include <functional>
#include <ostream>
#include <string>
#include <vector>

class InstCensus_c {
public:
	InstCensus_c();

	// One executed instruction. aInstData/aInstSize: the parcels as SoftCpu_c reads them (for the
	// disassembly of a sample); aIba/aP: instruction base address and P, for the watch list.
	void Record(uint16_t aFirstParcel, bool aMonitorMode, uint64_t aInstData, size_t aInstSize, CAddr_t aIba, CProgramAddr_t aP) {
		uint64_t &Count = mCounts[aMonitorMode ? 1 : 0][aFirstParcel];
		if (Count == 0 && mCounts[aMonitorMode ? 0 : 1][aFirstParcel] == 0) {
			mSamples[aFirstParcel] = Sample_s{aInstData, aInstSize};
		}
		++Count;
		if (mWatchIdx[aFirstParcel] != 0) RecordWatched(mWatchIdx[aFirstParcel] - 1, aIba, aP);
	}
	// An exchange: aFlags are the interrupt flags that caused it (of the package going out); the rest
	// describe the package coming in
	void RecordExchange(uint16_t aFlags, uint16_t aNewMode, uint8_t aNewCluster, bool aNewEci);

	// aDisassemble turns a sample's parcels into text
	void Report(std::ostream &aStream, const std::function<std::string(uint64_t aInstData, size_t aInstSize)> &aDisassemble) const;

	struct Watch_s {
		const char *Pattern;    // octal, with 'i', 'j', 'k' for free fields
		uint16_t Value;
		uint16_t Mask;
		const char *Why;
	};
	static const std::vector<Watch_s> &GetWatchList();
protected:
	void RecordWatched(size_t aWatchIdx, CAddr_t aIba, CProgramAddr_t aP);

	static const size_t cMaxAddrPerWatch = 16;
	struct Sample_s { uint64_t Data; size_t Size; };
	struct WatchAddr_s { CAddr_t Iba; CProgramAddr_t P; };

	std::array<std::vector<uint64_t>, 2> mCounts;       // [user, monitor][first parcel]
	std::vector<Sample_s> mSamples;                     // [first parcel]: the first instruction seen
	std::vector<uint8_t> mWatchIdx;                     // [first parcel]: 1 + index into the watch list, or 0
	std::vector<std::vector<WatchAddr_s>> mWatchAddrs;  // [watch]: first distinct addresses

	uint64_t mExchangeCnt = 0;
	std::array<uint64_t, 16> mFlagCounts{};             // exchanges caused by each flag
	std::array<uint64_t, 16> mModeCounts{};             // packages loaded with each mode bit set
	std::array<uint64_t, 256> mClusterCounts{};         // packages loaded with each cluster number
	uint64_t mEciCount = 0;                             // packages loaded with ECI set
};
