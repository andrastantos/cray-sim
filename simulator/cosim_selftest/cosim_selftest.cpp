// Self-test of the co-simulation checker (cosim.h) without RTL: a software core (a second
// cray-sim CPU with its own memory) plays the hardware and reports each instruction, its
// register writes and its stores to the checker, which compares them with the reference.
//
// Usage: cosim_selftest IMAGE [--mem WORDS] [--sv1] [--max N] [--seed N] [--delay MAX]
//                       [--fault KIND[@N]]
//
// IMAGE is a memory image with the exchange package the program starts from in words 0-15,
// as jrun leaves it (jrun.py prog.s --work DIR writes DIR/image.bin). The program ends with
// EXIT or TERMINATE.
//
// The core reports one instruction per cycle, in order, and delivers each register write and
// store 0 to MAX cycles later (--delay, default 8; 0 completes everything in its own cycle), as
// a pipeline would: writes to different registers in any order, writes to one register in
// program order, stores in program order. Before an exchange it drains, as the hardware must.
//
// --fault corrupts what the software core reports, at the first instruction from N on (default
// 0) where the fault applies, to check that the checker catches it. KIND is one of:
//   value        flip bit 0 of a register write's value
//   reg          report a register write against the next register of the same file
//   wrong-p      report the instruction at the wrong address
//   wrong-seq    report a register write under the next instruction's number
//   reorder      deliver a register write before an older write to the same register
//   store-data   flip bit 0 of a store's data
//   store-addr   flip bit 0 of a store's address
//   drop-store   leave a store out
//   extra-store  report a store twice
//   drop-write   leave a register write out
//   extra-write  report a register write twice
//   xflags       flip a flag in an exchange the hardware reports (needs --strict-flags to fail)
//
// --strict-flags makes a flags difference at an exchange a mismatch instead of a warning.
//
// When the software core has an enabled interrupt pending after an instruction (an exit, an
// error), it exchanges, as hardware would, and reports the exchange with its flags; the checker
// has the reference follow and compares the exchange-package stores.
//
// --max N stops after N instructions (default 10,000,000); that counts as a pass.
//
// Exit status: 0 the run passed, 1 the checker reported a mismatch, 2 usage or setup error,
// 3 the requested fault never found an instruction it applies to.

#include "cosim.h"
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <random>
#include <algorithm>

typedef SoftCpu_c::Reg_e Reg_e;

// The register a write would go to if its index were off by one, in the same file
static uint32_t NextReg(uint32_t aReg) {
	uint32_t Base = aReg & uint32_t(Reg_e::BaseMask);
	uint32_t Idx = aReg & uint32_t(Reg_e::RegMask);
	uint32_t Count = 8;
	if (Base == uint32_t(Reg_e::BBase) || Base == uint32_t(Reg_e::TBase)) Count = 64;
	if (Base == uint32_t(Reg_e::VBase)) return Base | ((Idx + 64) % (8 * 64));
	return Base | ((Idx + 1) % Count);
}

// What the core has yet to deliver: register writes and stores, each due at a cycle
struct Pending_s {
	uint64_t Due;
	uint64_t Seq;
	bool IsStore;
	uint32_t Reg;
	CAddr_t Addr;
	CInt_t Value;
};

class Pipe_c {
public:
	Pipe_c(Checker_c &aChecker, uint64_t aSeed, uint64_t aMaxDelay) : mChecker(aChecker), mRandom(aSeed), mMaxDelay(aMaxDelay) {}
	// Queue a write; it can't be due before an older write to the same register
	void Write(uint64_t aSeq, uint32_t aReg, CInt_t aValue, uint64_t aCycle) {
		uint64_t Due = std::max(aCycle + Delay(), mRegDue[aReg]);
		mRegDue[aReg] = Due;
		mQueue.push_back(Pending_s{Due, aSeq, false, aReg, 0, aValue});
	}
	// Queue a store; stores are due in program order
	void Store(uint64_t aSeq, CAddr_t aAddr, CInt_t aData, uint64_t aCycle) {
		mStoreDue = std::max(aCycle + Delay(), mStoreDue);
		mQueue.push_back(Pending_s{mStoreDue, aSeq, true, 0, aAddr, aData});
	}
	// Deliver everything due by aCycle (everything, with aCycle = ~0), oldest queued first
	size_t Deliver(uint64_t aCycle) {
		size_t Delivered = 0;
		std::vector<Pending_s> Due;
		auto Keep = std::stable_partition(mQueue.begin(), mQueue.end(), [aCycle](const Pending_s &aP) { return aP.Due > aCycle; });
		Due.assign(Keep, mQueue.end());
		mQueue.erase(Keep, mQueue.end());
		std::stable_sort(Due.begin(), Due.end(), [](const Pending_s &aA, const Pending_s &aB) { return aA.Due < aB.Due; });
		for (auto &P : Due) {
			if (P.IsStore) mChecker.Store(P.Seq, P.Addr, P.Value);
			else mChecker.RegWrite(P.Seq, P.Reg, P.Value);
			++Delivered;
		}
		return Delivered;
	}
	bool Empty() const { return mQueue.empty(); }
	// The reorder fault: make the newest queued write to aReg due before the older ones
	bool Reorder(uint32_t aReg) {
		Pending_s *Newest = nullptr;
		uint64_t OldestDue = ~uint64_t(0);
		size_t Count = 0;
		for (auto &P : mQueue) {
			if (P.IsStore || P.Reg != aReg) continue;
			++Count;
			OldestDue = std::min(OldestDue, P.Due);
			Newest = &P;
		}
		if (Count < 2) return false;
		Newest->Due = OldestDue - 1;
		return true;
	}
	bool HasQueuedWrite(uint32_t aReg) const {
		for (auto &P : mQueue) if (!P.IsStore && P.Reg == aReg) return true;
		return false;
	}
protected:
	uint64_t Delay() { return mMaxDelay == 0 ? 0 : mRandom() % (mMaxDelay + 1); }
	Checker_c &mChecker;
	std::mt19937_64 mRandom;
	uint64_t mMaxDelay;
	std::vector<Pending_s> mQueue;
	std::map<uint32_t, uint64_t> mRegDue;
	uint64_t mStoreDue = 0;
};

static int Usage(const char *aMsg) {
	std::cerr << "cosim_selftest: " << aMsg << std::endl;
	std::cerr << "usage: cosim_selftest IMAGE [--mem WORDS] [--sv1] [--max N] [--seed N] [--delay MAX] [--strict-flags] [--fault KIND[@N]]" << std::endl;
	return 2;
}

int main(int argc, const char **argv) {
	std::string ImageName;
	size_t MemWords = 0x100000;
	size_t MaxInsts = 10000000;
	uint64_t Seed = 1;
	uint64_t MaxDelay = 8;
	bool StrictFlags = false;
	MachineTypes_e Machine = MachineTypes_e::J90;
	std::string Fault;
	size_t FaultAt = 0;
	for (int i = 1; i < argc; ++i) {
		std::string Arg(argv[i]);
		if (Arg == "--mem" && i + 1 < argc) MemWords = std::stoul(argv[++i], nullptr, 0);
		else if (Arg == "--max" && i + 1 < argc) MaxInsts = std::stoul(argv[++i], nullptr, 0);
		else if (Arg == "--seed" && i + 1 < argc) Seed = std::stoull(argv[++i], nullptr, 0);
		else if (Arg == "--delay" && i + 1 < argc) MaxDelay = std::stoull(argv[++i], nullptr, 0);
		else if (Arg == "--strict-flags") StrictFlags = true;
		else if (Arg == "--sv1") Machine = MachineTypes_e::SV1;
		else if (Arg == "--fault" && i + 1 < argc) {
			Fault = argv[++i];
			size_t At = Fault.find('@');
			if (At != std::string::npos) { FaultAt = std::stoul(Fault.substr(At + 1), nullptr, 0); Fault = Fault.substr(0, At); }
		}
		else if (Arg.size() > 0 && Arg[0] == '-') return Usage(("unknown option " + Arg).c_str());
		else ImageName = Arg;
	}
	static const char *Faults[] = { "", "value", "reg", "wrong-p", "wrong-seq", "reorder", "store-data", "store-addr", "drop-store", "extra-store", "drop-write", "extra-write", "xflags" };
	if (std::find(std::begin(Faults), std::end(Faults), Fault) == std::end(Faults)) return Usage(("unknown fault " + Fault).c_str());
	if (ImageName.empty()) return Usage("no image");

	std::ifstream ImageFile(ImageName, std::ios::binary);
	if (!ImageFile.good()) return Usage(("can't open " + ImageName).c_str());
	std::vector<uint8_t> Image((std::istreambuf_iterator<char>(ImageFile)), std::istreambuf_iterator<char>());
	if (Image.size() > MemWords * 8) return Usage("the image is larger than the memory");

	try {
		// Two machines with their own memories: one for the reference, one for the software core
		Mainframe_c RefMachine(MemWords, Machine);
		Mainframe_c CoreMachine(MemWords, Machine);
		std::copy(Image.begin(), Image.end(), RefMachine.GetMemory().begin());
		std::copy(Image.begin(), Image.end(), CoreMachine.GetMemory().begin());
		ReferenceCpu_c Reference(RefMachine);
		ReferenceCpu_c Core(CoreMachine);
		Reference.LoadExchangePacket(0);
		Core.LoadExchangePacket(0);
		Checker_c::Options_s Options;
		Options.StrictFlags = StrictFlags;
		Options.TimeoutCycles = 1000 + 10 * MaxDelay;
		Checker_c Checker(Reference, Reference.GetLogger(), Options);
		Pipe_c Pipe(Checker, Seed, MaxDelay);

		bool FaultApplied = false;
		auto Applied = [&](const char *aWhere, uint64_t aSeq, CProgramAddr_t aP) {
			FaultApplied = true;
			std::cout << "cosim_selftest: fault " << Fault << " injected at " << aWhere << " #" << aSeq << " (" << InstAddr(aP) << ")" << std::endl;
		};
		size_t InstCnt = 0;
		size_t StoreCnt = 0;
		size_t WriteCnt = 0;
		size_t ExchangeCnt = 0;
		uint64_t Seq = 0;
		uint64_t Cycle = 0;
		bool CoreExited = false;
		bool Stopped = false;   // at --max, before the program ended
		int CoreExitCode = 0;
		try {
			while (!CoreExited) {
				if (InstCnt >= MaxInsts) { Stopped = true; break; }
				++Cycle;
				Checker.Cycle(Cycle);
				Pipe.Deliver(Cycle);
				CProgramAddr_t P = Core.GetProgramCounter();
				try {
					Core.Step();
				}
				catch (SimExit_x &Ex) {
					CoreExited = true;
					CoreExitCode = Ex.mExitCode;
				}
				std::vector<ReferenceCpu_c::RegWrite_s> Writes = Core.GetStepWrites();
				std::vector<ReferenceCpu_c::Store_s> Stores(Core.GetPendingStores().begin(), Core.GetPendingStores().end());
				Core.GetPendingStores().clear();
				++Seq;
				uint64_t WriteSeq = Seq;
				CProgramAddr_t ReportP = P;
				bool Reorder = false;

				// Corrupt what the hardware reports
				if (!Fault.empty() && !FaultApplied && InstCnt >= FaultAt) {
					if (Fault == "wrong-p") { ReportP += 1; Applied("instruction", Seq, P); }
					else if (!Writes.empty() && Fault == "value") { Writes[0].Value ^= 1; Applied("instruction", Seq, P); }
					else if (!Writes.empty() && Fault == "reg") { Writes[0].Reg = NextReg(Writes[0].Reg); Applied("instruction", Seq, P); }
					else if (!Writes.empty() && Fault == "drop-write") { Writes.erase(Writes.begin()); Applied("instruction", Seq, P); }
					else if (!Writes.empty() && Fault == "extra-write") { Writes.push_back(Writes[0]); Applied("instruction", Seq, P); }
					else if (!Writes.empty() && Fault == "wrong-seq") { WriteSeq = Seq + 1; Applied("instruction", Seq, P); }
					else if (!Writes.empty() && Fault == "reorder" && Pipe.HasQueuedWrite(Writes[0].Reg)) { Reorder = true; Applied("instruction", Seq, P); }
					else if (!Stores.empty() && Fault == "store-data") { Stores[0].Data ^= 1; Applied("instruction", Seq, P); }
					else if (!Stores.empty() && Fault == "store-addr") { Stores[0].Addr ^= 1; Applied("instruction", Seq, P); }
					else if (!Stores.empty() && Fault == "drop-store") { Stores.erase(Stores.begin()); Applied("instruction", Seq, P); }
					else if (!Stores.empty() && Fault == "extra-store") { Stores.push_back(Stores[0]); Applied("instruction", Seq, P); }
				}

				Checker.Instruction(Seq, ReportP);
				for (auto &Write : Writes) Pipe.Write(WriteSeq, Write.Reg, Write.Value, Cycle);
				for (auto &Store : Stores) Pipe.Store(Seq, Store.Addr, Store.Data, Cycle);
				if (Reorder) Pipe.Reorder(Writes[0].Reg);
				if (MaxDelay == 0) Pipe.Deliver(Cycle);
				InstCnt++;
				WriteCnt += Writes.size();
				StoreCnt += Stores.size();

				// An exchange, when the hardware would take one: drain, then exchange
				if (!CoreExited && Core.InterruptPending()) {
					Pipe.Deliver(~uint64_t(0));
					uint16_t Flags = Core.GetFlags();
					CProgramAddr_t XP = Core.GetProgramCounter();
					Core.HwExchange(Flags);
					std::vector<ReferenceCpu_c::RegWrite_s> XWrites = Core.GetStepWrites();
					std::vector<ReferenceCpu_c::Store_s> XStores(Core.GetPendingStores().begin(), Core.GetPendingStores().end());
					Core.GetPendingStores().clear();
					++Seq;
					if (Fault == "xflags" && !FaultApplied && InstCnt > FaultAt) { Flags ^= 1; Applied("exchange", Seq, XP); }
					Checker.Exchange(Seq, Flags);
					for (auto &Store : XStores) Pipe.Store(Seq, Store.Addr, Store.Data, Cycle);
					for (auto &Write : XWrites) Pipe.Write(Seq, Write.Reg, Write.Value, Cycle);
					ExchangeCnt++;
					StoreCnt += XStores.size();
					WriteCnt += XWrites.size();
				}
			}
			Pipe.Deliver(~uint64_t(0));
			if (!Stopped && !Checker.Exited()) throw CosimError_x("The hardware ended the program but the reference didn't");
			if (!Stopped && Checker.ExitCode() != CoreExitCode) throw CosimError_x("Exit codes differ");
			Checker.Finish();
		}
		catch (CosimError_x &Ex) {
			std::cout << "cosim_selftest: MISMATCH after " << InstCnt << " instructions: " << Ex.what() << std::endl;
			return 1;
		}
		if (!Fault.empty() && !FaultApplied) {
			std::cout << "cosim_selftest: fault " << Fault << " never applied (no instruction from " << FaultAt << " on has what it needs)" << std::endl;
			return 3;
		}
		std::cout << "cosim_selftest: PASS: " << InstCnt << " instructions, " << WriteCnt << " register writes, " << StoreCnt << " stores, " << ExchangeCnt << " exchanges checked";
		if (Checker.Warnings() != 0) std::cout << ", " << Checker.Warnings() << " warning(s)";
		std::cout << "; ";
		if (Stopped) std::cout << "stopped at --max" << std::endl; else std::cout << "exit code " << CoreExitCode << std::endl;
		return 0;
	}
	catch (std::exception &Ex) {
		std::cerr << "cosim_selftest: " << Ex.what() << std::endl;
		return 2;
	}
}
