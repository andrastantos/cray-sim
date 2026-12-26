#include "cosim.h"
#include "cray_cpu.h"
#include "sys_task_req.h"
#include <sstream>

// ReferenceCpu_c
//////////////////////////////////////////////////////////////////////////////////////////////////

ReferenceCpu_c::ReferenceCpu_c(const Configuration_c &aConfig, const Configuration_c &aDefaultConfig, Mainframe_c &aMainframe, Mainframe_c::BreakPoints_t &aBreakpoints, size_t aCpuId) :
	SoftCpu_c(aConfig, aDefaultConfig, aMainframe, aBreakpoints, aCpuId)
{
	SetStateObserver(this);
}

ReferenceCpu_c::ReferenceCpu_c(Mainframe_c &aMainframe) :
	SoftCpu_c(aMainframe)
{
	SetStateObserver(this);
}

void ReferenceCpu_c::OnStateChange(uint32_t aReg, CInt_t aVal, CAddr_t aVal2) {
	uint32_t Base = aReg & uint32_t(Reg_e::BaseMask);
	if (Base == uint32_t(Reg_e::Special)) {
		uint32_t Idx = aReg & uint32_t(Reg_e::RegMask);
		if (Idx != uint32_t(Reg_e::VL) && Idx != uint32_t(Reg_e::VM) && Idx != uint32_t(Reg_e::XP)) return;   // P and exchange aren't register writes
	}
	// One expectation per register: hardware writes the final value once
	for (auto &Write : mStepWrites) {
		if (Write.Reg == aReg) { Write.Value = aVal; return; }
	}
	bool FromHardware = mStepFromHardware && (Base == uint32_t(Reg_e::ABase) || Base == uint32_t(Reg_e::SBase));
	mStepWrites.push_back(RegWrite_s{aReg, aVal, FromHardware});
}

void ReferenceCpu_c::SetReg(uint32_t aReg, CInt_t aValue) {
	uint32_t Base = aReg & uint32_t(Reg_e::BaseMask);
	uint32_t Idx = aReg & uint32_t(Reg_e::RegMask);
	if (Base == uint32_t(Reg_e::ABase)) mState.A[Idx] = CAddr_t(aValue);
	else if (Base == uint32_t(Reg_e::SBase)) mState.S[Idx] = aValue;
	else CRAY_ASSERT(false);
}

bool ReferenceCpu_c::IsTimingDependentRead(uint32_t aFirstParcel) {
	uint32_t gh = (aFirstParcel >> 9) & 0177;
	uint32_t j = (aFirstParcel >> 3) & 07;
	uint32_t k = aFirstParcel & 07;
	if (gh == 0072) return k == 0 || k == 2 || k == 3;      // Si RT, Si SM, Si STj
	if (gh == 0026) return k == 7;                          // Ai SBj
	if (gh == 0033) return true;                            // Ai CI, Ai CA,Aj, Ai CE,Aj: channel status
	if (gh == 0073) return k == 1 && (j == 0 || j == 1);    // Si SR0, Si perf counter
	return false;
}

void ReferenceCpu_c::OnMemWrite(CAddr_t aPhysicalAddr, CInt_t aData) {
	mPendingStores.push_back(Store_s{aPhysicalAddr, aData});
}

void ReferenceCpu_c::LoadExchangePacket(CAddr_t aMemAddr) {
	RestoreFromExchangePacket(ReadExchangePacket(aMemAddr));
	mInReset = false;
}

void ReferenceCpu_c::Step() {
	mStepWrites.clear();
	mInReset = false;
	try {
		mStepFromHardware = false;
		try {
			mStepFromHardware = IsTimingDependentRead(uint32_t(SwapBytes(mMainframe.MemReadByType<CParcel_t>(mState.InstBaseAddr * cParcelsPerWord + mState.ProgramAddress))));
		}
		catch (std::exception &) {}   // out of range: the fetch below reports it

		TestBreakPoints();
		SingleStep();
	}
	catch (InstFetchOutOfBoundsError_x &) {
		mState.Flags.SetProgramRangeError();
	}
	catch (DataReadOutOfBoundsError_x &) {
		mState.Flags.SetOperandRangeError();
	}
	catch (DataWriteOutOfBoundsError_x &) {
		mState.Flags.SetOperandRangeError();
	}
	catch (TerminateInstError_x &) {
		mStepFromHardware = false;
		throw SimExit_x(1);   // cray_sim's exit status after TERMINATE
	}
	catch (...) {
		mStepFromHardware = false;
		throw;
	}
	mStepFromHardware = false;
}

// Must run before the hardware writes back its own exchange package, or the reference reads the wrong one
void ReferenceCpu_c::HwExchange(uint16_t aFlags) {
	mStepWrites.clear();
	ExchangePacket_c NewContext = ReadExchangePacket(mState.ExchangePacketAddress * 16);
	ExchangePacket_c CurrentContext = CreateExchangePacket();

	// Some interrupts aren't simulated the same way: the hardware's flags win
	Flags_c HwFlags(aFlags);
	Flags_c SwFlags = CurrentContext.GetFlag();
	if (SwFlags.Get() != aFlags) {
		mLogger << setloglevel(LogLevel_Event) << "Patching up exchange packet flags from " << HexPrinter(SwFlags.Get()) << " to " << HexPrinter(aFlags) << std::endl;
	}
	SwFlags.Set(aFlags);
	CurrentContext.SetFlag(SwFlags);

	NewContext.ClearFlags(); // Clear any pending interrupts on the way in
	WriteExchangePacket(CurrentContext, mState.ExchangePacketAddress * 16);   // the observer records the stores
	{
		LogLine_c LogLine = mLogger << setloglevel(LogLevel_Event);
		LogLine << "*************** EXCHANGE PACKET SWAP BEGINS ***************" << std::endl;
		LogLine << " **** with HW supplied    FLAGS: " << HexPrinter(aFlags) << ": " << HwFlags << std::endl;
		if (LogLine.good()) {
			LogLine << "Current Exchange Packet:" << std::endl;
			LogLine << "-----------------------------------------------------------" << std::endl;
			LogLine << CurrentContext;
			LogLine << "New Exchange Packet:" << std::endl;
			LogLine << "-----------------------------------------------------------" << std::endl;
			LogLine << NewContext;
		}
		LogLine << "*************** EXCHANGE PACKET SWAP ENDS ***************" << std::endl;
	}
	std::stringstream SyscallStr;
	ParseExchangePacket(CurrentContext, NewContext, SyscallStr, *this, mMainframe.GetOsType());
	if (SyscallStr.str().length() > 0) {
		mMainframe.GetEventDispatcher().Fire(SyscallStr.str());
		mLogger << setloglevel(LogLevel_Syscall) << SyscallStr.str() << std::endl;
	}
	PushHistory(StateChange_s(Reg_e::Exchange, CInt_t(mState.ExchangePacketAddress), CAddr_t(CurrentContext.GetFlag().Get())));
	RestoreFromExchangePacket(NewContext);
	// The registers the incoming package loads are the exchange's register writes (the hardware
	// reports them as it loads them); RestoreFromExchangePacket doesn't record them
	for (size_t i = 0; i < 8; ++i) OnStateChange(uint32_t(Reg_e::ABase) + uint32_t(i), CInt_t(mState.A[i]), 0);
	for (size_t i = 0; i < 8; ++i) OnStateChange(uint32_t(Reg_e::SBase) + uint32_t(i), mState.S[i], 0);
	OnStateChange(uint32_t(Reg_e::VL), CInt_t(mState.VL), 0);
}

std::string ReferenceCpu_c::Disassemble(CProgramAddr_t aAddr) {
	std::stringstream Disassembly, Explanation, InstCodes, HexInstCodes;
	try {
		Decode(aAddr, Disassembly, Explanation, InstCodes, HexInstCodes);
	}
	catch (std::exception &) {
		return "???";
	}
	return Disassembly.str();
}

// Checker_c
//////////////////////////////////////////////////////////////////////////////////////////////////

std::string Checker_c::RegName(uint32_t aReg) {
	typedef SoftCpu_c::Reg_e Reg_e;
	uint32_t Base = aReg & uint32_t(Reg_e::BaseMask);
	uint32_t Idx = aReg & uint32_t(Reg_e::RegMask);
	std::stringstream Str;
	if (Base == uint32_t(Reg_e::Special)) {
		if (Idx == uint32_t(Reg_e::VL)) return "VL";
		if (Idx == uint32_t(Reg_e::VM)) return "VM";
		if (Idx == uint32_t(Reg_e::XP)) return "XA";
		Str << "special register " << Idx;
	}
	else if (Base == uint32_t(Reg_e::ABase)) Str << "A" << Idx;
	else if (Base == uint32_t(Reg_e::SBase)) Str << "S" << Idx;
	else if (Base == uint32_t(Reg_e::BBase)) Str << "B" << Idx;
	else if (Base == uint32_t(Reg_e::TBase)) Str << "T" << Idx;
	else if (Base == uint32_t(Reg_e::SBBase)) Str << "SB" << Idx;
	else if (Base == uint32_t(Reg_e::STBase)) Str << "ST" << Idx;
	else if (Base == uint32_t(Reg_e::VBase)) Str << "V" << Idx / 64 << "[" << Idx % 64 << "]";
	else Str << "register " << HexPrinter(aReg);
	return Str.str();
}

void Checker_c::Fail(const std::string &aMsg) const {
	std::stringstream Str;
	Str << "======== " << aMsg;
	mLogger << setloglevel(LogLevel_Error) << Str.str() << std::endl;
	throw CosimError_x(Str.str());
}

std::string Checker_c::Describe(uint64_t aSeq) const {
	std::stringstream Str;
	auto It = mInFlight.find(aSeq);
	Str << "#" << aSeq;
	if (It != mInFlight.end()) {
		if (It->second.IsExchange) Str << " (the exchange at " << InstAddr(It->second.P) << ")";
		else Str << " (" << InstAddr(It->second.P) << ": " << mReference.Disassemble(It->second.P) << ")";
	}
	return Str.str();
}

std::string Checker_c::Outstanding(uint64_t aSeq) const {
	auto It = mInFlight.find(aSeq);
	if (It == mInFlight.end()) return "nothing";
	std::stringstream Str;
	bool First = true;
	for (auto &Write : It->second.Writes) {
		if (Write.Done) continue;
		Str << (First ? "" : ", ") << RegName(Write.Reg) << " <== " << HexPrinter(Write.Value);
		First = false;
	}
	if (It->second.PendingStores != 0) Str << (First ? "" : ", ") << It->second.PendingStores << " store(s)";
	return Str.str();
}

void Checker_c::NextSeq(uint64_t aSeq, const char *aWhat) {
	if (mExited) Fail(std::string(aWhat) + " reported after the end of the program");
	if (aSeq != mLastSeq + 1) {
		std::stringstream Str;
		Str << aWhat << " reported as #" << aSeq << "; the next is #" << mLastSeq + 1;
		Fail(Str.str());
	}
	mLastSeq = aSeq;
}

void Checker_c::File(uint64_t aSeq, CProgramAddr_t aProgramAddr, bool aIsExchange) {
	Inst_s &Inst = mInFlight[aSeq];
	Inst.P = aProgramAddr;
	Inst.IsExchange = aIsExchange;
	Inst.Cycle = mCycle;
	for (auto &Write : mReference.GetStepWrites()) {
		Inst.Writes.push_back(Expect_s{Write.Reg, Write.Value, Write.FromHardware, false});
		mPendingByReg[Write.Reg].insert(aSeq);
	}
	Inst.PendingWrites = Inst.Writes.size();
	auto &Stores = mReference.GetPendingStores();
	Inst.PendingStores = Stores.size();
	for (auto &Store : Stores) mStores.push_back(Store_s{aSeq, Store.Addr, Store.Data});
	Stores.clear();
	RetireIfDone(aSeq);
}

void Checker_c::RetireIfDone(uint64_t aSeq) {
	auto It = mInFlight.find(aSeq);
	if (It != mInFlight.end() && It->second.PendingWrites == 0 && It->second.PendingStores == 0) mInFlight.erase(It);
}

bool Checker_c::Instruction(uint64_t aSeq, CProgramAddr_t aProgramAddr) {
	NextSeq(aSeq, "Instruction");
	if (aProgramAddr != mReference.GetProgramCounter()) {
		std::stringstream Str;
		Str << "Mismatch in execution address of #" << aSeq << "! Reference: " << InstAddr(mReference.GetProgramCounter()) << " (" << mReference.Disassemble(mReference.GetProgramCounter()) << ") actual: " << InstAddr(aProgramAddr);
		Fail(Str.str());
	}
	try {
		mReference.Step();
	}
	catch (SimExit_x &Ex) {
		mExited = true;
		mExitCode = Ex.mExitCode;
	}
	File(aSeq, aProgramAddr, false);
	return !mExited;
}

void Checker_c::Exchange(uint64_t aSeq, uint16_t aFlags) {
	if (!mInFlight.empty()) {
		uint64_t Oldest = mInFlight.begin()->first;
		std::stringstream Str;
		Str << "Exchange (#" << aSeq << ") with instruction " << Describe(Oldest) << " still outstanding: " << Outstanding(Oldest);
		Fail(Str.str());
	}
	NextSeq(aSeq, "Exchange");
	uint16_t RefFlags = mReference.GetFlags();
	if (RefFlags != aFlags) {
		std::stringstream Str;
		Str << "Flags differ at the exchange (#" << aSeq << "): reference " << HexPrinter(RefFlags) << " hardware " << HexPrinter(aFlags);
		if (mOptions.StrictFlags) Fail(Str.str());
		mLogger << setloglevel(LogLevel_Warning) << "======== " << Str.str() << std::endl;
		++mWarnings;
	}
	CProgramAddr_t P = mReference.GetProgramCounter();
	mReference.HwExchange(aFlags);
	File(aSeq, P, true);
}

void Checker_c::RegWrite(uint64_t aSeq, uint32_t aReg, CInt_t aValue) {
	if (aSeq > mLastSeq) {
		std::stringstream Str;
		Str << "Write to " << RegName(aReg) << " by #" << aSeq << ", which hasn't been reported (the last is #" << mLastSeq << ")";
		Fail(Str.str());
	}
	auto It = mInFlight.find(aSeq);
	Expect_s *Expect = nullptr;
	if (It != mInFlight.end()) {
		for (auto &Write : It->second.Writes) {
			if (Write.Reg == aReg && !Write.Done) { Expect = &Write; break; }
		}
	}
	if (Expect == nullptr) {
		std::stringstream Str;
		Str << "Unexpected write " << RegName(aReg) << " <== " << HexPrinter(aValue) << " by " << Describe(aSeq) << "; it still owes: " << Outstanding(aSeq);
		Fail(Str.str());
	}
	auto &Pending = mPendingByReg[aReg];
	if (*Pending.begin() != aSeq) {
		std::stringstream Str;
		Str << "Write to " << RegName(aReg) << " by " << Describe(aSeq) << " arrived before the older one by " << Describe(*Pending.begin());
		Fail(Str.str());
	}
	if (Expect->FromHardware) {
		mReference.SetReg(aReg, aValue);   // a timing-dependent read: the hardware's value is the right one
	}
	else if (Expect->Value != aValue) {
		std::stringstream Str;
		Str << "Mismatch in " << RegName(aReg) << " written by " << Describe(aSeq) << ": expected " << HexPrinter(Expect->Value) << " actual " << HexPrinter(aValue);
		Fail(Str.str());
	}
	Expect->Done = true;
	Pending.erase(Pending.begin());
	if (Pending.empty()) mPendingByReg.erase(aReg);
	--It->second.PendingWrites;
	RetireIfDone(aSeq);
}

void Checker_c::Store(uint64_t aSeq, CAddr_t aAddr, CInt_t aData) {
	if (mStores.empty()) {
		std::stringstream Str;
		Str << "Store [" << HexPrinter(aAddr) << "] <== " << HexPrinter(aData) << " by " << Describe(aSeq) << " when the reference has none outstanding";
		Fail(Str.str());
	}
	const Store_s &Expected = mStores.front();
	if (Expected.Seq != aSeq || Expected.Addr != aAddr || Expected.Data != aData) {
		std::stringstream Str;
		Str << "Mismatch in store. Expected [" << HexPrinter(Expected.Addr) << "] <== " << HexPrinter(Expected.Data) << " by " << Describe(Expected.Seq)
			<< "; actual [" << HexPrinter(aAddr) << "] <== " << HexPrinter(aData) << " by #" << aSeq;
		Fail(Str.str());
	}
	mStores.pop_front();
	auto It = mInFlight.find(aSeq);
	CRAY_ASSERT(It != mInFlight.end() && It->second.PendingStores > 0);
	--It->second.PendingStores;
	RetireIfDone(aSeq);
}

uint64_t Checker_c::SeqOfTag(uint32_t aTag, unsigned aBits) const {
	uint64_t Mask = (uint64_t(1) << aBits) - 1;
	uint64_t Back = (mLastSeq - aTag) & Mask;
	if (Back >= mLastSeq) {
		std::stringstream Str;
		Str << "Tag " << aTag << " matches no instruction reported so far (the last is #" << mLastSeq << ")";
		Fail(Str.str());
	}
	return mLastSeq - Back;
}

uint64_t Checker_c::NextSeqOfTag(uint32_t aTag, unsigned aBits) const {
	uint64_t Mask = (uint64_t(1) << aBits) - 1;
	uint64_t Next = mLastSeq + 1;
	if ((Next & Mask) != aTag) {
		std::stringstream Str;
		Str << "Instruction tag " << aTag << " reported; the next instruction (#" << Next << ") has tag " << (Next & Mask);
		Fail(Str.str());
	}
	return Next;
}

void Checker_c::Cycle(uint64_t aCycle) {
	mCycle = aCycle;
	if (mInFlight.empty()) return;
	auto &Oldest = *mInFlight.begin();
	if (aCycle - Oldest.second.Cycle > mOptions.TimeoutCycles) {
		std::stringstream Str;
		Str << "Lost: " << Describe(Oldest.first) << " still owes " << Outstanding(Oldest.first) << " after " << aCycle - Oldest.second.Cycle << " cycles";
		Fail(Str.str());
	}
}

void Checker_c::Finish() {
	if (!mInFlight.empty()) {
		uint64_t Oldest = mInFlight.begin()->first;
		std::stringstream Str;
		Str << mInFlight.size() << " instruction(s) incomplete at the end; the oldest, " << Describe(Oldest) << ", still owes " << Outstanding(Oldest);
		Fail(Str.str());
	}
	CRAY_ASSERT(mStores.empty() && mPendingByReg.empty());
}

// RtlCpu_c and VerifCpu_c
//////////////////////////////////////////////////////////////////////////////////////////////////

RtlCpu_c::RtlCpu_c(const Configuration_c &aConfig, const Configuration_c &aDefaultConfig, Mainframe_c &aMainframe, size_t aCpuId) :
	Cpu_c(aConfig, aMainframe, aCpuId)
{}

CosimHardware_i *RtlCpu_c::GetHardware() {
	return static_cast<CosimMainframe_c &>(mMainframe).GetHardware();
}

void RtlCpu_c::MasterClear() {
	CosimHardware_i *Hardware = GetHardware();
	if (Hardware != nullptr) Hardware->SetReset(true);
}

void RtlCpu_c::DeadStart() {
	CosimHardware_i *Hardware = GetHardware();
	if (Hardware != nullptr) Hardware->SetReset(false);
}

std::string RtlCpu_c::GetName() const {
	std::stringstream Name;
	Name << "RTLCPU" << DecPrinter(mCpuId);
	return Name.str();
}

VerifCpu_c::VerifCpu_c(const Configuration_c &aConfig, const Configuration_c &aDefaultConfig, Mainframe_c &aMainframe, Mainframe_c::BreakPoints_t &aBreakpoints, size_t aCpuId) :
	RtlCpu_c(aConfig, aDefaultConfig, aMainframe, aCpuId),
	mReferenceCpu(aConfig, aDefaultConfig, aMainframe, aBreakpoints, aCpuId),
	mChecker(mReferenceCpu, mLogger)
{}

// CosimMainframe_c
//////////////////////////////////////////////////////////////////////////////////////////////////

std::unique_ptr<Cpu_c> CosimMainframe_c::CreateCpu(Mainframe_c *aThis, const std::string aName, const std::string aType, const Configuration_c &aCpuConfig, const Configuration_c &aDefaultCpuConfig, BreakPoints_t &aBreakPoints, size_t aCpuId) {
	if (aType == "Rtl") {
		return std::make_unique<RtlCpu_c>(aCpuConfig, aDefaultCpuConfig, *aThis, aCpuId);
	} else if (aType == "Verif") {
		return std::make_unique<VerifCpu_c>(aCpuConfig, aDefaultCpuConfig, *aThis, aBreakPoints, aCpuId);
	}
	throw InvalidParameter_x(boost::format("Invalid CPU Type specification for CPU %1%: %2% (co-simulation supports Rtl and Verif)") % aName % aType);
}

CosimMainframe_c::CosimMainframe_c(const Configuration_c &aConfig, CLogger_c &aLogger, CosimHardware_i &aHardware) :
	Mainframe_c(aConfig, aLogger, false /*aMultiThreaded*/, false /*aDisableAutoTerminal*/, CreateCpu, Mainframe_c::CreateIopCluster)
{
	mHardware = &aHardware;
}

CInt_t CosimMainframe_c::GetRealTimeClock() const {
	return mHardware != nullptr ? mHardware->GetRealTimeClock() : Mainframe_c::GetRealTimeClock();
}
