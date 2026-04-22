/*
 * VmDetectionRuntime.cpp — Per-call voicemail detection context and audio heuristics.
 */

#include "StdAfx.h"
#include "VmDetectionRuntime.h"

#include <math.h>
#include <algorithm>

// ---- VmDetectionRuntime ----

VmDetectionRuntime::VmDetectionRuntime()
	: audioBuffer(10000, 16000)
{
	Reset(-1, -1);
}

void VmDetectionRuntime::Reset(int newCallId, int rowIndex)
{
	callId = newCallId;
	batchRowIndex = rowIndex;
	state = VM_STATE_IDLE;
	earlyMediaStartTick = 0;
	mediaStartTick = 0;
	lastAnalysisTick = 0;
	has1xxWithSdp = false;
	remoteAudioActive = false;
	beepDetected = false;
	humanHelloDetected = false;
	byeSent = false;
	pendingDelete = false;
	activeUsers = 0;
	sipScore = 0;
	audioScore = 0;
	asrScore = 0;
	finalScore = 0;
	partialTranscript.Empty();
	matchEvidence.Empty();
	totalCapturedMs = 0;
	lastAnalyzedWindowMs = 0;
	currentWindowIndex = 0;
	audioBuffer.Reset();
}

int VmDetectionRuntime::NextAnalysisWindowMs() const
{
	if (currentWindowIndex >= VM_ANALYSIS_WINDOWS_COUNT) {
		return -1;
	}
	return VM_ANALYSIS_WINDOWS_MS[currentWindowIndex];
}

void VmDetectionRuntime::ComputeFinalScore()
{
	finalScore = sipScore + audioScore + asrScore;
}

// ---- Audio heuristics ----

double ComputeRmsEnergy(const int16_t* samples, size_t count)
{
	if (!samples || count == 0) return 0.0;

	double sumSq = 0.0;
	for (size_t i = 0; i < count; ++i) {
		double s = (double)samples[i];
		sumSq += s * s;
	}
	return sqrt(sumSq / (double)count);
}

int DetectInitialSilenceMs(const int16_t* samples, size_t count, int sampleRate, int16_t silenceThreshold)
{
	if (!samples || count == 0 || sampleRate <= 0) return 0;

	// Use 10ms frames
	size_t frameSize = (size_t)(sampleRate / 100);
	if (frameSize == 0) frameSize = 1;

	size_t silentFrames = 0;
	for (size_t offset = 0; offset + frameSize <= count; offset += frameSize) {
		double rms = ComputeRmsEnergy(samples + offset, frameSize);
		if (rms > (double)silenceThreshold) {
			break;
		}
		silentFrames++;
	}

	return (int)(silentFrames * 10); // each frame is 10ms
}

int DetectContinuousSpeechMs(const int16_t* samples, size_t count, int sampleRate, int16_t speechThreshold)
{
	if (!samples || count == 0 || sampleRate <= 0) return 0;

	size_t frameSize = (size_t)(sampleRate / 100);
	if (frameSize == 0) frameSize = 1;

	// Skip initial silence to find speech start
	bool inSpeech = false;
	int speechFrames = 0;
	int maxContinuousSpeech = 0;

	for (size_t offset = 0; offset + frameSize <= count; offset += frameSize) {
		double rms = ComputeRmsEnergy(samples + offset, frameSize);
		if (rms > (double)speechThreshold) {
			if (!inSpeech) {
				inSpeech = true;
				speechFrames = 0;
			}
			speechFrames++;
		}
		else {
			if (inSpeech) {
				if (speechFrames > maxContinuousSpeech) {
					maxContinuousSpeech = speechFrames;
				}
				inSpeech = false;
			}
		}
	}
	if (inSpeech && speechFrames > maxContinuousSpeech) {
		maxContinuousSpeech = speechFrames;
	}

	return maxContinuousSpeech * 10; // ms
}

int DetectBeep(const int16_t* samples, size_t count, int sampleRate)
{
	// Simple beep detection:
	// A beep is typically a short (200-1500ms) tone with relatively constant frequency
	// and high energy, with relatively stable amplitude.
	//
	// Strategy:
	// 1. Find sections with high sustained energy
	// 2. Check zero-crossing rate for pure tone characteristics
	// 3. Return confidence 0-100

	if (!samples || count == 0 || sampleRate <= 0) return 0;

	// Analyze the last 2 seconds max
	size_t analyzeCount = (size_t)(sampleRate * 2);
	if (analyzeCount > count) analyzeCount = count;
	const int16_t* analyzeStart = samples + (count - analyzeCount);

	// Use 20ms frames
	size_t frameSize = (size_t)(sampleRate / 50);
	if (frameSize < 2) return 0;

	int highEnergyFrames = 0;
	int consistentZcrFrames = 0;
	double prevZcr = -1.0;
	int totalFrames = 0;

	for (size_t offset = 0; offset + frameSize <= analyzeCount; offset += frameSize) {
		const int16_t* frame = analyzeStart + offset;
		totalFrames++;

		// Energy
		double rms = ComputeRmsEnergy(frame, frameSize);

		// Zero-crossing rate
		int zeroCrossings = 0;
		for (size_t j = 1; j < frameSize; ++j) {
			if ((frame[j] > 0 && frame[j - 1] <= 0) || (frame[j] <= 0 && frame[j - 1] > 0)) {
				zeroCrossings++;
			}
		}
		double zcr = (double)zeroCrossings / (double)frameSize * sampleRate;

		if (rms > 2000.0) {
			highEnergyFrames++;

			// Check if frequency is roughly consistent with a beep (300-3000 Hz)
			if (zcr > 300.0 && zcr < 6000.0) {
				if (prevZcr > 0 && fabs(zcr - prevZcr) / prevZcr < 0.15) {
					consistentZcrFrames++;
				}
			}
			prevZcr = zcr;
		}
		else {
			prevZcr = -1.0;
		}
	}

	if (totalFrames == 0) return 0;

	// Need at least 5 consecutive high-energy frames with consistent frequency
	// (that's about 100ms of tone)
	if (consistentZcrFrames >= 5) {
		int confidence = 60 + (consistentZcrFrames * 4);
		if (confidence > 100) confidence = 100;
		return confidence;
	}

	return 0;
}
