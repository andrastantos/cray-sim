// C++ port of cray-ng's rtl/ddr_model.py; see ddr_model.h. Every function follows its Python
// counterpart step for step, random draws included: keep them in the same order when changing
// either.

#include "ddr_model.h"
#include <algorithm>
#include <cstdio>
#include <set>
#include <sstream>

const char *const DdrModel_c::FuzzKnobs[9] = { "stall", "read_delay", "beat_gaps", "vis_delay", "arb", "reorder", "refresh", "depth", "cal" };

static const uint64_t WordMask = ~uint64_t(0);

static const char *const StatNames[] = {
	"cycles", "reads", "writes", "read_words", "write_words", "masked_beats",
	"row_hit", "row_closed", "row_conflict", "refreshes", "refresh_runs", "refresh_blocked_cycles", "bank_wait_cycles",
	"forced_stall_cycles", "forced_stall_midburst", "forced_stall_after_write", "full_stall_cycles",
	"vis_delays", "vis_delays_over_100", "read_delays", "read_delays_over_100", "beat_gaps",
	"cross_port_overtakes", "reordered_issues", "bus_busy_mem_clocks",
	"max_shared_occupancy", "max_port_fifo"
};

// Python's floor division (the model divides negative numbers in one place)
static int64_t FloorDiv(int64_t aA, int64_t aB) {
	int64_t q = aA / aB;
	if ((aA % aB != 0) && ((aA < 0) != (aB < 0))) --q;
	return q;
}

static std::string Hex(uint64_t aV) {   // Python's {:#x}
	char Buf[24];
	std::snprintf(Buf, sizeof(Buf), "0x%llx", (unsigned long long)aV);
	return Buf;
}

static std::string Dec(const DdrWord_s &aW) {   // Python's str() of an int or None
	return aW.Known ? std::to_string(aW.Value) : std::string("None");
}

// ---------------------------------------------------------------------------------------------

bool DdrModel_c::Bursty_c::operator()(double aBoost) {
	static const double Calm[4] = { 0.0, 0.02, 0.05, 0.10 };
	static const double Storm[4] = { 0.0, 0.50, 0.80, 0.95 };
	if (mLevel == 0) return false;
	if (mStorm) {
		if (mRng.Random() < 0.05) mStorm = false;
	} else if (mRng.Random() < 0.01) {
		mStorm = true;
	}
	double p = (mStorm ? Storm : Calm)[mLevel];
	return mRng.Random() < std::min(1.0, p * aBoost);
}

int64_t DdrModel_c::Delay(PyRandom_c &aRng, int aLevel, int64_t aScale) {
	if (aLevel == 0) return 0;
	static const double PSmall[4] = { 0, 0.10, 0.30, 0.50 };
	static const int64_t Small[4] = { 0, 4, 8, 16 };
	static const double PBig[4] = { 0, 0.002, 0.02, 0.05 };
	double r = aRng.Random();
	if (r < PBig[aLevel]) return aRng.RandInt(Small[aLevel] + 1, aScale * aLevel);
	if (r < PBig[aLevel] + PSmall[aLevel]) return aRng.RandInt(1, Small[aLevel]);
	return 0;
}

bool DdrModel_c::Req_s::operator==(const Req_s &aOther) const {
	if (Valid != aOther.Valid) return false;
	if (!Valid) return true;
	for (int i = 0; i < 7; ++i) if (F[i] != aOther.F[i]) return false;
	return true;
}

std::string DdrModel_c::Req_s::Format() const {
	if (!Valid) return "None";
	std::string s = "(";
	for (int i = 0; i < 7; ++i) {
		if (i) s += ", ";
		s += Dec(F[i]);
	}
	return s + ")";
}

// ---------------------------------------------------------------------------------------------

DdrModel_c::DdrModel_c(const DdrConfig_s &aConfig) : mCfg(aConfig) {
	if (mCfg.Priority.size() != mCfg.NumPorts || mCfg.Weight.size() != mCfg.NumPorts ||
	    *std::min_element(mCfg.Weight.begin(), mCfg.Weight.end()) < 1)
		throw std::invalid_argument("priority and weight need one entry per port; weights must be at least 1");
	if (mCfg.PortWdataDepth < mCfg.MaxBurst || mCfg.PortRdataDepth < mCfg.MaxBurst)
		throw std::invalid_argument("port_wdata_depth and port_rdata_depth must be at least max_burst");
	Reset();
}

PyRandom_c &DdrModel_c::Rng(const char *aKnob) {
	for (size_t i = 0; i < 9; ++i) if (std::string(FuzzKnobs[i]) == aKnob) return mRng[i];
	throw std::logic_error(std::string("unknown fuzz knob ") + aKnob);
}

int64_t &DdrModel_c::St(const char *aName) {
	for (auto &s : mSt) if (s.first == aName) return s.second;
	throw std::logic_error(std::string("unknown counter ") + aName);
}

void DdrModel_c::ResolveFuzz() {
	const DdrFuzzConfig_s &f = mCfg.Fuzz;
	const int Requested[9] = { f.Stall, f.ReadDelay, f.BeatGaps, f.VisDelay, f.Arb, f.Reorder, f.Refresh, f.Depth, f.Cal };
	PyRandom_c r(mCfg.Seed * 7919 + 1);
	mFuzzLevels.clear();
	for (size_t i = 0; i < 9; ++i) {
		int Lvl = mCfg.Mode == DdrConfig_s::Mode_e::Fuzz ? Requested[i] : 0;
		if (Lvl < 0) Lvl = int(r.ChoiceIndex({ 3, 1, 1, 1 }));   // off half the time
		mFuzzLevels[FuzzKnobs[i]] = Lvl;
	}
	mRng.clear();
	for (size_t i = 0; i < 9; ++i) mRng.emplace_back(mCfg.Seed * 1000003 + i);
	mStallSrc.clear();
	mGapSrc.clear();
	for (unsigned p = 0; p < mCfg.NumPorts; ++p) {
		mStallSrc.emplace_back(mCfg.Seed * 31 + p, Level("stall"));
		mGapSrc.emplace_back(mCfg.Seed * 37 + p, Level("beat_gaps"));
	}
	PyRandom_c &d = Rng("depth");
	const std::vector<unsigned> Depths = { 1, 2, 3 };
	mCmdDepth = Level("depth") ? d.Choice(Depths) : mCfg.PortCmdDepth;
	mSharedDepth = Level("depth") ? d.Choice(Depths) : mCfg.SharedQueueDepth;
	mCalCycles = Level("cal") ? Rng("cal").RandInt(20, 3000) : mCfg.CalCycles;
}

void DdrModel_c::Reset() {
	ResolveFuzz();
	mHp.assign(mCfg.NumPorts, Port_s());
	mShared.clear();
	size_t Nb = size_t(1) << mCfg.BankBits;
	mOpenRow.assign(Nb, -1);
	mRowReady.assign(Nb, 0);
	mColReady.assign(Nb, 0);
	mBankReady.assign(Nb, 0);
	mLastActivate.assign(Nb, -1000000000);
	mBusFree = 0;
	mBusDir = 0;
	mSharedUsed = 0;
	mReleases = decltype(mReleases)();
	mNextRefresh = (mCalCycles + 1) * mCfg.MemClocksPerCycle + mCfg.TRefi;
	mRefreshUntil = -1;
	mSeq = 0;
	mRr = mCfg.NumPorts - 1;
	mRrLeft = 0;
	mSt.clear();
	for (const char *n : StatNames) mSt.emplace_back(n, 0);
	mLatHist.clear();
	mCalDriven = DdrWord_s::X();
	mOut.assign(mCfg.NumPorts, DdrAvalonOut_s());   // the Python model forgets what it drove
}

DdrWord_s DdrModel_c::Uninit(uint64_t aAddr) const {
	switch (mCfg.Uninit) {
		case DdrConfig_s::Uninit_e::Zero: return DdrWord_s(0);
		case DdrConfig_s::Uninit_e::X: return DdrWord_s::X();
		default: break;
	}
	uint64_t x = aAddr * 0x9E3779B97F4A7C15ull + mCfg.Seed * 0xD1B54A32D192ED03ull;
	x ^= x >> 29;
	return DdrWord_s(x * 0xBF58476D1CE4E5B9ull);
}

DdrWord_s DdrModel_c::Peek(uint64_t aAddr) const {
	auto i = mMem.find(aAddr);
	return i != mMem.end() ? i->second : Uninit(aAddr);
}

void DdrModel_c::Poke(uint64_t aAddr, uint64_t aValue) { mMem[aAddr] = DdrWord_s(aValue & WordMask); }

void DdrModel_c::MemWrite(uint64_t aAddr, const DdrWord_s &aValue, uint64_t aBe) {
	if (aBe == 0) {
		++St("masked_beats");
		return;
	}
	if (aBe == 0xff) {
		mMem[aAddr] = aValue;
		return;
	}
	DdrWord_s Old = Peek(aAddr);
	if (!Old.Known || !aValue.Known) {
		mMem[aAddr] = DdrWord_s::X();   // partly unknown
		return;
	}
	uint64_t m = 0;
	for (int i = 0; i < 8; ++i) if ((aBe >> i) & 1) m |= uint64_t(0xff) << (8 * i);
	mMem[aAddr] = DdrWord_s((Old.Value & ~m) | (aValue.Value & m));
}

void DdrModel_c::Error(int64_t aK, unsigned aP, const std::string &aMsg) const {
	throw DdrError_x("DDR model, cycle " + std::to_string(aK) + ", port " + std::to_string(aP) + ": " + aMsg);
}

// ---------------------------------------------------------------------------------------------

void DdrModel_c::Accept(int64_t aK, unsigned aP, Port_s &aPort, const Req_s &aReq) {
	if (aPort.Pending.Valid && aReq != aPort.Pending)
		Error(aK, aP, "request changed while waitrequest_n was low: was " + aPort.Pending.Format() + ", now " + aReq.Format());
	aPort.Pending = Req_s();
	if (!aReq.Valid) return;
	uint64_t Rd = aReq.F[0].Value, Wr = aReq.F[1].Value, Addr = aReq.F[2].Value, Bc = aReq.F[3].Value, Bb = aReq.F[4].Value, Be = aReq.F[6].Value;
	const DdrWord_s &Wdata = aReq.F[5];
	if (Rd && Wr) Error(aK, aP, "read and write asserted together");
	if (Bc < 1 || Bc > mCfg.MaxBurst) Error(aK, aP, "burstcount " + std::to_string(Bc) + " outside 1.." + std::to_string(mCfg.MaxBurst));
	if (Addr + Bc > (uint64_t(1) << mCfg.AddrBits)) Error(aK, aP, "burst at " + Hex(Addr) + " runs past the end of memory");
	if (mCfg.WordOnly && Wr && Be != 0 && Be != 0xff) {
		char Buf[24];
		std::snprintf(Buf, sizeof(Buf), "0x%02llx", (unsigned long long)Be);
		Error(aK, aP, std::string("byteenable ") + Buf + ": only whole words (0x00 or 0xff) are expected");
	}
	if (Rd && aPort.WBurst) Error(aK, aP, "read issued in the middle of a write burst");
	if (Wr && aPort.WBurst) {
		const Cmd_s &w = *aPort.WBurst;
		if (Addr != w.Addr || Bc != w.Count)
			Error(aK, aP, "address/burstcount changed inside a write burst (" + Hex(w.Addr) + "/" + std::to_string(w.Count) + " -> " + Hex(Addr) + "/" + std::to_string(Bc) + ")");
		if (mCfg.RequireBb && Bb) Error(aK, aP, "beginbursttransfer asserted on a later beat of a write burst");
	} else if (mCfg.RequireBb && !Bb) {
		Error(aK, aP, "beginbursttransfer missing on the first cycle of a transfer");
	}
	if (!aPort.Ready) {
		aPort.Pending = aReq;
		return;
	}
	// Accepted at this edge
	std::shared_ptr<Cmd_s> c;
	if (Rd) {
		c = std::make_shared<Cmd_s>();
		c->Kind = 'r'; c->Port = aP; c->Addr = Addr; c->Count = unsigned(Bc); c->Accept = aK;
		c->Slot = std::make_shared<Slot_s>();
		c->Slot->Cmd = c;
		aPort.Slots.push_back(c->Slot);
		aPort.RdataUsed += Bc;
		c->Ripe = aK + 1 + Delay(Rng("vis_delay"), Level("vis_delay"), 300);
		aPort.Cmds.push_back(c);
		if (c->Ripe > aK + 1) {
			++St("vis_delays");
			if (c->Ripe - aK - 1 > 100) ++St("vis_delays_over_100");
		}
		++St("reads");
		St("read_words") += Bc;
	} else {
		if (!aPort.WBurst) {
			aPort.WBurst = std::make_shared<Cmd_s>();
			Cmd_s &n = *aPort.WBurst;
			n.Kind = 'w'; n.Port = aP; n.Addr = Addr; n.Count = unsigned(Bc); n.Accept = aK;
		}
		c = aPort.WBurst;
		c->Beats.emplace_back(Wdata, Be);
		aPort.WdataUsed += 1;
		if (c->Beats.size() == c->Count) {
			aPort.WBurst.reset();
			c->Accept = aK;
			c->Ripe = aK + 1 + Delay(Rng("vis_delay"), Level("vis_delay"), 300);
			if (c->Ripe > aK + 1) {
				++St("vis_delays");
				if (c->Ripe - aK - 1 > 100) ++St("vis_delays_over_100");
			}
			aPort.Cmds.push_back(c);
			aPort.LastWriteAccept = aK;
			++St("writes");
			St("write_words") += c->Count;
		}
	}
	c->Seq = mSeq++;
	c->Bank = unsigned((c->Addr >> mCfg.BankShift) & ((uint64_t(1) << mCfg.BankBits) - 1));
	c->Row = int64_t(c->Addr >> (mCfg.BankShift + mCfg.BankBits));
	St("max_port_fifo") = std::max<int64_t>(St("max_port_fifo"), int64_t(aPort.Cmds.size()));
}

void DdrModel_c::Transfer(int64_t aK) {
	int64_t End = aK * mCfg.MemClocksPerCycle + mCfg.MemClocksPerCycle - 1;
	while (!mReleases.empty() && mReleases.top() <= End) {
		mReleases.pop();
		mSharedUsed -= 1;
	}
	for (unsigned i = 0; i < mCfg.TransfersPerCycle; ++i)
		if (!TransferOne(aK)) break;
}

bool DdrModel_c::TransferOne(int64_t aK) {
	auto Need = [this](const Cmd_s &c) {
		return int64_t((c.Addr + c.Count - 1) / uint64_t(mCfg.BurstWords) - c.Addr / uint64_t(mCfg.BurstWords) + 1);
	};
	// A command fits if its bursts fit, or if the queue is empty (so a command larger than a
	// shrunken queue can't deadlock)
	std::vector<unsigned> Cands;
	for (unsigned p = 0; p < mCfg.NumPorts; ++p) {
		const Port_s &Port = mHp[p];
		if (!Port.Cmds.empty() && Port.Cmds.front()->Ripe <= aK &&
		    (mSharedUsed == 0 || mSharedUsed + Need(*Port.Cmds.front()) <= int64_t(mSharedDepth)))
			Cands.push_back(p);
	}
	if (Cands.empty()) return false;
	unsigned p;
	int Arb = Level("arb");
	if (Arb && (Arb >= 2 || Rng("arb").Random() < 0.3)) {
		p = Rng("arb").Choice(Cands);
	} else {
		int Top = mCfg.Priority[Cands[0]];
		for (unsigned q : Cands) Top = std::max(Top, mCfg.Priority[q]);
		std::vector<unsigned> TopCands;
		for (unsigned q : Cands) if (mCfg.Priority[q] == Top) TopCands.push_back(q);
		// Weighted round-robin with a rotating pointer
		if (std::find(TopCands.begin(), TopCands.end(), mRr) != TopCands.end() && mRrLeft > 0) {
			p = mRr;
			--mRrLeft;
		} else {
			p = 0;
			for (unsigned i = 0; i < mCfg.NumPorts; ++i) {
				unsigned q = (mRr + 1 + i) % mCfg.NumPorts;
				if (std::find(TopCands.begin(), TopCands.end(), q) != TopCands.end()) { p = q; break; }
			}
			mRr = p;
			mRrLeft = mCfg.Weight[p] - 1;
		}
	}
	std::shared_ptr<Cmd_s> c = mHp[p].Cmds.front();
	mHp[p].Cmds.pop_front();
	c->Entries = Need(*c);
	mSharedUsed += c->Entries;
	mShared.push_back(c);
	St("max_shared_occupancy") = std::max(St("max_shared_occupancy"), mSharedUsed);
	return true;
}

void DdrModel_c::Schedule(int64_t aK) {
	if (mShared.empty()) return;
	const int64_t Mc = mCfg.MemClocksPerCycle;
	int64_t Now = aK * Mc, End = Now + Mc - 1;
	bool Ideal = mCfg.Mode == DdrConfig_s::Mode_e::Ideal;
	if (!Ideal && End < mRefreshUntil) {
		++St("refresh_blocked_cycles");
		return;
	}
	// The oldest command of each bank is eligible; banks prepare their rows in parallel
	std::set<unsigned> Seen;
	std::vector<size_t> Elig;
	for (size_t i = 0; i < mShared.size(); ++i) {
		Cmd_s &c = *mShared[i];
		if (Seen.count(c.Bank)) continue;
		Elig.push_back(i);
		Seen.insert(c.Bank);
		if (!Ideal && mOpenRow[c.Bank] != c.Row) {
			unsigned b = c.Bank;
			int64_t Act;
			const char *Kind;
			if (mOpenRow[b] < 0) {
				Kind = "row_closed";
				Act = std::max({ Now, mBankReady[b], mRefreshUntil });
			} else {
				Kind = "row_conflict";
				Act = std::max({ Now, mBankReady[b], mRefreshUntil }) + mCfg.TRp;
			}
			Act = std::max(Act, mLastActivate[b] + mCfg.TRc);
			mOpenRow[b] = c.Row;
			mLastActivate[b] = Act;
			mRowReady[b] = Act + mCfg.TRcd;
			mColReady[b] = mRowReady[b];
			++St(Kind);
			c.Opened = true;
		}
	}
	std::vector<size_t> Ready;
	for (size_t i : Elig) {
		unsigned b = mShared[i]->Bank;
		if (Ideal || std::max(mRowReady[b], mColReady[b]) <= End) Ready.push_back(i);
	}
	if (Ready.empty()) {
		++St("bank_wait_cycles");
		return;
	}
	size_t i;
	int Reorder = Level("reorder");
	if (Reorder && Rng("reorder").Random() < 0.25 * Reorder) i = Rng("reorder").Choice(Ready);
	else i = Ready[0];
	std::shared_ptr<Cmd_s> c = mShared[i];
	mShared.erase(mShared.begin() + i);
	if (!Ideal && !c->Opened) ++St("row_hit");
	if (i != 0) ++St("reordered_issues");
	int64_t NBursts = c->Entries;
	int64_t First;
	if (Ideal) {
		First = aK + mCfg.IdealLatency - 1;
		mSharedUsed -= NBursts;
	} else {
		unsigned b = c->Bank;
		int64_t Col = std::max({ Now, mRowReady[b], mColReady[b] });
		mColReady[b] = Col + NBursts * mCfg.BurstMemClocks;
		for (int64_t j = 0; j < NBursts; ++j) mReleases.push(Col + j * mCfg.BurstMemClocks + 1);   // as each column command goes
		int64_t Data = Col + (c->Kind == 'r' ? mCfg.TCl : mCfg.TCwl);
		Data = std::max(Data, mBusFree + ((mBusDir != 0 && mBusDir != c->Kind) ? mCfg.TurnaroundMemClocks : 0));
		mBusFree = Data + NBursts * mCfg.BurstMemClocks;
		mBusDir = c->Kind;
		St("bus_busy_mem_clocks") += NBursts * mCfg.BurstMemClocks;
		if (c->Kind == 'w') mBankReady[b] = std::max(mBankReady[b], mBusFree + mCfg.TWr);
		else mBankReady[b] = std::max(mBankReady[b], mColReady[b]);
		First = -FloorDiv(-(Data + mCfg.BurstMemClocks), Mc) + mCfg.RdPortOffset;
	}
	if (c->Kind == 'w') {
		for (size_t j = 0; j < c->Beats.size(); ++j) MemWrite(c->Addr + j, c->Beats[j].first, c->Beats[j].second);
		mHp[c->Port].WdataUsed -= c->Count;
		return;
	}
	int64_t Extra = Delay(Rng("read_delay"), Level("read_delay"), 100);
	if (Extra) {
		++St("read_delays");
		if (Extra > 100) ++St("read_delays_over_100");
	}
	First += Extra;
	// Coverage: does this read overtake a write to the same word, accepted earlier by another port
	// and still held in that port's FIFO? (A legal stale read.)
	for (unsigned q = 0; q < mCfg.NumPorts; ++q) {
		if (q == c->Port) continue;
		for (const auto &w : mHp[q].Cmds) {
			if (w->Kind == 'w' && w->Accept < c->Accept && w->Addr <= c->Addr + c->Count - 1 && c->Addr <= w->Addr + w->Count - 1) {
				++St("cross_port_overtakes");
				break;
			}
		}
	}
	Slot_s &s = *c->Slot;
	s.HasWords = true;
	s.Words.clear();
	s.Ready.clear();
	for (unsigned j = 0; j < c->Count; ++j) {
		s.Words.push_back(Peek(c->Addr + j));
		s.Ready.push_back(First + j);
	}
}

void DdrModel_c::Present(int64_t aK, unsigned aP, Port_s &aPort, DdrWord_s &aRdv, DdrWord_s &aData) {
	aRdv = DdrWord_s(0);
	if (aPort.Slots.empty()) return;
	Slot_s &s = *aPort.Slots.front();
	if (!s.HasWords || s.Ready[s.Next] > aK || aK < aPort.NextWordOk) return;
	if (mGapSrc[aP]()) {
		++St("beat_gaps");
		return;
	}
	aData = s.Words[s.Next];
	if (s.Next == 0) ++mLatHist[aK - s.Cmd->Accept];
	++s.Next;
	aPort.RdataUsed -= 1;
	if (s.Next == s.Words.size()) {
		s.Cmd.reset();   // break the slot <-> command cycle
		aPort.Slots.pop_front();
		aPort.NextWordOk = aK + 1 + mCfg.ReadCmdGap;
	}
	aRdv = DdrWord_s(1);
}

void DdrModel_c::DoCycle(int64_t aK, const std::vector<Req_s> &aReqs) {
	const int64_t Mc = mCfg.MemClocksPerCycle;
	++St("cycles");
	for (unsigned p = 0; p < mCfg.NumPorts; ++p) Accept(aK, p, mHp[p], aReqs[p]);
	// Refresh
	if (mCfg.Mode != DdrConfig_s::Mode_e::Ideal && aK * Mc >= mNextRefresh) {
		int Lvl = Level("refresh");
		PyRandom_c &r = Rng("refresh");
		int64_t Run = 1;
		if (Lvl && r.Random() < 0.1 * Lvl) {
			Run = r.RandInt(2, 4 * Lvl);
			++St("refresh_runs");
		}
		// Precharge all once every bank's last access has finished, then tRFC per refresh
		int64_t Start = std::max(aK * Mc, mBusFree);
		for (int64_t b : mBankReady) Start = std::max(Start, b);
		Start += mCfg.TRp;
		mRefreshUntil = Start + Run * mCfg.TRfc;
		std::fill(mOpenRow.begin(), mOpenRow.end(), -1);
		St("refreshes") += Run;
		int64_t Jitter = Lvl ? r.RandInt(FloorDiv(-mCfg.TRefi, 2), FloorDiv(mCfg.TRefi, 2)) : 0;
		mNextRefresh = aK * Mc + mCfg.TRefi + Jitter;
	}
	Transfer(aK);
	Schedule(aK);
	bool Cal = aK >= mCalCycles;
	for (unsigned p = 0; p < mCfg.NumPorts; ++p) {
		Port_s &Port = mHp[p];
		DdrWord_s Rdv, Data;
		Present(aK, p, Port, Rdv, Data);
		mOut[p].ReadDataValid = Rdv;
		if (Rdv.Value) mOut[p].ReadData = Data;
		int64_t Occupancy = int64_t(Port.Cmds.size()) + (Port.WBurst ? 1 : 0);
		bool Ready;
		if (Port.WBurst) {
			Ready = Port.WdataUsed < int64_t(mCfg.PortWdataDepth);
		} else {
			Ready = Occupancy < int64_t(mCmdDepth) && Port.WdataUsed < int64_t(mCfg.PortWdataDepth) &&
			        Port.RdataUsed + int64_t(mCfg.MaxBurst) <= int64_t(mCfg.PortRdataDepth);
		}
		Ready = Ready && Cal;
		if (Ready && Cal) {
			double Boost = 1.0;
			if (Port.WBurst) Boost = 3.0;
			else if (Port.LastWriteAccept == aK) Boost = 3.0;
			if (mStallSrc[p](Boost)) {
				Ready = false;
				++St("forced_stall_cycles");
				if (Port.WBurst) ++St("forced_stall_midburst");
				else if (Boost > 1) ++St("forced_stall_after_write");
			}
		} else if (Cal) {
			++St("full_stall_cycles");
		}
		Port.Ready = Ready ? 1 : 0;
		mOut[p].WaitRequestN = DdrWord_s(uint64_t(Port.Ready));
	}
	if (mCalDriven != DdrWord_s(Cal ? 1 : 0)) mCalDriven = DdrWord_s(Cal ? 1 : 0);
}

const std::vector<DdrAvalonOut_s> &DdrModel_c::Cycle(bool aInReset, const std::vector<DdrAvalonIn_s> &aInputs) {
	if (aInputs.size() != mCfg.NumPorts) throw std::invalid_argument("DdrModel_c::Cycle: one input per port");
	if (aInReset) {
		if (!mInReset || mK != 0) Reset();
		mInReset = true;
		mK = 0;
		for (auto &o : mOut) {
			o.WaitRequestN = DdrWord_s(0);
			o.ReadDataValid = DdrWord_s(0);
		}
		mCalDriven = DdrWord_s(0);
		return mOut;
	}
	mInReset = false;
	++mK;
	std::vector<Req_s> Reqs(mCfg.NumPorts);
	for (unsigned p = 0; p < mCfg.NumPorts; ++p) {
		const DdrAvalonIn_s &in = aInputs[p];
		if (!in.Read.Known || !in.Write.Known) {
			if (mK > 1) Error(mK, p, "read or write is X after reset");
			continue;
		}
		if (!in.Read.Value && !in.Write.Value) continue;
		bool Wr = in.Write.Value != 0;
		if (!in.Address.Known || !in.BurstCount.Known || !in.BeginBurstTransfer.Known || !in.ByteEnable.Known ||
		    (Wr && !in.WriteData.Known && (!in.ByteEnable.Known || in.ByteEnable.Value != 0)))
			Error(mK, p, "X on a request signal: address=" + Dec(in.Address) + " burstcount=" + Dec(in.BurstCount) +
			             " beginbursttransfer=" + Dec(in.BeginBurstTransfer) + " byteenable=" + Dec(in.ByteEnable));
		Req_s &r = Reqs[p];
		r.Valid = true;
		r.F[0] = in.Read; r.F[1] = in.Write; r.F[2] = in.Address; r.F[3] = in.BurstCount; r.F[4] = in.BeginBurstTransfer;
		r.F[5] = Wr ? in.WriteData : DdrWord_s(0);
		r.F[6] = Wr ? in.ByteEnable : DdrWord_s(0xff);
	}
	DoCycle(mK, Reqs);
	return mOut;
}

// ---------------------------------------------------------------------------------------------

std::string DdrModel_c::TraceSummary() const {
	std::ostringstream s;
	s << "S";
	for (const char *k : FuzzKnobs) s << " " << k << "=" << mFuzzLevels.at(k);
	s << " cmd_depth=" << mCmdDepth << " shared_depth=" << mSharedDepth << " cal_cycles=" << mCalCycles;
	for (const auto &st : mSt) s << " " << st.first << "=" << st.second;
	s << " lat ";
	bool First = true;
	for (const auto &l : mLatHist) {
		if (!First) s << " ";
		s << l.first << ":" << l.second;
		First = false;
	}
	return s.str();
}

std::string DdrModel_c::Report() const {
	auto st = [this](const char *n) {
		for (const auto &s : mSt) if (s.first == n) return s.second;
		return int64_t(0);
	};
	static const char *const ModeNames[] = { "ideal", "calibrated", "fuzz" };
	std::ostringstream s;
	char Buf[64];
	s << "DDR model: mode=" << ModeNames[int(mCfg.Mode)] << " seed=" << mCfg.Seed << " cycles=" << st("cycles") << "\n";
	if (mCfg.Mode == DdrConfig_s::Mode_e::Fuzz) {
		s << "  fuzz levels:";
		for (const char *k : FuzzKnobs) s << " " << k << "=" << mFuzzLevels.at(k);
		s << " (cmd_depth=" << mCmdDepth << " shared_depth=" << mSharedDepth << " cal=" << mCalCycles << ")\n";
	}
	double Cyc = double(std::max<int64_t>(1, st("cycles")));
	double Bus = double(st("bus_busy_mem_clocks")) / (Cyc * double(mCfg.MemClocksPerCycle));
	int64_t Acts = st("row_hit") + st("row_closed") + st("row_conflict");
	std::snprintf(Buf, sizeof(Buf), "%.1f", 100 * Bus);
	s << "  traffic: reads=" << st("reads") << " (" << st("read_words") << " words) writes=" << st("writes") << " ("
	  << st("write_words") << " words, " << st("masked_beats") << " masked beats); data bus busy " << Buf << "%\n";
	if (Acts) {
		std::snprintf(Buf, sizeof(Buf), "%.1f", 100.0 * double(st("row_hit")) / double(Acts));
		s << "  rows: hit " << st("row_hit") << " closed " << st("row_closed") << " conflict " << st("row_conflict")
		  << " (hit rate " << Buf << "%); refreshes " << st("refreshes") << " (runs " << st("refresh_runs") << "), "
		  << st("refresh_blocked_cycles") << " cycles blocked by refresh\n";
	}
	if (!mLatHist.empty()) {
		int64_t Tot = 0, Acc = 0, Med = 0;
		bool HaveMed = false;
		for (const auto &l : mLatHist) Tot += l.second;
		for (const auto &l : mLatHist) {
			Acc += l.second;
			if (!HaveMed && Acc * 2 >= Tot) { Med = l.first; HaveMed = true; }
		}
		s << "  read latency (first word): min " << mLatHist.begin()->first << " median " << Med << " max " << mLatHist.rbegin()->first << "\n";
	}
	s << "  coverage:";
	for (const char *k : { "forced_stall_cycles", "forced_stall_midburst", "forced_stall_after_write", "full_stall_cycles",
	                       "vis_delays", "vis_delays_over_100", "read_delays", "read_delays_over_100", "beat_gaps",
	                       "cross_port_overtakes", "reordered_issues", "max_shared_occupancy", "max_port_fifo" })
		s << " " << k << "=" << st(k);
	return s.str();
}
