#pragma once

// A random number generator that gives exactly the numbers of CPython's random.Random (3.x):
// MT19937 seeded from an integer the way CPython does it, and random(), getrandbits(),
// randrange(), randint(), choice() and choices() with weights, each consuming the generator the
// same way CPython's implementation does. So a C++ port of a Python model can be compared with
// it cycle for cycle, random decisions included (ddr_model.h uses it for its fuzz modes).

#include <cstdint>
#include <stdexcept>
#include <vector>

class PyRandom_c {
public:
	explicit PyRandom_c(uint64_t aSeed = 0) { Seed(aSeed); }

	// random.seed(n) for a non-negative integer n: init_by_array with the 32-bit words of n,
	// least significant first (a single 0 word for n == 0)
	void Seed(uint64_t aSeed) {
		uint32_t Key[2] = { uint32_t(aSeed), uint32_t(aSeed >> 32) };
		InitByArray(Key, (aSeed >> 32) != 0 ? 2 : 1);
	}

	uint32_t GenRand32() {
		static const uint32_t Mag01[2] = { 0x0u, 0x9908b0dfu };
		uint32_t y;
		if (mIdx >= N) {
			int kk;
			for (kk = 0; kk < N - M; ++kk) {
				y = (mMt[kk] & 0x80000000u) | (mMt[kk + 1] & 0x7fffffffu);
				mMt[kk] = mMt[kk + M] ^ (y >> 1) ^ Mag01[y & 0x1u];
			}
			for (; kk < N - 1; ++kk) {
				y = (mMt[kk] & 0x80000000u) | (mMt[kk + 1] & 0x7fffffffu);
				mMt[kk] = mMt[kk + (M - N)] ^ (y >> 1) ^ Mag01[y & 0x1u];
			}
			y = (mMt[N - 1] & 0x80000000u) | (mMt[0] & 0x7fffffffu);
			mMt[N - 1] = mMt[M - 1] ^ (y >> 1) ^ Mag01[y & 0x1u];
			mIdx = 0;
		}
		y = mMt[mIdx++];
		y ^= (y >> 11);
		y ^= (y << 7) & 0x9d2c5680u;
		y ^= (y << 15) & 0xefc60000u;
		y ^= (y >> 18);
		return y;
	}

	// random.random(): 53 bits from two draws
	double Random() {
		uint32_t a = GenRand32() >> 5, b = GenRand32() >> 6;
		return (a * 67108864.0 + b) * (1.0 / 9007199254740992.0);
	}

	// random.getrandbits(k), for 1 <= k <= 64: 32-bit words least significant first, the last
	// one shifted down to the bits that remain
	uint64_t GetRandBits(unsigned aBits) {
		if (aBits == 0 || aBits > 64) throw std::invalid_argument("PyRandom_c::GetRandBits: 1 to 64 bits");
		if (aBits <= 32) return GenRand32() >> (32 - aBits);
		uint64_t Lo = GenRand32();
		uint64_t Hi = GenRand32() >> (64 - aBits);
		return Lo | (Hi << 32);
	}

	// random._randbelow(n): getrandbits(n.bit_length()) until it's below n
	uint64_t RandBelow(uint64_t aN) {
		if (aN == 0) throw std::invalid_argument("PyRandom_c::RandBelow: empty range");
		unsigned Bits = 0;
		for (uint64_t v = aN; v != 0; v >>= 1) ++Bits;
		uint64_t r = GetRandBits(Bits);
		while (r >= aN) r = GetRandBits(Bits);
		return r;
	}

	// random.randrange(n) and random.randint(a, b) (both ends included)
	uint64_t RandRange(uint64_t aN) { return RandBelow(aN); }
	int64_t RandInt(int64_t aLow, int64_t aHigh) {
		if (aHigh < aLow) throw std::invalid_argument("PyRandom_c::RandInt: empty range");
		return aLow + int64_t(RandBelow(uint64_t(aHigh - aLow) + 1));
	}

	// random.choice(seq)
	template <typename T> const T &Choice(const std::vector<T> &aSeq) {
		if (aSeq.empty()) throw std::invalid_argument("PyRandom_c::Choice: empty sequence");
		return aSeq[size_t(RandBelow(aSeq.size()))];
	}

	// random.choices(population, weights)[0], as an index into the population: bisect_right of
	// random() * total into the running sums of the weights, limited to the last index
	size_t ChoiceIndex(const std::vector<double> &aWeights) {
		if (aWeights.empty()) throw std::invalid_argument("PyRandom_c::ChoiceIndex: no weights");
		std::vector<double> Cum;
		double Sum = 0;
		for (double w : aWeights) { Sum += w; Cum.push_back(Sum); }
		double x = Random() * Cum.back();
		size_t Lo = 0, Hi = Cum.size() - 1;
		while (Lo < Hi) {
			size_t Mid = (Lo + Hi) / 2;
			if (x < Cum[Mid]) Hi = Mid; else Lo = Mid + 1;
		}
		return Lo;
	}

private:
	static const int N = 624;
	static const int M = 397;
	uint32_t mMt[N];
	int mIdx = N + 1;

	void InitGenRand(uint32_t aSeed) {
		mMt[0] = aSeed;
		for (int i = 1; i < N; ++i) mMt[i] = 1812433253u * (mMt[i - 1] ^ (mMt[i - 1] >> 30)) + uint32_t(i);
		mIdx = N;
	}

	void InitByArray(const uint32_t *aKey, int aLen) {
		InitGenRand(19650218u);
		int i = 1, j = 0;
		for (int k = (N > aLen ? N : aLen); k; --k) {
			mMt[i] = (mMt[i] ^ ((mMt[i - 1] ^ (mMt[i - 1] >> 30)) * 1664525u)) + aKey[j] + uint32_t(j);
			++i; ++j;
			if (i >= N) { mMt[0] = mMt[N - 1]; i = 1; }
			if (j >= aLen) j = 0;
		}
		for (int k = N - 1; k; --k) {
			mMt[i] = (mMt[i] ^ ((mMt[i - 1] ^ (mMt[i - 1] >> 30)) * 1566083941u)) - uint32_t(i);
			++i;
			if (i >= N) { mMt[0] = mMt[N - 1]; i = 1; }
		}
		mMt[0] = 0x80000000u;
	}
};
