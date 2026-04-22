/*
 * VmDetectionRuntime.h — Per-call voicemail detection context.
 *
 * Tracks the state machine, scores, timestamps, partial transcript and the
 * audio buffer for a single BatchDialer call being analysed for voicemail.
 */

#pragma once

#include "CallAudioBuffer.h"
#include <stdint.h>

// State machine for embedded voicemail detection
enum VmDetectState
{
	VM_STATE_IDLE,
	VM_STATE_EARLY_MEDIA_CANDIDATE,
	VM_STATE_MEDIA_ACTIVE,
	VM_STATE_BUFFERING,
	VM_STATE_PARTIAL_ASR_RUNNING,
	VM_STATE_AWAITING_MORE_AUDIO,
	VM_STATE_CONFIRMED_VOICEMAIL,
	VM_STATE_REJECTED_HUMAN,
	VM_STATE_FINISHED
};

// Progressive analysis windows in milliseconds (smaller = faster detection before 200 OK)
static const int VM_ANALYSIS_WINDOWS_MS[] = { 800, 1500, 2500, 4000, 6000 };
static const int VM_ANALYSIS_WINDOWS_COUNT = sizeof(VM_ANALYSIS_WINDOWS_MS) / sizeof(VM_ANALYSIS_WINDOWS_MS[0]);

// Confidence threshold for voicemail decision
static const int VM_CONFIDENCE_THRESHOLD = 80;

struct VmDetectionRuntime
{
	int callId;

	VmDetectState state;

	DWORD earlyMediaStartTick;
	DWORD mediaStartTick;
	DWORD lastAnalysisTick;

	bool has1xxWithSdp;
	bool remoteAudioActive;
	bool beepDetected;
	bool humanHelloDetected;
	bool byeSent;
	bool pendingDelete;
	LONG activeUsers;

	int sipScore;
	int audioScore;
	int asrScore;
	int finalScore;

	CString partialTranscript;
	CString matchEvidence;

	int totalCapturedMs;
	int lastAnalyzedWindowMs;
	int currentWindowIndex;    // index into VM_ANALYSIS_WINDOWS_MS

	CallAudioBuffer audioBuffer;

	// Row index in the BatchDialer list for this call
	int batchRowIndex;

	VmDetectionRuntime();
	void Reset(int newCallId, int rowIndex);

	// Returns the next window to analyze (ms), or -1 if all done.
	int NextAnalysisWindowMs() const;

	// Compute the combined final score.
	void ComputeFinalScore();
};

// ---- Audio heuristics (lightweight, suitable for worker thread) ----

// Compute RMS energy of a PCM buffer.
double ComputeRmsEnergy(const int16_t* samples, size_t count);

// Detect initial silence duration in milliseconds.
int DetectInitialSilenceMs(const int16_t* samples, size_t count, int sampleRate, int16_t silenceThreshold = 500);

// Detect continuous speech duration after initial silence, in milliseconds.
int DetectContinuousSpeechMs(const int16_t* samples, size_t count, int sampleRate, int16_t speechThreshold = 800);

// Simple beep detector: returns confidence 0-100
int DetectBeep(const int16_t* samples, size_t count, int sampleRate);
