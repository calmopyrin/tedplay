#pragma once

#define _USE_MATH_DEFINES
#include <math.h>
// math.h may have come without M_PI before
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/*
	Takes the output of a sound chip, one value per step of its state (a
	tick), to the replay rate.
	- nearest: the latest tick
	- box: the average of the ticks over the output sample's period, the
	  ticks at its two ends counting with the part inside it
	- FIR: a halfband filter halves the tick rate, then a polyphase windowed
	  sinc filter goes to the replay rate. Its pass band is as wide as the
	  number of taps allows at the replay rate, 20 kHz at most; what aliases
	  lands above the pass band.
*/
enum {
	RESAMPLER_AUTO = 0,		// FIR with the taps the replay rate needs
	RESAMPLER_NEAREST,
	RESAMPLER_BOX,
	RESAMPLER_FIR32,
	RESAMPLER_FIR64,
	RESAMPLER_MODES
};

class Resampler {
public:
	enum { MAX_TAPS = 192, PHASES = 64, RING = 256, HB_TAPS = 19, HB_RING = 32 };

	Resampler() : mode(RESAMPLER_NEAREST), taps(0), coef(0) {
		reset();
	}
	~Resampler() {
		delete[] coef;
	}
	/*
		A Blackman windowed sinc filter of N taps has a transition band of
		about 5.5 / N times its input rate. Auto takes the taps that keep a
		20 kHz pass band (or 45% of the replay rate if that is lower) with
		the stop band where the first aliases would be.
	*/
	static unsigned int autoTaps(double tickRate, unsigned int outRate) {
		const double in = tickRate / 2;
		const double pass = outRate * 0.45 < 20000.0 ? outRate * 0.45 : 20000.0;
		double stop = outRate - pass;
		if (stop > in - pass)
			stop = in - pass;
		const double n = 5.5 * in / (stop - pass);
		unsigned int taps = ((unsigned int) n + 7) & ~7u;
		if (taps < 16)
			taps = 16;
		else if (taps > MAX_TAPS)
			taps = MAX_TAPS;
		return taps;
	}
	static unsigned int tapsOf(int mode, double tickRate, unsigned int outRate) {
		switch (mode) {
			case RESAMPLER_FIR32: return 32;
			case RESAMPLER_FIR64: return 64;
			case RESAMPLER_AUTO: return autoTaps(tickRate, outRate);
			default: return 0;
		}
	}
	// minTaps raises the number of taps of the auto mode
	void setup(double tickRate, unsigned int outRate, int newMode, unsigned int minTaps = 0) {
		mode = newMode;
		unsigned int n = tapsOf(mode, tickRate, outRate);
		if (mode == RESAMPLER_AUTO && n < minTaps) {
			n = (minTaps + 7) & ~7u;
			if (n > MAX_TAPS)
				n = MAX_TAPS;
		}
		if (n != taps) {
			delete[] coef;
			coef = n ? new float[(PHASES + 1) * n] : 0;
			taps = n;
		}
		if (taps)
			design(tickRate / 2, outRate);
		boxScale = (float) (outRate / tickRate);
		reset();
	}
	void reset() {
		for (int i = 0; i < 2 * HB_RING; i++)
			hbRing[i] = 0;
		for (int i = 0; i < 2 * RING; i++)
			ring[i] = 0;
		hbPos = ringPos = parity = 0;
		last1 = 0;
		boxSum = boxCarry = 0;
	}
	// one tick
	inline void push(float v) {
		last1 = v;
		boxSum += v;
		if (!taps)
			return;
		hbRing[hbPos] = hbRing[hbPos + HB_RING] = v;
		hbPos = (hbPos + 1) & (HB_RING - 1);
		if (++parity < 2)
			return;
		parity = 0;
		// the halfband filter: every second coefficient is zero but the middle one
		const float *x = hbRing + hbPos + HB_RING - HB_TAPS;
		const int c = HB_TAPS / 2;
		float y = 0.5f * x[c];
		for (int k = 1; k <= c; k += 2)
			y += hb[k] * (x[c - k] + x[c + k]);
		ring[ringPos] = ring[ringPos + RING] = y;
		ringPos = (ringPos + 1) & (RING - 1);
	}
	// the output sample 'frac' (0.32 fixed point) of a tick after the latest one
	inline float output(unsigned int frac) {
		if (mode == RESAMPLER_NEAREST)
			return last1;
		if (mode == RESAMPLER_BOX) {
			// the rest of the tick the previous output fell into, the ticks since, the part of the latest one
			const float rest = (1.0f - (float) (frac * (1.0 / 4294967296.0))) * last1;
			const float sum = boxCarry + boxSum - rest;
			boxCarry = rest;
			boxSum = 0;
			return sum * boxScale;
		}
		// the position after the latest halfband output, in its samples
		const unsigned int phase = (unsigned int) ((((unsigned long long) parity << 32) | frac) >> 1);
		const unsigned int p = phase >> (32 - PHASE_BITS);
		const float f = (float) ((phase & ((1u << (32 - PHASE_BITS)) - 1)) * (1.0 / (1u << (32 - PHASE_BITS))));
		const float *c0 = coef + p * taps;
		const float *c1 = c0 + taps;
		const float *x = ring + ringPos + RING - taps;
		// independent sums let the multiplications overlap
		float a0 = 0, a1 = 0, a2 = 0, a3 = 0, b0 = 0, b1 = 0, b2 = 0, b3 = 0;
		for (unsigned int i = 0; i < taps; i += 4) {
			a0 += c0[i] * x[i]; a1 += c0[i + 1] * x[i + 1]; a2 += c0[i + 2] * x[i + 2]; a3 += c0[i + 3] * x[i + 3];
			b0 += c1[i] * x[i]; b1 += c1[i + 1] * x[i + 1]; b2 += c1[i + 2] * x[i + 2]; b3 += c1[i + 3] * x[i + 3];
		}
		const float a = (a0 + a1) + (a2 + a3), b = (b0 + b1) + (b2 + b3);
		// between the two neighbouring phases of the filter
		return a + (b - a) * f;
	}
	int getMode() const { return mode; }
	unsigned int getTaps() const { return taps; }

private:
	enum { PHASE_BITS = 6 };	// 1 << PHASE_BITS == PHASES
	static double blackman(double x, double n) {
		return 0.42 + 0.5 * cos(2 * M_PI * x / n) + 0.08 * cos(4 * M_PI * x / n);
	}
	static double sinc(double x) {
		return x == 0 ? 1.0 : sin(M_PI * x) / (M_PI * x);
	}
	void design(double in, unsigned int outRate) {
		// the halfband filter at the tick rate
		for (int k = 0; k <= HB_TAPS / 2; k++)
			hb[k] = (float) (0.5 * sinc(k * 0.5) * blackman(k, HB_TAPS + 1));
		double hbSum = hb[0];
		for (int k = 1; k <= HB_TAPS / 2; k++)
			hbSum += 2 * hb[k];
		for (int k = 0; k <= HB_TAPS / 2; k++)
			hb[k] = (float) (hb[k] / hbSum);
		// the cut off: middle of the transition band, below both Nyquist rates
		const double width = 5.5 * in / taps;
		double fc = 20000.0 + width / 2;
		if (fc > outRate / 2.0)
			fc = outRate / 2.0;
		if (fc > in / 2)
			fc = in / 2;
		const double fcn = fc / in;
		// row p is for an output p / PHASES of a sample after the latest input; the taps run from the oldest input
		for (unsigned int p = 0; p <= PHASES; p++) {
			float *row = coef + p * taps;
			double sum = 0;
			for (unsigned int j = 0; j < taps; j++) {
				const double x = double(taps - 1 - j) + double(p) / PHASES - taps / 2.0;
				const double v = 2 * fcn * sinc(2 * fcn * x) * blackman(x, taps);
				row[j] = (float) v;
				sum += v;
			}
			for (unsigned int j = 0; j < taps; j++)
				row[j] = (float) (row[j] / sum);
		}
	}
	int mode;
	unsigned int taps;
	float *coef;
	float hb[HB_TAPS / 2 + 1];
	float hbRing[2 * HB_RING];
	float ring[2 * RING];
	unsigned int hbPos, ringPos, parity;
	float last1;
	// box average: the sum of the ticks since the previous output and the part of its tick after it
	float boxSum, boxCarry, boxScale;
};
