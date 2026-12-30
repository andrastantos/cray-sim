// Test vectors for the cray-ng FP RTL (verilog/core/src/ex_float_add.sv, ex_float_mul.sv, ex_float_recip.sv), from cray_float.cpp.
//
// The multiply vector format is the one ex_float_mul_tb.sv reads, one vector per line, hex fields:
//     E_T_R_H_JJJJJJJJJJJJJJJJ_KKKKKKKKKKKKKKKK____O_RRRRRRRRRRRRRRRR
// E: enabled, T: two_minus (2 - J*K), R: do_rounding, H: half_precision, J and K: operands, O: range error, R: result.
// The reciprocal vector format is the one ex_float_recip_tb.sv reads:
//     E_JJJJJJJJJJJJJJJJ____RRRRRRRRRRRRRRRR
// E: enabled, J: operand, R: result.
// The add vector format is the one ex_float_add_tb.sv reads:
//     E_JJJJJJJJJJJJJJJJ_KKKKKKKKKKKKKKKK____O_RRRRRRRRRRRRRRRR
// E: enabled, J and K: operands, O: range error, R: result of J + K.
// Lines starting with // are comments.
//
// Usage:
//     fp_vectors mul-regen <in> <out>
//         Copies <in> to <out>, with every range error and result recomputed by cray_float.cpp. Everything
//         else on a line (flags, operands) is kept. Prints how many lines changed.
//     fp_vectors mul-gen [-count <n>] [-seed <s>] [-two-minus]
//         Writes vectors to stdout: <n> (default 1000) each of full, rounded and half precision, on normalized
//         operands with exponents in 036000-037777; with -two-minus, also <n> of 2 - J*K, with K = cray-sim's
//         reciprocal approximation of J. The default seed is 2026.
//     fp_vectors rcp-regen <in> <out>
//         As mul-regen, for a reciprocal vector file: every result recomputed.
//     fp_vectors add-regen <in> <out>
//         As mul-regen, for an add vector file: every range error and result recomputed.

#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <fstream>
#include <iostream>
#include <random>
#include "utils.h"
#include "cray_types.h"

static CFloat_t MulResult(bool aTwoMinus, bool aRounding, bool aHalf, uint64_t aJ, uint64_t aK, bool &aRangeError) {
	return FloatMult(CFloat_t{CInt_t(aJ)}, CFloat_t{CInt_t(aK)}, aRounding, aHalf, aTwoMinus, aRangeError);
}

static int MulRegen(const char *aIn, const char *aOut) {
	std::ifstream In(aIn);
	if (!In) { std::cerr << "Can't open " << aIn << std::endl; return 1; }
	std::ofstream Out(aOut);
	if (!Out) { std::cerr << "Can't open " << aOut << std::endl; return 1; }
	std::string Line;
	int Count = 0, Changed = 0;
	while (std::getline(In, Line)) {
		size_t Start = Line.find_first_not_of(" \t");
		if (Start == std::string::npos || Line.compare(Start, 2, "//") == 0) { Out << Line << "\n"; continue; }
		std::string V = Line.substr(Start);
		if (V.size() < 63) { std::cerr << aIn << ": short line: " << Line << std::endl; return 1; }
		bool TwoMinus = V[2] != '0', Rounding = V[4] != '0', Half = V[6] != '0';
		uint64_t J = strtoull(V.substr(8, 16).c_str(), nullptr, 16);
		uint64_t K = strtoull(V.substr(25, 16).c_str(), nullptr, 16);
		uint64_t Old = strtoull(V.substr(47, 16).c_str(), nullptr, 16);
		bool OldError = V[45] != '0', NewError;
		uint64_t New = uint64_t(MulResult(TwoMinus, Rounding, Half, J, K, NewError).Value);
		char Buf[17];
		snprintf(Buf, sizeof(Buf), "%016llX", (unsigned long long)New);
		Out << Line.substr(0, Start) << V.substr(0, 45) << (NewError ? '1' : '0') << V[46] << Buf << V.substr(63) << "\n";
		++Count;
		if (New != Old || NewError != OldError) ++Changed;
	}
	std::cout << aIn << ": " << Count << " vectors, " << Changed << " changed" << std::endl;
	return 0;
}

static int RcpRegen(const char *aIn, const char *aOut) {
	std::ifstream In(aIn);
	if (!In) { std::cerr << "Can't open " << aIn << std::endl; return 1; }
	std::ofstream Out(aOut);
	if (!Out) { std::cerr << "Can't open " << aOut << std::endl; return 1; }
	std::string Line;
	int Count = 0, Changed = 0;
	while (std::getline(In, Line)) {
		size_t Start = Line.find_first_not_of(" \t");
		if (Start == std::string::npos || Line.compare(Start, 2, "//") == 0) { Out << Line << "\n"; continue; }
		std::string V = Line.substr(Start);
		if (V.size() < 38) { std::cerr << aIn << ": short line: " << Line << std::endl; return 1; }
		uint64_t J = strtoull(V.substr(2, 16).c_str(), nullptr, 16);
		uint64_t Old = strtoull(V.substr(22, 16).c_str(), nullptr, 16);
		uint64_t New = uint64_t(ReciprocApprox(CFloat_t{CInt_t(J)}).Value);
		char Buf[17];
		snprintf(Buf, sizeof(Buf), "%016llX", (unsigned long long)New);
		Out << Line.substr(0, Start) << V.substr(0, 22) << Buf << V.substr(38) << "\n";
		++Count;
		if (New != Old) ++Changed;
	}
	std::cout << aIn << ": " << Count << " vectors, " << Changed << " changed" << std::endl;
	return 0;
}

static int AddRegen(const char *aIn, const char *aOut) {
	std::ifstream In(aIn);
	if (!In) { std::cerr << "Can't open " << aIn << std::endl; return 1; }
	std::ofstream Out(aOut);
	if (!Out) { std::cerr << "Can't open " << aOut << std::endl; return 1; }
	std::string Line;
	int Count = 0, Changed = 0;
	while (std::getline(In, Line)) {
		size_t Start = Line.find_first_not_of(" \t");
		if (Start == std::string::npos || Line.compare(Start, 2, "//") == 0) { Out << Line << "\n"; continue; }
		std::string V = Line.substr(Start);
		if (V.size() < 57) { std::cerr << aIn << ": short line: " << Line << std::endl; return 1; }
		uint64_t J = strtoull(V.substr(2, 16).c_str(), nullptr, 16);
		uint64_t K = strtoull(V.substr(19, 16).c_str(), nullptr, 16);
		uint64_t Old = strtoull(V.substr(41, 16).c_str(), nullptr, 16);
		bool OldError = V[39] != '0', NewError;
		uint64_t New = uint64_t(FloatAdd(CFloat_t{CInt_t(J)}, CFloat_t{CInt_t(K)}, NewError).Value);
		char Buf[17];
		snprintf(Buf, sizeof(Buf), "%016llX", (unsigned long long)New);
		Out << Line.substr(0, Start) << V.substr(0, 39) << (NewError ? '1' : '0') << V[40] << Buf << V.substr(57) << "\n";
		++Count;
		if (New != Old || NewError != OldError) ++Changed;
	}
	std::cout << aIn << ": " << Count << " vectors, " << Changed << " changed" << std::endl;
	return 0;
}

static int MulGen(int aCount, uint64_t aSeed, bool aTwoMinus) {
	std::mt19937_64 Rnd(aSeed);
	// Sign and coefficient random, coefficient bit 47 set, exponent in 036000-037777
	auto Normalized = [&]() {
		return (Rnd() & ((1ull << 63) | ((1ull << 48) - 1))) | (1ull << 47) | (uint64_t(036000 + Rnd() % 04000) << 48);
	};
	printf("// Normalized operands, mid-range exponents: full, rounded and half precision%s (fp_vectors mul-gen, seed %llu)\n", aTwoMinus ? ", 2 - J*K" : "", (unsigned long long)aSeed);
	for (int Mode = 0; Mode < 4; ++Mode) {
		for (int Idx = 0; Idx < aCount; ++Idx) {
			uint64_t J = Normalized(), K = Normalized();
			if (Mode == 3) {
				if (!aTwoMinus) break;
				K = uint64_t(ReciprocApprox(CFloat_t{CInt_t(J)}).Value);
			}
			bool TwoMinus = Mode == 3, Rounding = Mode == 1, Half = Mode == 2;
			bool RangeError;
			uint64_t R = uint64_t(MulResult(TwoMinus, Rounding, Half, J, K, RangeError).Value);
			printf("1_%d_%d_%d_%016llX_%016llX____%d_%016llX\n", TwoMinus, Rounding, Half, (unsigned long long)J, (unsigned long long)K, RangeError, (unsigned long long)R);
		}
	}
	return 0;
}

static int Usage() {
	std::cerr << "Usage: fp_vectors mul-regen <in> <out>" << std::endl;
	std::cerr << "       fp_vectors mul-gen [-count <n>] [-seed <s>] [-two-minus]" << std::endl;
	std::cerr << "       fp_vectors rcp-regen <in> <out>" << std::endl;
	std::cerr << "       fp_vectors add-regen <in> <out>" << std::endl;
	return 1;
}

int main(int argc, const char *argv[]) {
	if (argc < 2) return Usage();
	if (strcmp(argv[1], "mul-regen") == 0) {
		if (argc != 4) return Usage();
		return MulRegen(argv[2], argv[3]);
	}
	if (strcmp(argv[1], "add-regen") == 0) {
		if (argc != 4) return Usage();
		return AddRegen(argv[2], argv[3]);
	}
	if (strcmp(argv[1], "rcp-regen") == 0) {
		if (argc != 4) return Usage();
		return RcpRegen(argv[2], argv[3]);
	}
	if (strcmp(argv[1], "mul-gen") == 0) {
		int Count = 1000;
		uint64_t Seed = 2026;
		bool TwoMinus = false;
		for (int Idx = 2; Idx < argc; ++Idx) {
			if (strcmp(argv[Idx], "-count") == 0 && Idx + 1 < argc) Count = atoi(argv[++Idx]);
			else if (strcmp(argv[Idx], "-seed") == 0 && Idx + 1 < argc) Seed = strtoull(argv[++Idx], nullptr, 0);
			else if (strcmp(argv[Idx], "-two-minus") == 0) TwoMinus = true;
			else return Usage();
		}
		return MulGen(Count, Seed, TwoMinus);
	}
	return Usage();
}
