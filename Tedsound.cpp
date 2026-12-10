#include "Audio.h"
#include "Tedmem.h"
#include "Resampler.h"
#include <math.h>
#ifdef _DEBUG
#include <cstdio>
#endif

#define PRECISION 0
#define OSCRELOADVAL (0x400 << PRECISION)
// 2 dB per volume step, 8 is the default level
#define TED_LEVEL 200
#define AMP(X) ((unsigned int)(384.0 * pow(10.0, (double(X) - 8.0) / 10.0)))

unsigned int		   TED::masterVolume;
static int             Volume;
static int             Snd1Status;
static int             Snd2Status;
static int             DAStatus;
static unsigned short  Freq1;
static unsigned short  Freq2;
static unsigned int    FlipFlop;
static int             dcOutput[2];
static int             oscCount[2];
static int             OscReload[2];
static unsigned int    ctrlReg;
static unsigned int    noiseOn;
static unsigned int    noiseState;
static unsigned char   noiseCounter;
static int			   volumeTable[128];

// a channel set to $3FE goes high after this many ticks
#define OSCTRANSIENTRELOAD 180000

static unsigned int shiftReg(unsigned char &imf)
{
	unsigned char temp = imf >> 1;
	temp ^= (imf >> 4);
	temp ^= (imf >> 5);
	temp ^= (imf >> 7);
	imf <<= 1;
	imf |= (temp & 1);
	return imf;
}

// one step of the counters, 8 TED cycles
static inline void stepCounters()
{
	if (ctrlReg & 0x80) {
		// the counters stand, a channel set to $3FE goes high after a while
		for (int ch = 0; ch < 2; ch++) {
			const unsigned int bit = 0x10 << ch;
			if (dcOutput[ch] && dcOutput[ch] < OSCTRANSIENTRELOAD) {
				dcOutput[ch]++;
				FlipFlop &= ~bit;
			} else
				FlipFlop |= bit;
		}
		noiseCounter = (noiseCounter << 4) | 0x0F;
		return;
	}
	// Oscillator 1
	if (dcOutput[0]) {
		if (dcOutput[0] < OSCTRANSIENTRELOAD)
			dcOutput[0]++;
		else
			FlipFlop |= 0x10;
	} else if (++oscCount[0] == OSCRELOADVAL) {
		oscCount[0] = OscReload[0];
		FlipFlop ^= 0x10;
	}
	// Oscillator 2, it also clocks the noise generator
	if (dcOutput[1]) {
		if (dcOutput[1] < OSCTRANSIENTRELOAD)
			dcOutput[1]++;
		else
			FlipFlop |= (0x20 | (noiseOn << 1));
	} else if (++oscCount[1] == OSCRELOADVAL) {
		oscCount[1] = OscReload[1];
		noiseState = (shiftReg(noiseCounter) & 1) << 5;
		FlipFlop ^= 0x20;
	}
}

inline void TED::setFreq(unsigned int channel, int freq)
{
	if (freq == 0x3FE) {
		if (!dcOutput[channel])
			dcOutput[channel] = 1;
	} else {
		dcOutput[channel] = 0;
		FlipFlop &= ~0x40;
	}
	OscReload[channel] = ((freq + 1)&0x3FF) << PRECISION;
}

void TED::oscillatorReset()
{
	FlipFlop = 0;
	dcOutput[0] = dcOutput[1] = 0;
	oscCount[0] = OscReload[0];
	oscCount[1] = OscReload[1];
	noiseCounter = 0xFF;
	noiseOn = noiseState = 0;
	ctrlReg = 0;
	Freq1 = Freq2 = 0;
	DAStatus = Snd1Status = Snd2Status = 0;
}

// call only once!
void TED::oscillatorInit()
{
	unsigned int i;

	oscillatorReset();

	for (i = 0; i < 64; i++) {
		int chdbl = (i & 0x30) == 0x30;
		int vol = ((i & 0x0F) < 9 ? (i & 0x0F) : 8);
		int base = 586 + (vol - 1) * 1024;
		int nonl = ((chdbl && vol > 1) ? vol * vol * 54 - 173 * vol + 162 : 0);
		volumeTable[i] = (vol && i & 0x30) ?
			base + chdbl * (base + (nonl * 35 + 50) / 100) : 0;
	}
	// with the noise bit set the noise takes the place of the second channel
	for (; i < 128; i++) {
		int j = i & 0x3F;
		if ((j & 0x30) == 0x30)
			j &= ~0x20;
		volumeTable[i] = volumeTable[j];
	}

	// set player specific parameters
	waveForm[0] = waveForm[1] = 1;
	masterVolume = AMP(8);
	setplaybackSpeed(3);
	enableChannel(0, true);
	enableChannel(1, true);
	enableChannel(2, true);
}

void TED::writeSoundReg(unsigned int reg, unsigned char value)
{
#if defined(_DEBUG) && 0
	static FILE *f = std::fopen("freqlog.txt", "a");
	if (f)
		std::fprintf(f, "%04X <- %02X in cycle %llu", 0xff0e + reg, value, CycleCounter);
	fprintf(f, "\n");
#endif

	switch (reg) {
		case 0:
			Freq1 = (Freq1 & 0x300) | value;
			setFreq(0, Freq1);
			break;
		case 1:
			Freq2 = (Freq2 & 0x300) | value;
			setFreq(1, Freq2);
			break;
		case 2:
			Freq2 = (Freq2 & 0xFF) | (value << 8);
			setFreq(1, Freq2);
			break;
		case 3:
			ctrlReg = value;
			if ((DAStatus = value & 0x80)) {
				oscCount[0] = OscReload[0];
				oscCount[1] = OscReload[1];
				if (!dcOutput[0]) FlipFlop |= 0x10;
				if (!dcOutput[1]) FlipFlop |= 0x20;
				noiseCounter = 0xFF;
			}
			noiseOn = (value ^ 0x20) & ((value & 0x40) >> 1);
			Volume = value & 0x0F;
			if (Volume > 8) Volume = 8;
			Volume = (Volume << 9);
			Snd1Status = value & 0x10;
			Snd2Status = value & 0x20;
			break;
		case 4:
			Freq1 = (Freq1 & 0xFF) | (value << 8);
			setFreq(0, Freq1);
			break;
	}
}

void TED::storeToBuffer(short *buffer, unsigned int count)
{
	static double			lp_accu = 0;
	static double			hp_accu = 0;

	// the high pass runs at the TED sound clock, its cutoff does not depend on the replay rate
	const double hpCutoff = 20.0;	// Hz
	const double hpc = 2.0 * 3.14159265358979323846 * hpCutoff / double(TED_SOUND_CLOCK);
	
	// TODO: a proper windowed lowpass FIR filter
#if 0
	const double lpc = 1.0 - exp( - double(sampleRate) / 2.0 / double(TED_SOUND_CLOCK));
	do {
		double accu = (double) *buffer;
		// apply low pass filter -> lp_accu = lpc*accu + (1-lpc)*lp_accu
		lp_accu += lpc * (accu - lp_accu);
		accu = lp_accu - hp_accu;
		// update hp filter pole
		hp_accu +=  hpc * accu;
		// fill the buffer
		*buffer++ = ((short)accu);
	} while(--count);
#else
	do {
		double accu = (double) *buffer;
		accu = accu - hp_accu;
		// update hp filter pole
		hp_accu +=  hpc * accu;
		// fill the buffer
		*buffer++ = (short)accu;
	} while(--count);
#endif
}

inline unsigned int TED::waveSquare(unsigned int channel)
{
	return Volume;
}

inline unsigned int TED::waveSawTooth(unsigned int channel)
{
	unsigned int mod;

#if 0
	int msb = OSCRELOADVAL + 1 - OscReload[channel];
	int diff = 2 * msb - int(FlipFlop[channel]) * msb - int(oscCount[channel]) + int(OscReload[channel]);
	//if (diff < 0) diff = 0;
	//if (oscCount[channel] >= 0x3fa) diff = 0;
	mod = (Volume * diff) / (2 * msb);
#else
	int diff = int(oscCount[channel]) - int(OscReload[channel]);
	if (diff < 0) diff = 0;
	mod = (Volume * diff) / (OSCRELOADVAL + 1 - OscReload[channel]);
#endif
	return mod;
}

inline unsigned int TED::waveTriangle(unsigned int channel)
{
	unsigned int mod;
	int msb;

#if 0
	msb = OSCRELOADVAL + 1 - OscReload[channel];
	int diff = FlipFlop[channel] ? int(oscCount[channel]) - int(OscReload[channel]) 
		: int(OSCRELOADVAL) - int(oscCount[channel]);
	//if (diff < 0) diff = 0;
	//if (oscCount[channel] >= 0x3fa) diff = 0;
	mod = (3 * Volume * diff / msb / 2);
#else
	/*
		msb = (OscReload[channel] + OSCRELOADVAL) / 2;
	int diff = oscCount[channel] < msb ? oscCount[channel] - OscReload[channel] : OSCRELOADVAL - oscCount[channel];
	mod = (2 * diff * Volume / (OSCRELOADVAL - OscReload[channel] + 1));
	if (mod > Volume) mod = Volume;
	*/
	msb = (OscReload[channel] + OSCRELOADVAL) / 2;
	mod = oscCount[channel] < msb ? oscCount[channel] : (oscCount[channel] - msb);
	mod = (mod * Volume / msb);
#endif
	return mod;
}

inline unsigned int TED::getWaveSample(unsigned int channel, unsigned int wave)
{
	unsigned int sm;

	switch (wave) {
		default:
		case 1: // square
			return waveSquare(channel);
		case 2: // sawtooth
			return waveSawTooth(channel);
		case 4: // triangle
			return waveTriangle(channel);

		// combined waveforms á la SID
		case 3: // square + sawtooth
			sm = waveSawTooth(channel) + waveSquare(channel);
			return sm /= 2;
		case 5: // square + triangle
			sm = waveTriangle(channel) + waveSquare(channel);
			return sm /= 2;
		case 6: // sawtooth + triangle
			sm = waveTriangle(channel) + waveSawTooth(channel);
			return sm /= 2;
		case 7: // square + sawtooth + triangle
			sm = waveTriangle(channel) + waveSawTooth(channel) + waveSquare(channel);
			return sm /= 3;
	}
}

void TED::renderSound(unsigned int nrsamples, short *buffer)
{
	// the level of the TED relative to the SID card, in percent
	const unsigned int tedVolume = masterVolume * TED_LEVEL / 100;
	// the channel select bits and the noise level the enabled channels let through
	const unsigned int chMask = (channelMask[0] & 0x10) | (channelMask[1] & 0x20) | (channelMask[2] & 0x40);
	const bool squares = waveForm[0] == 1 && waveForm[1] == 1;
	unsigned int result;

	for (;nrsamples--;) {
		stepCounters();
		if (DAStatus) {
			// digi
			*buffer++ = short((volumeTable[ctrlReg & 0x3F] & channelMask[2]) * tedVolume / 1000);
		} else if (squares) {
			const unsigned int bits = (ctrlReg & FlipFlop & chMask) | (noiseOn & noiseState & channelMask[2]);
			*buffer++ = short(volumeTable[(ctrlReg & 0x0F) | bits] * tedVolume / 1000);
		} else {
			int s1on = (Snd1Status && (FlipFlop & 0x10));
			int s2on = (Snd2Status && (FlipFlop & 0x20));
			int non = (noiseOn & noiseState) != 0;
			result = s1on ? (getWaveSample(0, waveForm[0]) & channelMask[0]) : 0;
			if (s2on) {
				result += getWaveSample(1, waveForm[1]) & channelMask[1];
			} else if (non) {
				result += volumeTable[0x20 | (Volume >> 9)] & channelMask[2];
			}
			if ((s2on || non) && s1on && Volume) {
				unsigned int vol = Volume >> 9;
				result = (result * volumeTable[0x30 | vol]) / (volumeTable[0x10 | vol] * 2);
			}

			*buffer++ = result * tedVolume / 1000;
		}
	}
}

void TED::setMasterVolume(unsigned int shift)
{
	if (!shift)
		masterVolume = 0;
	else
		masterVolume = AMP(shift);
}

void TED::selectWaveForm(unsigned int channel, unsigned int wave)
{
	waveForm[channel] = wave;
}

void TED::setplaybackSpeed(unsigned int speed)
{
	unsigned int speeds[] = { 16, 8, 4, 3, 2 };
	playbackSpeed = speeds[(speed - 1) % sizeof(speeds)];
}

unsigned int TED::getTimeSinceLastReset()
{
	ClockCycle elapsedCycles = CycleCounter - lastResetCycle;
	unsigned int secondsPlayed = (unsigned int)(double(elapsedCycles) / double(TED_SOUND_CLOCK * 4) + 0.5);
	return secondsPlayed;
}

void TED::setSampleRate(unsigned int value)
{
	initFilter(value, filterOrder);
}

void TED::setFilterOrder(unsigned int value)
{
	initFilter(sampleRate, value);
}

void TED::initFilter(unsigned int sampleRate_, unsigned int filterOrder_)
{
	// the resampling to the replay rate is done in Audio::audioCallback, filterOrder is the minimum number of taps
	if (!resampler)
		resampler = new Resampler();
	resampler->setup(TED_SOUND_CLOCK, sampleRate_, RESAMPLER_AUTO, filterOrder_);
	filterOrder = filterOrder_;
	sampleRate = sampleRate_;
}
