// Replays traces recorded by cray-ng's Python DDR controller model (rtl/ddr_model_tb.py --trace)
// against the C++ port (cosim/ddr_model.h), and checks that it gives the same outputs at every
// edge, the same protocol error at the same edge, and the same counters at the end. It also runs
// the C++ contract checker (cosim/ddr_contract.h) on the same pins and requires the same counts
// and errors as the Python checker.
//
// Usage: ddr_replay [--checker-only] TRACE...
// Exit status 0 if every trace matches. Prints the first difference of each one that doesn't.
//
// --checker-only: don't compare the outputs. For traces from a deliberately broken Python model
// (tests/ddr_replay/run.py) that returns wrong read data but writes memory as usual: the C++
// model then still holds the same memory, and the checkers must report the same errors. The
// checker always sees the recorded outputs, so in normal mode too.
//
// Trace format (one line each, values in hex, x for unknown):
//   ddr_trace 1 name=value ...   the model's settings (ddr_model.py, trace_header)
//   R <inputs> | <outputs>        a rising edge with reset asserted
//   C <inputs> | <outputs>        a rising edge
//   E <inputs> | <message>        a rising edge at which the model stopped with a protocol error
//   K reads= fences= stale= errors=  the Python contract checker's counts (ddr_model_tb.py)
//   KE <message>                  one of its errors, in order
//   S ...                         the counters at the end (ddr_model.py, trace_summary)
// Inputs: per port read write address burstcount beginbursttransfer writedata byteenable.
// Outputs: cal_success, then per port waitrequest_n readdatavalid readdata.

#include "ddr_contract.h"
#include "ddr_model.h"
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace {

struct Fail_x : std::runtime_error {
	explicit Fail_x(const std::string &aMsg) : std::runtime_error(aMsg) {}
};

std::vector<int> IntList(const std::string &aText) {
	std::vector<int> v;
	std::stringstream s(aText);
	std::string item;
	while (std::getline(s, item, ',')) v.push_back(std::stoi(item));
	return v;
}

bool Bool(const std::string &aText) {
	if (aText == "True") return true;
	if (aText == "False") return false;
	throw Fail_x("bad boolean " + aText);
}

DdrConfig_s ParseHeader(const std::string &aLine) {
	std::istringstream s(aLine);
	std::string Magic, Version, Item;
	s >> Magic >> Version;
	if (Magic != "ddr_trace" || Version != "1") throw Fail_x("not a DDR model trace (version 1)");
	DdrConfig_s c;
	while (s >> Item) {
		size_t Eq = Item.find('=');
		if (Eq == std::string::npos) throw Fail_x("bad setting " + Item);
		std::string k = Item.substr(0, Eq), v = Item.substr(Eq + 1);
		auto i64 = [&]() { return int64_t(std::stoll(v)); };
		auto u = [&]() { return unsigned(std::stoul(v)); };
		auto Knob = [&]() { return v == "-" ? -1 : std::stoi(v); };
		if (k == "mode") {
			if (v == "ideal") c.Mode = DdrConfig_s::Mode_e::Ideal;
			else if (v == "calibrated") c.Mode = DdrConfig_s::Mode_e::Calibrated;
			else if (v == "fuzz") c.Mode = DdrConfig_s::Mode_e::Fuzz;
			else throw Fail_x("unknown mode " + v);
		}
		else if (k == "seed") c.Seed = std::stoull(v);
		else if (k == "num_ports") c.NumPorts = u();
		else if (k == "addr_bits") c.AddrBits = u();
		else if (k == "max_burst") c.MaxBurst = u();
		else if (k == "port_cmd_depth") c.PortCmdDepth = u();
		else if (k == "port_wdata_depth") c.PortWdataDepth = u();
		else if (k == "port_rdata_depth") c.PortRdataDepth = u();
		else if (k == "shared_queue_depth") c.SharedQueueDepth = u();
		else if (k == "transfers_per_cycle") c.TransfersPerCycle = u();
		else if (k == "priority") c.Priority = IntList(v);
		else if (k == "weight") c.Weight = IntList(v);
		else if (k == "mem_clocks_per_cycle") c.MemClocksPerCycle = i64();
		else if (k == "t_rp") c.TRp = i64();
		else if (k == "t_rcd") c.TRcd = i64();
		else if (k == "t_cl") c.TCl = i64();
		else if (k == "t_cwl") c.TCwl = i64();
		else if (k == "t_wr") c.TWr = i64();
		else if (k == "t_rc") c.TRc = i64();
		else if (k == "t_refi") c.TRefi = i64();
		else if (k == "t_rfc") c.TRfc = i64();
		else if (k == "burst_mem_clocks") c.BurstMemClocks = i64();
		else if (k == "burst_words") c.BurstWords = i64();
		else if (k == "turnaround_mem_clocks") c.TurnaroundMemClocks = i64();
		else if (k == "rd_port_offset") c.RdPortOffset = i64();
		else if (k == "read_cmd_gap") c.ReadCmdGap = i64();
		else if (k == "ideal_latency") c.IdealLatency = i64();
		else if (k == "cal_cycles") c.CalCycles = i64();
		else if (k == "bank_shift") c.BankShift = u();
		else if (k == "bank_bits") c.BankBits = u();
		else if (k == "word_only") c.WordOnly = Bool(v);
		else if (k == "require_bb") c.RequireBb = Bool(v);
		else if (k == "uninit") {
			if (v == "random") c.Uninit = DdrConfig_s::Uninit_e::Random;
			else if (v == "zero") c.Uninit = DdrConfig_s::Uninit_e::Zero;
			else if (v == "x") c.Uninit = DdrConfig_s::Uninit_e::X;
			else throw Fail_x("unknown uninit " + v);
		}
		else if (k == "fuzz.stall") c.Fuzz.Stall = Knob();
		else if (k == "fuzz.read_delay") c.Fuzz.ReadDelay = Knob();
		else if (k == "fuzz.beat_gaps") c.Fuzz.BeatGaps = Knob();
		else if (k == "fuzz.vis_delay") c.Fuzz.VisDelay = Knob();
		else if (k == "fuzz.arb") c.Fuzz.Arb = Knob();
		else if (k == "fuzz.reorder") c.Fuzz.Reorder = Knob();
		else if (k == "fuzz.refresh") c.Fuzz.Refresh = Knob();
		else if (k == "fuzz.depth") c.Fuzz.Depth = Knob();
		else if (k == "fuzz.cal") c.Fuzz.Cal = Knob();
		else throw Fail_x("unknown setting " + k);
	}
	return c;
}

DdrWord_s Word(const std::string &aText) {
	if (aText == "x") return DdrWord_s::X();
	return DdrWord_s(std::stoull(aText, nullptr, 16));
}

std::string Text(const DdrWord_s &aW) {
	if (!aW.Known) return "x";
	std::ostringstream s;
	s << std::hex << aW.Value;
	return s.str();
}

// "<inputs> | <rest>": the inputs, and the rest of the line
std::vector<DdrAvalonIn_s> ParseInputs(const std::string &aBody, unsigned aPorts, std::string &aRest) {
	size_t Bar = aBody.find(" | ");
	if (Bar == std::string::npos) throw Fail_x("no | in the line");
	aRest = aBody.substr(Bar + 3);
	std::istringstream s(aBody.substr(0, Bar));
	std::vector<DdrAvalonIn_s> In(aPorts);
	for (auto &p : In) {
		std::string t[7];
		for (auto &x : t) if (!(s >> x)) throw Fail_x("too few inputs");
		p.Read = Word(t[0]); p.Write = Word(t[1]); p.Address = Word(t[2]); p.BurstCount = Word(t[3]);
		p.BeginBurstTransfer = Word(t[4]); p.WriteData = Word(t[5]); p.ByteEnable = Word(t[6]);
	}
	return In;
}

// The recorded outputs: cal_success, then per port waitrequest_n readdatavalid readdata
std::vector<DdrAvalonOut_s> ParseOutputs(const std::string &aText, unsigned aPorts) {
	std::istringstream s(aText);
	std::string t[3];
	if (!(s >> t[0])) throw Fail_x("no outputs");
	std::vector<DdrAvalonOut_s> Out(aPorts);
	for (auto &o : Out) {
		for (auto &x : t) if (!(s >> x)) throw Fail_x("too few outputs");
		o.WaitRequestN = Word(t[0]); o.ReadDataValid = Word(t[1]); o.ReadData = Word(t[2]);
	}
	return Out;
}

std::string Outputs(const DdrModel_c &aModel) {
	std::string s = Text(aModel.GetCalSuccess());
	for (const auto &o : aModel.GetOutputs()) s += " " + Text(o.WaitRequestN) + " " + Text(o.ReadDataValid) + " " + Text(o.ReadData);
	return s;
}

// Returns the number of edges replayed; throws Fail_x on the first difference
size_t Replay(const std::string &aPath, bool aCheckerOnly) {
	std::ifstream f(aPath);
	if (!f) throw Fail_x("can't open the trace");
	std::string Line;
	if (!std::getline(f, Line)) throw Fail_x("empty trace");
	DdrConfig_s Cfg = ParseHeader(Line);
	DdrModel_c Model(Cfg);
	DdrContract_c Contract(Cfg.NumPorts, [&Model](uint64_t aAddr) { return Model.Peek(aAddr); });
	std::vector<DdrAvalonOut_s> LastOut(Cfg.NumPorts);   // the outputs recorded at the previous edge
	int64_t CheckEdge = 0;          // edges after reset, numbered as the Python test bench's Runner does
	bool CheckerDone = false;
	size_t KErrors = 0;
	// The Runner samples the ports for the edge after its last one before it stops, so its checker
	// sees the last outputs once more (with no new request), unless the model stopped on an error
	auto FinishChecker = [&](bool aEnded) {
		if (CheckerDone) return;
		CheckerDone = true;
		if (!aEnded) Contract.Edge(++CheckEdge, std::vector<DdrAvalonIn_s>(Cfg.NumPorts, DdrAvalonIn_s()), LastOut);
	};
	size_t LineNo = 1, Edges = 0;
	bool Ended = false, Summary = false;
	while (std::getline(f, Line)) {
		++LineNo;
		auto At = [&](const std::string &aMsg) { return Fail_x("line " + std::to_string(LineNo) + ": " + aMsg); };
		if (Line.size() < 2) throw At("short line");
		char Kind = Line[0];
		if (Summary) throw At("a line after the summary");
		if (Line.compare(0, 2, "K ") == 0) {
			FinishChecker(Ended);
			std::string Got = Contract.Summary();
			if (Got != Line) throw At("contract checker counts differ\n  python: " + Line + "\n  c++:    " + Got);
			continue;
		}
		if (Line.compare(0, 3, "KE ") == 0) {
			FinishChecker(Ended);
			if (KErrors >= Contract.Errors().size()) throw At("the Python checker has more errors: " + Line.substr(3));
			if (Contract.Errors()[KErrors] != Line.substr(3)) throw At("contract checker errors differ\n  python: " + Line.substr(3) + "\n  c++:    " + Contract.Errors()[KErrors]);
			++KErrors;
			continue;
		}
		if (Kind == 'S') {
			std::string Got = Model.TraceSummary();
			if (Got != Line) throw At("counters differ\n  python: " + Line + "\n  c++:    " + Got);
			Summary = true;
			continue;
		}
		if (Ended) throw At("an edge after the protocol error");
		std::string Rest;
		std::vector<DdrAvalonIn_s> In = ParseInputs(Line.substr(2), Cfg.NumPorts, Rest);
		++Edges;
		if (Kind == 'C' || Kind == 'E') Contract.Edge(++CheckEdge, In, LastOut);
		if (Kind == 'R' || Kind == 'C') {
			try {
				Model.Cycle(Kind == 'R', In);
			} catch (const DdrError_x &e) {
				throw At(std::string("the C++ model stopped with: ") + e.what());
			}
			std::string Got = Outputs(Model);
			if (!aCheckerOnly && Got != Rest) throw At("outputs differ\n  python: " + Rest + "\n  c++:    " + Got);
			LastOut = ParseOutputs(Rest, Cfg.NumPorts);
		} else if (Kind == 'E') {
			try {
				Model.Cycle(false, In);
			} catch (const DdrError_x &e) {
				if (Rest != e.what()) throw At("a different error\n  python: " + Rest + "\n  c++:    " + e.what());
				Ended = true;
				continue;
			}
			throw At("the Python model stopped with an error here, the C++ one didn't: " + Rest);
		} else {
			throw At(std::string("unknown line kind ") + Kind);
		}
	}
	if (!Summary) throw Fail_x("no summary line at the end (was the trace finished?)");
	return Edges;
}

}   // namespace

int main(int argc, char **argv) {
	int First = 1;
	bool CheckerOnly = false;
	if (argc > 1 && std::string(argv[1]) == "--checker-only") {
		CheckerOnly = true;
		First = 2;
	}
	if (argc <= First) {
		std::cerr << "Usage: ddr_replay [--checker-only] TRACE...\n";
		return 2;
	}
	int Failed = 0;
	for (int i = First; i < argc; ++i) {
		try {
			size_t Edges = Replay(argv[i], CheckerOnly);
			std::cout << "PASS " << argv[i] << " (" << Edges << " edges)\n";
		} catch (const std::exception &e) {
			std::cout << "FAIL " << argv[i] << ": " << e.what() << "\n";
			++Failed;
		}
	}
	std::cout << (Failed ? "FAILED" : "ALL PASS") << "\n";
	return Failed ? 1 : 0;
}
