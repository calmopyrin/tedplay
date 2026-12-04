//  Issues:
//  - Filter cutoff frequencies not 100% accurate
//  - Combined waveforms of the 6581 incorrect (SID card used 8580 anyway)
//  - filter distortion not emulated
//  - no joystick or paddle support
//  - probably many more

#include <math.h>
#include <memory.h>
#include "Sid.h"
#include "Tedmem.h"

#define DIGIBLASTER_MULT 14

#ifndef M_PI
#define M_PI 3.1415926535897932384626433832795
#endif

// Hack to store master volume
unsigned int SIDsound::masterVolume = 0;
unsigned int SIDsound::combinedWaveFormMask;
unsigned int SIDsound::combinedGainShift[4];
unsigned int SIDsound::combinedOutMask[4];

//
//	Random number generator for noise waveform
//

// Test a bit. Returns 1 if bit is set.
inline static long bit(long val, unsigned int bitnr)
{
	return (val >> bitnr) & 1;
}

inline void SIDsound::SIDVoice::updateShiftReg()
{
	unsigned int bit22 = bit(shiftReg,22);
	unsigned int bit17 = bit(shiftReg,17);

	// store state for output
	waveNoiseOut = waveNoise(shiftReg);
	// Shift left by 1 bit and mask
	shiftReg = ((shiftReg) << 1) & 0x7fffff;
	// Feed taps to bit 0
	shiftReg |= (bit22 ^ bit17);
}

inline int SIDsound::waveNoise(unsigned int shiftReg)
{
	// Pick out bits to make output value, left shift by 4
	return
#if 1
		// https://sourceforge.net/p/sidplay-residfp/wiki/SID%20internals%20-%20Noise%20Generator
		// https://barandis.github.io/nim64/api/nim64/chips/ic6581/waveform.html
		(bit(shiftReg, 20) << 11) |
		(bit(shiftReg, 18) << 10) |
		(bit(shiftReg, 14) << 9) |
		(bit(shiftReg, 11) << 8) |
		(bit(shiftReg, 9) << 7) |
		(bit(shiftReg, 5) << 6) |
		(bit(shiftReg, 2) << 5) |
		(bit(shiftReg, 0) << 4);
#else
		(bit(shiftReg, 22) << 11) |
		(bit(shiftReg, 20) << 10) |
		(bit(shiftReg, 16) << 9) |
		(bit(shiftReg, 13) << 8) |
		(bit(shiftReg, 11) << 7) |
		(bit(shiftReg, 7) << 6) |
		(bit(shiftReg, 4) << 5) |
		(bit(shiftReg, 2) << 4);
#endif
};

// The combined waveforms of the 8580 are loud. On the 6581 triangle + sawtooth is weak,
// sawtooth + pulse and all three are silent, only triangle + pulse is about as loud as the
// single waveforms. The order is the one of the COMBINED_ enum.
void SIDsound::setCombinedWaves(bool is8580)
{
	static const unsigned int gain8580[4] = { 1, 2, 2, 1 };
	static const unsigned int gain6581[4] = { 31, 31, 31, 31 };	// no gain
	static const unsigned int mask8580[4] = { 0xFFF, 0xFFF, 0xFFF, 0xFFF };
	static const unsigned int mask6581[4] = { 0x2F0, 0xFFF, 0x000, 0x000 };
	for (int i = 0; i < 4; i++) {
		combinedGainShift[i] = is8580 ? gain8580[i] : gain6581[i];
		combinedOutMask[i] = is8580 ? mask8580[i] : mask6581[i];
	}
}

void SIDsound::setModel(unsigned int model)
{
	int i;

	switch (model) {
		case SID8580DB:
			//enableDigiBlaster_ = true;
		case SID8580:
			for ( i=0; i<2048; i++) {
				cutOffFreq[i] = 12500.0 * (i + 1) / 2048.0; // linear, 0 - 12.5 kHz
			}
			dcWave = 0x000;
			dcMixer = 0;
			dcVoice = 0;
			combinedWaveFormMask = 0xFF;
			setCombinedWaves(true);
			break;

		case SID6581: // R4 actually
			for (i=0; i<2048; i++)
				cutOffFreq[i] = 240.0 + 11060.0 * (1.0 + tanh(((double)i - 1214.0) / 323.0)) / 2.0;
			dcWave = 0x380;
			dcMixer = -0xFFF*0xFF/18 >> 7;
			dcVoice = 0x800*0xFF;
			combinedWaveFormMask = 0x3F;
			setCombinedWaves(false);
			break;

		case SID6581R1: // 6581 R1
			// exponential rise up to FC = 0x3FF, then a step down at FC = 0x400 and a saturating rise
			for (i=0; i<1024; i++)
				cutOffFreq[i] = 198.6 + 11.29 * exp((double)i / 162.4);
			for (; i<2048; i++) {
				double x = ((double)i - 1024.0) / 1023.0;
				cutOffFreq[i] = 4600.0 + 13400.0 * x * (2.0 - x);
			}
			dcWave = 0x380;
			dcMixer = -0xFFF*0xFF/18 >> 7;
			dcVoice = 0x800*0xFF;
			combinedWaveFormMask = 0x3F;
			setCombinedWaves(false);
			break;
	}
	setFilterCutoff();
	model_ = model;
}

// Static data members
const unsigned int SIDsound::RateCountPeriod[16] = {
	0x7F00,0x0006,0x003C,0x0330,0x20C0,0x6755,0x3800,0x500E,
	0x1212,0x0222,0x1848,0x59B8,0x3840,0x77E2,0x7625,0x0A93
};

void SIDsound::calcEnvelopeTable()
{
	// number of SID clocks per sample
	sidCyclesPerSampleInt = (unsigned int) ((double) sidBaseFreq / (double) sampleRate);
	clockDeltaFraction = sidBaseFreq - sidCyclesPerSampleInt * sampleRate;
	clockDeltaRemainder = 0;
}

void SIDsound::setFrequency(unsigned int sid_frequency)
{
	switch (sid_frequency) {
		case 0:
			sidBaseFreq = TED_SOUND_CLOCK * 4; // 312 * 114 * 50 / 2;
			break;
		default:
			sidBaseFreq = SOUND_FREQ_PAL_C64;
			break;
	}
	calcEnvelopeTable();
}

void SIDsound::setSampleRate(unsigned int sampleRate_)
{
	sampleRate = sampleRate_;
	calcEnvelopeTable();
}

SIDsound::SIDsound(unsigned int model, unsigned int chnlDisableMask) : enableDigiBlaster(false), sampleRate(TED_SOUND_CLOCK)
{
	unsigned int i;

	// Link voices together
	for (i=0; i<3; i++) {
		voice[i].index = i;
		voice[i].modulatedBy = &voice[(i+2)%3]; // previous voice
		voice[i].modulatesThis = &voice[(i+1)%3]; // next voice
		voice[i].disabled = !!((chnlDisableMask >> i) & 1);
	}

	filterCutoff = 0;
	setModel(model);
	setFrequency(0);
	reset();
}

void SIDsound::reset(void)
{
	volume = masterVolume;

	lastByteWritten = 0;

	for (int v=0; v<3; v++) {
		voice[v].wave = WAVE_NONE;
		voice[v].egState = voice[v].envNextState = EG_RELEASE;
		voice[v].accu = 0;
		voice[v].freq = voice[v].pw = 0;
		voice[v].envCurrLevel = voice[v].envSustainLevel = 0;
		voice[v].gate = voice[v].ring = voice[v].test = 0;
		voice[v].filter = voice[v].sync = 0;
		voice[v].muted = 0;
		// Initial value of internal shift register
		voice[v].shiftReg = 0x7FFFFC;
		voice[v].envExpCounter = 0;
		voice[v].envAttackAdd = voice[v].envDecaySub = voice[v].envReleaseSub = 0;
		voice[v].waveNoiseOut = 0;
		voice[v].lastWaveFormOutput = 0;
		voice[v].envCounterCompare = 0;
		voice[v].envExpPeriod = 1;
		voice[v].envRead = 0;
		voice[v].envCounterEnabled = voice[v].envStatePipeline = voice[v].envEnvelopePipeline = 0;
		voice[v].envExponentialPipeline = voice[v].envResetLfsr = 0;
		voice[v].envCounter = 0x7fff;
	}

	filterType = FILTER_NONE;
	filterCutoff = filterResonance = 0;

	Vhp = Vbp = Vlp = 0;
	setFilterCutoff();
	setResonance();

	dcDigiBlaster = 0;
	clockDeltaRemainder = 0;
}

inline int SIDsound::getWaveSample(SIDVoice &v)
{
	switch (v.wave) {
		case WAVE_TRI:
			return waveTriangle(v);
		case WAVE_SAW:
			return waveSaw(v);
		case WAVE_PULSE:
			return wavePulse(v);
		case WAVE_TRISAW:
			return waveTriSaw(v);
		case WAVE_TRIPULSE:
			return waveTriPulse(v);
		case WAVE_SAWPULSE:
			return waveSawPulse(v);
		case WAVE_TRISAWPULSE:
			return waveTriSawPulse(v);
		case WAVE_NOISE:
			return v.waveNoiseOut;
		case WAVE_NONE:
			if (v.lastWaveFormOutput)
				v.lastWaveFormOutput >>= 1;
			return v.lastWaveFormOutput;
		default:
			return 0x000;
	}
}

unsigned char SIDsound::read(unsigned int adr)
{
	switch(adr) {
		case 0x19:
		case 0x1A:
			// POTX/POTY paddle AD converters (unemulated)
			lastByteWritten = 0;
			return 0xFF;

		// Voice 3 (only) oscillator readout
		case 0x1B:
			lastByteWritten = 0;
			{
				unsigned int bits = (voice[2].wave >> 4) & 0xF;
				// check if power of 2, i.e. no combined waveform
				unsigned char mask = !(bits & (bits - 1)) ? 0xFF : combinedWaveFormMask;
				return (unsigned char)(voice[2].lastWaveFormOutput >> 4) & (mask);
			}

		// Voice 3 EG readout
		case 0x1C:
			return voice[2].envRead;

		case 0x1E: // Digiblaster DAC readout
			if (enableDigiBlaster && model_ == SID8580)
			{
				return (unsigned char) (dcDigiBlaster >> DIGIBLASTER_MULT);
			}
			return lastByteWritten;

		default:
			// Write-only registers return the last value written
			return lastByteWritten;
	}
}

void SIDsound::write(unsigned int adr, unsigned char value)
{
	lastByteWritten = value;

	SIDVoice &v = voice[adr < 21 ? adr / 7 : 0];	// voice number, only used for the voice registers
	switch (adr) {
		case 0:
		case 7:
		case 14:
			v.freq = (unsigned short)((v.freq & 0xff00) | value);
			break;

		case 1:
		case 8:
		case 15:
			v.freq = (unsigned short)((v.freq & 0xff) | (value << 8));
			break;

		case 2:
		case 9:
		case 16:
			v.pw = (v.pw & 0xf00000) | (value << 12);
			break;

		case 3:
		case 10:
		case 17:
			v.pw = (v.pw & 0x0ff000) | ((value & 0xf) << 20);
			break;

		case 4:
		case 11:
		case 18:
			if ((value ^ v.gate) & 1) {
				v.gate = value & 1;
				v.envGate(v.gate != 0);
			}
			v.sync = value & 2;
			v.ring = value & 4;
			if ((value & 8)/* && !v.test*/) {
				v.accu = 0;
				v.shiftReg = 0x7fffff;
				v.waveNoiseOut = waveNoise(v.shiftReg);
				v.test = 0xFFF;
			}
			else if (!(value & 8)) {
				v.test = 0x000;
			}
			if ((value >> 4) > 8) {
				v.shiftReg &= 0x7fffff ^ (1 << 22) ^ (1 << 20) ^ (1 << 16) ^ (1 << 13) ^ (1 << 11) ^ (1 << 7) ^ (1 << 4) ^ (1 << 2);
				v.waveNoiseOut = waveNoise(v.shiftReg);
			} else if (!(value >> 4)) {
				// Latch wave output if waveform 0 is selected
				v.lastWaveFormOutput = getWaveSample(v);
			}
			v.wave = (value >> 4) & 0x0F;
			break;

		case 5:
		case 12:
		case 19:
			v.envAttackAdd = value >> 4;
			v.envDecaySub = value & 0x0F;
			if (v.egState == EG_ATTACK)
				v.envCounterCompare = v.envAttackAdd;
			else if (v.egState == EG_DECAY)
				v.envCounterCompare = v.envDecaySub;
			break;

		case 6:
		case 13:
		case 20:
			v.envSustainLevel = (value >> 4) * 0x11;
			v.envReleaseSub = value & 0x0F;
			if (v.egState == EG_RELEASE)
				v.envCounterCompare = v.envReleaseSub;
			break;

		case 21:
			if ((value ^ filterCutoff) & 7) {
				filterCutoff = (value & 7) | (filterCutoff & 0x7F8);
				setFilterCutoff();
			}
			break;

		case 22:
			filterCutoff = (value << 3) | (filterCutoff & 7);
			setFilterCutoff();
			break;

		case 23:
			voice[0].filter = value & 1;
			voice[1].filter = value & 2;
			voice[2].filter = value & 4;
			filterResonance = (unsigned char)(value >> 4);
			setResonance();
			break;

		case 24:
			volume = value & 0x0F;
			voice[2].muted = value & 0x80;
			filterType = (unsigned char)((value >> 4) & 7);
			break;

		case 30: // Digiblaster DAC
			if (enableDigiBlaster && model_ == SID8580)
			{
				dcDigiBlaster = (value ^ 0x00) << DIGIBLASTER_MULT;
			}
			break;

		case 31: // Digiblaster ADC
			break;
	}
}

inline void SIDsound::setFilterCutoff()
{
	static const double freqDomainDivCoeff = 2 * M_PI * 1.048576;
	// The filter works on the sampled and held voice mix which loses some high frequencies,
	// the factor compensates for that
	static const double sampleHoldCompensation = 1.15;
	w0 = int(cutOffFreq[filterCutoff] * sampleHoldCompensation * freqDomainDivCoeff);
	// Limit cutoff to Nyquist frq to keep the sample based filter stable
	const double NyquistFrq = double(sampleRate) / 2;
	const double maxCutOff = NyquistFrq > 16000.0 ? 16000.0 : NyquistFrq;
	const int w0MaxDt = int(maxCutOff * freqDomainDivCoeff); // 16000
	if (w0 > w0MaxDt) w0 = w0MaxDt;
	w0 >>= 6;
}

//
//	Set filter resonance
//
inline void SIDsound::setResonance()
{
	// 1/Q = 2^((4 - resonance) / 8)
	resonanceCoeffDiv1024 = (int) (1579.2 * exp(-0.087 * ((double)(filterResonance + 1))) + 0.5);
}

inline unsigned int SIDsound::clock()
{
	unsigned int count = sidCyclesPerSampleInt;
	unsigned int newCount = clockDeltaFraction + clockDeltaRemainder;

	if (newCount >= sampleRate) {
		clockDeltaRemainder = newCount - sampleRate;
		count++;
	} else
		clockDeltaRemainder = newCount;
	return count;
}

// simplified version of http://bel.fi/~alankila/c64-sw/index-cpp.html
inline int SIDsound::filterOutput(unsigned int cycles, int Vi)
{
	const int w0deltaTime = w0;
	Vi >>= 7;
	unsigned int count = cycles;

	do {
		Vhp = (Vbp * resonanceCoeffDiv1024 >> 10) - Vlp - Vi;
		int dVlp = (w0deltaTime * Vbp >> 14);
		Vlp -= dVlp;
		int dVbp = (w0deltaTime * Vhp >> 14);
		Vbp -= dVbp;
	} while (--count);

	int Vf;

	switch (filterType) {
		default:
		case FILTER_NONE:
			Vf = 0;
			break;
		case FILTER_LP:
			Vf = Vlp;
			break;
		case FILTER_BP:
			Vf = Vbp;
			break;
		case FILTER_LPBP:
			Vf = Vlp + Vbp;
			break;
		case FILTER_HP:
			Vf = Vhp;
			break;
		case FILTER_NOTCH:
			Vf = Vlp + Vhp;
			break;
		case FILTER_HPBP:
			Vf = Vbp + Vhp;
			break;
		case FILTER_ALL:
			Vf = Vlp + Vbp + Vhp;
			break;
	}
	return Vf << 7;
}

inline void SIDsound::SIDVoice::envSetExpPeriod()
{
	switch (envCurrLevel) {
		case 0xff: envExpPeriod = 1; break;
		case 0x5d: envExpPeriod = 2; break;
		case 0x36: envExpPeriod = 4; break;
		case 0x1a: envExpPeriod = 8; break;
		case 0x0e: envExpPeriod = 16; break;
		case 0x06: envExpPeriod = 30; break;
		case 0x00: envExpPeriod = 1; break;
	}
}

inline void SIDsound::SIDVoice::envStateChange()
{
	--envStatePipeline;
	switch (envNextState) {
		case EG_ATTACK:
			if (!envStatePipeline) {
				egState = EG_ATTACK;
				envCounterCompare = envAttackAdd;
				envCounterEnabled = 1;
			}
			break;
		case EG_RELEASE:
			if ((egState == EG_ATTACK && !envStatePipeline) || (egState == EG_DECAY && envStatePipeline == 1)) {
				egState = EG_RELEASE;
				envCounterCompare = envReleaseSub;
			}
			break;
	}
}

// The chip does not change state at once: after a gate change the previous
// rate stays in effect for a few cycles. Together with the rate counter not
// being reset, this is what causes the ADSR delay.
void SIDsound::SIDVoice::envGate(bool on)
{
	if (on) {
		envNextState = EG_ATTACK;
		egState = EG_DECAY;
		envCounterCompare = envDecaySub;
		if (envExponentialPipeline)
			envStatePipeline = 3;
		else if (envResetLfsr && envCounterEnabled && envExpCounter + 1 == envExpPeriod)
			envStatePipeline = envExpPeriod != 1 ? 4 : 3;
		else
			envStatePipeline = 2;
	} else {
		envNextState = EG_RELEASE;
		envStatePipeline = envEnvelopePipeline ? 3 : 2;
	}
}

// Envelope generator: a 15 bit LFSR rate counter that is compared with the
// value of the current rate. A match restarts the counter and clocks the
// exponential divider and the envelope counter through a short pipeline.
// Based on: http://blog.kevtris.org/?p=13
inline void SIDsound::SIDVoice::doEnvelopeGenerator(const unsigned int cycles)
{
	unsigned int counts = cycles;

	do {
		envRead = envCurrLevel;

		if (envStatePipeline)
			envStateChange();

		if (envEnvelopePipeline && --envEnvelopePipeline == 0) {
			if (envCounterEnabled) {
				if (egState == EG_ATTACK) {
					if (++envCurrLevel == 0xFF) {
						egState = EG_DECAY;
						envCounterCompare = envDecaySub;
					}
				} else if (--envCurrLevel == 0) {
					envCounterEnabled = 0;
				}
				envSetExpPeriod();
			}
		} else if (envExponentialPipeline && --envExponentialPipeline == 0) {
			envExpCounter = 0;
			if ((egState == EG_DECAY && envCurrLevel != envSustainLevel) || egState == EG_RELEASE)
				envEnvelopePipeline = 1;
		} else if (envResetLfsr) {
			envCounter = 0x7fff;
			envResetLfsr = 0;
			if (egState == EG_ATTACK) {
				envExpCounter = 0;
				envEnvelopePipeline = 2;
			} else if (envCounterEnabled && ++envExpCounter == envExpPeriod) {
				envExponentialPipeline = envExpPeriod != 1 ? 2 : 1;
			}
		}

		if (envCounter != RateCountPeriod[envCounterCompare & 0x0f])
			envCounter = ((envCounter << 1) | (((envCounter >> 14) ^ (envCounter >> 13)) & 1)) & 0x7FFF;
		else
			envResetLfsr = 1;
	} while (--counts);
}

inline void SIDsound::SIDVoice::doOscillator()
{
	// Waveform generator
	if (!test && freq) {
		accPrev = accu;
		// Update accumulator
		// accu is 24 bit
		accu = (accu + freq) & 0xFFFFFF;
		// Update noise shift register
		if (!(accPrev & 0x080000) && (accu & 0x080000))
			updateShiftReg();
	}
	msbAccuRisingEdge = !(accPrev & 0x800000) && (accu & 0x800000);
}

inline void SIDsound::SIDVoice::applySync()
{
	if (modulatesThis->sync && msbAccuRisingEdge && !(sync && !(modulatedBy->msbAccuRisingEdge)))
		modulatesThis->accu = accu & 0x7FFFFF;
}

template <bool AVERAGE> inline int SIDsound::stepVoices(unsigned int cyclesToDo)
{
	int waveSum[3] = { 0, 0, 0 };
	// Unrolled loop for the three voices
	unsigned int i = cyclesToDo;
	do {
		voice[0].doOscillator();
		voice[1].doOscillator();
		voice[2].doOscillator();
		// Apply syncing
		voice[0].applySync();
		voice[1].applySync();
		voice[2].applySync();
		if (AVERAGE) {
			waveSum[0] += getWaveSample(voice[0]);
			waveSum[1] += getWaveSample(voice[1]);
			waveSum[2] += getWaveSample(voice[2]);
		}
	} while (--i);
	// Envelope
	voice[0].doEnvelopeGenerator(cyclesToDo);
	voice[1].doEnvelopeGenerator(cyclesToDo);
	voice[2].doEnvelopeGenerator(cyclesToDo);

	// Outputs for normal and filtered sounds
	int sumFilteredOutput = 0;
	int sumOutput = 0;

	int j = 2;
	do {
		SIDVoice& v = voice[j];

		int output = v.disabled ? 0x0000 : (AVERAGE ? waveSum[j] / (int) cyclesToDo : getWaveSample(v));
		int envelope = v.envCurrLevel; // envelope is 8 bits

		if (v.filter)
			sumFilteredOutput += (output - dcWave) * envelope + dcVoice;
		else {
			if (v.muted)
				sumOutput += (0x0000 - dcWave) * envelope + dcVoice;
			else
				sumOutput += (output - dcWave) * envelope + dcVoice;
		}
	} while (j--);

	return (sumOutput + filterOutput(cyclesToDo, sumFilteredOutput)
		+ dcMixer + dcDigiBlaster) * volume;
}

void SIDsound::calcSamples(short *buf, long counts)
{
	for (;counts--;) {
		// the voices are averaged over the SID cycles of the sample
		int sample = stepVoices<true>(clock()) >> 11;
		if (sample > 32767) sample = 32767;
		else if (sample < -32768) sample = -32768;
		*buf++ = (short) sample;
	}
	// Waveform 0 outputs the previous oscillator value (with analogue fade in the real chip)
	// Remember last value for OSC3 readout
	voice[0].lastWaveFormOutput = getWaveSample(voice[0]);
	voice[1].lastWaveFormOutput = getWaveSample(voice[1]);
	voice[2].lastWaveFormOutput = getWaveSample(voice[2]);
}

SIDsound::~SIDsound()
{
	masterVolume = volume;
}
