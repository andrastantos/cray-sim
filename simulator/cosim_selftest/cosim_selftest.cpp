// Self-test of the co-simulation checker (cosim.h) without RTL: a software core (a second
// cray-sim CPU with its own memory) plays the hardware and reports each instruction, its
// register writes and its stores to the checker, which compares them with the reference.
//
// Usage: cosim_selftest IMAGE [--mem WORDS] [--sv1] [--max N] [--fault KIND[@N]]
//
// IMAGE is a memory image with the exchange package the program starts from in words 0-15,
// as jrun leaves it (jrun.py prog.s --work DIR writes DIR/image.bin). The program ends with
// EXIT or TERMINATE.
//
// --fault corrupts what the software core reports, at the first instruction from N on (default
// 0) where the fault applies, to check that the checker catches it. KIND is one of:
//   value        flip bit 0 of a register write's value
//   reg          report a register write against the next register of the same file
//   wrong-p      report the instruction at the wrong address
//   store-data   flip bit 0 of a store's data
//   store-addr   flip bit 0 of a store's address
//   drop-store   leave a store out
//   extra-store  report a store twice
//   drop-write   leave a register write out
//   xflags       flip a flag in an exchange the hardware reports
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

typedef SoftCpu_c::Reg_e Reg_e;

static void Report(Checker_c &aChecker, const ReferenceCpu_c::RegWrite_s &aWrite) {
	uint32_t Base = aWrite.Reg & uint32_t(Reg_e::BaseMask);
	uint32_t Idx = aWrite.Reg & uint32_t(Reg_e::RegMask);
	if (Base == uint32_t(Reg_e::Special)) {
		if (Idx == uint32_t(Reg_e::VL)) aChecker.CheckVL(aWrite.Value);
		else if (Idx == uint32_t(Reg_e::VM)) aChecker.CheckVM(aWrite.Value);
	}
	else if (Base == uint32_t(Reg_e::ABase)) aChecker.CheckRegA(Idx, CAddr_t(aWrite.Value));
	else if (Base == uint32_t(Reg_e::SBase)) aChecker.CheckRegS(Idx, aWrite.Value);
	else if (Base == uint32_t(Reg_e::BBase)) aChecker.CheckRegB(Idx, CAddr_t(aWrite.Value));
	else if (Base == uint32_t(Reg_e::TBase)) aChecker.CheckRegT(Idx, aWrite.Value);
	else if (Base == uint32_t(Reg_e::VBase)) aChecker.CheckRegV(Idx / 64, Idx % 64, aWrite.Value);
	// SB and ST (shared registers) need clusters, which the lightweight mainframe doesn't have
}

// The register a write would go to if its index were off by one, in the same file
static uint32_t NextReg(uint32_t aReg) {
	uint32_t Base = aReg & uint32_t(Reg_e::BaseMask);
	uint32_t Idx = aReg & uint32_t(Reg_e::RegMask);
	uint32_t Count = 8;
	if (Base == uint32_t(Reg_e::BBase) || Base == uint32_t(Reg_e::TBase)) Count = 64;
	if (Base == uint32_t(Reg_e::VBase)) return Base | ((Idx + 64) % (8 * 64));
	return Base | ((Idx + 1) % Count);
}

static int Usage(const char *aMsg) {
	std::cerr << "cosim_selftest: " << aMsg << std::endl;
	std::cerr << "usage: cosim_selftest IMAGE [--mem WORDS] [--sv1] [--max N] [--fault KIND[@N]]" << std::endl;
	return 2;
}

int main(int argc, const char **argv) {
	std::string ImageName;
	size_t MemWords = 0x100000;
	size_t MaxInsts = 10000000;
	MachineTypes_e Machine = MachineTypes_e::J90;
	std::string Fault;
	size_t FaultAt = 0;
	for (int i = 1; i < argc; ++i) {
		std::string Arg(argv[i]);
		if (Arg == "--mem" && i + 1 < argc) MemWords = std::stoul(argv[++i], nullptr, 0);
		else if (Arg == "--max" && i + 1 < argc) MaxInsts = std::stoul(argv[++i], nullptr, 0);
		else if (Arg == "--sv1") Machine = MachineTypes_e::SV1;
		else if (Arg == "--fault" && i + 1 < argc) {
			Fault = argv[++i];
			size_t At = Fault.find('@');
			if (At != std::string::npos) { FaultAt = std::stoul(Fault.substr(At + 1), nullptr, 0); Fault = Fault.substr(0, At); }
		}
		else if (Arg.size() > 0 && Arg[0] == '-') return Usage(("unknown option " + Arg).c_str());
		else ImageName = Arg;
	}
	static const char *Faults[] = { "", "value", "reg", "wrong-p", "store-data", "store-addr", "drop-store", "extra-store", "drop-write", "xflags" };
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
		Checker_c Checker(Reference, Reference.GetLogger());

		bool FaultApplied = false;
		size_t InstCnt = 0;
		size_t StoreCnt = 0;
		size_t WriteCnt = 0;
		size_t ExchangeCnt = 0;
		bool CoreExited = false;
		bool Stopped = false;   // at --max, before the program ended
		int CoreExitCode = 0;
		try {
			while (!CoreExited) {
				if (InstCnt >= MaxInsts) { Stopped = true; break; }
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

				// Corrupt what the hardware reports
				if (!Fault.empty() && !FaultApplied && InstCnt >= FaultAt) {
					if (Fault == "wrong-p") { P += 1; FaultApplied = true; }
					else if (!Writes.empty() && Fault == "value") { Writes[0].Value ^= 1; FaultApplied = true; }
					else if (!Writes.empty() && Fault == "reg") { Writes[0].Reg = NextReg(Writes[0].Reg); FaultApplied = true; }
					else if (!Writes.empty() && Fault == "drop-write") { Writes.erase(Writes.begin()); FaultApplied = true; }
					else if (!Stores.empty() && Fault == "store-data") { Stores[0].Data ^= 1; FaultApplied = true; }
					else if (!Stores.empty() && Fault == "store-addr") { Stores[0].Addr ^= 1; FaultApplied = true; }
					else if (!Stores.empty() && Fault == "drop-store") { Stores.erase(Stores.begin()); FaultApplied = true; }
					else if (!Stores.empty() && Fault == "extra-store") { Stores.push_back(Stores[0]); FaultApplied = true; }
					if (FaultApplied) std::cout << "cosim_selftest: fault " << Fault << " injected at instruction " << InstCnt << " (" << InstAddr(P) << ")" << std::endl;
				}

				Checker.Instruction(P);
				for (auto &Write : Writes) Report(Checker, Write);
				for (auto &Store : Stores) Checker.CheckStore(Store.Addr, Store.Data);
				InstCnt++;
				WriteCnt += Writes.size();
				StoreCnt += Stores.size();

				// An exchange, when the hardware would take one
				if (!CoreExited && Core.InterruptPending()) {
					uint16_t Flags = Core.GetFlags();
					Core.HwExchange(Flags);
					std::vector<ReferenceCpu_c::Store_s> XStores(Core.GetPendingStores().begin(), Core.GetPendingStores().end());
					Core.GetPendingStores().clear();
					if (Fault == "xflags" && !FaultApplied && InstCnt > FaultAt) {
						Flags ^= 1;
						FaultApplied = true;
						std::cout << "cosim_selftest: fault xflags injected at exchange " << ExchangeCnt << std::endl;
					}
					Checker.HwExchange(Flags);
					for (auto &Store : XStores) Checker.CheckStore(Store.Addr, Store.Data);
					ExchangeCnt++;
					StoreCnt += XStores.size();
				}
			}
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
		std::cout << "cosim_selftest: PASS: " << InstCnt << " instructions, " << WriteCnt << " register writes, " << StoreCnt << " stores, " << ExchangeCnt << " exchanges checked; ";
		if (Stopped) std::cout << "stopped at --max" << std::endl; else std::cout << "exit code " << CoreExitCode << std::endl;
		return 0;
	}
	catch (std::exception &Ex) {
		std::cerr << "cosim_selftest: " << Ex.what() << std::endl;
		return 2;
	}
}
