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

#include "StdAfx.h"
#include "BatchDialer.h"

#include "microsip.h"
#include "settings.h"
#include "mainDlg.h"
#include "langpack.h"
#include "CSVFile.h"

namespace {
	enum {
		BATCH_COL_LINE,
		BATCH_COL_NAME,
		BATCH_COL_NUMBER,
		BATCH_COL_SIP_CODE,
		BATCH_COL_SIP_CLASS,
		BATCH_COL_SIP_REASON,
		BATCH_COL_STATUS,
		BATCH_COL_SCENARIO,
		BATCH_COL_DURATION,
		BATCH_COL_ATTEMPTED_AT,
		BATCH_COL_INFO,
	};

	enum {
		IDT_TIMER_BATCH_NEXT = 1,
		IDT_TIMER_BATCH_MEDIA_ANALYSIS = 2,
		IDT_TIMER_BATCH_HANGUP_RETRY = 3,
	};

	const UINT WM_BATCH_MEDIA_ANALYSIS_DONE = WM_APP + 513;
	const UINT WM_BATCH_EMBEDDED_VM_RESULT = WM_APP + 514;

	// Result structure for embedded whisper analysis (posted from worker thread)
	struct EmbeddedVmResult {
		int callId;
		int rowIndex;
		int finalScore;
		CString transcript;
		CString evidence;
		CString scenario;
		int windowMs;
		int decisionLatencyMs;
	};

	// ---- PJMEDIA capture port for remote audio ----
	struct CapturePortData {
		BatchDialer* dialer;
		pjsua_call_id callId;
		pj_pool_t* pool;
	};

	static pj_status_t capture_port_put_frame(pjmedia_port* port, pjmedia_frame* frame)
	{
		if (!port || !frame || !frame->buf || frame->size == 0) {
			return PJ_SUCCESS;
		}
		if (frame->type != PJMEDIA_FRAME_TYPE_AUDIO) {
			return PJ_SUCCESS;
		}
		CapturePortData* data = (CapturePortData*)port->port_data.pdata;
		if (!data || !data->dialer) {
			return PJ_SUCCESS;
		}
		const int16_t* samples = (const int16_t*)frame->buf;
		size_t sampleCount = frame->size / sizeof(int16_t);
		data->dialer->OnRemoteAudioFrame(data->callId, samples, sampleCount);
		return PJ_SUCCESS;
	}

	static pj_status_t capture_port_get_frame(pjmedia_port* port, pjmedia_frame* frame)
	{
		// This port is a sink only (recording), so get_frame returns silence
		if (frame) {
			frame->type = PJMEDIA_FRAME_TYPE_NONE;
			frame->size = 0;
		}
		return PJ_SUCCESS;
	}

	static pj_status_t capture_port_on_destroy(pjmedia_port* port)
	{
		if (port && port->port_data.pdata) {
			CapturePortData* data = (CapturePortData*)port->port_data.pdata;
			pj_pool_t* pool = data->pool;
			delete data;
			port->port_data.pdata = NULL;
			if (pool) {
				pj_pool_safe_release(&pool);
			}
		}
		return PJ_SUCCESS;
	}
	const int VOICEMAIL_CONFIDENCE_THRESHOLD = 80;
	const int MEDIA_ANALYSIS_WINDOWS_MS[] = { 4000, 6500, 8000 };

	struct MediaAnalysisRequest {
		HWND hWnd;
		int rowIndex;
		pjsua_call_id callId;
		CString samplePath;
		int windowMs;
		bool finalWindow;
	};

	struct MediaAnalysisResult {
		int rowIndex;
		pjsua_call_id callId;
		CString samplePath;
		CString transcript;
		int confidence;
		CString scenario;
		CString info;
		int windowMs;
		bool finalWindow;
		int decisionLatencyMs;
	};

	CString GetArrayValue(const CStringArray& values, int index)
	{
		if (index >= 0 && index < values.GetCount()) {
			return values.GetAt(index);
		}
		return _T("");
	}

	CString GetNowTimestamp()
	{
		return CTime::GetCurrentTime().Format(_T("%Y-%m-%d %H:%M:%S"));
	}

	bool HasConnected(const pjsua_call_info* call_info)
	{
		return call_info && msip_get_duration((pj_time_val*)&call_info->connect_duration) > 0;
	}

	CString YesNo(bool value)
	{
		return value ? _T("Yes") : _T("No");
	}

	void AppendDiagnosticPart(CString& target, CString label, CString value)
	{
		value.Trim();
		if (value.IsEmpty()) {
			return;
		}
		if (!target.IsEmpty()) {
			target.Append(_T("; "));
		}
		target.Append(label);
		target.Append(_T("="));
		target.Append(value);
	}

	bool FileExists(CString path)
	{
		return !path.IsEmpty() && GetFileAttributes(path) != INVALID_FILE_ATTRIBUTES;
	}

	CString QuoteArgument(CString value)
	{
		value.Replace(_T("\""), _T("\\\""));
		return _T("\"") + value + _T("\"");
	}

	CString GetExeDirectory()
	{
		if (!accountSettings.pathExe.IsEmpty()) {
			return accountSettings.pathExe;
		}
		TCHAR path[MAX_PATH];
		if (GetModuleFileName(NULL, path, MAX_PATH)) {
			CString exe(path);
			int slash = exe.ReverseFind('\\');
			if (slash != -1) {
				return exe.Left(slash);
			}
		}
		return _T(".");
	}

	bool FindWhisperRuntime(CString* exePath, CString* modelPath)
	{
		CString exeDir = GetExeDirectory();
		CString candidates[] = {
			exeDir + _T("\\whisper-cli.exe"),
		};
		CString models[] = {
			exeDir + _T("\\Models\\ggml-base-q5_1.bin"),
			exeDir + _T("\\models\\ggml-base-q5_1.bin"),
			exeDir + _T("\\Models\\ggml-base.bin"),
			exeDir + _T("\\models\\ggml-base.bin"),
		};

		CString foundExe;
		CString foundModel;
		for (int i = 0; i < sizeof(candidates) / sizeof(candidates[0]); ++i) {
			if (FileExists(candidates[i])) {
				foundExe = candidates[i];
				break;
			}
		}
		for (int i = 0; i < sizeof(models) / sizeof(models[0]); ++i) {
			if (FileExists(models[i])) {
				foundModel = models[i];
				break;
			}
		}

		if (exePath) {
			*exePath = foundExe;
		}
		if (modelPath) {
			*modelPath = foundModel;
		}
		return !foundExe.IsEmpty() && !foundModel.IsEmpty();
	}

	CString NormalizeTranscript(CString text)
	{
		text.MakeLower();
		struct CharMap {
			int from;
			TCHAR to;
		};
		CharMap chars[] = {
			{ 0x00E1, _T('a') }, { 0x00E0, _T('a') }, { 0x00E2, _T('a') }, { 0x00E3, _T('a') }, { 0x00E4, _T('a') },
			{ 0x00C1, _T('a') }, { 0x00C0, _T('a') }, { 0x00C2, _T('a') }, { 0x00C3, _T('a') }, { 0x00C4, _T('a') },
			{ 0x00E9, _T('e') }, { 0x00EA, _T('e') }, { 0x00E8, _T('e') }, { 0x00EB, _T('e') },
			{ 0x00C9, _T('e') }, { 0x00CA, _T('e') }, { 0x00C8, _T('e') }, { 0x00CB, _T('e') },
			{ 0x00ED, _T('i') }, { 0x00EC, _T('i') }, { 0x00EE, _T('i') }, { 0x00EF, _T('i') },
			{ 0x00CD, _T('i') }, { 0x00CC, _T('i') }, { 0x00CE, _T('i') }, { 0x00CF, _T('i') },
			{ 0x00F3, _T('o') }, { 0x00F4, _T('o') }, { 0x00F5, _T('o') }, { 0x00F2, _T('o') }, { 0x00F6, _T('o') },
			{ 0x00D3, _T('o') }, { 0x00D4, _T('o') }, { 0x00D5, _T('o') }, { 0x00D2, _T('o') }, { 0x00D6, _T('o') },
			{ 0x00FA, _T('u') }, { 0x00F9, _T('u') }, { 0x00FB, _T('u') }, { 0x00FC, _T('u') },
			{ 0x00DA, _T('u') }, { 0x00D9, _T('u') }, { 0x00DB, _T('u') }, { 0x00DC, _T('u') },
			{ 0x00E7, _T('c') }, { 0x00C7, _T('c') },
		};
		for (int i = 0; i < sizeof(chars) / sizeof(chars[0]); ++i) {
			text.Replace((TCHAR)chars[i].from, chars[i].to);
		}
		text.Replace(_T("á"), _T("a"));
		text.Replace(_T("à"), _T("a"));
		text.Replace(_T("â"), _T("a"));
		text.Replace(_T("ã"), _T("a"));
		text.Replace(_T("ä"), _T("a"));
		text.Replace(_T("é"), _T("e"));
		text.Replace(_T("ê"), _T("e"));
		text.Replace(_T("è"), _T("e"));
		text.Replace(_T("í"), _T("i"));
		text.Replace(_T("ì"), _T("i"));
		text.Replace(_T("î"), _T("i"));
		text.Replace(_T("ó"), _T("o"));
		text.Replace(_T("ô"), _T("o"));
		text.Replace(_T("õ"), _T("o"));
		text.Replace(_T("ò"), _T("o"));
		text.Replace(_T("ú"), _T("u"));
		text.Replace(_T("ù"), _T("u"));
		text.Replace(_T("û"), _T("u"));
		text.Replace(_T("ç"), _T("c"));
		LPCTSTR punctuation[] = {
			_T("\r"), _T("\n"), _T("\t"), _T("."), _T(","), _T(";"), _T(":"),
			_T("!"), _T("?"), _T("\""), _T("'"), _T("("), _T(")"), _T("["),
			_T("]"), _T("-")
		};
		for (int i = 0; i < sizeof(punctuation) / sizeof(punctuation[0]); ++i) {
			text.Replace(punctuation[i], _T(" "));
		}
		while (text.Replace(_T("  "), _T(" ")) > 0) {
		}
		text.Trim();
		return text;
	}

	bool ContainsPhrase(CString text, LPCTSTR phrase, CString* matchedPhrase = NULL)
	{
		if (text.Find(phrase) == -1) {
			return false;
		}
		if (matchedPhrase) {
			*matchedPhrase = phrase;
		}
		return true;
	}

	bool ContainsAnyPhrase(CString text, const LPCTSTR* phrases, int count, CString* matchedPhrase = NULL)
	{
		for (int i = 0; i < count; ++i) {
			if (ContainsPhrase(text, phrases[i], matchedPhrase)) {
				return true;
			}
		}
		return false;
	}

	void ApplyVoicemailScore(int score, CString evidence, int& bestScore, CString& bestEvidence)
	{
		if (score > bestScore) {
			bestScore = score;
			bestEvidence = evidence;
		}
	}

	int ScoreVoicemailTranscript(CString transcript, CString* matchedPhrase)
	{
		CString text = NormalizeTranscript(transcript);
		struct PhraseScore {
			LPCTSTR phrase;
			int score;
		};
		PhraseScore phrases[] = {
			{ _T("encaminhada para a caixa postal"), 96 },
			{ _T("encaminhada para caixa postal"), 96 },
			{ _T("encaminhado para a caixa postal"), 96 },
			{ _T("encaminhado para caixa postal"), 96 },
			{ _T("caixa de mensagens"), 95 },
			{ _T("caixa postal"), 95 },
			{ _T("deixe seu recado"), 92 },
			{ _T("deixe o seu recado"), 92 },
			{ _T("deixe um recado"), 90 },
			{ _T("deixe sua mensagem"), 90 },
			{ _T("deixe a sua mensagem"), 90 },
			{ _T("deixe uma mensagem"), 90 },
			{ _T("apos o sinal"), 88 },
			{ _T("mensagem sera cobrada"), 88 },
			{ _T("sujeita a cobranca"), 84 },
			{ _T("sujeito a cobranca"), 84 },
			{ _T("nao posso atender agora"), 86 },
			{ _T("no momento nao pode atender"), 88 },
			{ _T("nao pode atender"), 84 },
			{ _T("nao ha ninguem disponivel"), 84 },
			{ _T("chamada nao pode ser atendida"), 84 },
			{ _T("grave sua mensagem"), 90 },
			{ _T("grave a sua mensagem"), 90 },
			{ _T("grave uma mensagem"), 90 },
			{ _T("grave seu recado"), 95 },
			{ _T("grave o seu recado"), 95 },
			{ _T("grave um recado"), 90 },
			{ _T("recado agora"), 86 },
		};

		int best = 0;
		CString bestPhrase;
		for (int i = 0; i < sizeof(phrases) / sizeof(phrases[0]); ++i) {
			if (text.Find(phrases[i].phrase) != -1) {
				CString evidence;
				evidence.Format(_T("phrase=%s"), phrases[i].phrase);
				ApplyVoicemailScore(phrases[i].score, evidence, best, bestPhrase);
			}
		}

		LPCTSTR actionPhrases[] = { _T("deixe"), _T("grave") };
		LPCTSTR messagePhrases[] = { _T("mensagem"), _T("recado") };
		LPCTSTR signalPhrases[] = { _T("sinal"), _T("bip") };
		LPCTSTR mailboxPhrases[] = { _T("caixa postal"), _T("caixa de mensagens") };
		LPCTSTR forwardPhrases[] = { _T("encaminhada"), _T("encaminhado"), _T("encaminhando"), _T("encaminhar") };
		LPCTSTR unavailablePhrases[] = {
			_T("desligado"),
			_T("fora da area"),
			_T("fora de area"),
			_T("fora da area de cobertura"),
			_T("ocupado"),
			_T("nao pode atender"),
			_T("nao posso atender"),
			_T("nao ha ninguem disponivel"),
			_T("nao foi possivel completar"),
			_T("nao pode ser atendida")
		};

		CString actionTerm;
		CString messageTerm;
		CString signalTerm;
		CString mailboxTerm;
		CString forwardTerm;
		CString unavailableTerm;
		bool hasAction = ContainsAnyPhrase(text, actionPhrases, sizeof(actionPhrases) / sizeof(actionPhrases[0]), &actionTerm);
		bool hasMessage = ContainsAnyPhrase(text, messagePhrases, sizeof(messagePhrases) / sizeof(messagePhrases[0]), &messageTerm);
		bool hasSignal = ContainsAnyPhrase(text, signalPhrases, sizeof(signalPhrases) / sizeof(signalPhrases[0]), &signalTerm);
		bool hasMailbox = ContainsAnyPhrase(text, mailboxPhrases, sizeof(mailboxPhrases) / sizeof(mailboxPhrases[0]), &mailboxTerm);
		bool hasForward = ContainsAnyPhrase(text, forwardPhrases, sizeof(forwardPhrases) / sizeof(forwardPhrases[0]), &forwardTerm);
		bool hasUnavailable = ContainsAnyPhrase(text, unavailablePhrases, sizeof(unavailablePhrases) / sizeof(unavailablePhrases[0]), &unavailableTerm);

		if (hasForward && hasMailbox) {
			ApplyVoicemailScore(96, _T("rule=forwarded-mailbox"), best, bestPhrase);
		}
		if (hasAction && hasMessage && hasSignal) {
			ApplyVoicemailScore(94, _T("rule=message-action+signal"), best, bestPhrase);
		}
		if (hasForward && hasMessage) {
			ApplyVoicemailScore(92, _T("rule=forwarded-message"), best, bestPhrase);
		}
		if (hasUnavailable && hasMailbox) {
			ApplyVoicemailScore(92, _T("rule=unavailable-mailbox"), best, bestPhrase);
		}
		if (hasUnavailable && hasAction && hasMessage) {
			ApplyVoicemailScore(90, _T("rule=unavailable-message-action"), best, bestPhrase);
		}
		if (hasUnavailable && hasMessage && hasSignal) {
			ApplyVoicemailScore(88, _T("rule=unavailable-message-signal"), best, bestPhrase);
		}
		if (hasAction && hasMessage) {
			ApplyVoicemailScore(86, _T("rule=message-action"), best, bestPhrase);
		}
		if (hasMessage && hasSignal) {
			ApplyVoicemailScore(86, _T("rule=message-signal"), best, bestPhrase);
		}
		if (matchedPhrase) {
			*matchedPhrase = bestPhrase;
		}
		return best;
	}

	bool RunWhisperTranscription(CString samplePath, CString& transcript, CString& info)
	{
		CString exePath;
		CString modelPath;
		if (!FindWhisperRuntime(&exePath, &modelPath)) {
			info = _T("Whisper runtime not found. Expected whisper-cli.exe and Models\\ggml-base-q5_1.bin near the executable.");
			return false;
		}
		if (samplePath.IsEmpty() || !FileExists(samplePath)) {
			info = _T("WAV sample not found for Whisper analysis.");
			return false;
		}

		SECURITY_ATTRIBUTES sa;
		ZeroMemory(&sa, sizeof(sa));
		sa.nLength = sizeof(sa);
		sa.bInheritHandle = TRUE;

		HANDLE readPipe = NULL;
		HANDLE writePipe = NULL;
		if (!CreatePipe(&readPipe, &writePipe, &sa, 0)) {
			info = _T("Could not create pipe for Whisper output.");
			return false;
		}
		SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);

		CString command;
		command.Format(_T("%s -m %s -f %s -l pt -nt -np"),
			QuoteArgument(exePath),
			QuoteArgument(modelPath),
			QuoteArgument(samplePath)
		);

		STARTUPINFO si;
		PROCESS_INFORMATION pi;
		ZeroMemory(&si, sizeof(si));
		ZeroMemory(&pi, sizeof(pi));
		si.cb = sizeof(si);
		si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
		si.hStdOutput = writePipe;
		si.hStdError = writePipe;
		si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
		si.wShowWindow = SW_HIDE;

		CString workDir = exePath.Left(exePath.ReverseFind('\\'));
		LPTSTR cmdLine = command.GetBuffer();
		BOOL created = CreateProcess(NULL, cmdLine, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, workDir, &si, &pi);
		command.ReleaseBuffer();
		CloseHandle(writePipe);

		if (!created) {
			CloseHandle(readPipe);
			info.Format(_T("Could not start Whisper. Win32 error %lu."), GetLastError());
			return false;
		}

		CStringA output;
		char buffer[4096];
		DWORD read = 0;
		while (ReadFile(readPipe, buffer, sizeof(buffer) - 1, &read, NULL) && read > 0) {
			buffer[read] = 0;
			output.Append(buffer, read);
		}
		WaitForSingleObject(pi.hProcess, INFINITE);

		DWORD exitCode = 0;
		GetExitCodeProcess(pi.hProcess, &exitCode);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
		CloseHandle(readPipe);

		transcript = MSIP::Utf8DecodeUni(output);
		transcript.Replace(_T("\r"), _T(" "));
		transcript.Replace(_T("\n"), _T(" "));
		transcript.Trim();

		if (exitCode != 0) {
			info.Format(_T("Whisper exited with code %lu."), exitCode);
			return false;
		}
		if (transcript.IsEmpty()) {
			info = _T("Whisper returned an empty transcript.");
			return false;
		}

		info = _T("Whisper CLI analysis completed");
		return true;
	}

	UINT RunMediaAnalysisThread(LPVOID pParam)
	{
		MediaAnalysisRequest* request = (MediaAnalysisRequest*)pParam;
		MediaAnalysisResult* result = new MediaAnalysisResult();
		result->rowIndex = request->rowIndex;
		result->callId = request->callId;
		result->samplePath = request->samplePath;
		result->confidence = 0;
		result->scenario = _T("Unknown");
		result->windowMs = request->windowMs;
		result->finalWindow = request->finalWindow;
		result->decisionLatencyMs = 0;

		DWORD startedAt = GetTickCount();
		CString transcript;
		CString info;
		bool transcribed = RunWhisperTranscription(request->samplePath, transcript, info);

		result->decisionLatencyMs = (int)(GetTickCount() - startedAt);
		if (transcribed) {
			CString matchedPhrase;
			int confidence = ScoreVoicemailTranscript(transcript, &matchedPhrase);
			result->transcript = transcript;
			result->confidence = confidence;
			if (confidence >= VOICEMAIL_CONFIDENCE_THRESHOLD) {
				result->scenario = _T("Voicemail");
				result->info.Format(_T("Voicemail detected by Whisper CLI; %s; window=%dms"), matchedPhrase, request->windowMs);
			}
			else {
				result->info.Format(_T("No voicemail phrase detected by Whisper CLI; window=%dms"), request->windowMs);
			}
		}
		else {
			result->transcript = transcript;
			result->info = info;
		}

		if (!::IsWindow(request->hWnd) || !::PostMessage(request->hWnd, WM_BATCH_MEDIA_ANALYSIS_DONE, 0, (LPARAM)result)) {
			delete result;
		}
		delete request;
		return 0;
	}
}

BatchDialer::BatchDialer(CWnd* pParent /*=NULL*/)
	: CBaseDialog(BatchDialer::IDD, pParent)
{
	m_nameIndex = -1;
	m_numberIndex = -1;
	m_activeRow = -1;
	m_activeCallId = PJSUA_INVALID_ID;
	m_mediaRecorderId = PJSUA_INVALID_ID;
	m_mediaRecorderSlot = PJSUA_INVALID_ID;
	m_mediaRecorderCallId = PJSUA_INVALID_ID;
	m_mediaAnalysisRow = -1;
	m_mediaAnalysisInFlight = 0;
	m_waitingForMediaAnalysisBeforeNextCall = false;
	m_pendingVoicemailHangupCallId = PJSUA_INVALID_ID;
	m_pendingVoicemailHangupRetries = 0;
	m_state = BATCH_STATE_EMPTY;

	// Embedded whisper init
	m_whisperInitialized = false;
	m_whisperInitFailed = false;
	m_vmWorkerThread = NULL;
	m_vmWorkerEvent = NULL;
	m_vmWorkerStop = false;
	m_capturePortSlot = PJSUA_INVALID_ID;
	m_capturePort = NULL;
	m_capturePool = NULL;
	m_captureCallId = PJSUA_INVALID_ID;
	InitializeCriticalSection(&m_vmRuntimesCs);

	Create(IDD, pParent);
}

BatchDialer::~BatchDialer()
{
	ShutdownEmbeddedWhisper();
	ClearAllVmRuntimes();
	DeleteCriticalSection(&m_vmRuntimesCs);
}

BOOL BatchDialer::OnInitDialog()
{
	CBaseDialog::OnInitDialog();

	AutoMove(IDC_BATCH_LIST, 0, 0, 100, 100);
	AutoMove(IDC_BATCH_STATUS, 0, 100, 100, 0);
	AutoMove(IDC_BATCH_SUMMARY, 100, 0, 0, 0);

	TranslateDialog(this->m_hWnd);

	m_list.SetExtendedStyle(m_list.GetExtendedStyle() | LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);

	CFont* font = m_list.GetFont();
	LOGFONT lf;
	font->GetLogFont(&lf);
	lf.lfHeight = -MulDiv(12, dpiY, 96);
	font = new CFont();
	font->CreateFontIndirect(&lf);
	m_list.SetFont(font);
	((CEdit*)GetDlgItem(IDC_BATCH_INTERVAL))->SetFont(font);
	((CStatic*)GetDlgItem(IDC_BATCH_SUMMARY))->SetFont(font);
	((CStatic*)GetDlgItem(IDC_BATCH_STATUS))->SetFont(font);

	m_list.InsertColumn(BATCH_COL_LINE, Translate(_T("Line")), LVCFMT_LEFT, 40);
	m_list.InsertColumn(BATCH_COL_NAME, Translate(_T("Name")), LVCFMT_LEFT, 90);
	m_list.InsertColumn(BATCH_COL_NUMBER, Translate(_T("Number")), LVCFMT_LEFT, 110);
	m_list.InsertColumn(BATCH_COL_SIP_CODE, Translate(_T("SIP")), LVCFMT_LEFT, 45);
	m_list.InsertColumn(BATCH_COL_SIP_CLASS, Translate(_T("Class")), LVCFMT_LEFT, 45);
	m_list.InsertColumn(BATCH_COL_SIP_REASON, Translate(_T("Reason")), LVCFMT_LEFT, 105);
	m_list.InsertColumn(BATCH_COL_STATUS, Translate(_T("Status")), LVCFMT_LEFT, 95);
	m_list.InsertColumn(BATCH_COL_SCENARIO, Translate(_T("Scenario")), LVCFMT_LEFT, 80);
	m_list.InsertColumn(BATCH_COL_DURATION, Translate(_T("Duration")), LVCFMT_LEFT, 65);
	m_list.InsertColumn(BATCH_COL_ATTEMPTED_AT, Translate(_T("Attempted At")), LVCFMT_LEFT, 125);
	m_list.InsertColumn(BATCH_COL_INFO, Translate(_T("Info")), LVCFMT_LEFT, 160);

	((CEdit*)GetDlgItem(IDC_BATCH_INTERVAL))->SetWindowText(_T("2"));
	UpdateButtons();
	UpdateSummary();
	UpdateStatusText(Translate(_T("Import a CSV file to begin.")));

	return TRUE;
}

void BatchDialer::PostNcDestroy()
{
	CBaseDialog::PostNcDestroy();
	mainDlg->pageBatchDialer = NULL;
	delete this;
}

void BatchDialer::DoDataExchange(CDataExchange* pDX)
{
	CBaseDialog::DoDataExchange(pDX);
	DDX_Control(pDX, IDC_BATCH_LIST, m_list);
}

BEGIN_MESSAGE_MAP(BatchDialer, CBaseDialog)
	ON_WM_DESTROY()
	ON_WM_TIMER()
	ON_BN_CLICKED(IDOK, OnBnClickedOk)
	ON_BN_CLICKED(IDCANCEL, OnBnClickedCancel)
	ON_BN_CLICKED(IDC_BATCH_IMPORT, OnBnClickedImport)
	ON_BN_CLICKED(IDC_BATCH_START, OnBnClickedStart)
	ON_BN_CLICKED(IDC_BATCH_PAUSE, OnBnClickedPause)
	ON_BN_CLICKED(IDC_BATCH_STOP, OnBnClickedStop)
	ON_BN_CLICKED(IDC_BATCH_EXPORT, OnBnClickedExport)
	ON_MESSAGE(WM_BATCH_MEDIA_ANALYSIS_DONE, OnMediaAnalysisDone)
	ON_MESSAGE(WM_BATCH_EMBEDDED_VM_RESULT, OnEmbeddedVmResult)
END_MESSAGE_MAP()

void BatchDialer::OnDestroy()
{
	KillTimer(IDT_TIMER_BATCH_NEXT);
	KillTimer(IDT_TIMER_BATCH_MEDIA_ANALYSIS);
	KillTimer(IDT_TIMER_BATCH_HANGUP_RETRY);
	StopInMemoryCapture();
	ShutdownEmbeddedWhisper();
	StopMediaAnalysisRecorder(false);
	ClearCampaign();
	CDialog::OnDestroy();
}

void BatchDialer::OnTimer(UINT_PTR TimerVal)
{
	if (TimerVal == IDT_TIMER_BATCH_NEXT) {
		KillTimer(IDT_TIMER_BATCH_NEXT);
		if (m_state == BATCH_STATE_WAITING || m_state == BATCH_STATE_RUNNING) {
			m_state = BATCH_STATE_RUNNING;
			AttemptNextCall();
			return;
		}
	}
	if (TimerVal == IDT_TIMER_BATCH_MEDIA_ANALYSIS) {
		KillTimer(IDT_TIMER_BATCH_MEDIA_ANALYSIS);
		StartMediaAnalysisWindow(false);
		return;
	}
	if (TimerVal == IDT_TIMER_BATCH_HANGUP_RETRY) {
		KillTimer(IDT_TIMER_BATCH_HANGUP_RETRY);
		RetryVoicemailHangup();
		return;
	}
	CDialog::OnTimer(TimerVal);
}

void BatchDialer::OnBnClickedOk()
{
	OnBnClickedStart();
}

void BatchDialer::OnBnClickedCancel()
{
	mainDlg->ShowWindow(SW_HIDE);
}

void BatchDialer::OnBnClickedImport()
{
	if (m_activeCallId != PJSUA_INVALID_ID || m_state == BATCH_STATE_RUNNING || m_state == BATCH_STATE_WAITING) {
		AfxMessageBox(Translate(_T("Pause or stop the current batch before importing a new file.")));
		return;
	}

	CFileDialog dlgFile(TRUE, _T("csv"), 0, OFN_FILEMUSTEXIST | OFN_HIDEREADONLY, _T("CSV Files (*.csv)|*.csv|"), this);
	if (dlgFile.DoModal() == IDOK) {
		LoadCampaign(dlgFile.GetPathName());
	}
}

void BatchDialer::OnBnClickedStart()
{
	if (!m_rows.GetCount()) {
		AfxMessageBox(Translate(_T("Import a CSV file before starting the batch dialer.")));
		return;
	}

	int callsCount = mainDlg->messagesDlg->GetCallsCount(true);
	int allowedCalls = m_activeCallId != PJSUA_INVALID_ID ? 1 : 0;
	if (callsCount > allowedCalls) {
		AfxMessageBox(Translate(_T("Finish the current call before starting the batch dialer.")));
		return;
	}

	if (m_activeCallId == PJSUA_INVALID_ID && !pjsua_acc_is_valid(account) && !pjsua_acc_is_valid(account_local) && !accountSettings.enableLocalAccount) {
		AfxMessageBox(Translate(_T("An active SIP account is required to start the batch dialer.")));
		return;
	}

	if (m_activeCallId == PJSUA_INVALID_ID && !HasPendingRows()) {
		m_state = BATCH_STATE_COMPLETED;
		UpdateButtons();
		UpdateSummary();
		UpdateStatusText(Translate(_T("Campaign finished. No pending numbers remain.")));
		return;
	}

	KillTimer(IDT_TIMER_BATCH_NEXT);
	m_state = BATCH_STATE_RUNNING;
	UpdateButtons();
	UpdateSummary();

	if (m_activeCallId != PJSUA_INVALID_ID) {
		UpdateStatusText(Translate(_T("Batch dialer resumed. Waiting for the current call to finish.")));
		return;
	}

	AttemptNextCall();
}

void BatchDialer::OnBnClickedPause()
{
	if (m_state == BATCH_STATE_RUNNING || m_state == BATCH_STATE_WAITING) {
		KillTimer(IDT_TIMER_BATCH_NEXT);
		m_state = BATCH_STATE_PAUSED;
		UpdateButtons();
		UpdateSummary();
		UpdateStatusText(Translate(_T("Batch dialer paused.")));
	}
}

void BatchDialer::OnBnClickedStop()
{
	if (m_state != BATCH_STATE_EMPTY) {
		KillTimer(IDT_TIMER_BATCH_NEXT);
		KillTimer(IDT_TIMER_BATCH_MEDIA_ANALYSIS);
		KillTimer(IDT_TIMER_BATCH_HANGUP_RETRY);
		StopMediaAnalysisRecorder(false);
		m_waitingForMediaAnalysisBeforeNextCall = false;
		m_pendingVoicemailHangupCallId = PJSUA_INVALID_ID;
		m_pendingVoicemailHangupRetries = 0;
		m_state = BATCH_STATE_STOPPED;
		UpdateButtons();
		UpdateSummary();
		UpdateStatusText(Translate(_T("Batch dialer stopped. The current call was left untouched.")));
	}
}

void BatchDialer::OnBnClickedExport()
{
	if (!m_rows.GetCount()) {
		AfxMessageBox(Translate(_T("There is no batch data to export.")));
		return;
	}

	CString suggestedName = GetSourceFilenameLabel();
	int dotPos = suggestedName.ReverseFind('.');
	if (dotPos != -1) {
		suggestedName = suggestedName.Left(dotPos);
	}
	suggestedName.Append(_T("_results"));

	CFileDialog dlgFile(FALSE, _T("csv"), suggestedName, OFN_PATHMUSTEXIST | OFN_OVERWRITEPROMPT | OFN_HIDEREADONLY, _T("CSV Files (*.csv)|*.csv|"), this);
	if (dlgFile.DoModal() == IDOK) {
		CString filename = dlgFile.GetPathName();
		if (dlgFile.GetFileExt().IsEmpty()) {
			filename.Append(_T(".csv"));
		}
		ExportCampaign(filename);
	}
}

LRESULT BatchDialer::OnMediaAnalysisDone(WPARAM wParam, LPARAM lParam)
{
	UNREFERENCED_PARAMETER(wParam);
	MediaAnalysisResult* result = (MediaAnalysisResult*)lParam;
	if (!result) {
		return 0;
	}

	ApplyMediaAnalysisResult(
		result->rowIndex,
		result->callId,
		result->samplePath,
		result->transcript,
		result->confidence,
		result->scenario,
		result->info,
		result->windowMs,
		result->finalWindow,
		result->decisionLatencyMs
	);
	delete result;
	return 0;
}

void BatchDialer::ClearCampaign()
{
	KillTimer(IDT_TIMER_BATCH_NEXT);
	KillTimer(IDT_TIMER_BATCH_MEDIA_ANALYSIS);
	StopMediaAnalysisRecorder(false);
	for (int i = 0; i < m_rows.GetCount(); ++i) {
		delete m_rows.GetAt(i);
	}
	m_rows.RemoveAll();
	m_sourceHeaders.RemoveAll();
	m_sourceFilename.Empty();
	m_statusMessage.Empty();
	m_nameIndex = -1;
	m_numberIndex = -1;
	m_activeRow = -1;
	m_activeCallId = PJSUA_INVALID_ID;
	m_mediaRecorderId = PJSUA_INVALID_ID;
	m_mediaRecorderSlot = PJSUA_INVALID_ID;
	m_mediaRecorderCallId = PJSUA_INVALID_ID;
	m_mediaAnalysisRow = -1;
	m_mediaAnalysisInFlight = 0;
	m_waitingForMediaAnalysisBeforeNextCall = false;
	m_pendingVoicemailHangupCallId = PJSUA_INVALID_ID;
	m_pendingVoicemailHangupRetries = 0;
	m_state = BATCH_STATE_EMPTY;
	if (::IsWindow(m_list.m_hWnd)) {
		m_list.DeleteAllItems();
	}
}

bool BatchDialer::LoadCampaign(CString filename)
{
	CCSVFile CSVFile;
	CSVFile.SetCodePage(CP_UTF8);
	if (!CSVFile.Open(filename, CCSVFile::modeRead | CFile::typeText | CFile::shareDenyWrite)) {
		AfxMessageBox(Translate(_T("The selected CSV file could not be opened.")));
		return false;
	}

	ClearCampaign();

	CStringArray values;
	bool headerRead = false;
	int lineNumber = 0;
	while (CSVFile.ReadData(values)) {
		if (!headerRead) {
			if (!values.GetCount()) {
				break;
			}
			m_sourceHeaders.Copy(values);
			for (int i = 0; i < m_sourceHeaders.GetCount(); ++i) {
				if (m_numberIndex == -1 && m_sourceHeaders.GetAt(i).CompareNoCase(_T("Number")) == 0) {
					m_numberIndex = i;
				}
				if (m_nameIndex == -1 && m_sourceHeaders.GetAt(i).CompareNoCase(_T("Name")) == 0) {
					m_nameIndex = i;
				}
			}
			headerRead = true;
			continue;
		}

		if (values.GetCount() > m_sourceHeaders.GetCount()) {
			for (int i = m_sourceHeaders.GetCount(); i < values.GetCount(); ++i) {
				CString extraHeader;
				extraHeader.Format(_T("Column%d"), i + 1);
				m_sourceHeaders.Add(extraHeader);
			}
		}

		BatchDialRow* row = new BatchDialRow();
		row->line = ++lineNumber;
		row->sourceValues.Copy(values);
		row->name = GetArrayValue(row->sourceValues, m_nameIndex);
		row->number = GetArrayValue(row->sourceValues, m_numberIndex);
		row->number.Trim();

		if (row->number.IsEmpty()) {
			row->status = _T("Failed");
			row->sipClass = _T("LocalError");
			row->finalStatus = _T("LocalError");
			row->callConnected = _T("No");
			row->detectedScenario = _T("Unknown");
			row->mediaAnalysisStage = _T("Skipped");
			row->resultInfo = _T("Missing number");
		}
		else {
			row->status = _T("Pending");
			row->detectedScenario = _T("Unknown");
		}

		m_rows.Add(row);
		AppendRow(m_rows.GetCount() - 1);
	}
	CSVFile.Close();

	if (!headerRead || m_numberIndex == -1) {
		ClearCampaign();
		AfxMessageBox(Translate(_T("The CSV must contain a Number column.")));
		return false;
	}

	if (!m_rows.GetCount()) {
		ClearCampaign();
		AfxMessageBox(Translate(_T("The CSV file does not contain any data rows.")));
		return false;
	}

	m_sourceFilename = filename;
	m_state = HasPendingRows() ? BATCH_STATE_LOADED : BATCH_STATE_COMPLETED;

	UpdateButtons();
	UpdateSummary();
	if (m_state == BATCH_STATE_COMPLETED) {
		UpdateStatusText(Translate(_T("CSV loaded, but there are no valid numbers to dial.")));
	}
	else {
		CString status;
		status.Format(_T("%s (%s)"), Translate(_T("CSV loaded")), GetSourceFilenameLabel());
		UpdateStatusText(status);
	}

	return true;
}

bool BatchDialer::ExportCampaign(CString filename)
{
	CCSVFile CSVFile;
	CSVFile.SetCodePage(CP_UTF8);
	if (!CSVFile.Open(filename, CCSVFile::modeCreate | CCSVFile::modeWrite | CFile::typeText | CFile::shareExclusive)) {
		AfxMessageBox(Translate(_T("The result CSV could not be created.")));
		return false;
	}

	CStringArray headers;
	headers.Copy(m_sourceHeaders);
	headers.Add(_T("SipCode"));
	headers.Add(_T("SipClass"));
	headers.Add(_T("SipReason"));
	headers.Add(_T("FinalStatus"));
	headers.Add(_T("CallConnected"));
	headers.Add(_T("CallDurationSec"));
	headers.Add(_T("AttemptedAt"));
	headers.Add(_T("ResultInfo"));
	headers.Add(_T("SipHeaders"));
	headers.Add(_T("Q850Cause"));
	headers.Add(_T("SdpPresent"));
	headers.Add(_T("SdpSummary"));
	headers.Add(_T("DetectedScenario"));
	headers.Add(_T("EarlyMediaDetected"));
	headers.Add(_T("PaiPresent"));
	headers.Add(_T("EarlyMediaSipCode"));
	headers.Add(_T("MediaAnalysisStage"));
	headers.Add(_T("MediaTranscript"));
	headers.Add(_T("ScenarioConfidence"));
	headers.Add(_T("AudioSamplePath"));
	headers.Add(_T("MediaEngine"));
	headers.Add(_T("MediaDecisionLatencyMs"));
	headers.Add(_T("HangupRequestedAt"));
	headers.Add(_T("HangupResult"));
	headers.Add(_T("HelperInfo"));
	CSVFile.WriteData(headers);

	for (int i = 0; i < m_rows.GetCount(); ++i) {
		BatchDialRow* row = m_rows.GetAt(i);
		CStringArray values;
		for (int j = 0; j < m_sourceHeaders.GetCount(); ++j) {
			values.Add(GetSourceValue(row, j));
		}
		if (row->sipCode > 0) {
			CString sipCode;
			sipCode.Format(_T("%d"), row->sipCode);
			values.Add(sipCode);
		}
		else {
			values.Add(_T(""));
		}
		values.Add(row->sipClass);
		values.Add(row->sipReason);
		values.Add(row->finalStatus);
		values.Add(row->callConnected);

		if (row->attempted || row->durationSec > 0) {
			CString duration;
			duration.Format(_T("%d"), row->durationSec);
			values.Add(duration);
		}
		else {
			values.Add(_T(""));
		}

		values.Add(row->attemptedAt);
		values.Add(row->resultInfo);
		values.Add(row->sipHeaders);
		values.Add(row->q850Cause);
		values.Add(row->sdpPresent ? _T("Yes") : _T("No"));
		values.Add(row->sdpSummary);
		values.Add(row->detectedScenario);
		values.Add(row->earlyMediaDetected ? _T("Yes") : _T("No"));
		values.Add(row->paiPresent ? _T("Yes") : _T("No"));
		if (row->earlyMediaSipCode > 0) {
			CString earlyCode;
			earlyCode.Format(_T("%d"), row->earlyMediaSipCode);
			values.Add(earlyCode);
		}
		else {
			values.Add(_T(""));
		}
		values.Add(row->mediaAnalysisStage);
		values.Add(row->mediaTranscript);
		if (row->scenarioConfidence > 0) {
			CString confidence;
			confidence.Format(_T("%d"), row->scenarioConfidence);
			values.Add(confidence);
		}
		else {
			values.Add(_T(""));
		}
		values.Add(row->audioSamplePath);
		values.Add(row->mediaEngine);
		if (row->mediaDecisionLatencyMs > 0) {
			CString latency;
			latency.Format(_T("%d"), row->mediaDecisionLatencyMs);
			values.Add(latency);
		}
		else {
			values.Add(_T(""));
		}
		values.Add(row->hangupRequestedAt);
		values.Add(row->hangupResult);
		values.Add(row->helperInfo);
		CSVFile.WriteData(values);
	}

	CSVFile.Close();

	CString status;
	status.Format(_T("%s (%s)"), Translate(_T("Results exported")), filename);
	UpdateStatusText(status);
	return true;
}

void BatchDialer::UpdateButtons()
{
	bool hasRows = m_rows.GetCount() > 0;
	bool pending = HasPendingRows();
	bool canResume = hasRows && (pending || m_activeCallId != PJSUA_INVALID_ID);
	bool running = m_state == BATCH_STATE_RUNNING || m_state == BATCH_STATE_WAITING;
	int activeCalls = mainDlg && mainDlg->messagesDlg ? mainDlg->messagesDlg->GetCallsCount(true) : 0;
	bool hasActiveCalls = activeCalls > 0;
	bool canStart = canResume && !running && activeCalls <= (m_activeCallId != PJSUA_INVALID_ID ? 1 : 0);

	GetDlgItem(IDC_BATCH_IMPORT)->EnableWindow(m_activeCallId == PJSUA_INVALID_ID && !running && !hasActiveCalls);
	GetDlgItem(IDC_BATCH_START)->EnableWindow(canStart);
	GetDlgItem(IDC_BATCH_PAUSE)->EnableWindow(running);
	GetDlgItem(IDC_BATCH_STOP)->EnableWindow(hasRows && m_state != BATCH_STATE_EMPTY && m_state != BATCH_STATE_STOPPED && m_state != BATCH_STATE_COMPLETED);
	GetDlgItem(IDC_BATCH_EXPORT)->EnableWindow(hasRows);
	GetDlgItem(IDC_BATCH_INTERVAL)->EnableWindow(!running && !hasActiveCalls);
}

void BatchDialer::UpdateSummary()
{
	int pending = 0;
	int active = 0;
	int completed = 0;
	int rejected = 0;
	int failed = 0;

	for (int i = 0; i < m_rows.GetCount(); ++i) {
		BatchDialRow* row = m_rows.GetAt(i);
		if (row->status == _T("Pending")) {
			pending++;
		}
		else if (row->status == _T("Dialing")) {
			active++;
		}
		else if (row->callConnected == _T("Yes") || row->status == _T("Answered")) {
			completed++;
		}
		else if (!row->sipClass.IsEmpty() && row->sipClass != _T("2xx")) {
			rejected++;
		}
		else if (row->status == _T("Failed")) {
			failed++;
		}
	}

	CString summary;
	summary.Format(_T("T:%d P:%d A:%d OK:%d SIP-Fail:%d Local:%d"), m_rows.GetCount(), pending, active, completed, rejected, failed);
	((CStatic*)GetDlgItem(IDC_BATCH_SUMMARY))->SetWindowText(summary);
}

void BatchDialer::UpdateStatusText(CString text)
{
	if (!text.IsEmpty()) {
		m_statusMessage = text;
	}
	else {
		switch (m_state) {
		case BATCH_STATE_EMPTY:
			m_statusMessage = Translate(_T("Import a CSV file to begin."));
			break;
		case BATCH_STATE_LOADED:
			m_statusMessage = Translate(_T("Campaign loaded and ready."));
			break;
		case BATCH_STATE_RUNNING:
			m_statusMessage = Translate(_T("Batch dialer running."));
			break;
		case BATCH_STATE_WAITING:
			m_statusMessage = Translate(_T("Waiting for the next call."));
			break;
		case BATCH_STATE_PAUSED:
			m_statusMessage = Translate(_T("Batch dialer paused."));
			break;
		case BATCH_STATE_PAUSED_OTHER:
			m_statusMessage = Translate(_T("Batch dialer paused by another call."));
			break;
		case BATCH_STATE_STOPPED:
			m_statusMessage = Translate(_T("Batch dialer stopped."));
			break;
		case BATCH_STATE_COMPLETED:
			m_statusMessage = Translate(_T("Campaign finished."));
			break;
		}
	}
	((CStatic*)GetDlgItem(IDC_BATCH_STATUS))->SetWindowText(m_statusMessage);
}

void BatchDialer::RefreshRow(int rowIndex)
{
	if (rowIndex < 0 || rowIndex >= m_rows.GetCount()) {
		return;
	}

	BatchDialRow* row = m_rows.GetAt(rowIndex);
	CString value;
	value.Format(_T("%d"), row->line);
	m_list.SetItemText(rowIndex, BATCH_COL_LINE, value);
	m_list.SetItemText(rowIndex, BATCH_COL_NAME, row->name);
	m_list.SetItemText(rowIndex, BATCH_COL_NUMBER, row->number);

	if (row->sipCode > 0) {
		value.Format(_T("%d"), row->sipCode);
	}
	else {
		value.Empty();
	}
	m_list.SetItemText(rowIndex, BATCH_COL_SIP_CODE, value);
	m_list.SetItemText(rowIndex, BATCH_COL_SIP_CLASS, row->sipClass);
	m_list.SetItemText(rowIndex, BATCH_COL_SIP_REASON, row->sipReason);
	m_list.SetItemText(rowIndex, BATCH_COL_STATUS, row->finalStatus.IsEmpty() ? row->status : row->finalStatus);
	m_list.SetItemText(rowIndex, BATCH_COL_SCENARIO, row->detectedScenario);

	if (row->attempted || row->durationSec > 0) {
		value.Format(_T("%d"), row->durationSec);
	}
	else {
		value.Empty();
	}
	m_list.SetItemText(rowIndex, BATCH_COL_DURATION, value);
	m_list.SetItemText(rowIndex, BATCH_COL_ATTEMPTED_AT, row->attemptedAt);
	m_list.SetItemText(rowIndex, BATCH_COL_INFO, row->resultInfo);
}

void BatchDialer::RefreshAllRows()
{
	for (int i = 0; i < m_rows.GetCount(); ++i) {
		RefreshRow(i);
	}
}

void BatchDialer::AppendRow(int rowIndex)
{
	if (rowIndex < 0 || rowIndex >= m_rows.GetCount()) {
		return;
	}
	BatchDialRow* row = m_rows.GetAt(rowIndex);
	CString line;
	line.Format(_T("%d"), row->line);
	int item = m_list.InsertItem(rowIndex, line);
	UNREFERENCED_PARAMETER(item);
	RefreshRow(rowIndex);
}

int BatchDialer::GetIntervalMs()
{
	CString text;
	((CEdit*)GetDlgItem(IDC_BATCH_INTERVAL))->GetWindowText(text);
	text.Trim();

	int seconds = _wtoi(text);
	if (seconds < 0) {
		seconds = 0;
	}
	if (seconds > 3600) {
		seconds = 3600;
	}

	CString normalized;
	normalized.Format(_T("%d"), seconds);
	((CEdit*)GetDlgItem(IDC_BATCH_INTERVAL))->SetWindowText(normalized);

	return seconds == 0 ? 1 : seconds * 1000;
}

int BatchDialer::GetNextPendingRow() const
{
	for (int i = 0; i < m_rows.GetCount(); ++i) {
		if (m_rows.GetAt(i)->status == _T("Pending")) {
			return i;
		}
	}
	return -1;
}

bool BatchDialer::HasPendingRows() const
{
	return GetNextPendingRow() != -1;
}

void BatchDialer::AttemptNextCall()
{
	if (m_state != BATCH_STATE_RUNNING || m_activeCallId != PJSUA_INVALID_ID) {
		UpdateButtons();
		UpdateSummary();
		UpdateStatusText();
		return;
	}

	int rowIndex = GetNextPendingRow();
	if (rowIndex == -1) {
		m_state = BATCH_STATE_COMPLETED;
		UpdateButtons();
		UpdateSummary();
		UpdateStatusText(Translate(_T("Campaign finished.")));
		return;
	}

	BatchDialRow* row = m_rows.GetAt(rowIndex);
	m_activeRow = rowIndex;
	row->status = _T("Dialing");
	row->sipCode = 0;
	row->sipClass.Empty();
	row->sipReason.Empty();
	row->finalStatus = _T("Dialing");
	row->callConnected.Empty();
	row->durationSec = 0;
	row->attemptedAt = GetNowTimestamp();
	row->resultInfo.Empty();
	row->sipHeaders.Empty();
	row->q850Cause.Empty();
	row->sdpPresent = false;
	row->sdpSummary.Empty();
	row->detectedScenario = _T("Unknown");
	row->earlyMediaDetected = false;
	row->paiPresent = false;
	row->earlyMediaSipCode = 0;
	row->mediaAnalysisStage.Empty();
	row->mediaTranscript.Empty();
	row->scenarioConfidence = 0;
	row->audioSamplePath.Empty();
	row->attempted = true;
	RefreshRow(rowIndex);

	pjsua_call_id callId = mainDlg->MakeCallId(row->number, false, false, false, row->name);
	if (callId == PJSUA_INVALID_ID) {
		FinalizeRow(rowIndex, NULL, NULL, true, _T("Call could not be started"));
		m_activeRow = -1;
		m_activeCallId = PJSUA_INVALID_ID;
		ScheduleNextCall();
		return;
	}

	m_activeCallId = callId;

	CString status;
	status.Format(_T("%s %d/%d"), Translate(_T("Dialing row")), row->line, m_rows.GetCount());
	UpdateButtons();
	UpdateSummary();
	UpdateStatusText(status);
}

void BatchDialer::ScheduleNextCall()
{
	KillTimer(IDT_TIMER_BATCH_NEXT);

	if (m_state != BATCH_STATE_RUNNING) {
		UpdateButtons();
		UpdateSummary();
		UpdateStatusText();
		return;
	}

	if (!HasPendingRows()) {
		m_state = BATCH_STATE_COMPLETED;
		UpdateButtons();
		UpdateSummary();
		UpdateStatusText(Translate(_T("Campaign finished.")));
		return;
	}

	m_state = BATCH_STATE_WAITING;
	SetTimer(IDT_TIMER_BATCH_NEXT, GetIntervalMs(), NULL);
	UpdateButtons();
	UpdateSummary();
	UpdateStatusText(Translate(_T("Waiting for the next call.")));
}

void BatchDialer::PauseForOtherCall(CString reason)
{
	if (m_state != BATCH_STATE_RUNNING && m_state != BATCH_STATE_WAITING) {
		return;
	}

	KillTimer(IDT_TIMER_BATCH_NEXT);
	m_state = BATCH_STATE_PAUSED_OTHER;
	UpdateButtons();
	UpdateSummary();
	UpdateStatusText(reason);
}

void BatchDialer::FinalizeRow(int rowIndex, const pjsua_call_info* call_info, call_user_data* user_data, bool localError, CString localErrorInfo)
{
	if (rowIndex < 0 || rowIndex >= m_rows.GetCount()) {
		return;
	}

	BatchDialRow* row = m_rows.GetAt(rowIndex);
	bool connected = HasConnected(call_info);
	if (localError) {
		row->sipCode = 0;
		row->sipClass = _T("LocalError");
		row->sipReason.Empty();
		row->finalStatus = _T("LocalError");
		row->status = _T("Failed");
		row->callConnected = _T("No");
		row->durationSec = 0;
		row->resultInfo = localErrorInfo;
	}
	else if (call_info) {
		CString sipReason = row->sipReason;
		CString callInfoReason = MSIP::PjToStr(&call_info->last_status_text, true);
		callInfoReason.Trim();
		if (!callInfoReason.IsEmpty()) {
			sipReason = callInfoReason;
		}
		if (call_info->last_status > 0) {
			ApplySipClassification(row, call_info->last_status, sipReason, connected);
		}
		else if (row->sipCode > 0) {
			ApplySipClassification(row, row->sipCode, row->sipReason, connected);
		}
		else {
			row->sipClass = _T("LocalError");
			row->sipReason.Empty();
			row->finalStatus = _T("NoFinalResponse");
			row->status = row->finalStatus;
			row->callConnected = YesNo(connected);
		}
		row->durationSec = msip_get_duration((pj_time_val*)&call_info->connect_duration);
		row->resultInfo = BuildCallResultInfo(row, call_info, user_data);
	}

	if (row->detectedScenario == _T("Voicemail")) {
		row->finalStatus = _T("Voicemail");
		row->status = _T("Voicemail");
	}

	if (row->attemptedAt.IsEmpty()) {
		row->attemptedAt = GetNowTimestamp();
	}
	row->attempted = true;
	RefreshRow(rowIndex);
}

void BatchDialer::ApplySipClassification(BatchDialRow* row, int sipCode, CString sipReason, bool connected) const
{
	if (!row) {
		return;
	}

	row->sipCode = sipCode;
	row->sipReason = sipReason;
	row->callConnected = YesNo(connected);

	if (sipCode > 0) {
		row->sipClass.Format(_T("%dxx"), sipCode / 100);
	}
	else {
		row->sipClass = _T("LocalError");
		row->finalStatus = _T("LocalError");
		row->status = _T("Failed");
		return;
	}

	switch (sipCode) {
	case 200:
		row->finalStatus = connected ? _T("Answered") : _T("OK");
		break;
	case 404:
	case 484:
		row->finalStatus = _T("InvalidNumber");
		break;
	case 480:
	case 408:
		row->finalStatus = _T("Unavailable");
		break;
	case 486:
	case 600:
		row->finalStatus = _T("Busy");
		break;
	case 487:
		row->finalStatus = _T("Canceled/Terminated");
		break;
	case 500:
	case 502:
	case 503:
	case 504:
		row->finalStatus = _T("NetworkOrServerFailure");
		break;
	case 603:
		row->finalStatus = _T("Declined");
		break;
	default:
		if (sipCode >= 200 && sipCode < 300) {
			row->finalStatus = connected ? _T("Answered") : _T("Completed");
		}
		else if (sipCode >= 300 && sipCode < 400) {
			row->finalStatus = _T("Redirect");
		}
		else if (sipCode >= 400 && sipCode < 500) {
			row->finalStatus = _T("Client/DestinationFailure");
		}
		else if (sipCode >= 500 && sipCode < 600) {
			row->finalStatus = _T("Server/NetworkFailure");
		}
		else if (sipCode >= 600 && sipCode < 700) {
			row->finalStatus = _T("GlobalFailure");
		}
		else {
			row->finalStatus = _T("SIPFailure");
		}
		break;
	}

	row->status = row->finalStatus;
}

CString BatchDialer::BuildCallResultInfo(const BatchDialRow* row, const pjsua_call_info* call_info, call_user_data* user_data) const
{
	if (!call_info) {
		return _T("");
	}

	if (row && row->detectedScenario == _T("Voicemail")) {
		CString result = row->resultInfo;
		if (!row->mediaAnalysisStage.IsEmpty()) {
			AppendDiagnosticPart(result, _T("MediaAnalysis"), row->mediaAnalysisStage);
		}
		if (row->scenarioConfidence > 0) {
			CString confidence;
			confidence.Format(_T("%d"), row->scenarioConfidence);
			AppendDiagnosticPart(result, _T("ScenarioConfidence"), confidence);
		}
		if (!row->mediaTranscript.IsEmpty()) {
			AppendDiagnosticPart(result, _T("Transcript"), row->mediaTranscript);
		}
		if (!result.IsEmpty()) {
			return result;
		}
		return _T("Voicemail detected in early media");
	}

	if (HasConnected(call_info)) {
		return _T("Call connected and ended");
	}

	if (call_info->last_status == 487 && user_data) {
		CString reason;
		user_data->CS.Lock();
		reason = user_data->reason;
		user_data->CS.Unlock();
		if (!reason.IsEmpty()) {
			return reason;
		}
	}

	CString result;
	if (row) {
		if (!row->q850Cause.IsEmpty()) {
			AppendDiagnosticPart(result, _T("Q850"), row->q850Cause);
		}
		if (!row->sipHeaders.IsEmpty()) {
			AppendDiagnosticPart(result, _T("Headers"), row->sipHeaders);
		}
		if (!row->sdpSummary.IsEmpty()) {
			AppendDiagnosticPart(result, _T("SDP"), row->sdpSummary);
		}
		if (!row->mediaAnalysisStage.IsEmpty()) {
			AppendDiagnosticPart(result, _T("MediaAnalysis"), row->mediaAnalysisStage);
		}
		if (row->scenarioConfidence > 0) {
			CString confidence;
			confidence.Format(_T("%d"), row->scenarioConfidence);
			AppendDiagnosticPart(result, _T("ScenarioConfidence"), confidence);
		}
		if (!row->sipReason.IsEmpty()) {
			AppendDiagnosticPart(result, _T("Reason"), row->sipReason);
		}
	}

	if (!result.IsEmpty()) {
		return result;
	}

	CString text = MSIP::PjToStr(&call_info->last_status_text, true);
	text.Trim();
	if (!text.IsEmpty()) {
		return text;
	}

	return _T("No final SIP reason available");
}

CString BatchDialer::ExtractHeaderValue(pjsip_msg* msg, const char* name, int len) const
{
	if (!msg || !name || len <= 0) {
		return _T("");
	}
	pj_str_t headerName = { (char*)name, len };
	pjsip_generic_string_hdr* header = (pjsip_generic_string_hdr*)pjsip_msg_find_hdr_by_name(msg, &headerName, NULL);
	if (!header) {
		return _T("");
	}
	CString value = MSIP::PjToStr(&header->hvalue, true);
	value.Trim();
	return value;
}

CString BatchDialer::ExtractQ850Cause(CString reasonHeader) const
{
	int q850Pos = reasonHeader.Find(_T("Q.850"));
	if (q850Pos == -1) {
		return _T("");
	}

	CString value = reasonHeader.Mid(q850Pos);
	int causePos = value.Find(_T("cause="));
	if (causePos == -1) {
		return _T("");
	}

	value = value.Mid(causePos + 6);
	int endPos = value.FindOneOf(_T("; \t\r\n"));
	if (endPos != -1) {
		value = value.Left(endPos);
	}
	value.Trim(_T(" \""));
	return value;
}

CString BatchDialer::BuildSdpSummary(CString sdp) const
{
	CString summary;
	CString codecs;
	CString direction;
	bool hasAudio = HasActiveAudioInSdp(sdp) || sdp.Find(_T("\nm=audio")) != -1 || sdp.Find(_T("\rm=audio")) != -1 || sdp.Left(7) == _T("m=audio");

	if (sdp.Find(_T("a=sendonly")) != -1) {
		direction = _T("sendonly");
	}
	else if (sdp.Find(_T("a=recvonly")) != -1) {
		direction = _T("recvonly");
	}
	else if (sdp.Find(_T("a=inactive")) != -1) {
		direction = _T("inactive");
	}
	else if (sdp.Find(_T("a=sendrecv")) != -1) {
		direction = _T("sendrecv");
	}

	int pos = 0;
	while ((pos = sdp.Find(_T("a=rtpmap:"), pos)) != -1) {
		int lineEnd = sdp.Find(_T("\n"), pos);
		CString line = lineEnd == -1 ? sdp.Mid(pos) : sdp.Mid(pos, lineEnd - pos);
		line.Trim();
		int spacePos = line.Find(_T(" "));
		if (spacePos != -1) {
			CString codec = line.Mid(spacePos + 1);
			codec.Trim();
			if (!codec.IsEmpty() && codecs.Find(codec) == -1) {
				if (!codecs.IsEmpty()) {
					codecs.Append(_T(","));
				}
				codecs.Append(codec);
			}
		}
		pos += 9;
	}

	AppendDiagnosticPart(summary, _T("audio"), hasAudio ? _T("yes") : _T("no"));
	AppendDiagnosticPart(summary, _T("dir"), direction);
	AppendDiagnosticPart(summary, _T("codecs"), codecs);
	return summary;
}

bool BatchDialer::HasActiveAudioInSdp(CString sdp) const
{
	CString normalized = sdp;
	normalized.MakeLower();

	bool hasAudio = normalized.Find(_T("\nm=audio")) != -1
		|| normalized.Find(_T("\rm=audio")) != -1
		|| normalized.Left(7) == _T("m=audio");
	if (!hasAudio) {
		return false;
	}

	return normalized.Find(_T("a=inactive")) == -1;
}

void BatchDialer::CaptureSipDiagnostics(BatchDialRow* row, pjsip_rx_data* rdata, int statusCode, const pj_str_t* statusText)
{
	if (!row || !rdata || !rdata->msg_info.msg) {
		return;
	}

	if (statusCode >= 200) {
		CString reason = statusText ? MSIP::PjToStr(statusText, true) : _T("");
		reason.Trim();
		ApplySipClassification(row, statusCode, reason, false);
	}
	else if (statusCode > 0 && row->sipReason.IsEmpty() && statusText) {
		CString reason = MSIP::PjToStr(statusText, true);
		reason.Trim();
		if (!reason.IsEmpty()) {
			row->sipReason = reason;
		}
	}

	CString headers;
	CString reasonHeader = ExtractHeaderValue(rdata->msg_info.msg, "Reason", 6);
	CString warningHeader = ExtractHeaderValue(rdata->msg_info.msg, "Warning", 7);
	CString userAgentHeader = ExtractHeaderValue(rdata->msg_info.msg, "User-Agent", 10);
	CString serverHeader = ExtractHeaderValue(rdata->msg_info.msg, "Server", 6);
	CString diversionHeader = ExtractHeaderValue(rdata->msg_info.msg, "Diversion", 9);
	CString paiHeader = ExtractHeaderValue(rdata->msg_info.msg, "P-Asserted-Identity", 19);

	AppendDiagnosticPart(headers, _T("Reason"), reasonHeader);
	AppendDiagnosticPart(headers, _T("Warning"), warningHeader);
	AppendDiagnosticPart(headers, _T("User-Agent"), userAgentHeader);
	AppendDiagnosticPart(headers, _T("Server"), serverHeader);
	AppendDiagnosticPart(headers, _T("Diversion"), diversionHeader);
	AppendDiagnosticPart(headers, _T("P-Asserted-Identity"), paiHeader);
	if (!paiHeader.IsEmpty()) {
		row->paiPresent = true;
	}

	if (!headers.IsEmpty()) {
		row->sipHeaders = headers;
	}
	if (!reasonHeader.IsEmpty()) {
		CString cause = ExtractQ850Cause(reasonHeader);
		if (!cause.IsEmpty()) {
			row->q850Cause = cause;
		}
	}

	pjsip_msg_body* body = rdata->msg_info.msg->body;
	if (body && body->len
		&& pj_strcmp2(&body->content_type.type, "application") == 0
		&& pj_strcmp2(&body->content_type.subtype, "sdp") == 0) {
		CStringA sdpA((const char*)body->data, (int)body->len);
		CString sdp = MSIP::Utf8DecodeUni(sdpA);
		row->sdpPresent = true;
		row->sdpSummary = BuildSdpSummary(sdp);
		if (statusCode > 100 && statusCode < 200 && HasActiveAudioInSdp(sdp)) {
			row->earlyMediaDetected = true;
			if (!paiHeader.IsEmpty()) {
				row->paiPresent = true;
			}
			row->earlyMediaSipCode = statusCode;
			if (row->mediaAnalysisStage.IsEmpty()) {
				row->mediaAnalysisStage = _T("EarlyMediaCandidate");
			}
		}
		if (row->detectedScenario.IsEmpty()) {
			row->detectedScenario = _T("Unknown");
		}
	}
}

bool BatchDialer::HasWhisperRuntime(CString* exePath, CString* modelPath) const
{
	return FindWhisperRuntime(exePath, modelPath);
}

CString BatchDialer::CreateMediaSamplePath(int rowIndex) const
{
	TCHAR tempPath[MAX_PATH];
	if (!GetTempPath(MAX_PATH, tempPath)) {
		return _T("");
	}

	CString folder(tempPath);
	if (folder.Right(1) != _T("\\")) {
		folder.Append(_T("\\"));
	}
	folder.Append(_T("MicroSIPBatchDialer"));
	CreateDirectory(folder, NULL);

	CTime now = CTime::GetCurrentTime();
	CString filename;
	filename.Format(_T("%s\\early_media_%04d_%ld.wav"), folder, rowIndex + 1, (long)now.GetTime());
	return filename;
}

bool BatchDialer::StartMediaAnalysisRecorder(int rowIndex, const pjsua_call_info* call_info)
{
	if (!call_info || rowIndex < 0 || rowIndex >= m_rows.GetCount()) {
		return false;
	}
	if (m_mediaRecorderId != PJSUA_INVALID_ID) {
		return false;
	}
	if (call_info->id != m_activeCallId || call_info->conf_slot == PJSUA_INVALID_ID) {
		return false;
	}

	BatchDialRow* row = m_rows.GetAt(rowIndex);
	if (!row->earlyMediaDetected
		|| row->mediaAnalysisStage == _T("Analyzing")
		|| row->mediaAnalysisStage == _T("Recording")
		|| row->mediaAnalysisStage == _T("WhisperUnavailable")
		|| row->mediaAnalysisStage == _T("RecorderError")
		|| row->mediaAnalysisStage == _T("Completed")
		|| row->mediaAnalysisStage == _T("Detected")) {
		return false;
	}

	CString exePath;
	CString modelPath;
	if (!HasWhisperRuntime(&exePath, &modelPath)) {
		row->mediaAnalysisStage = _T("WhisperUnavailable");
		row->helperInfo = _T("Whisper runtime not found. Put whisper-cli.exe, whisper DLLs and Models\\ggml-base-q5_1.bin next to microsip.exe.");
		row->resultInfo = row->helperInfo;
		RefreshRow(rowIndex);
		return false;
	}

	row->audioSamplePath = CreateMediaSamplePath(rowIndex);
	if (row->audioSamplePath.IsEmpty()) {
		row->mediaAnalysisStage = _T("RecorderError");
		row->resultInfo = _T("Could not create WAV sample path.");
		RefreshRow(rowIndex);
		return false;
	}

	CString samplePath = row->audioSamplePath;
	char* samplePathPj = MSIP::WideCharToPjStr(samplePath);
	pjsua_recorder_id recorderId = PJSUA_INVALID_ID;
	pj_status_t status = pjsua_recorder_create(&pj_str(samplePathPj), 0, NULL, -1, 0, &recorderId);
	if (status != PJ_SUCCESS || recorderId == PJSUA_INVALID_ID) {
		row->mediaAnalysisStage = _T("RecorderError");
		row->resultInfo.Format(_T("Could not create early media WAV recorder: %s"), MSIP::GetErrorMessage(status));
		RefreshRow(rowIndex);
		return false;
	}

	pjsua_conf_port_id recorderSlot = pjsua_recorder_get_conf_port(recorderId);
	if (recorderSlot == PJSUA_INVALID_ID || pjsua_conf_connect(call_info->conf_slot, recorderSlot) != PJ_SUCCESS) {
		pjsua_recorder_destroy(recorderId);
		row->mediaAnalysisStage = _T("RecorderError");
		row->resultInfo = _T("Could not connect remote audio to early media WAV recorder.");
		RefreshRow(rowIndex);
		return false;
	}

	m_mediaRecorderId = recorderId;
	m_mediaRecorderSlot = recorderSlot;
	m_mediaRecorderCallId = call_info->id;
	m_mediaAnalysisRow = rowIndex;
	row->mediaAnalysisStage = _T("Recording");
	KillTimer(IDT_TIMER_BATCH_MEDIA_ANALYSIS);
	ScheduleMediaAnalysisWindow();
	RefreshRow(rowIndex);
	UpdateStatusText(Translate(_T("Recording early media for voicemail detection.")));
	return true;
}

void BatchDialer::StopMediaAnalysisRecorder(bool analyze)
{
	if (m_mediaRecorderId == PJSUA_INVALID_ID) {
		return;
	}

	int rowIndex = m_mediaAnalysisRow;
	pjsua_call_id callId = m_mediaRecorderCallId;
	CString samplePath;
	if (rowIndex >= 0 && rowIndex < m_rows.GetCount()) {
		samplePath = m_rows.GetAt(rowIndex)->audioSamplePath;
	}

	if (is_pjsua_running()) {
		if (m_mediaRecorderSlot != PJSUA_INVALID_ID && callId != PJSUA_INVALID_ID) {
			pjsua_call_info callInfo;
			if (pjsua_call_get_info(callId, &callInfo) == PJ_SUCCESS && callInfo.conf_slot != PJSUA_INVALID_ID) {
				pjsua_conf_disconnect(callInfo.conf_slot, m_mediaRecorderSlot);
			}
		}
		pjsua_recorder_destroy(m_mediaRecorderId);
	}

	m_mediaRecorderId = PJSUA_INVALID_ID;
	m_mediaRecorderSlot = PJSUA_INVALID_ID;
	m_mediaRecorderCallId = PJSUA_INVALID_ID;
	m_mediaAnalysisRow = -1;

	if (analyze && rowIndex >= 0 && rowIndex < m_rows.GetCount() && !samplePath.IsEmpty()) {
		m_rows.GetAt(rowIndex)->mediaAnalysisStage = _T("Analyzing");
		RefreshRow(rowIndex);
		StartWhisperAnalysis(rowIndex, callId, samplePath, MEDIA_ANALYSIS_WINDOWS_MS[(sizeof(MEDIA_ANALYSIS_WINDOWS_MS) / sizeof(MEDIA_ANALYSIS_WINDOWS_MS[0])) - 1], true);
	}
	else if (!analyze && rowIndex >= 0 && rowIndex < m_rows.GetCount()) {
		BatchDialRow* row = m_rows.GetAt(rowIndex);
		if (row->detectedScenario != _T("Voicemail")
			&& (row->mediaAnalysisStage == _T("Recording")
				|| row->mediaAnalysisStage == _T("Listening")
				|| row->mediaAnalysisStage == _T("Analyzing"))) {
			if (!row->helperInfo.IsEmpty() && row->scenarioConfidence == 0 && row->mediaTranscript.IsEmpty()) {
				row->mediaAnalysisStage = _T("AnalysisError");
			}
			else {
				row->mediaAnalysisStage = _T("Completed");
			}
			RefreshRow(rowIndex);
		}
	}
}

void BatchDialer::ScheduleMediaAnalysisWindow()
{
	if (m_mediaAnalysisRow < 0 || m_mediaAnalysisRow >= m_rows.GetCount() || m_mediaRecorderId == PJSUA_INVALID_ID) {
		return;
	}
	KillTimer(IDT_TIMER_BATCH_MEDIA_ANALYSIS);
	SetTimer(IDT_TIMER_BATCH_MEDIA_ANALYSIS, MEDIA_ANALYSIS_WINDOWS_MS[(sizeof(MEDIA_ANALYSIS_WINDOWS_MS) / sizeof(MEDIA_ANALYSIS_WINDOWS_MS[0])) - 1], NULL);
}

void BatchDialer::StartMediaAnalysisWindow(bool finalWindow)
{
	UNREFERENCED_PARAMETER(finalWindow);
	StopMediaAnalysisRecorder(true);
}

void BatchDialer::StartWhisperAnalysis(int rowIndex, pjsua_call_id callId, CString samplePath, int windowMs, bool finalWindow)
{
	if (rowIndex < 0 || rowIndex >= m_rows.GetCount() || samplePath.IsEmpty()) {
		return;
	}

	MediaAnalysisRequest* request = new MediaAnalysisRequest();
	request->hWnd = m_hWnd;
	request->rowIndex = rowIndex;
	request->callId = callId;
	request->samplePath = samplePath;
	request->windowMs = windowMs;
	request->finalWindow = finalWindow;
	m_mediaAnalysisInFlight++;
	if (!AfxBeginThread(RunMediaAnalysisThread, request)) {
		if (m_mediaAnalysisInFlight > 0) {
			m_mediaAnalysisInFlight--;
		}
		delete request;
		BatchDialRow* row = m_rows.GetAt(rowIndex);
		row->mediaAnalysisStage = _T("AnalysisError");
		row->resultInfo = _T("Could not start Whisper analysis thread.");
		RefreshRow(rowIndex);
	}
}

void BatchDialer::ApplyMediaAnalysisResult(int rowIndex, pjsua_call_id callId, CString samplePath, CString transcript, int confidence, CString scenario, CString info, int windowMs, bool finalWindow, int decisionLatencyMs)
{
	if (m_mediaAnalysisInFlight > 0) {
		m_mediaAnalysisInFlight--;
	}
	if (rowIndex < 0 || rowIndex >= m_rows.GetCount()) {
		return;
	}

	BatchDialRow* row = m_rows.GetAt(rowIndex);
	if (!samplePath.IsEmpty() && row->audioSamplePath != samplePath) {
		return;
	}
	row->audioSamplePath = samplePath;
	row->mediaTranscript = transcript;
	row->scenarioConfidence = confidence;
	row->mediaDecisionLatencyMs = decisionLatencyMs;
	if (!info.IsEmpty()) {
		row->helperInfo = info;
	}
	if (scenario == _T("Voicemail")) {
		row->mediaAnalysisStage = _T("Detected");
	}
	else if (transcript.IsEmpty() && !info.IsEmpty() && info.Find(_T("runtime not found")) != -1) {
		row->mediaAnalysisStage = _T("WhisperUnavailable");
	}
	else if (transcript.IsEmpty() && !info.IsEmpty() && finalWindow) {
		row->mediaAnalysisStage = _T("AnalysisError");
	}
	else {
		row->mediaAnalysisStage = (finalWindow || m_mediaRecorderId == PJSUA_INVALID_ID) ? _T("Completed") : _T("Listening");
	}
	if (!scenario.IsEmpty()) {
		row->detectedScenario = scenario;
	}
	if (!info.IsEmpty() && (scenario == _T("Voicemail") || finalWindow || m_mediaRecorderId == PJSUA_INVALID_ID)) {
		if (!row->resultInfo.IsEmpty()) {
			row->resultInfo.Append(_T("; "));
		}
		row->resultInfo.Append(info);
	}

	if (scenario == _T("Voicemail") && confidence >= VOICEMAIL_CONFIDENCE_THRESHOLD) {
		row->detectedScenario = _T("Voicemail");
		row->finalStatus = _T("Voicemail");
		row->status = _T("Voicemail");
		KillTimer(IDT_TIMER_BATCH_MEDIA_ANALYSIS);
		if (m_mediaRecorderCallId == callId) {
			StopMediaAnalysisRecorder(false);
		}
		CString hangupInfo;
		row->hangupRequestedAt = GetNowTimestamp();
		bool hangupSent = HangupVoicemailCall(rowIndex, callId, hangupInfo);
		row->hangupResult = hangupInfo;
		AppendDiagnosticPart(row->resultInfo, hangupSent ? _T("Hangup") : _T("HangupSkipped"), hangupInfo);
		QueueVoicemailHangupRetry(callId);
	}
	else if (scenario != _T("Voicemail")
		&& row->mediaAnalysisStage != _T("WhisperUnavailable")
		&& row->mediaAnalysisStage != _T("AnalysisError")
		&& !finalWindow
		&& m_mediaRecorderId != PJSUA_INVALID_ID
		&& callId == m_mediaRecorderCallId) {
		CString status;
		status.Format(_T("Listening for voicemail greeting (%d ms analyzed)."), windowMs);
		UpdateStatusText(status);
		ScheduleMediaAnalysisWindow();
	}

	RefreshRow(rowIndex);
	UpdateSummary();
	ContinueAfterMediaAnalysisIfReady();
}

bool BatchDialer::HangupVoicemailCall(int rowIndex, pjsua_call_id preferredCallId, CString& info)
{
	info.Empty();
	if (!is_pjsua_running()) {
		info = _T("PJSUA not running");
		return false;
	}

	pjsua_call_id candidates[2] = { preferredCallId, PJSUA_INVALID_ID };
	if (rowIndex == m_activeRow) {
		candidates[1] = m_activeCallId;
	}

	CString lastError;
	for (int i = 0; i < 2; ++i) {
		pjsua_call_id callId = candidates[i];
		if (callId == PJSUA_INVALID_ID) {
			continue;
		}
		if (i == 1 && callId == candidates[0]) {
			continue;
		}

		pjsua_call_info callInfo;
		pj_status_t infoStatus = pjsua_call_get_info(callId, &callInfo);
		if (infoStatus != PJ_SUCCESS) {
			lastError.Format(_T("call_id=%d get_info failed: %s"), callId, MSIP::GetErrorMessage(infoStatus));
			continue;
		}
		if (callInfo.state == PJSIP_INV_STATE_DISCONNECTED) {
			lastError.Format(_T("call_id=%d already disconnected"), callId);
			continue;
		}

		if (callInfo.conf_slot != PJSUA_INVALID_ID) {
			pjsua_conf_disconnect(callInfo.conf_slot, 0);
			pjsua_conf_disconnect(0, callInfo.conf_slot);
		}

		pj_status_t hangupStatus = pjsua_call_hangup(callId, 0, NULL, NULL);
		if (mainDlg && ::IsWindow(mainDlg->m_hWnd)) {
			mainDlg->PostMessage(UM_CALL_HANGUP, (WPARAM)callId, 0);
		}
		CString stateText = MSIP::PjToStr(&callInfo.state_text, true);
		stateText.Trim();
		if (hangupStatus == PJ_SUCCESS) {
			call_user_data* userData = (call_user_data*)pjsua_call_get_user_data(callId);
			if (mainDlg && mainDlg->messagesDlg) {
				mainDlg->messagesDlg->OnEndCall(&callInfo, userData);
			}
			info.Format(_T("requested call_id=%d state=%s"), callId, stateText.IsEmpty() ? _T("?") : stateText);
			return true;
		}

		lastError.Format(_T("call_id=%d state=%s hangup failed: %s"),
			callId,
			stateText.IsEmpty() ? _T("?") : stateText,
			MSIP::GetErrorMessage(hangupStatus)
		);
	}

	if (lastError.IsEmpty()) {
		lastError.Format(_T("no active batch call; preferred=%d active=%d activeRow=%d resultRow=%d"),
			preferredCallId,
			m_activeCallId,
			m_activeRow,
			rowIndex
		);
	}
	info = lastError;
	return false;
}

void BatchDialer::QueueVoicemailHangupRetry(pjsua_call_id callId)
{
	if (callId == PJSUA_INVALID_ID) {
		return;
	}
	m_pendingVoicemailHangupCallId = callId;
	m_pendingVoicemailHangupRetries = 0;
	KillTimer(IDT_TIMER_BATCH_HANGUP_RETRY);
	SetTimer(IDT_TIMER_BATCH_HANGUP_RETRY, 500, NULL);
}

void BatchDialer::RetryVoicemailHangup()
{
	if (m_pendingVoicemailHangupCallId == PJSUA_INVALID_ID || !is_pjsua_running()) {
		m_pendingVoicemailHangupCallId = PJSUA_INVALID_ID;
		return;
	}

	pjsua_call_info callInfo;
	if (pjsua_call_get_info(m_pendingVoicemailHangupCallId, &callInfo) != PJ_SUCCESS || callInfo.state == PJSIP_INV_STATE_DISCONNECTED) {
		m_pendingVoicemailHangupCallId = PJSUA_INVALID_ID;
		m_pendingVoicemailHangupRetries = 0;
		return;
	}

	if (mainDlg && ::IsWindow(mainDlg->m_hWnd)) {
		mainDlg->PostMessage(UM_CALL_HANGUP, (WPARAM)m_pendingVoicemailHangupCallId, 0);
	}
	pjsua_call_hangup(m_pendingVoicemailHangupCallId, 0, NULL, NULL);

	m_pendingVoicemailHangupRetries++;
	if (m_pendingVoicemailHangupRetries < 8) {
		SetTimer(IDT_TIMER_BATCH_HANGUP_RETRY, 500, NULL);
	}
	else {
		m_pendingVoicemailHangupCallId = PJSUA_INVALID_ID;
		m_pendingVoicemailHangupRetries = 0;
	}
}

void BatchDialer::ContinueAfterMediaAnalysisIfReady()
{
	if (!m_waitingForMediaAnalysisBeforeNextCall) {
		return;
	}

	m_waitingForMediaAnalysisBeforeNextCall = false;
	if (m_activeCallId != PJSUA_INVALID_ID || m_state != BATCH_STATE_WAITING) {
		return;
	}

	if (HasPendingRows()) {
		m_state = BATCH_STATE_RUNNING;
		ScheduleNextCall();
		return;
	}

	if (m_state != BATCH_STATE_STOPPED) {
		m_state = BATCH_STATE_COMPLETED;
		UpdateButtons();
		UpdateSummary();
		UpdateStatusText(Translate(_T("Campaign finished.")));
	}
}

CString BatchDialer::GetSourceValue(const BatchDialRow* row, int index) const
{
	if (!row) {
		return _T("");
	}
	return GetArrayValue(row->sourceValues, index);
}

CString BatchDialer::GetSourceFilenameLabel() const
{
	int slashPos = m_sourceFilename.ReverseFind('\\');
	if (slashPos == -1) {
		return m_sourceFilename;
	}
	return m_sourceFilename.Mid(slashPos + 1);
}

bool BatchDialer::IsSessionActive() const
{
	return m_state == BATCH_STATE_RUNNING || m_state == BATCH_STATE_WAITING;
}

void BatchDialer::OnCallState(pjsua_call_info* call_info, call_user_data* user_data)
{
	UNREFERENCED_PARAMETER(user_data);
	if (!call_info || !m_rows.GetCount()) {
		return;
	}

	if (IsSessionActive() && call_info->state != PJSIP_INV_STATE_DISCONNECTED) {
		if (m_activeCallId != PJSUA_INVALID_ID) {
			if (call_info->id != m_activeCallId) {
				PauseForOtherCall(Translate(_T("Batch dialer paused by another call.")));
			}
		}
		else {
			PauseForOtherCall(Translate(_T("Batch dialer paused by another call.")));
		}
	}
}

void BatchDialer::OnCallMediaState(pjsua_call_info* call_info, call_user_data* user_data)
{
	UNREFERENCED_PARAMETER(user_data);
	if (!call_info || call_info->id != m_activeCallId || m_activeRow < 0 || m_activeRow >= m_rows.GetCount()) {
		return;
	}

	if (call_info->media_status != PJSUA_CALL_MEDIA_ACTIVE) {
		return;
	}

	BatchDialRow* row = m_rows.GetAt(m_activeRow);

	// Always attempt embedded whisper capture when media becomes active for batch calls.
	// Don't gate on earlyMediaDetected — media can become active at any point.
	if (IsEmbeddedWhisperReady() && row->detectedScenario != _T("Voicemail")) {
		if (m_captureCallId != call_info->id) {
			VmDetectionRuntime& rt = GetOrCreateVmRuntime(call_info->id, m_activeRow);
			rt.Reset(call_info->id, m_activeRow);
			rt.remoteAudioActive = true;
			rt.mediaStartTick = GetTickCount();
			rt.state = VM_STATE_MEDIA_ACTIVE;
			StartInMemoryCapture(call_info->id, call_info);
			row->mediaEngine = _T("EmbeddedWhisper");
			row->mediaAnalysisStage = _T("Capturing");
			RefreshRow(m_activeRow);
		}
	}
	else if (row->earlyMediaDetected && row->detectedScenario != _T("Voicemail")) {
		// Fallback to legacy CLI pipeline
		StartMediaAnalysisRecorder(m_activeRow, call_info);
	}
}

void BatchDialer::OnSipTransactionState(pjsua_call_id call_id, pjsip_rx_data* rdata, int statusCode, const pj_str_t* statusText)
{
	if (call_id != m_activeCallId || m_activeRow < 0 || m_activeRow >= m_rows.GetCount()) {
		return;
	}

	BatchDialRow* row = m_rows.GetAt(m_activeRow);
	CaptureSipDiagnostics(row, rdata, statusCode, statusText);

	// Embedded whisper: set up SIP score on ANY 1xx/2xx with SDP, not just earlyMediaDetected
	if (IsEmbeddedWhisperReady() && row->detectedScenario != _T("Voicemail")) {
		VmDetectionRuntime& rt = GetOrCreateVmRuntime(call_id, m_activeRow);

		// Score SIP signals
		if (!rt.has1xxWithSdp && row->sdpPresent && statusCode > 100 && statusCode < 200) {
			rt.has1xxWithSdp = true;
			rt.earlyMediaStartTick = GetTickCount();
			rt.sipScore += 25;
			if (statusCode == 180 || statusCode == 183) {
				rt.sipScore += 10;
			}
			if (row->earlyMediaDetected) {
				rt.sipScore += 5; // Extra score for confirmed early media with active audio in SDP
			}
			if (rt.state == VM_STATE_IDLE) {
				rt.state = VM_STATE_EARLY_MEDIA_CANDIDATE;
			}
			row->mediaEngine = _T("EmbeddedWhisper");
		}

		// Start capture immediately when media is active, don't wait for OnCallMediaState
		if (is_pjsua_running() && m_captureCallId != call_id) {
			pjsua_call_info callInfo;
			if (pjsua_call_get_info(call_id, &callInfo) == PJ_SUCCESS
				&& callInfo.media_status == PJSUA_CALL_MEDIA_ACTIVE
				&& callInfo.conf_slot != PJSUA_INVALID_ID) {
				rt.remoteAudioActive = true;
				rt.mediaStartTick = GetTickCount();
				if (rt.state < VM_STATE_MEDIA_ACTIVE) {
					rt.state = VM_STATE_MEDIA_ACTIVE;
				}
				StartInMemoryCapture(call_id, &callInfo);
				row->mediaEngine = _T("EmbeddedWhisper");
				row->mediaAnalysisStage = _T("Capturing");
			}
		}
	}

	// Legacy fallback for non-embedded whisper
	if (!IsEmbeddedWhisperReady() && row->earlyMediaDetected && is_pjsua_running()) {
		pjsua_call_info callInfo;
		if (pjsua_call_get_info(call_id, &callInfo) == PJ_SUCCESS && callInfo.media_status == PJSUA_CALL_MEDIA_ACTIVE) {
			StartMediaAnalysisRecorder(m_activeRow, &callInfo);
		}
	}

	RefreshRow(m_activeRow);
	UpdateSummary();
}

void BatchDialer::OnIncomingCall(pjsua_call_id call_id)
{
	if (!m_rows.GetCount()) {
		return;
	}

	if (IsSessionActive() && call_id != m_activeCallId) {
		PauseForOtherCall(Translate(_T("Batch dialer paused by an incoming call.")));
	}
}

void BatchDialer::OnCallEnded(pjsua_call_info* call_info, call_user_data* user_data)
{
	if (!call_info || call_info->id != m_activeCallId || m_activeRow < 0 || m_activeRow >= m_rows.GetCount()) {
		return;
	}

	// Stop embedded capture if running for this call
	if (m_captureCallId == call_info->id) {
		StopInMemoryCapture();
	}
	RemoveVmRuntime(call_info->id);

	if (m_mediaRecorderCallId == call_info->id) {
		KillTimer(IDT_TIMER_BATCH_MEDIA_ANALYSIS);
		StopMediaAnalysisRecorder(false);
	}
	if (m_pendingVoicemailHangupCallId == call_info->id) {
		KillTimer(IDT_TIMER_BATCH_HANGUP_RETRY);
		m_pendingVoicemailHangupCallId = PJSUA_INVALID_ID;
		m_pendingVoicemailHangupRetries = 0;
	}

	FinalizeRow(m_activeRow, call_info, user_data);

	m_activeRow = -1;
	m_activeCallId = PJSUA_INVALID_ID;

	if (m_state == BATCH_STATE_RUNNING) {
		ScheduleNextCall();
		return;
	}

	if (!HasPendingRows() && m_state != BATCH_STATE_STOPPED) {
		m_state = BATCH_STATE_COMPLETED;
		UpdateButtons();
		UpdateSummary();
		UpdateStatusText(Translate(_T("Campaign finished.")));
		return;
	}

	UpdateButtons();
	UpdateSummary();
	UpdateStatusText();
}

// ==============================================================================
// Embedded Whisper Integration
// ==============================================================================

bool BatchDialer::InitializeEmbeddedWhisper()
{
	if (m_whisperInitialized) {
		return m_whisperEngine.IsReady();
	}
	if (m_whisperInitFailed) {
		return false;
	}

	CString modelPath;
	if (!WhisperEngine::FindModel(modelPath)) {
		m_whisperInitFailed = true;
		return false;
	}

	if (!m_whisperEngine.Initialize(modelPath)) {
		m_whisperInitFailed = true;
		return false;
	}

	// Create worker thread event
	m_vmWorkerEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
	if (!m_vmWorkerEvent) {
		m_whisperEngine.Shutdown();
		m_whisperInitFailed = true;
		return false;
	}

	// Start worker thread
	m_vmWorkerStop = false;
	CWinThread* thread = AfxBeginThread(VmWorkerThreadProc, this, THREAD_PRIORITY_BELOW_NORMAL, 0, 0, NULL);
	if (!thread) {
		CloseHandle(m_vmWorkerEvent);
		m_vmWorkerEvent = NULL;
		m_whisperEngine.Shutdown();
		m_whisperInitFailed = true;
		return false;
	}
	m_vmWorkerThread = thread->m_hThread;

	m_whisperInitialized = true;
	return true;
}

void BatchDialer::ShutdownEmbeddedWhisper()
{
	// Signal worker to stop
	m_vmWorkerStop = true;
	if (m_vmWorkerEvent) {
		SetEvent(m_vmWorkerEvent);
	}

	// Wait for worker thread to exit
	if (m_vmWorkerThread) {
		WaitForSingleObject(m_vmWorkerThread, 5000);
		m_vmWorkerThread = NULL;
	}

	if (m_vmWorkerEvent) {
		CloseHandle(m_vmWorkerEvent);
		m_vmWorkerEvent = NULL;
	}

	StopInMemoryCapture();
	ClearAllVmRuntimes();
	m_whisperEngine.Shutdown();
	m_whisperInitialized = false;
}

bool BatchDialer::IsEmbeddedWhisperReady() const
{
	if (m_whisperInitFailed) {
		return false;
	}
	if (m_whisperInitialized && m_whisperEngine.IsReady()) {
		return true;
	}

	// Try lazy init (cast away const for the lazy init pattern)
	BatchDialer* self = const_cast<BatchDialer*>(this);
	return self->InitializeEmbeddedWhisper();
}

VmDetectionRuntime* BatchDialer::FindVmRuntime(int callId)
{
	EnterCriticalSection(&m_vmRuntimesCs);
	std::map<int, VmDetectionRuntime*>::iterator it = m_vmRuntimes.find(callId);
	VmDetectionRuntime* result = (it != m_vmRuntimes.end()) ? it->second : NULL;
	LeaveCriticalSection(&m_vmRuntimesCs);
	return result;
}

VmDetectionRuntime* BatchDialer::AcquireVmRuntime(int callId)
{
	EnterCriticalSection(&m_vmRuntimesCs);
	std::map<int, VmDetectionRuntime*>::iterator it = m_vmRuntimes.find(callId);
	VmDetectionRuntime* result = NULL;
	if (it != m_vmRuntimes.end()) {
		VmDetectionRuntime* rt = it->second;
		if (rt && !rt->pendingDelete && !rt->byeSent && rt->state != VM_STATE_FINISHED) {
			InterlockedIncrement(&rt->activeUsers);
			result = rt;
		}
	}
	LeaveCriticalSection(&m_vmRuntimesCs);
	return result;
}

void BatchDialer::ReleaseVmRuntime(VmDetectionRuntime* rt)
{
	if (!rt) {
		return;
	}

	int callId = rt->callId;
	LONG activeUsers = InterlockedDecrement(&rt->activeUsers);
	if (activeUsers > 0) {
		return;
	}

	VmDetectionRuntime* deleteLater = NULL;
	EnterCriticalSection(&m_vmRuntimesCs);
	std::map<int, VmDetectionRuntime*>::iterator it = m_vmRuntimes.find(callId);
	if (it != m_vmRuntimes.end() && it->second == rt && rt->pendingDelete && rt->activeUsers <= 0) {
		m_vmRuntimes.erase(it);
		deleteLater = rt;
	}
	else if (rt->pendingDelete && rt->activeUsers <= 0) {
		deleteLater = rt;
	}
	LeaveCriticalSection(&m_vmRuntimesCs);

	if (deleteLater) {
		delete deleteLater;
	}
}

VmDetectionRuntime& BatchDialer::GetOrCreateVmRuntime(int callId, int rowIndex)
{
	EnterCriticalSection(&m_vmRuntimesCs);
	std::map<int, VmDetectionRuntime*>::iterator it = m_vmRuntimes.find(callId);
	if (it != m_vmRuntimes.end()) {
		LeaveCriticalSection(&m_vmRuntimesCs);
		return *(it->second);
	}
	VmDetectionRuntime* rt = new VmDetectionRuntime();
	rt->Reset(callId, rowIndex);
	m_vmRuntimes[callId] = rt;
	LeaveCriticalSection(&m_vmRuntimesCs);
	return *rt;
}

void BatchDialer::RemoveVmRuntime(int callId)
{
	VmDetectionRuntime* deleteLater = NULL;
	EnterCriticalSection(&m_vmRuntimesCs);
	std::map<int, VmDetectionRuntime*>::iterator it = m_vmRuntimes.find(callId);
	if (it != m_vmRuntimes.end()) {
		VmDetectionRuntime* rt = it->second;
		rt->state = VM_STATE_FINISHED;
		rt->byeSent = true;
		rt->pendingDelete = true;
		m_vmRuntimes.erase(it);
		if (rt->activeUsers <= 0) {
			deleteLater = rt;
		}
	}
	LeaveCriticalSection(&m_vmRuntimesCs);

	if (deleteLater) {
		delete deleteLater;
	}
}

void BatchDialer::ClearAllVmRuntimes()
{
	std::vector<VmDetectionRuntime*> deleteList;
	EnterCriticalSection(&m_vmRuntimesCs);
	for (std::map<int, VmDetectionRuntime*>::iterator it = m_vmRuntimes.begin(); it != m_vmRuntimes.end();) {
		VmDetectionRuntime* rt = it->second;
		std::map<int, VmDetectionRuntime*>::iterator eraseIt = it;
		++it;
		if (rt) {
			rt->state = VM_STATE_FINISHED;
			rt->byeSent = true;
			rt->pendingDelete = true;
		}
		if (!rt || rt->activeUsers <= 0) {
			if (rt) {
				deleteList.push_back(rt);
			}
		}
		m_vmRuntimes.erase(eraseIt);
	}
	LeaveCriticalSection(&m_vmRuntimesCs);

	for (size_t i = 0; i < deleteList.size(); ++i) {
		delete deleteList[i];
	}
}

bool BatchDialer::StartInMemoryCapture(pjsua_call_id callId, const pjsua_call_info* callInfo)
{
	if (!callInfo || callInfo->conf_slot == PJSUA_INVALID_ID) {
		return false;
	}
	if (m_capturePort != NULL) {
		// Already capturing — don't double-register
		return (m_captureCallId == callId);
	}
	if (!is_pjsua_running()) {
		return false;
	}

	// Create a PJMEDIA port that receives audio from the remote party
	pj_pool_t* pool = pjsua_pool_create("vm_cap", 256, 256);
	if (!pool) {
		return false;
	}

	pjmedia_port* port = (pjmedia_port*)pj_pool_zalloc(pool, sizeof(pjmedia_port));
	if (!port) {
		pj_pool_release(pool);
		return false;
	}

	// Get conference bridge info to match format
	pjsua_conf_port_info confInfo;
	if (pjsua_conf_get_port_info(0, &confInfo) != PJ_SUCCESS) {
		pj_pool_release(pool);
		return false;
	}

	// CRITICAL: Reset the audio buffer to match the actual conference bridge sample rate.
	// The bridge typically runs at 8000 Hz (for PCMA/PCMU) or 16000 Hz for wideband codecs.
	// If the buffer uses a wrong sample rate, GetTotalCapturedMs() will be incorrect.
	VmDetectionRuntime* rt = FindVmRuntime(callId);
	if (rt) {
		int actualRate = (int)confInfo.clock_rate;
		if (actualRate <= 0) actualRate = 8000;
		// Re-create buffer with correct sample rate (10 seconds buffer)
		rt->audioBuffer.Reinitialize(10000, actualRate);
	}

	pj_str_t name = pj_str((char*)"vm_capture");
	pj_status_t status = pjmedia_port_info_init(
		&port->info,
		&name,
		0x564D4350,  // 'VMCP' as 32-bit signature
		confInfo.clock_rate,
		confInfo.channel_count,
		confInfo.bits_per_sample,
		confInfo.clock_rate * confInfo.channel_count * 20 / 1000  // 20ms frames
	);
	if (status != PJ_SUCCESS) {
		pj_pool_release(pool);
		return false;
	}

	CapturePortData* portData = new CapturePortData();
	portData->dialer = this;
	portData->callId = callId;
	portData->pool = pool;

	port->port_data.pdata = portData;
	port->put_frame = capture_port_put_frame;
	port->get_frame = capture_port_get_frame;
	port->on_destroy = capture_port_on_destroy;

	// Add port to conference bridge
	pjsua_conf_port_id slotId;
	status = pjsua_conf_add_port(pool, port, &slotId);
	if (status != PJ_SUCCESS) {
		delete portData;
		port->port_data.pdata = NULL;
		pj_pool_release(pool);
		return false;
	}

	// Connect remote audio to our capture port
	status = pjsua_conf_connect(callInfo->conf_slot, slotId);
	if (status != PJ_SUCCESS) {
		pjsua_conf_remove_port(slotId);
		pjmedia_port_destroy(port);
		return false;
	}

	m_capturePort = port;
	m_capturePortSlot = slotId;
	m_capturePool = pool;
	m_captureCallId = callId;

	// Signal the worker that capture has started
	if (m_vmWorkerEvent) {
		SetEvent(m_vmWorkerEvent);
	}

	return true;
}

void BatchDialer::StopInMemoryCapture()
{
	pjsua_conf_port_id portSlot;
	pjmedia_port* port;

	EnterCriticalSection(&m_vmRuntimesCs);
	portSlot = m_capturePortSlot;
	port = m_capturePort;

	m_capturePortSlot = PJSUA_INVALID_ID;
	m_capturePort = NULL;
	m_capturePool = NULL;
	m_captureCallId = PJSUA_INVALID_ID;
	LeaveCriticalSection(&m_vmRuntimesCs);

	if (portSlot != PJSUA_INVALID_ID && is_pjsua_running()) {
		// Just remove our custom port from the conference bridge. 
		// PJSIP automatically drops all active transmitters/receivers to this port when removed.
		// Doing a manual pjsua_conf_disconnect here is extremely dangerous and can trigger 
		// STATUS_HEAP_CORRUPTION if the call's conf_slot is being simultaneously destroyed!
		pjsua_conf_remove_port(portSlot);
	}

	if (port) {
		pjmedia_port_destroy(port);
	}
}

void BatchDialer::OnRemoteAudioFrame(pjsua_call_id callId, const int16_t* samples, size_t sampleCount)
{
	// Called from PJMEDIA thread — must be fast, no UI, no heavy work
	VmDetectionRuntime* rt = AcquireVmRuntime(callId);
	if (!rt) {
		return;
	}
	rt->audioBuffer.PushSamples(samples, sampleCount);

	// Signal worker that new audio is available
	if (m_vmWorkerEvent) {
		SetEvent(m_vmWorkerEvent);
	}
	ReleaseVmRuntime(rt);
}

UINT BatchDialer::VmWorkerThreadProc(LPVOID pParam)
{
	BatchDialer* self = (BatchDialer*)pParam;
	if (self) {
		self->VmWorkerLoop();
	}
	return 0;
}

void BatchDialer::VmWorkerLoop()
{
	while (!m_vmWorkerStop) {
		// Wait for signal or timeout (poll every 150ms)
		WaitForSingleObject(m_vmWorkerEvent, 150);

		if (m_vmWorkerStop) {
			break;
		}

		// Iterate over active runtimes by id; the UI thread can finish and
		// retire a runtime while this worker is between analysis windows.
		EnterCriticalSection(&m_vmRuntimesCs);
		std::vector<int> activeCallIds;
		for (std::map<int, VmDetectionRuntime*>::iterator it = m_vmRuntimes.begin(); it != m_vmRuntimes.end(); ++it) {
			VmDetectionRuntime* rt = it->second;
			if (rt && rt->state >= VM_STATE_MEDIA_ACTIVE && rt->state < VM_STATE_CONFIRMED_VOICEMAIL
				&& !rt->byeSent && !rt->pendingDelete && !rt->humanHelloDetected) {
				activeCallIds.push_back(rt->callId);
			}
		}
		LeaveCriticalSection(&m_vmRuntimesCs);

		for (size_t i = 0; i < activeCallIds.size(); ++i) {
			if (m_vmWorkerStop) break;
			VmDetectionRuntime* rt = AcquireVmRuntime(activeCallIds[i]);
			if (!rt) {
				continue;
			}
			AnalyzeVmRuntime(rt);
			ReleaseVmRuntime(rt);
		}
	}
}

void BatchDialer::AnalyzeVmRuntime(VmDetectionRuntime* rt)
{
	if (!rt || rt->byeSent || rt->pendingDelete || rt->humanHelloDetected) {
		return;
	}

	int capturedMs = rt->audioBuffer.GetTotalCapturedMs();
	int nextWindow = rt->NextAnalysisWindowMs();
	if (nextWindow < 0) {
		// All windows exhausted
		return;
	}

	if (capturedMs < nextWindow) {
		// Not enough audio yet
		return;
	}

	DWORD analysisStart = GetTickCount();

	// Run audio heuristics on the current window
	std::vector<int16_t> windowSamples;
	if (rt->audioBuffer.ReadLastWindowMs(nextWindow, windowSamples) && !windowSamples.empty()) {
		int sampleRate = rt->audioBuffer.GetSampleRate();

		// Initial silence detection
		int silenceMs = DetectInitialSilenceMs(windowSamples.data(), windowSamples.size(), sampleRate);
		if (silenceMs > 250 && silenceMs < 1200) {
			rt->audioScore += 10;
		}

		// Continuous speech detection
		int speechMs = DetectContinuousSpeechMs(windowSamples.data(), windowSamples.size(), sampleRate);
		if (speechMs >= 900) {
			rt->audioScore += 15;
		}

		// Low energy variance (automated message tends to have constant volume)
		double rms = ComputeRmsEnergy(windowSamples.data(), windowSamples.size());
		if (rms > 500.0 && rms < 8000.0) {
			rt->audioScore += 5;
		}

		// Beep detection
		int beepConf = DetectBeep(windowSamples.data(), windowSamples.size(), sampleRate);
		if (beepConf >= 60) {
			rt->beepDetected = true;
			rt->audioScore += 30;
		}
	}

	// Run ASR (from 1500ms window onwards to detect quickly)
	if (nextWindow >= 1500) {
		RunEmbeddedPartialAsr(rt, nextWindow);
	}

	// Compute final score
	rt->ComputeFinalScore();
	rt->lastAnalyzedWindowMs = nextWindow;
	rt->lastAnalysisTick = GetTickCount();
	rt->currentWindowIndex++;

	int decisionLatencyMs = (int)(GetTickCount() - analysisStart);

	// Decision
	if (rt->beepDetected) {
		PostEmbeddedVmResult(rt->callId, rt->batchRowIndex, rt->finalScore,
			rt->partialTranscript, _T("Beep"), _T("Voicemail"), nextWindow, decisionLatencyMs);
	}
	else if (!rt->byeSent && !rt->humanHelloDetected && rt->finalScore >= VM_CONFIDENCE_THRESHOLD) {
		PostEmbeddedVmResult(rt->callId, rt->batchRowIndex, rt->finalScore,
			rt->partialTranscript, rt->matchEvidence, _T("Voicemail"), nextWindow, decisionLatencyMs);
	}
	else if (rt->humanHelloDetected) {
		PostEmbeddedVmResult(rt->callId, rt->batchRowIndex, rt->finalScore,
			rt->partialTranscript, rt->matchEvidence, _T("HumanDetected"), nextWindow, decisionLatencyMs);
	}
	else if (rt->currentWindowIndex >= VM_ANALYSIS_WINDOWS_COUNT) {
		// Final window, no voicemail detected
		PostEmbeddedVmResult(rt->callId, rt->batchRowIndex, rt->finalScore,
			rt->partialTranscript, rt->matchEvidence, _T("Unknown"), nextWindow, decisionLatencyMs);
	}
	else {
		// Intermediate window update!
		PostEmbeddedVmResult(rt->callId, rt->batchRowIndex, rt->finalScore,
			rt->partialTranscript, rt->matchEvidence, _T("Analyzing"), nextWindow, decisionLatencyMs);
	}
}

bool BatchDialer::RunEmbeddedPartialAsr(VmDetectionRuntime* rt, int windowMs)
{
	if (!rt || !m_whisperEngine.IsReady()) {
		return false;
	}

	std::vector<int16_t> pcm;
	if (!rt->audioBuffer.ReadLastWindowMs(windowMs, pcm) || pcm.empty()) {
		return false;
	}

	rt->state = VM_STATE_PARTIAL_ASR_RUNNING;

	CString text;
	if (!m_whisperEngine.TranscribePcm16Mono(pcm.data(), pcm.size(), rt->audioBuffer.GetSampleRate(), text)) {
		rt->state = VM_STATE_AWAITING_MORE_AUDIO;
		return false;
	}

	rt->partialTranscript = text;

	// Score the transcript
	CString evidence;
	int score = ScoreVoicemailTranscriptEmbedded(text, &evidence);
	rt->asrScore = score;
	rt->matchEvidence = evidence;

	// Check for human rejection
	CString normalizedText = text;
	normalizedText.MakeLower();
	if (normalizedText.Find(_T("alo")) != -1 || normalizedText.Find(_T("oi")) != -1
		|| normalizedText.Find(_T("fala")) != -1 || normalizedText.Find(_T("quem e")) != -1
		|| normalizedText.Find(_T("alô")) != -1) {
		// Very short text + human pattern → reject
		if (text.GetLength() < 30) {
			rt->humanHelloDetected = true;
			rt->state = VM_STATE_REJECTED_HUMAN;
		}
	}

	if (rt->state != VM_STATE_REJECTED_HUMAN) {
		rt->state = VM_STATE_AWAITING_MORE_AUDIO;
	}

	return true;
}

int BatchDialer::ScoreVoicemailTranscriptEmbedded(CString transcript, CString* matchEvidence) const
{
	// Reuse the existing ScoreVoicemailTranscript from the anonymous namespace
	return ScoreVoicemailTranscript(transcript, matchEvidence);
}

void BatchDialer::PostEmbeddedVmResult(int callId, int rowIndex, int finalScore, CString transcript, CString evidence, CString scenario, int windowMs, int decisionLatencyMs)
{
	if (!::IsWindow(m_hWnd)) {
		return;
	}

	EmbeddedVmResult* result = new EmbeddedVmResult();
	result->callId = callId;
	result->rowIndex = rowIndex;
	result->finalScore = finalScore;
	result->transcript = transcript;
	result->evidence = evidence;
	result->scenario = scenario;
	result->windowMs = windowMs;
	result->decisionLatencyMs = decisionLatencyMs;

	if (!::PostMessage(m_hWnd, WM_BATCH_EMBEDDED_VM_RESULT, 0, (LPARAM)result)) {
		delete result;
	}
}

void BatchDialer::TriggerEmbeddedVoicemailHangup(int callId, int rowIndex, int confidence, CString transcript, CString evidence)
{
	if (rowIndex < 0 || rowIndex >= m_rows.GetCount()) {
		return;
	}

	BatchDialRow* row = m_rows.GetAt(rowIndex);
	row->detectedScenario = _T("Voicemail");
	row->finalStatus = _T("Voicemail");
	row->status = _T("Voicemail");
	row->scenarioConfidence = confidence;
	row->mediaTranscript = transcript;
	row->mediaAnalysisStage = _T("Detected");

	CString info;
	info.Format(_T("Voicemail detected by EmbeddedWhisper; %s; confidence=%d"), evidence, confidence);
	if (!row->resultInfo.IsEmpty()) {
		row->resultInfo.Append(_T("; "));
	}
	row->resultInfo.Append(info);

	// Stop capture
	StopInMemoryCapture();

	// Hangup
	row->hangupRequestedAt = GetNowTimestamp();
	CString hangupInfo;
	bool hangupSent = HangupVoicemailCall(rowIndex, callId, hangupInfo);
	row->hangupResult = hangupInfo;
	AppendDiagnosticPart(row->resultInfo, hangupSent ? _T("Hangup") : _T("HangupSkipped"), hangupInfo);
	QueueVoicemailHangupRetry(callId);

	RefreshRow(rowIndex);
	UpdateSummary();
}

LRESULT BatchDialer::OnEmbeddedVmResult(WPARAM wParam, LPARAM lParam)
{
	UNREFERENCED_PARAMETER(wParam);
	EmbeddedVmResult* result = (EmbeddedVmResult*)lParam;
	if (!result) {
		return 0;
	}

	if (result->callId != m_activeCallId || result->rowIndex != m_activeRow) {
		delete result;
		return 0;
	}

	int rowIndex = result->rowIndex;
	if (rowIndex >= 0 && rowIndex < m_rows.GetCount()) {
		BatchDialRow* row = m_rows.GetAt(rowIndex);

		row->mediaTranscript = result->transcript;
		row->scenarioConfidence = result->finalScore;
		row->mediaDecisionLatencyMs = result->decisionLatencyMs;

		if (result->scenario == _T("Voicemail") && (result->finalScore >= VM_CONFIDENCE_THRESHOLD || result->evidence == _T("Beep"))) {
			TriggerEmbeddedVoicemailHangup(result->callId, rowIndex, result->finalScore, result->transcript, result->evidence);
		}
		else if (result->scenario == _T("HumanDetected")) {
			row->mediaAnalysisStage = _T("HumanDetected");
			row->detectedScenario = _T("Human");
			CString info;
			info.Format(_T("Human detected by EmbeddedWhisper; window=%dms"), result->windowMs);
			if (!row->resultInfo.IsEmpty()) {
				row->resultInfo.Append(_T("; "));
			}
			row->resultInfo.Append(info);
			StopInMemoryCapture();
			RefreshRow(rowIndex);
		}
		else if (result->scenario == _T("Unknown") || result->windowMs >= VM_ANALYSIS_WINDOWS_MS[VM_ANALYSIS_WINDOWS_COUNT - 1]) {
			// Final window reached, no voicemail
			row->mediaAnalysisStage = _T("Completed");
			CString info;
			info.Format(_T("EmbeddedWhisper analysis completed; score=%d; window=%dms"), result->finalScore, result->windowMs);
			if (!row->resultInfo.IsEmpty()) {
				row->resultInfo.Append(_T("; "));
			}
			row->resultInfo.Append(info);
			StopInMemoryCapture();
			RefreshRow(rowIndex);
		}
		else if (result->scenario == _T("Analyzing")) {
			// Intermediate result, still analyzing
			row->mediaAnalysisStage = _T("Analyzing");
			CString status;
			status.Format(_T("Analyzing early media (%d ms, score=%d)"), result->windowMs, result->finalScore);
			UpdateStatusText(status);
			RefreshRow(rowIndex);
		}
	}

	delete result;
	return 0;
}
