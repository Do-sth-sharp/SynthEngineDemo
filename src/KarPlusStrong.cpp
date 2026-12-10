#include "KarPlusStrong.h"

#include <random>

#if defined(_M_X64) || defined(_M_IX86) || defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#define KPS_HAS_X86 1
#else
#define KPS_HAS_X86 0
#endif //x86

#if defined(__ARM_NEON__) || defined(__ARM_NEON) || defined(__arm64__) \
	|| defined(__aarch64__) || defined(_M_ARM) || defined(_M_ARM64)
#include <arm_neon.h>
#define KPS_HAS_NEON 1
#else
#define KPS_HAS_NEON 0
#endif //NEON

#define KPS_SAMPLERATE_MAX 192000
#define KPS_FREQ_MIN 8.2
#define KPS_FREQ_MAX 12543.9
#define KPS_AVERAGE_R 0.5

KarPlusStrong::KarPlusStrong(int seed, KarPlusStrong::Device device) {
	/** Init Random Engine */
	std::mt19937 randomEngine(seed);
	std::uniform_real_distribution<float> randomDistribution(-1, 1);

	/** Create Noise Array */
	const int KPSNoiseLength =
		std::ceil((1 / KPS_FREQ_MIN) * KPS_SAMPLERATE_MAX);
	this->noiseSource.resize(KPSNoiseLength);
	for (int i = 0; i < this->noiseSource.size(); i++) {
		this->noiseSource.getReference(i) = randomDistribution(randomEngine);
	}

	/** Prepare Temp */
	this->temp0.resize(KPSNoiseLength);
	this->temp1.resize(KPSNoiseLength);

	/** Set Device */
	switch (device) {
	case KarPlusStrong::Device::AVX512:
		if (juce::SystemStats::hasAVX512F()) {
			this->prepareNextClipFunc = KarPlusStrong::prepareNextClipAVX512;
			this->copyClipFunc = KarPlusStrong::copyClipAVX512;
			break;
		}
		[[fallthrough]];
	case KarPlusStrong::Device::AVX2:
		if (juce::SystemStats::hasAVX2()) {
			this->prepareNextClipFunc = KarPlusStrong::prepareNextClipAVX2;
			this->copyClipFunc = KarPlusStrong::copyClipAVX2;
			break;
		}
		[[fallthrough]];
	case KarPlusStrong::Device::SSE3:
		if (juce::SystemStats::hasSSE3()) {
			this->prepareNextClipFunc = KarPlusStrong::prepareNextClipSSE3;
			this->copyClipFunc = KarPlusStrong::copyClipSSE3;
			break;
		}
		[[fallthrough]];
	case KarPlusStrong::Device::NEON:
		if (juce::SystemStats::hasNeon()) {
			this->prepareNextClipFunc = KarPlusStrong::prepareNextClipNEON;
			this->copyClipFunc = KarPlusStrong::copyClipNEON;
			break;
		}
	}
}

bool KarPlusStrong::synth(juce::AudioBuffer<float>& buffer, double sampleRate,
	int startSample, int length,
	juce::Array<double> freq, int frameLength, int frameOffset) const {
	/** Check Size */
	if (buffer.getNumChannels() < 1) { return false; }
	if (static_cast<int64_t>(startSample) + length >= buffer.getNumSamples()) { 
		return false;
	}

	/** Synth */
	double currentFreq = 440;
	bool tempReverseFlag = false;
	for (int start = 0, clipLength = 0; start < length - 1; start += clipLength) {
		/** Get Clip Length */
		int frameNum = (start + frameOffset) / frameLength;
		if (frameNum < freq.size()) {
			double freqTemp = freq.getUnchecked(frameNum);
			if (freqTemp >= KPS_FREQ_MIN && freqTemp <= KPS_FREQ_MAX) {
				currentFreq = freqTemp;
			}
		}
		clipLength = (1 / currentFreq) * sampleRate;
		if (start + clipLength >= length) {
			clipLength = length - 1 - start;
		}

		/** Select Buffer */
		const float* ptr0 = (start == 0)
			? this->noiseSource.data()
			: (tempReverseFlag ? temp1.data() : temp0.data());
		float* ptr1 = tempReverseFlag ? temp0.data() : temp1.data();
		tempReverseFlag = !tempReverseFlag;

		/** Prepare Clip */
		this->prepareNextClipFunc(ptr0, ptr1, this->noiseSource.size());

		/** Get Decay */
		float startDecay = 1 - static_cast<float>(start) / length;
		float endDecay = 1 - static_cast<float>(start + clipLength - 1) / length;

		/** Copy Data */
		this->copyClipFunc(ptr1,
			&(buffer.getWritePointer(0))[startSample + start],
			startDecay, endDecay, clipLength);
	}

	return true;
}

void KarPlusStrong::prepareNextClip(const float* source0, float* source1, int size) {
	jassert(source0 && source1);

	for (int i = 0; i < size; i++) {
		source1[i] = source0[i] * KPS_AVERAGE_R
			+ source0[(i == 0) ? (size - 1) : (i - 1)] * (1 - KPS_AVERAGE_R);
	}
}

void KarPlusStrong::copyClip(
	const float* src, float* dst,
	float startDecay, float endDecay,
	int size) {
	jassert(src && dst);

	for (int i = 0; i < size; i++) {
		float decay = startDecay + static_cast<float>(i) / (size - 1) * (endDecay - startDecay);
		dst[i] = dst[i] + (src[i] * decay);
	}
}

#if KPS_HAS_X86 && (__SSE3__ || JUCE_MSVC)
void KarPlusStrong::prepareNextClipSSE3(
	const float* source0, float* source1, int size) {
	jassert(source0 && source1);

	/** Average Coef */
	__m128 src0Coef = _mm_set1_ps(KPS_AVERAGE_R);
	__m128 src1Coef = _mm_set1_ps(1 - KPS_AVERAGE_R);

	/** Caculate Start Point */
	source1[0] = source0[0] * KPS_AVERAGE_R
		+ source0[size - 1] * (1 - KPS_AVERAGE_R);

	/** Caculate Loop */
	for (int i = 1; (i + 4) <= size; i += 4) {
		__m128 src0Data = _mm_loadu_ps(&source0[i]);
		__m128 src0Res = _mm_mul_ps(src0Data, src0Coef);

		__m128 src1Data = _mm_loadu_ps(&source0[i - 1]);
		__m128 src1Res = _mm_mul_ps(src1Data, src1Coef);

		__m128 dstData = _mm_add_ps(src0Res, src1Res);
		_mm_storeu_ps(&source1[i], dstData);
	}

	/** Caculate End */
	if (int remainder = ((size - 1) % 4)) {
		for (int i = size - remainder; i < size; i++) {
			source1[i] = source0[i] * KPS_AVERAGE_R
				+ source0[i - 1] * (1 - KPS_AVERAGE_R);
		}
	}
}

void KarPlusStrong::copyClipSSE3(
	const float* src, float* dst,
	float startDecay, float endDecay,
	int size) {
	jassert(src && dst);

	/** Decay Memory */
	const float decayDiffer = endDecay - startDecay;
	__m128 decayDifferData = _mm_set1_ps(decayDiffer);
	__m128 sizeM1Data = _mm_set1_ps(size - 1);
	__m128 startDecayData = _mm_set1_ps(startDecay);
#if JUCE_MSVC
	_MM_ALIGN16 float incrementalCore[4] = { 0, 1, 2, 3 };
	__m128 incrementalCoreData = _mm_load_ps(incrementalCore);
#else
    float incrementalCore[4] = { 0, 1, 2, 3 };
    __m128 incrementalCoreData = _mm_loadu_ps(incrementalCore);
#endif

	/** Caculate Loop */
	for (int i = 0; i + 4 <= size; i += 4) {
		/** Get Decay */
		__m128 decayBase = _mm_set1_ps(i);
		__m128 decayArg = _mm_add_ps(decayBase, incrementalCoreData);
		__m128 decayProportion = _mm_div_ps(decayArg, sizeM1Data);
		__m128 decaySize = _mm_mul_ps(decayProportion, decayDifferData);
		__m128 decayRes = _mm_add_ps(startDecayData, decaySize);
		
		/** Add Data To Dst */
		__m128 srcData = _mm_loadu_ps(&src[i]);
		__m128 srcRes = _mm_mul_ps(srcData, decayRes);
		__m128 dstData = _mm_loadu_ps(&dst[i]);
		__m128 dstRes = _mm_add_ps(dstData, srcRes);
		_mm_storeu_ps(&dst[i], dstRes);
	}

	/** Caculate End */
	if (int remainder = (size % 4)) {
		for (int i = size - remainder; i < size; i++) {
			float decay =
				startDecay + static_cast<float>(i) / (size - 1) * decayDiffer;
			dst[i] = dst[i] + (src[i] * decay);
		}
	}
}

#else //__SSE3__ || JUCE_MSVC
void KarPlusStrong::prepareNextClipSSE3(
	const float* source0, float* source1, int size) {
	KarPlusStrong::prepareNextClip(source0, source1, size);
}

void KarPlusStrong::copyClipSSE3(
	const float* src, float* dst,
	float startDecay, float endDecay,
	int size) {
	KarPlusStrong::copyClip(src, dst, startDecay, endDecay, size);
}

#endif //KPS_HAS_X86 && (__SSE3__ || JUCE_MSVC)

#if KPS_HAS_NEON
void KarPlusStrong::prepareNextClipNEON(
	const float* source0, float* source1, int size) {
	jassert(source0 && source1);

	/** Average Coef */
	const float32x4_t src0Coef = vdupq_n_f32(KPS_AVERAGE_R);
	const float32x4_t src1Coef = vdupq_n_f32(1 - KPS_AVERAGE_R);

	/** Caculate Start Point */
	source1[0] = source0[0] * KPS_AVERAGE_R
		+ source0[size - 1] * (1 - KPS_AVERAGE_R);

	/** Caculate Loop */
	for (int i = 1; (i + 4) <= size; i += 4) {
		const float32x4_t src0Data = vld1q_f32(&source0[i]);
		const float32x4_t src1Data = vld1q_f32(&source0[i - 1]);
		const float32x4_t dstData = vaddq_f32(
			vmulq_f32(src0Data, src0Coef), vmulq_f32(src1Data, src1Coef));
		vst1q_f32(&source1[i], dstData);
	}

	/** Caculate End */
	if (int remainder = ((size - 1) % 4)) {
		for (int i = size - remainder; i < size; i++) {
			source1[i] = source0[i] * KPS_AVERAGE_R
				+ source0[i - 1] * (1 - KPS_AVERAGE_R);
		}
	}
}

void KarPlusStrong::copyClipNEON(
	const float* src, float* dst,
	float startDecay, float endDecay, int size) {
	jassert(src && dst);

	/** Decay Memory */
	const float decayDiffer = endDecay - startDecay;
	for (int i = 0; i + 4 <= size; i += 4) {
		/** Get Decay */
		float decayValues[4];
		for (int lane = 0; lane < 4; lane++) {
			decayValues[lane] = startDecay
				+ static_cast<float>(i + lane) / (size - 1) * decayDiffer;
		}

		/** Add Data To Dst */
		const float32x4_t decay = vld1q_f32(decayValues);
		const float32x4_t srcData = vld1q_f32(&src[i]);
		const float32x4_t dstData = vld1q_f32(&dst[i]);
		vst1q_f32(&dst[i], vaddq_f32(dstData, vmulq_f32(srcData, decay)));
	}

	/** Caculate End */
	if (int remainder = (size % 4)) {
		for (int i = size - remainder; i < size; i++) {
			const float decay = startDecay
				+ static_cast<float>(i) / (size - 1) * decayDiffer;
			dst[i] = dst[i] + (src[i] * decay);
		}
	}
}
#else
void KarPlusStrong::prepareNextClipNEON(
	const float* source0, float* source1, int size) {
	KarPlusStrong::prepareNextClip(source0, source1, size);
}

void KarPlusStrong::copyClipNEON(
	const float* src, float* dst,
	float startDecay, float endDecay, int size) {
	KarPlusStrong::copyClip(src, dst, startDecay, endDecay, size);
}
#endif //KPS_HAS_NEON

#if KPS_HAS_X86 && (__AVX2__ || JUCE_MSVC)
void KarPlusStrong::prepareNextClipAVX2(
	const float* source0, float* source1, int size) {
	jassert(source0 && source1);

	/** Average Coef */
	__m256 src0Coef = _mm256_set1_ps(KPS_AVERAGE_R);
	__m256 src1Coef = _mm256_set1_ps(1 - KPS_AVERAGE_R);

	/** Caculate Start Point */
	source1[0] = source0[0] * KPS_AVERAGE_R
		+ source0[size - 1] * (1 - KPS_AVERAGE_R);

	/** Caculate Loop */
	for (int i = 1; (i + 8) <= size; i += 8) {
		__m256 src0Data = _mm256_loadu_ps(&source0[i]);
		__m256 src0Res = _mm256_mul_ps(src0Data, src0Coef);

		__m256 src1Data = _mm256_loadu_ps(&source0[i - 1]);
		__m256 src1Res = _mm256_mul_ps(src1Data, src1Coef);

		__m256 dstData = _mm256_add_ps(src0Res, src1Res);
		_mm256_storeu_ps(&source1[i], dstData);
	}

	/** Caculate End */
	if (int remainder = ((size - 1) % 8)) {
		for (int i = size - remainder; i < size; i++) {
			source1[i] = source0[i] * KPS_AVERAGE_R
				+ source0[i - 1] * (1 - KPS_AVERAGE_R);
		}
	}
}

void KarPlusStrong::copyClipAVX2(
	const float* src, float* dst,
	float startDecay, float endDecay,
	int size) {
	jassert(src && dst);

	/** Decay Memory */
	const float decayDiffer = endDecay - startDecay;
	__m256 decayDifferData = _mm256_set1_ps(decayDiffer);
	__m256 sizeM1Data = _mm256_set1_ps(size - 1);
	__m256 startDecayData = _mm256_set1_ps(startDecay);
	float incrementalCore[8] = { 0, 1, 2, 3, 4, 5, 6, 7 };
	__m256 incrementalCoreData = _mm256_loadu_ps(incrementalCore);

	/** Caculate Loop */
	for (int i = 0; i + 8 <= size; i += 8) {
		/** Get Decay */
		__m256 decayBase = _mm256_set1_ps(i);
		__m256 decayArg = _mm256_add_ps(decayBase, incrementalCoreData);
		__m256 decayProportion = _mm256_div_ps(decayArg, sizeM1Data);
		__m256 decaySize = _mm256_mul_ps(decayProportion, decayDifferData);
		__m256 decayRes = _mm256_add_ps(startDecayData, decaySize);

		/** Add Data To Dst */
		__m256 srcData = _mm256_loadu_ps(&src[i]);
		__m256 srcRes = _mm256_mul_ps(srcData, decayRes);
		__m256 dstData = _mm256_loadu_ps(&dst[i]);
		__m256 dstRes = _mm256_add_ps(dstData, srcRes);
		_mm256_storeu_ps(&dst[i], dstRes);
	}

	/** Caculate End */
	if (int remainder = (size % 8)) {
		for (int i = size - remainder; i < size; i++) {
			float decay =
				startDecay + static_cast<float>(i) / (size - 1) * decayDiffer;
			dst[i] = dst[i] + (src[i] * decay);
		}
	}
}

#else //__AVX2__ || JUCE_MSVC
void KarPlusStrong::prepareNextClipAVX2(
		const float* source0, float* source1, int size) {
	KarPlusStrong::prepareNextClipSSE3(source0, source1, size);
}

void KarPlusStrong::copyClipAVX2(
		const float* src, float* dst,
		float startDecay, float endDecay,
		int size) {
	KarPlusStrong::copyClipSSE3(src, dst, startDecay, endDecay, size);
}

#endif //KPS_HAS_X86 && (__AVX2__ || JUCE_MSVC)

#if KPS_HAS_X86 && (__AVX512F__ || JUCE_MSVC)
void KarPlusStrong::prepareNextClipAVX512(
	const float* source0, float* source1, int size) {
	jassert(source0 && source1);

	/** Average Coef */
	__m512 src0Coef = _mm512_set1_ps(KPS_AVERAGE_R);
	__m512 src1Coef = _mm512_set1_ps(1 - KPS_AVERAGE_R);

	/** Caculate Start Point */
	source1[0] = source0[0] * KPS_AVERAGE_R
		+ source0[size - 1] * (1 - KPS_AVERAGE_R);

	/** Caculate Loop */
	for (int i = 1; (i + 16) <= size; i += 16) {
		__m512 src0Data = _mm512_loadu_ps(&source0[i]);
		__m512 src0Res = _mm512_mul_ps(src0Data, src0Coef);

		__m512 src1Data = _mm512_loadu_ps(&source0[i - 1]);
		__m512 src1Res = _mm512_mul_ps(src1Data, src1Coef);

		__m512 dstData = _mm512_add_ps(src0Res, src1Res);
		_mm512_storeu_ps(&source1[i], dstData);
	}

	/** Caculate End */
	if (int remainder = ((size - 1) % 16)) {
		for (int i = size - remainder; i < size; i++) {
			source1[i] = source0[i] * KPS_AVERAGE_R
				+ source0[i - 1] * (1 - KPS_AVERAGE_R);
		}
	}
}

void KarPlusStrong::copyClipAVX512(
	const float* src, float* dst,
	float startDecay, float endDecay,
	int size) {
	jassert(src && dst);

	/** Decay Memory */
	const float decayDiffer = endDecay - startDecay;
	__m512 decayDifferData = _mm512_set1_ps(decayDiffer);
	__m512 sizeM1Data = _mm512_set1_ps(size - 1);
	__m512 startDecayData = _mm512_set1_ps(startDecay);
	float incrementalCore[16] =
	{ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
	__m512 incrementalCoreData = _mm512_loadu_ps(incrementalCore);

	/** Caculate Loop */
	for (int i = 0; i + 16 <= size; i += 16) {
		/** Get Decay */
		__m512 decayBase = _mm512_set1_ps(i);
		__m512 decayArg = _mm512_add_ps(decayBase, incrementalCoreData);
		__m512 decayProportion = _mm512_div_ps(decayArg, sizeM1Data);
		__m512 decaySize = _mm512_mul_ps(decayProportion, decayDifferData);
		__m512 decayRes = _mm512_add_ps(startDecayData, decaySize);

		/** Add Data To Dst */
		__m512 srcData = _mm512_loadu_ps(&src[i]);
		__m512 srcRes = _mm512_mul_ps(srcData, decayRes);
		__m512 dstData = _mm512_loadu_ps(&dst[i]);
		__m512 dstRes = _mm512_add_ps(dstData, srcRes);
		_mm512_storeu_ps(&dst[i], dstRes);
	}

	/** Caculate End */
	if (int remainder = (size % 16)) {
		for (int i = size - remainder; i < size; i++) {
			float decay =
				startDecay + static_cast<float>(i) / (size - 1) * decayDiffer;
			dst[i] = dst[i] + (src[i] * decay);
		}
	}
}

#else //__AVX512F__ || JUCE_MSVC
void KarPlusStrong::prepareNextClipAVX512(
		const float* source0, float* source1, int size) {
	KarPlusStrong::prepareNextClipAVX2(source0, source1, size);
}

void KarPlusStrong::copyClipAVX512(
		const float* src, float* dst,
		float startDecay, float endDecay,
		int size) {
	KarPlusStrong::copyClipAVX2(src, dst, startDecay, endDecay, size);
}

#endif //KPS_HAS_X86 && (__AVX512F__ || JUCE_MSVC)
