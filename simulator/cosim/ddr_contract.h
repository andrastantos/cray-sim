#pragma once

// The DDR controller's contract, as a passive monitor on its Avalon ports: for every word a read
// returns, is the value one the controller may legally return? C++ port of Checker in cray-ng's
// rtl/ddr_model_tb.py (doc/interconnect.md, "The contract checker"; doc/verification.md, "Memory").
//
// It decides from the guarantees measured on the real controller only, not from any model's
// implementation, so it checks a fabric (or a core) driving the controller model or the real one:
// - a read sees every write to the word accepted earlier on its own port, and none accepted
//   later on its own port;
// - once a read on port q returns (a fence), every write accepted on q before that read was
//   accepted is visible to every port: visible to any read accepted at or after the fence's last
//   word, and older than any write accepted at or after it;
// - writes on one port take effect in the order accepted;
// - a read can't see a write accepted after its data came back.
// A write w is ruled out for read r if some write v that r must see is known to be newer than w.
// Anything else is possible, including the old value, unless r must see some write.
//
// Usage: call Edge() at every rising edge of the port clock after reset, before the controller
// (model) handles that edge, with the inputs as sampled at the edge and the outputs the ports saw
// in the cycle before it (the model's outputs from the previous edge).

#include "ddr_model.h"
#include <deque>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

class DdrContract_c {
public:
	// aInitial: the memory's content before any write seen here (the model's Peek, for one)
	DdrContract_c(unsigned aNumPorts, std::function<DdrWord_s(uint64_t)> aInitial);

	void Edge(int64_t aEdge, const std::vector<DdrAvalonIn_s> &aInputs, const std::vector<DdrAvalonOut_s> &aPrevOutputs);

	const std::vector<std::string> &Errors() const { return mErrors; }
	uint64_t Reads() const { return mReads; }       // words read and checked
	uint64_t Fences() const { return mFences; }     // reads completed (each one is a fence for its port)
	uint64_t Stale() const { return mStale; }       // legal reads that didn't return the newest accepted value
	// The same counts as the line rtl/ddr_model_tb.py writes into a trace
	std::string Summary() const;

private:
	struct Write_s {
		DdrWord_s Value;
		unsigned Port;
		int64_t Accept;
		int64_t Fenced = -1;    // edge of the fence that made it visible everywhere; -1: none yet
	};
	struct Read_s {
		unsigned Port;
		uint64_t Addr;
		unsigned Count;
		int64_t Accept;
		std::vector<DdrWord_s> Data;
		std::vector<int64_t> Edges;
	};
	struct Port_s {
		std::deque<Read_s> Reads;           // accepted, data outstanding
		bool InBurst = false;               // a write burst being collected
		uint64_t BurstAddr = 0;
		unsigned BurstCount = 0;
		std::vector<std::pair<DdrWord_s, uint64_t>> Beats;
		std::deque<Write_s *> Unfenced;     // accepted, not yet fenced
	};

	std::function<DdrWord_s(uint64_t)> mInitialOf;
	std::vector<Port_s> mPorts;
	std::deque<Write_s> mAllWrites;                                 // stable storage
	std::unordered_map<uint64_t, std::vector<Write_s *>> mWrites;   // per word, in the order accepted
	std::unordered_map<uint64_t, DdrWord_s> mInitial;
	std::vector<std::string> mErrors;
	uint64_t mReads = 0, mFences = 0, mStale = 0;

	void Touch(uint64_t aAddr);
	static bool Newer(const Write_s &aV, const Write_s &aW);
	void ReadDone(const Read_s &aRead);
	void Check(const Read_s &aRead, uint64_t aAddr, const DdrWord_s &aValue, int64_t aEdge);
};
