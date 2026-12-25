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
		if (Idx != uint32_t(Reg_e::VL) && Idx != uint32_t(Reg_e::VM)) return;   // P and exchange aren't register writes
	}
	mStepWrites.push_back(RegWrite_s{aReg, aVal});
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
		throw SimExit_x(1);   // cray_sim's exit status after TERMINATE
	}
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

void Checker_c::Fail(const std::string &aMsg) const {
	std::stringstream Str;
	Str << "======== " << aMsg << " (after the instruction at " << InstAddr(mLastP) << ": " << mReference.Disassemble(mLastP) << ")";
	mLogger << setloglevel(LogLevel_Error) << Str.str() << std::endl;
	throw CosimError_x(Str.str());
}

bool Checker_c::Instruction(CProgramAddr_t aProgramAddr) {
	if (mExited) Fail("Instruction reported after the end of the program");
	if (aProgramAddr != mReference.GetProgramCounter()) {
		std::stringstream Str;
		Str << "Mismatch in execution address! Reference: " << InstAddr(mReference.GetProgramCounter()) << " actual: " << InstAddr(aProgramAddr);
		Fail(Str.str());
	}
	mLastP = aProgramAddr;
	try {
		mReference.Step();
	}
	catch (SimExit_x &Ex) {
		mExited = true;
		mExitCode = Ex.mExitCode;
	}
	return !mExited;
}

template <typename tValue> static std::string MismatchStr(const char *aWhat, tValue aExpected, tValue aActual) {
	std::stringstream Str;
	Str << "Mismatch in " << aWhat << " value: " << HexPrinter(aExpected) << " actual: " << HexPrinter(aActual);
	return Str.str();
}

static std::string RegStr(const char *aFile, size_t aRegIdx) {
	std::stringstream Str;
	Str << aFile << aRegIdx << " register";
	return Str.str();
}

void Checker_c::CheckRegA(size_t aRegIdx, CAddr_t aValue) const {
	CAddr_t Expected = mReference.GetAReg(aRegIdx);
	if (aValue != Expected) Fail(MismatchStr(RegStr("A", aRegIdx).c_str(), Expected, aValue));
}

void Checker_c::CheckRegS(size_t aRegIdx, CInt_t aValue) const {
	CInt_t Expected = mReference.GetSReg(aRegIdx);
	if (aValue != Expected) Fail(MismatchStr(RegStr("S", aRegIdx).c_str(), Expected, aValue));
}

void Checker_c::CheckRegB(size_t aRegIdx, CAddr_t aValue) const {
	CAddr_t Expected = mReference.GetBReg(aRegIdx);
	if (aValue != Expected) Fail(MismatchStr(RegStr("B", aRegIdx).c_str(), Expected, aValue));
}

void Checker_c::CheckRegT(size_t aRegIdx, CInt_t aValue) const {
	CInt_t Expected = mReference.GetTReg(aRegIdx);
	if (aValue != Expected) Fail(MismatchStr(RegStr("T", aRegIdx).c_str(), Expected, aValue));
}

void Checker_c::CheckRegV(size_t aRegIdx, size_t aElementIdx, CInt_t aValue) const {
	CInt_t Expected = mReference.GetVReg(aRegIdx, aElementIdx);
	if (aValue != Expected) {
		std::stringstream What;
		What << "V" << aRegIdx << " register element " << aElementIdx;
		Fail(MismatchStr(What.str().c_str(), Expected, aValue));
	}
}

void Checker_c::CheckVL(CInt_t aValue) const {
	CInt_t Expected = mReference.GetVL();
	if (aValue != Expected) Fail(MismatchStr("VL", Expected, aValue));
}

void Checker_c::CheckVM(CInt_t aValue) const {
	CInt_t Expected = mReference.GetVM();
	if (aValue != Expected) Fail(MismatchStr("VM", Expected, aValue));
}

void Checker_c::CheckStore(CAddr_t aAddr, CInt_t aData) {
	auto &Pending = mReference.GetPendingStores();
	if (Pending.empty()) {
		std::stringstream Str;
		Str << "Store to " << HexPrinter(aAddr) << " (data " << HexPrinter(aData) << ") when the reference has none pending";
		Fail(Str.str());
	}
	ReferenceCpu_c::Store_s Expected = Pending.front();
	Pending.pop_front();
	if (Expected.Addr != aAddr || Expected.Data != aData) {
		std::stringstream Str;
		Str << "Mismatch in store. Expected addr: " << HexPrinter(Expected.Addr) << " actual addr: " << HexPrinter(aAddr) << " expected data: " << HexPrinter(Expected.Data) << " actual data: " << HexPrinter(aData);
		Fail(Str.str());
	}
}

void Checker_c::Finish() {
	auto &Pending = mReference.GetPendingStores();
	if (!Pending.empty()) {
		std::stringstream Str;
		Str << Pending.size() << " store(s) of the reference never seen from the hardware; first: " << HexPrinter(Pending.front().Addr) << " <== " << HexPrinter(Pending.front().Data);
		Fail(Str.str());
	}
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
