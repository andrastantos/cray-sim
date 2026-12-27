// The DDR controller's contract checker; see ddr_contract.h. Follows Checker in cray-ng's
// rtl/ddr_model_tb.py; ddr_replay compares the two on recorded traces.

#include "ddr_contract.h"
#include <algorithm>
#include <cstdio>
#include <set>
#include <sstream>

static std::string WordText(const DdrWord_s &aW) {
	if (!aW.Known) return "X";
	char Buf[24];
	std::snprintf(Buf, sizeof(Buf), "0x%llx", (unsigned long long)aW.Value);
	return Buf;
}

DdrContract_c::DdrContract_c(unsigned aNumPorts, std::function<DdrWord_s(uint64_t)> aInitial) :
	mInitialOf(aInitial), mPorts(aNumPorts) {}

void DdrContract_c::Touch(uint64_t aAddr) {
	if (mInitial.find(aAddr) == mInitial.end()) mInitial[aAddr] = mInitialOf(aAddr);
}

void DdrContract_c::Edge(int64_t aEdge, const std::vector<DdrAvalonIn_s> &aInputs, const std::vector<DdrAvalonOut_s> &aPrevOutputs) {
	for (unsigned p = 0; p < mPorts.size(); ++p) {
		Port_s &Port = mPorts[p];
		const DdrAvalonIn_s &In = aInputs[p];
		const DdrAvalonOut_s &Out = aPrevOutputs[p];
		// A request accepted at this edge: presented with waitrequest_n high in the cycle before
		bool Ready = Out.WaitRequestN.Known && Out.WaitRequestN.Value == 1;
		bool Rd = In.Read.Known && In.Read.Value;
		bool Wr = In.Write.Known && In.Write.Value;
		// The words a request covers keep the value they have when it is first presented (the
		// Python test bench reads it when it puts the request on the port), so a write accepted
		// meanwhile on another port can't become the "initial" value
		if (Rd != Wr && !(Wr && Port.InBurst)) {
			for (uint64_t i = 0; i < In.BurstCount.Value; ++i) Touch(In.Address.Value + i);
		}
		if (Ready && Rd && !Wr) {
			Read_s r;
			r.Port = p;
			r.Addr = In.Address.Value;
			r.Count = unsigned(In.BurstCount.Value);
			r.Accept = aEdge;
			Port.Reads.push_back(r);
		} else if (Ready && Wr && !Rd) {
			if (!Port.InBurst) {
				Port.InBurst = true;
				Port.BurstAddr = In.Address.Value;
				Port.BurstCount = unsigned(In.BurstCount.Value);
				Port.Beats.clear();
			}
			Port.Beats.emplace_back(In.WriteData, In.ByteEnable.Value);
			if (Port.Beats.size() == Port.BurstCount) {
				// The burst's writes, accepted with its last beat; masked beats write nothing
				for (unsigned i = 0; i < Port.BurstCount; ++i) {
					if (Port.Beats[i].second == 0) continue;
					mAllWrites.push_back(Write_s{ Port.Beats[i].first, p, aEdge });
					Write_s *w = &mAllWrites.back();
					mWrites[Port.BurstAddr + i].push_back(w);
					Port.Unfenced.push_back(w);
				}
				Port.InBurst = false;
			}
		}
		// Read data presented in the cycle before arrives at this edge
		if (Out.ReadDataValid.Known && Out.ReadDataValid.Value == 1) {
			if (Port.Reads.empty()) {
				mErrors.push_back("port " + std::to_string(p) + " edge " + std::to_string(aEdge) + ": readdatavalid with no read outstanding");
				continue;
			}
			Read_s &r = Port.Reads.front();
			r.Data.push_back(Out.ReadData);
			r.Edges.push_back(aEdge);
			if (r.Data.size() == r.Count) {
				Read_s Done = r;
				Port.Reads.pop_front();
				ReadDone(Done);
			}
		}
	}
}

bool DdrContract_c::Newer(const Write_s &aV, const Write_s &aW) {
	if (aV.Port == aW.Port) return aV.Accept > aW.Accept;
	return aW.Fenced >= 0 && aW.Fenced <= aV.Accept;
}

void DdrContract_c::ReadDone(const Read_s &aRead) {
	// Check each word against the writes known when its data arrived
	for (unsigned i = 0; i < aRead.Count; ++i) Check(aRead, aRead.Addr + i, aRead.Data[i], aRead.Edges[i]);
	// The read is a fence for its port's earlier writes
	std::deque<Write_s *> &q = mPorts[aRead.Port].Unfenced;
	int64_t Last = aRead.Edges.back();
	while (!q.empty() && q.front()->Accept < aRead.Accept) {
		q.front()->Fenced = Last;
		q.pop_front();
	}
	++mFences;
}

void DdrContract_c::Check(const Read_s &aRead, uint64_t aAddr, const DdrWord_s &aValue, int64_t aEdge) {
	++mReads;
	std::vector<const Write_s *> Ws, Must;
	auto i = mWrites.find(aAddr);
	if (i != mWrites.end()) {
		for (const Write_s *w : i->second)
			if (w->Accept < aEdge && !(w->Port == aRead.Port && w->Accept > aRead.Accept)) Ws.push_back(w);
	}
	for (const Write_s *w : Ws)
		if ((w->Port == aRead.Port && w->Accept < aRead.Accept) || (w->Fenced >= 0 && w->Fenced <= aRead.Accept)) Must.push_back(w);
	std::vector<DdrWord_s> Vals;
	for (const Write_s *w : Ws) {
		bool RuledOut = false;
		for (const Write_s *v : Must) if (Newer(*v, *w)) { RuledOut = true; break; }
		if (!RuledOut) Vals.push_back(w->Value);
	}
	if (Must.empty()) {
		auto Init = mInitial.find(aAddr);
		Vals.push_back(Init != mInitial.end() ? Init->second : DdrWord_s::X());
	}
	if (std::find(Vals.begin(), Vals.end(), aValue) == Vals.end()) {
		std::set<std::string> Legal;
		for (const DdrWord_s &v : Vals) Legal.insert(WordText(v));
		std::ostringstream s;
		char Addr[24];
		std::snprintf(Addr, sizeof(Addr), "0x%06llx", (unsigned long long)aAddr);
		s << "port " << aRead.Port << " read of " << Addr << " (accepted edge " << aRead.Accept << ", data edge " << aEdge
		  << ") returned " << (aValue.Known ? WordText(aValue) : std::string("None")) << "; legal: [";
		const char *Sep = "";
		for (const std::string &l : Legal) { s << Sep << "'" << l << "'"; Sep = ", "; }
		s << "]";
		mErrors.push_back(s.str());
		return;
	}
	// Stale: not the newest write accepted before the read (the first of equals, as Python's max())
	const Write_s *Newest = nullptr;
	for (const Write_s *w : Ws)
		if (w->Accept < aRead.Accept && (Newest == nullptr || w->Accept > Newest->Accept)) Newest = w;
	if (Newest != nullptr && aValue != Newest->Value) ++mStale;
}

std::string DdrContract_c::Summary() const {
	return "K reads=" + std::to_string(mReads) + " fences=" + std::to_string(mFences) + " stale=" + std::to_string(mStale) +
	       " errors=" + std::to_string(mErrors.size());
}
