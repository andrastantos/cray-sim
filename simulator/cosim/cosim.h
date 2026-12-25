#pragma once

// Co-simulation of an RTL CPU against cray-sim. See doc/verification.md in cray-ng.
//
// Ported from the lock-step test bench of the cray-xmp J90 RTL (Verilog/J90/tb/dpi_cpu.*,
// dpi_mainframe.*). What changed in the port:
// - No Questa or DPI dependency: the test bench driving the RTL implements CosimHardware_i
//   and calls the checker directly (from a Verilator main(), or from a DPI shim under Questa).
// - The checking moved out of the mainframe CPU class into Checker_c, so it can run without
//   a mainframe configuration (the self-test does that).
// - The reference CPU has its own memory and reports its writes through
//   SoftCpu_c::StateObserver_i, instead of queueing writes to a memory shared with the RTL.
// - Comparisons are still against the reference's state after each instruction, as in the
//   original (which ran the RTL in single-step mode). Tag-keyed expectations, so the checks
//   work with the pipeline running, are the next step.
//
// The IOP channel classes (dpi_iop.*) are not ported: they drove the old RTL's channel FIFOs
// over APB, and cray-ng's channel interface doesn't exist yet.

#include "cray_softcpu.h"
#include "cray_mainframe.h"
#include <deque>
#include <string>
#include <vector>

class CosimError_x : public Generic_x {
public:
	explicit CosimError_x(const std::string &aMsg) : Generic_x(aMsg) {}
};

// What the co-simulation classes need from the test bench that drives the RTL
class CosimHardware_i {
public:
	virtual ~CosimHardware_i() {}
	virtual void SetReset(bool aInReset) = 0;       // master clear (true) or dead start (false) of the RTL CPU
	virtual CInt_t GetRealTimeClock() const = 0;    // the RTL's real-time clock
};

// The reference: cray-sim's software CPU, stepped by the checker one instruction at a time.
// Exchanges happen only when the hardware does one (HwExchange).
class ReferenceCpu_c : public SoftCpu_c, public SoftCpu_c::StateObserver_i {
public:
	ReferenceCpu_c(const Configuration_c &aConfig, const Configuration_c &aDefaultConfig, Mainframe_c &aMainframe, Mainframe_c::BreakPoints_t &aBreakpoints, size_t aCpuId);
	explicit ReferenceCpu_c(Mainframe_c &aMainframe);   // lightweight, for the self-test (no configuration)
	virtual ~ReferenceCpu_c() override { SetStateObserver(nullptr); }

	virtual void Exchange() override { CRAY_ASSERT(false); }   // exchanges are led by the hardware
	// The hardware exchanged with these flags: patch them into the outgoing package and exchange
	void HwExchange(uint16_t aFlags);
	// Load the state from the exchange package at aMemAddr (word address), as a dead start would
	void LoadExchangePacket(CAddr_t aMemAddr);
	// Execute one instruction. Range errors set the flags, as SoftCpu_c::Tick does.
	// Throws SimExit_x when the program ends (with exit code 1 for TERMINATE).
	void Step();

	struct RegWrite_s { uint32_t Reg; CInt_t Value; };
	struct Store_s { CAddr_t Addr; CInt_t Data; };
	// Register writes of the last Step() or HwExchange()
	const std::vector<RegWrite_s> &GetStepWrites() const { return mStepWrites; }
	// Stores not yet matched against the hardware's, oldest first
	std::deque<Store_s> &GetPendingStores() { return mPendingStores; }

	// True if an enabled interrupt is pending: hardware would exchange now (used by the self-test's
	// software core, which plays the hardware)
	bool InterruptPending() { return CheckInterrupts(); }
	uint16_t GetFlags() const { return mState.Flags.Get(); }
	CInt_t GetVL() const { return mState.VL; }
	CInt_t GetVM() const { return mState.VM; }
	void SetSReg(size_t aRegIdx, CInt_t aValue) { mState.S[aRegIdx] = aValue; }
	std::string Disassemble(CProgramAddr_t aAddr);

	// StateObserver_i
	virtual void OnStateChange(uint32_t aReg, CInt_t aVal, CAddr_t aVal2) override;
	virtual void OnMemWrite(CAddr_t aPhysicalAddr, CInt_t aData) override;
protected:
	virtual void SetIoInterrupt() override {}   // eaten: the hardware's exchange brings it
	std::vector<RegWrite_s> mStepWrites;
	std::deque<Store_s> mPendingStores;
};

// Compares what the RTL reports against the reference (VerifCpu_c in the original)
class Checker_c {
public:
	explicit Checker_c(ReferenceCpu_c &aReference, CLogger_c &aLogger) : mReference(aReference), mLogger(aLogger) {}

	// The hardware executed the instruction at aProgramAddr: check P, step the reference.
	// Returns false if the program ended (EXIT or TERMINATE in the reference).
	bool Instruction(CProgramAddr_t aProgramAddr);
	// Register writes, checked against the reference's state after the last instruction
	void CheckRegA(size_t aRegIdx, CAddr_t aValue) const;
	void CheckRegS(size_t aRegIdx, CInt_t aValue) const;
	void CheckRegB(size_t aRegIdx, CAddr_t aValue) const;
	void CheckRegT(size_t aRegIdx, CInt_t aValue) const;
	void CheckRegV(size_t aRegIdx, size_t aElementIdx, CInt_t aValue) const;
	void CheckVL(CInt_t aValue) const;
	void CheckVM(CInt_t aValue) const;
	// A value the hardware read from a timing-dependent source: take it into the reference
	void SetRegA(size_t aRegIdx, CAddr_t aValue) { mReference.SetAReg(aRegIdx, aValue); }
	void SetRegS(size_t aRegIdx, CInt_t aValue) { mReference.SetSReg(aRegIdx, aValue); }
	// A store, checked in order against the reference's stores
	void CheckStore(CAddr_t aAddr, CInt_t aData);
	// The hardware exchanged with these flags
	void HwExchange(uint16_t aFlags) { mReference.HwExchange(aFlags); }
	// End of the test: every reference store must have been matched
	void Finish();

	bool Exited() const { return mExited; }
	int ExitCode() const { return mExitCode; }
	ReferenceCpu_c &GetReference() { return mReference; }
protected:
	[[noreturn]] void Fail(const std::string &aMsg) const;
	ReferenceCpu_c &mReference;
	CLogger_c &mLogger;
	CProgramAddr_t mLastP = 0;
	bool mExited = false;
	int mExitCode = 0;
};

// The RTL CPU's place in a mainframe (DpiCpu_c in the original): it executes nothing itself;
// reset goes to the hardware through CosimHardware_i
class RtlCpu_c : public Cpu_c {
public:
	RtlCpu_c(const Configuration_c &aConfig, const Configuration_c &aDefaultConfig, Mainframe_c &aMainframe, size_t aCpuId);
	virtual ~RtlCpu_c() override {}

	virtual void MasterClear() override;
	virtual void DeadStart() override;
	virtual void Tick() override {}

	// Interrupts are generated inside the RTL; the C++ side must not route any to this CPU
	virtual bool IsTsBlocked() const override { return false; }
	virtual bool IsSelectedForExternalInterrupts() const override { return true; }
	virtual void SetIoInterrupt() override { CRAY_ASSERT(false); }
	virtual void SetInterProcessorInterrupt() override { CRAY_ASSERT(false); }
	virtual uint8_t GetCluster() const override { return 0; }
	virtual void SetDeadLockInterrupt() override { CRAY_ASSERT(false); }
	virtual CProgramAddr_t GetAbsoluteProgramCounter() const override { return 0; }
	virtual void GetStatus(StatusReport_c &aStatus, boost::timer::nanosecond_type aElapsedTime, bool aLongFormat) const override {}
	virtual std::string GetName() const override;
	virtual void Dump(size_t aIdent = 0) const override {}
	virtual uint16_t GetExchangePacketAddress() const override { return 0; }
	virtual void DumpHistory() override {}
	virtual void ClearHistory() override {}
#ifdef COLLECT_PERF
	virtual uint64_t GetJumpsTaken() const override { return 0ULL; }
	virtual uint64_t GetJumpsNotTaken() const override { return 0ULL; }
#endif
	virtual void Exchange() override { CRAY_ASSERT(false); }
protected:
	virtual void SetProgrammableClockInterrupt() override { CRAY_ASSERT(false); }
	CosimHardware_i *GetHardware();
};

// An RTL CPU checked against a reference CPU (VerifCpu_c in the original)
class VerifCpu_c : public RtlCpu_c {
public:
	VerifCpu_c(const Configuration_c &aConfig, const Configuration_c &aDefaultConfig, Mainframe_c &aMainframe, Mainframe_c::BreakPoints_t &aBreakpoints, size_t aCpuId);
	Checker_c &GetChecker() { return mChecker; }
protected:
	ReferenceCpu_c mReferenceCpu;
	Checker_c mChecker;
};

// A mainframe whose CPUs are RTL CPUs ("Rtl", or "Verif" for checked ones), with the RTC
// taken from the hardware (DpiMainframe_c in the original)
class CosimMainframe_c : public Mainframe_c {
public:
	CosimMainframe_c(const Configuration_c &aConfig, CLogger_c &aLogger, CosimHardware_i &aHardware);

	static std::unique_ptr<Cpu_c> CreateCpu(Mainframe_c *aThis, const std::string aName, const std::string aType, const Configuration_c &aCpuConfig, const Configuration_c &aDefaultCpuConfig, BreakPoints_t &aBreakPoints, size_t aCpuId);

	virtual CInt_t GetRealTimeClock() const override;
	// Set after the base class is constructed, so null while the CPUs are being created
	CosimHardware_i *GetHardware() { return mHardware; }
	RtlCpu_c &GetRtlCpu(size_t aIdx) { return *static_cast<RtlCpu_c *>(&GetCpu(aIdx)); }   // CreateCpu only makes RtlCpu_c's
protected:
	CosimHardware_i *mHardware = nullptr;
};
