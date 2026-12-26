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
// - The checks are keyed by sequence number (doc/verification.md, "The checker"): each reported
//   instruction steps the reference, which files the instruction's register writes and stores as
//   expectations under its number; the hardware's writes are matched against them in any order
//   across registers, in order within a register. The original compared against the reference's
//   state after each instruction, which only worked with the RTL single-stepping.
//
// The IOP channel classes (dpi_iop.*) are not ported: they drove the old RTL's channel FIFOs
// over APB, and cray-ng's channel interface doesn't exist yet.

#include "cray_softcpu.h"
#include "cray_mainframe.h"
#include <deque>
#include <map>
#include <set>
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

	// A register write: Reg is a SoftCpu_c::Reg_e code (V elements as VBase + 64 * register + element;
	// VL, VM and XP as Special codes). FromHardware marks the result of a timing-dependent read, whose
	// value the hardware decides (IsTimingDependentRead).
	struct RegWrite_s { uint32_t Reg; CInt_t Value; bool FromHardware; };
	struct Store_s { CAddr_t Addr; CInt_t Data; };
	// Register writes of the last Step() or HwExchange(), one per register (the last value written)
	const std::vector<RegWrite_s> &GetStepWrites() const { return mStepWrites; }
	// Stores of the reference not yet taken by the checker, oldest first
	std::deque<Store_s> &GetPendingStores() { return mPendingStores; }
	// Overwrite a register with the hardware's value (timing-dependent reads; A and S registers only)
	void SetReg(uint32_t aReg, CInt_t aValue);

	// RT, SR0, the performance counters and the shared registers: the value depends on timing, so the
	// checker takes it from the hardware
	static bool IsTimingDependentRead(uint32_t aFirstParcel);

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
	bool mStepFromHardware = false;
	std::deque<Store_s> mPendingStores;
};

// Compares what the RTL reports against the reference (VerifCpu_c in the original), keyed by
// sequence number. The test bench numbers the instructions and exchanges the hardware reports
// 1, 2, 3, ... in program order (it extends the hardware's short tags); every register write
// and store carries the number of the instruction it belongs to.
class Checker_c {
public:
	struct Options_s {
		uint64_t TimeoutCycles = 100000;   // an instruction with writes or stores outstanding longer is reported lost
		bool StrictFlags = false;          // a flags difference at an exchange fails instead of warning
	};
	explicit Checker_c(ReferenceCpu_c &aReference, CLogger_c &aLogger) : Checker_c(aReference, aLogger, Options_s()) {}
	Checker_c(ReferenceCpu_c &aReference, CLogger_c &aLogger, const Options_s &aOptions) : mReference(aReference), mLogger(aLogger), mOptions(aOptions) {}

	// The hardware reached the instruction at aProgramAddr (at the point after which it can't be
	// killed): check P, step the reference, file its writes and stores. aSeq must be the next number.
	// Returns false if the program ended (EXIT or TERMINATE in the reference).
	bool Instruction(uint64_t aSeq, CProgramAddr_t aProgramAddr);
	// The hardware exchanged with these flags. Every earlier instruction must be complete (the
	// hardware drains first). The exchange's stores (outgoing package) and register writes (incoming
	// package) are then expected under aSeq, which must be the next number.
	void Exchange(uint64_t aSeq, uint16_t aFlags);
	// A register write (aReg as in ReferenceCpu_c::RegWrite_s) of instruction aSeq
	void RegWrite(uint64_t aSeq, uint32_t aReg, CInt_t aValue);
	// A store of instruction aSeq; stores are compared in program order
	void Store(uint64_t aSeq, CAddr_t aAddr, CInt_t aData);
	// The test bench's time, for the lost-write timeout
	void Cycle(uint64_t aCycle);

	// Hardware tags are the low aBits bits of the sequence number. The number of a write's or store's
	// tag: the most recent instruction reported with that tag (right while fewer than 2^aBits
	// instructions are in flight); Fail()s if no instruction reported so far has the tag
	uint64_t SeqOfTag(uint32_t aTag, unsigned aBits) const;
	// The number of a reported instruction's or exchange's tag: the next one; Fail()s if the tag isn't its
	uint64_t NextSeqOfTag(uint32_t aTag, unsigned aBits) const;
	// End of the test: nothing may be outstanding
	void Finish();

	// Register codes for RegWrite
	static uint32_t RegA(size_t aIdx) { return uint32_t(SoftCpu_c::Reg_e::ABase) + uint32_t(aIdx); }
	static uint32_t RegS(size_t aIdx) { return uint32_t(SoftCpu_c::Reg_e::SBase) + uint32_t(aIdx); }
	static uint32_t RegB(size_t aIdx) { return uint32_t(SoftCpu_c::Reg_e::BBase) + uint32_t(aIdx); }
	static uint32_t RegT(size_t aIdx) { return uint32_t(SoftCpu_c::Reg_e::TBase) + uint32_t(aIdx); }
	static uint32_t RegV(size_t aIdx, size_t aElement) { return uint32_t(SoftCpu_c::Reg_e::VBase) + uint32_t(aIdx * 64 + aElement); }
	static uint32_t RegVL() { return uint32_t(SoftCpu_c::Reg_e::VL); }
	static uint32_t RegVM() { return uint32_t(SoftCpu_c::Reg_e::VM); }
	static uint32_t RegXA() { return uint32_t(SoftCpu_c::Reg_e::XP); }
	static std::string RegName(uint32_t aReg);

	bool Exited() const { return mExited; }
	int ExitCode() const { return mExitCode; }
	uint64_t LastSeq() const { return mLastSeq; }
	size_t InFlight() const { return mInFlight.size(); }
	size_t Warnings() const { return mWarnings; }
	ReferenceCpu_c &GetReference() { return mReference; }
protected:
	struct Expect_s { uint32_t Reg; CInt_t Value; bool FromHardware; bool Done; };
	struct Inst_s {
		CProgramAddr_t P;
		bool IsExchange;
		uint64_t Cycle;                    // when it was reported
		std::vector<Expect_s> Writes;
		size_t PendingWrites;
		size_t PendingStores;
	};
	struct Store_s { uint64_t Seq; CAddr_t Addr; CInt_t Data; };

	[[noreturn]] void Fail(const std::string &aMsg) const;
	void NextSeq(uint64_t aSeq, const char *aWhat);
	void File(uint64_t aSeq, CProgramAddr_t aProgramAddr, bool aIsExchange);   // take the reference's last step as expectations
	void RetireIfDone(uint64_t aSeq);
	std::string Describe(uint64_t aSeq) const;                                  // the instruction, for messages
	std::string Outstanding(uint64_t aSeq) const;                               // what it still owes

	ReferenceCpu_c &mReference;
	CLogger_c &mLogger;
	Options_s mOptions;
	std::map<uint64_t, Inst_s> mInFlight;
	std::deque<Store_s> mStores;
	std::map<uint32_t, std::set<uint64_t>> mPendingByReg;   // register -> instructions with a write to it outstanding
	uint64_t mLastSeq = 0;
	uint64_t mCycle = 0;
	size_t mWarnings = 0;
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
