#pragma once

// C++ port of cray-ng's rtl/ddr_model.py: a simulation-only model of the Cyclone V hard memory
// controller as seen from its Avalon-MM ports, for the Verilator harness (doc/verification.md,
// "Memory"; doc/interconnect.md, "Simulation model of the controller").
//
// The Python model is the specification. This one does the same thing step for step, including
// its random decisions (PyRandom_c gives CPython's random numbers), so the two give the same
// outputs on every cycle in every mode. ddr_replay checks that against traces recorded by the
// Python model's test bench (rtl/ddr_model_tb.py --trace).
//
// Cycle-based: Cycle() is one rising edge of the port clock. It takes the inputs as sampled at
// that edge and returns the outputs driven after it. Protocol misuse by the master throws
// DdrError_x, with the Python model's message.
//
// Needs only the standard library, so the harness can use it without sim_lib.

#include "py_random.h"
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <queue>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

class DdrError_x : public std::runtime_error {
public:
	explicit DdrError_x(const std::string &aMsg) : std::runtime_error(aMsg) {}
};

// A value that may be unknown (X in the Python model's Silicon simulation)
struct DdrWord_s {
	uint64_t Value = 0;
	bool Known = false;
	DdrWord_s() {}
	DdrWord_s(uint64_t aValue) : Value(aValue), Known(true) {}
	static DdrWord_s X() { return DdrWord_s(); }
	bool operator==(const DdrWord_s &aOther) const { return Known == aOther.Known && (!Known || Value == aOther.Value); }
	bool operator!=(const DdrWord_s &aOther) const { return !(*this == aOther); }
};

struct DdrFuzzConfig_s {
	// Levels 0 (off) to 3 (heavy); -1: drawn from the seed (off half the time). See ddr_model.py.
	int Stall = -1, ReadDelay = -1, BeatGaps = -1, VisDelay = -1, Arb = -1, Reorder = -1, Refresh = -1, Depth = -1, Cal = -1;
};

struct DdrConfig_s {
	enum class Mode_e { Ideal, Calibrated, Fuzz };
	enum class Uninit_e { Random, Zero, X };
	Mode_e Mode = Mode_e::Calibrated;
	uint64_t Seed = 1;
	unsigned NumPorts = 3;
	unsigned AddrBits = 24;
	unsigned MaxBurst = 16;
	unsigned PortCmdDepth = 8;
	unsigned PortWdataDepth = 64;
	unsigned PortRdataDepth = 64;
	unsigned SharedQueueDepth = 8;
	unsigned TransfersPerCycle = 3;
	std::vector<int> Priority = { 1, 1, 1 };
	std::vector<int> Weight = { 1, 1, 1 };
	int64_t MemClocksPerCycle = 3;
	int64_t TRp = 4, TRcd = 4, TCl = 5, TCwl = 5, TWr = 5, TRc = 15, TRefi = 2341, TRfc = 34;
	int64_t BurstMemClocks = 4;
	int64_t BurstWords = 2;
	int64_t TurnaroundMemClocks = 4;
	int64_t RdPortOffset = 9;
	int64_t ReadCmdGap = 1;
	int64_t IdealLatency = 4;
	int64_t CalCycles = 200;
	unsigned BankShift = 8;
	unsigned BankBits = 3;
	bool WordOnly = true;
	bool RequireBb = true;
	Uninit_e Uninit = Uninit_e::Random;
	DdrFuzzConfig_s Fuzz;
};

// One port's inputs at an edge, with the Avalon signal names
struct DdrAvalonIn_s {
	DdrWord_s Read = 0, Write = 0, Address = 0, BurstCount = 1, BeginBurstTransfer = 0, WriteData = 0, ByteEnable = 0xff;
};

// One port's outputs after an edge (unknown until first driven, as in the Python model)
struct DdrAvalonOut_s {
	DdrWord_s WaitRequestN, ReadDataValid, ReadData;
};

class DdrModel_c {
public:
	static const char *const FuzzKnobs[9];

	explicit DdrModel_c(const DdrConfig_s &aConfig);

	// One rising edge: aInReset is the reset input (true also for X); aInputs has one entry per port
	const std::vector<DdrAvalonOut_s> &Cycle(bool aInReset, const std::vector<DdrAvalonIn_s> &aInputs);
	const std::vector<DdrAvalonOut_s> &GetOutputs() const { return mOut; }
	DdrWord_s GetCalSuccess() const { return mCalDriven; }

	// Backdoor access to the memory (what a read issued now would return), and preloading
	DdrWord_s Peek(uint64_t aAddr) const;
	void Poke(uint64_t aAddr, uint64_t aValue);

	// Statistics, as ddr_model.py's report() and trace_summary() print them
	std::string Report() const;
	std::string TraceSummary() const;

	const DdrConfig_s &GetConfig() const { return mCfg; }

private:
	struct Slot_s;
	struct Cmd_s {
		char Kind = 'r';               // 'r' or 'w'
		unsigned Port = 0;
		uint64_t Addr = 0;
		unsigned Count = 0;
		std::vector<std::pair<DdrWord_s, uint64_t>> Beats;   // write data and byte enables
		int64_t Accept = 0;
		int64_t Ripe = 0;
		unsigned Bank = 0;
		int64_t Row = 0;
		std::shared_ptr<Slot_s> Slot;
		uint64_t Seq = 0;
		bool Opened = false;           // this command's row was opened for it (not a row hit)
		int64_t Entries = 0;
	};
	struct Slot_s {
		std::shared_ptr<Cmd_s> Cmd;
		bool HasWords = false;         // filled when the scheduler issues the read
		std::vector<DdrWord_s> Words;
		std::vector<int64_t> Ready;
		size_t Next = 0;
	};
	// A request as the Python model compares it: (rd, wr, addr, bc, bb, wdata, be)
	struct Req_s {
		bool Valid = false;
		DdrWord_s F[7];
		bool operator==(const Req_s &aOther) const;
		bool operator!=(const Req_s &aOther) const { return !(*this == aOther); }
		std::string Format() const;
	};
	struct Port_s {
		std::deque<std::shared_ptr<Cmd_s>> Cmds;    // accepted, not yet in the shared queue
		std::shared_ptr<Cmd_s> WBurst;              // write burst being collected
		int64_t WdataUsed = 0;
		int64_t RdataUsed = 0;
		std::deque<std::shared_ptr<Slot_s>> Slots;  // reads in acceptance order
		int64_t NextWordOk = 0;
		Req_s Pending;                              // last cycle's request, not accepted
		int Ready = 0;
		int64_t LastWriteAccept = -10;
	};
	class Bursty_c {
	public:
		Bursty_c(uint64_t aSeed, int aLevel) : mRng(aSeed), mLevel(aLevel) {}
		bool operator()(double aBoost = 1.0);
	private:
		PyRandom_c mRng;
		int mLevel;
		bool mStorm = false;
	};

	DdrConfig_s mCfg;
	std::unordered_map<uint64_t, DdrWord_s> mMem;
	std::map<std::string, int> mFuzzLevels;
	std::vector<PyRandom_c> mRng;                   // one per fuzz knob, in FuzzKnobs order
	std::vector<Bursty_c> mStallSrc, mGapSrc;
	unsigned mCmdDepth = 0, mSharedDepth = 0;
	int64_t mCalCycles = 0;
	std::vector<Port_s> mHp;
	std::vector<std::shared_ptr<Cmd_s>> mShared;
	std::vector<int64_t> mOpenRow, mRowReady, mColReady, mBankReady, mLastActivate;   // open row -1: none
	int64_t mBusFree = 0;
	char mBusDir = 0;                               // 0: none yet
	int64_t mSharedUsed = 0;
	std::priority_queue<int64_t, std::vector<int64_t>, std::greater<int64_t>> mReleases;   // memory clocks an entry frees at
	int64_t mNextRefresh = 0, mRefreshUntil = -1;
	uint64_t mSeq = 0;
	unsigned mRr = 0;
	int mRrLeft = 0;
	std::vector<std::pair<std::string, int64_t>> mSt;   // counters, in the Python model's order
	std::map<int64_t, int64_t> mLatHist;
	DdrWord_s mCalDriven;
	std::vector<DdrAvalonOut_s> mOut;
	int64_t mK = 0;
	bool mInReset = true;

	int Level(const char *aKnob) const { return mFuzzLevels.at(aKnob); }
	PyRandom_c &Rng(const char *aKnob);
	int64_t &St(const char *aName);
	int64_t Delay(PyRandom_c &aRng, int aLevel, int64_t aScale);
	DdrWord_s Uninit(uint64_t aAddr) const;
	void MemWrite(uint64_t aAddr, const DdrWord_s &aValue, uint64_t aBe);
	[[noreturn]] void Error(int64_t aK, unsigned aP, const std::string &aMsg) const;
	void ResolveFuzz();
	void Reset();
	void Accept(int64_t aK, unsigned aP, Port_s &aPort, const Req_s &aReq);
	void Transfer(int64_t aK);
	bool TransferOne(int64_t aK);
	void Schedule(int64_t aK);
	void Present(int64_t aK, unsigned aP, Port_s &aPort, DdrWord_s &aRdv, DdrWord_s &aData);
	void DoCycle(int64_t aK, const std::vector<Req_s> &aReqs);
};
