/*
 * Copyright (C) 2011-2024 MicroSIP (http://www.microsip.org)
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

#pragma once

#include "resource.h"
#include "global.h"
#include "BaseDialog.h"
#include "WhisperEngine.h"
#include "VmDetectionRuntime.h"

#include <map>

enum BatchDialerState {
	BATCH_STATE_EMPTY,
	BATCH_STATE_LOADED,
	BATCH_STATE_RUNNING,
	BATCH_STATE_WAITING,
	BATCH_STATE_PAUSED,
	BATCH_STATE_PAUSED_OTHER,
	BATCH_STATE_STOPPED,
	BATCH_STATE_COMPLETED
};

struct BatchDialRow {
	int line;
	CString name;
	CString number;
	CString status;
	int sipCode;
	CString sipClass;
	CString sipReason;
	CString finalStatus;
	CString callConnected;
	int durationSec;
	CString attemptedAt;
	CString resultInfo;
	CString sipHeaders;
	CString q850Cause;
	bool sdpPresent;
	CString sdpSummary;
	CString detectedScenario;
	bool earlyMediaDetected;
	bool paiPresent;
	int earlyMediaSipCode;
	CString mediaAnalysisStage;
	CString mediaTranscript;
	int scenarioConfidence;
	CString audioSamplePath;
	CString mediaEngine;
	int mediaDecisionLatencyMs;
	CString hangupRequestedAt;
	CString hangupResult;
	CString helperInfo;
	CStringArray sourceValues;
	bool attempted;

	BatchDialRow()
		: line(0),
		sipCode(0),
		durationSec(0),
		sdpPresent(false),
		earlyMediaDetected(false),
		paiPresent(false),
		earlyMediaSipCode(0),
		scenarioConfidence(0),
		mediaDecisionLatencyMs(0),
		attempted(false)
	{
	}
};

class BatchDialer :
	public CBaseDialog
{
public:
	BatchDialer(CWnd* pParent = NULL);
	~BatchDialer();

	enum { IDD = IDD_BATCH_DIALER };

	void TabFocusSet() override {};
	bool GotoTab(int i, CTabCtrl* tab) { return false; };
	void ProcessCommand(CString str) override {};

	void OnCallState(pjsua_call_info* call_info, call_user_data* user_data);
	void OnCallMediaState(pjsua_call_info* call_info, call_user_data* user_data);
	void OnSipTransactionState(pjsua_call_id call_id, pjsip_rx_data* rdata, int statusCode, const pj_str_t* statusText);
	void OnIncomingCall(pjsua_call_id call_id);
	void OnCallEnded(pjsua_call_info* call_info, call_user_data* user_data);

	// Called from the PJMEDIA capture port to feed remote audio into the buffer.
	// Must be safe to call from the PJSIP media thread.
	void OnRemoteAudioFrame(pjsua_call_id callId, const int16_t* samples, size_t sampleCount);

protected:
	virtual BOOL OnInitDialog();
	virtual void PostNcDestroy();
	virtual void DoDataExchange(CDataExchange* pDX);
	DECLARE_MESSAGE_MAP()

private:
	CListCtrl m_list;
	CArray<BatchDialRow*, BatchDialRow*> m_rows;
	CStringArray m_sourceHeaders;
	CString m_sourceFilename;
	CString m_statusMessage;
	int m_nameIndex;
	int m_numberIndex;
	int m_activeRow;
	pjsua_call_id m_activeCallId;
	pjsua_recorder_id m_mediaRecorderId;
	pjsua_conf_port_id m_mediaRecorderSlot;
	pjsua_call_id m_mediaRecorderCallId;
	int m_mediaAnalysisRow;
	int m_mediaAnalysisInFlight;
	bool m_waitingForMediaAnalysisBeforeNextCall;
	pjsua_call_id m_pendingVoicemailHangupCallId;
	int m_pendingVoicemailHangupRetries;
	BatchDialerState m_state;

	// ---- Embedded Whisper integration ----
	WhisperEngine m_whisperEngine;
	bool m_whisperInitialized;
	bool m_whisperInitFailed;

	// Per-call voicemail detection runtime (keyed by call_id)
	std::map<int, VmDetectionRuntime*> m_vmRuntimes;
	CRITICAL_SECTION m_vmRuntimesCs;

	// Worker thread for embedded analysis
	HANDLE m_vmWorkerThread;
	HANDLE m_vmWorkerEvent;       // signaled when there's work or shutdown
	volatile bool m_vmWorkerStop; // set to true to stop the worker thread

	// PJMEDIA capture port for remote audio
	pjsua_conf_port_id m_capturePortSlot;
	pjmedia_port* m_capturePort;
	pj_pool_t* m_capturePool;
	pjsua_call_id m_captureCallId;

	bool InitializeEmbeddedWhisper();
	void ShutdownEmbeddedWhisper();
	bool IsEmbeddedWhisperReady() const;

	VmDetectionRuntime* FindVmRuntime(int callId);
	VmDetectionRuntime* AcquireVmRuntime(int callId);
	void ReleaseVmRuntime(VmDetectionRuntime* rt);
	VmDetectionRuntime& GetOrCreateVmRuntime(int callId, int rowIndex);
	void RemoveVmRuntime(int callId);
	void ClearAllVmRuntimes();

	bool StartInMemoryCapture(pjsua_call_id callId, const pjsua_call_info* callInfo);
	void StopInMemoryCapture();

	static UINT VmWorkerThreadProc(LPVOID pParam);
	void VmWorkerLoop();
	void AnalyzeVmRuntime(VmDetectionRuntime* rt);
	bool RunEmbeddedPartialAsr(VmDetectionRuntime* rt, int windowMs);
	int  ScoreVoicemailTranscriptEmbedded(CString transcript, CString* matchEvidence) const;
	void PostEmbeddedVmResult(int callId, int rowIndex, int finalScore, CString transcript, CString evidence, CString scenario, int windowMs, int decisionLatencyMs);
	void TriggerEmbeddedVoicemailHangup(int callId, int rowIndex, int confidence, CString transcript, CString evidence);
	// ---- End embedded Whisper ----

	void ClearCampaign();
	bool LoadCampaign(CString filename);
	bool ExportCampaign(CString filename);
	void UpdateButtons();
	void UpdateSummary();
	void UpdateStatusText(CString text = _T(""));
	void RefreshRow(int rowIndex);
	void RefreshAllRows();
	void AppendRow(int rowIndex);
	int GetIntervalMs();
	int GetNextPendingRow() const;
	bool HasPendingRows() const;
	void AttemptNextCall();
	void ScheduleNextCall();
	void PauseForOtherCall(CString reason);
	void FinalizeRow(int rowIndex, const pjsua_call_info* call_info, call_user_data* user_data, bool localError = false, CString localErrorInfo = _T(""));
	void ApplySipClassification(BatchDialRow* row, int sipCode, CString sipReason, bool connected) const;
	CString BuildCallResultInfo(const BatchDialRow* row, const pjsua_call_info* call_info, call_user_data* user_data) const;
	void CaptureSipDiagnostics(BatchDialRow* row, pjsip_rx_data* rdata, int statusCode, const pj_str_t* statusText);
	CString BuildSdpSummary(CString sdp) const;
	bool HasActiveAudioInSdp(CString sdp) const;
	CString ExtractHeaderValue(pjsip_msg* msg, const char* name, int len) const;
	CString ExtractQ850Cause(CString reasonHeader) const;
	bool HasWhisperRuntime(CString* exePath = NULL, CString* modelPath = NULL) const;
	CString CreateMediaSamplePath(int rowIndex) const;
	bool StartMediaAnalysisRecorder(int rowIndex, const pjsua_call_info* call_info);
	void StopMediaAnalysisRecorder(bool analyze);
	void ScheduleMediaAnalysisWindow();
	void StartMediaAnalysisWindow(bool finalWindow);
	void StartWhisperAnalysis(int rowIndex, pjsua_call_id callId, CString samplePath, int windowMs, bool finalWindow);
	void ApplyMediaAnalysisResult(int rowIndex, pjsua_call_id callId, CString samplePath, CString transcript, int confidence, CString scenario, CString info, int windowMs, bool finalWindow, int decisionLatencyMs);
	bool HangupVoicemailCall(int rowIndex, pjsua_call_id preferredCallId, CString& info);
	void QueueVoicemailHangupRetry(pjsua_call_id callId);
	void RetryVoicemailHangup();
	void ContinueAfterMediaAnalysisIfReady();
	CString GetSourceValue(const BatchDialRow* row, int index) const;
	CString GetSourceFilenameLabel() const;
	bool IsSessionActive() const;

public:
	afx_msg void OnDestroy();
	afx_msg void OnTimer(UINT_PTR TimerVal);
	afx_msg void OnBnClickedOk();
	afx_msg void OnBnClickedCancel();
	afx_msg void OnBnClickedImport();
	afx_msg void OnBnClickedStart();
	afx_msg void OnBnClickedPause();
	afx_msg void OnBnClickedStop();
	afx_msg void OnBnClickedExport();
	afx_msg LRESULT OnMediaAnalysisDone(WPARAM wParam, LPARAM lParam);
	afx_msg LRESULT OnEmbeddedVmResult(WPARAM wParam, LPARAM lParam);
};
