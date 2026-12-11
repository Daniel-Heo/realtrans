#include "CSettings.h"
#include <fstream>
#include <iostream>
#include <stdexcept> // std::invalid_argument, std::out_of_range 예외를 처리하기 위해 포함
#include "Resource.h"
#include "json.hpp" 
#include "StrConvert.h"
#include "CDlgSummary.h"
#include "language.h"
#include "BgJob.h"
#include "RealTrans.h"
#include "Util.h"

// 음성인식 엔진 기본값(TASK_12): 실행 장치, 음성인식 정밀도
#define DEFULAT_ASR_DEVICE "cuda"
#define DEFULAT_VOICE_LANG "en"
#define DEFULAT_TARGET_LANG "ko"
#define DEFULAT_INPUT_DEV "speaker"
#define DEFULAT_TRANSPARENT 95
#define DEFULAT_BG_COLOR "#000000"

// nlohmann 라이브러리의 네임스페이스 사용
using json = nlohmann::json;

// 환경 설정을 위한 JSON 객체 생성
extern json settings;

// 싱글톤 인스턴스 초기화
CSettings* CSettings::s_instance = nullptr;

// 다이얼로그 참조를 위한 외부 변수 처리
//extern CDlgSummary* DlgSum;
//extern std::string addText;

// 번역 결과 언어
WCHAR langArr[32][2][40] = {
	{L"Korean", L"KO"}, {L"American English", L"EN-US"}, {L"British English", L"EN-GB"}, {L"Arabic", L"AR"}, {L"Bulgarian", L"BG"},
	{L"Czech", L"CS"}, {L"Danish", L"DA"}, {L"German", L"DE"}, {L"Greek", L"EL"}, {L"Spanish", L"ES"}, {L"Estonian", L"ET"},
	{L"Finnish", L"FI"}, {L"French", L"FR"}, {L"Hungarian", L"HU"}, {L"Indonesian", L"ID"}, {L"Italian", L"IT"}, {L"Japanese", L"JA"},
	{L"Lithuanian", L"LT"}, {L"Latvian", L"LV"}, {L"Norwegian", L"NB"}, {L"Dutch", L"NL"}, {L"Polish", L"PL"}, {L"Brazilian Portuguese", L"PT-BR"},
	{L"Portuguese", L"PT-PT"}, {L"Romanian", L"RO"}, {L"Russian", L"RU"}, {L"Slovak", L"SK"}, {L"Slovenian", L"SL"}, {L"Swedish", L"SV"},
	{L"Turkish", L"TR"}, {L"Ukrainian", L"UK"}, {L"Chinese", L"ZH"}
};

// 음성·번역 언어: Cohere 14개(설계서 D9, TASK_12 결정 1·2)
const LanguageData kCohereLangs[kCohereLangCount] = {
	{L"Arabic", L"ar"}, {L"German", L"de"}, {L"Greek", L"el"}, {L"English", L"en"}, {L"Spanish", L"es"},
	{L"French", L"fr"}, {L"Italian", L"it"}, {L"Japanese", L"ja"}, {L"Korean", L"ko"}, {L"Dutch", L"nl"},
	{L"Polish", L"pl"}, {L"Portuguese", L"pt"}, {L"Vietnamese", L"vi"}, {L"Chinese", L"zh"}
};

namespace {
// 음성 언어 '자동' 항목
const LanguageData kVoiceAuto = { L"Auto", L"" VOICE_LANG_AUTO };
// 실행 장치(D2): 표시 이름, 설정 값
const LanguageData kAsrDevices[] = { {L"CUDA", L"cuda"}, {L"CPU", L"cpu"} };

// 옛 NLLB 언어 코드 → Cohere 언어 코드(옛 화면의 "Arabic"은 kas_Arab 를 저장했음)
struct CodeMap { const char* from; const char* to; };
const CodeMap kNllbToCohere[] = {
	{"arb_Arab", "ar"}, {"kas_Arab", "ar"}, {"acm_Arab", "ar"}, {"acq_Arab", "ar"}, {"aeb_Arab", "ar"},
	{"ajp_Arab", "ar"}, {"apc_Arab", "ar"}, {"ars_Arab", "ar"}, {"ary_Arab", "ar"}, {"arz_Arab", "ar"},
	{"deu_Latn", "de"}, {"ell_Grek", "el"}, {"eng_Latn", "en"}, {"spa_Latn", "es"}, {"fra_Latn", "fr"},
	{"ita_Latn", "it"}, {"jpn_Jpan", "ja"}, {"kor_Hang", "ko"}, {"nld_Latn", "nl"}, {"pol_Latn", "pl"},
	{"por_Latn", "pt"}, {"vie_Latn", "vi"}, {"zho_Hans", "zh"}, {"zho_Hant", "zh"}
};
const char kOldVoiceAll[] = "ALL";   // 옛 음성 언어 '전체' 값

bool IsCohereCode(const std::string& code) {
	for (int i = 0; i < kCohereLangCount; ++i) {
		if (CompareStringWString(code, kCohereLangs[i].data)) return true;
	}
	return false;
}

// 콤보박스에 (표시 이름, 값) 목록을 넣는다
void FillCombo(HWND hCombo, const LanguageData* items, int count) {
	for (int i = 0; i < count; ++i) {
		const LRESULT index = SendMessage(hCombo, CB_ADDSTRING, 0, (LPARAM)items[i].language);
		SendMessage(hCombo, CB_SETITEMDATA, (WPARAM)index, (LPARAM)items[i].data);
	}
}

// 콤보박스에서 값이 같은 항목을 선택
void SelectComboData(HWND hCombo, const std::string& value) {
	const int itemCount = (int)SendMessage(hCombo, CB_GETCOUNT, 0, 0);
	for (int i = 0; i < itemCount; ++i) {
		const LPARAM itemData = SendMessage(hCombo, CB_GETITEMDATA, (WPARAM)i, 0);
		if (itemData != CB_ERR && CompareStringWString(value, (WCHAR*)itemData)) {
			SendMessage(hCombo, CB_SETCURSEL, (WPARAM)i, 0);
			return;
		}
	}
}

// 선택된 항목의 값(없으면 빈 문자열)
std::string SelectedComboData(HWND hCombo) {
	const LRESULT nSel = SendMessage(hCombo, CB_GETCURSEL, 0, 0);
	if (nSel == CB_ERR) return std::string();
	const LPARAM itemData = SendMessage(hCombo, CB_GETITEMDATA, nSel, 0);
	if (itemData == CB_ERR || itemData == 0) return std::string();
	return WCHARToString((WCHAR*)itemData);
}

// 언어 코드 하나 변환: Cohere 코드면 그대로, NLLB 코드면 대응 코드, 그 밖은 기본값. 바뀌면 로그
bool MigrateLangKey(const char* key, const char* defCode, bool allowAuto) {
	const std::string old = settings.contains(key) && settings[key].is_string() ? settings[key].get<std::string>() : std::string();
	std::string now;
	if (IsCohereCode(old) || (allowAuto && old == VOICE_LANG_AUTO)) return false;
	if (allowAuto && old == kOldVoiceAll) now = VOICE_LANG_AUTO;
	for (const CodeMap& m : kNllbToCohere) {
		if (now.empty() && old == m.from) now = m.to;
	}
	if (now.empty()) now = defCode;   // 14개 밖 언어
	settings[key] = now;
	AppLog(L"설정 변환: " + Utf8ToWide(key) + L" '" + Utf8ToWide(old) + L"' → '" + Utf8ToWide(now) + L"'");
	return true;
}
}

// 환경설정 언어,  요약 언어
LPCWSTR langEnv[] = {
	L"Korean",
	L"English",
	L"German",
	L"Spanish",
	L"French",
	L"Italian",
	L"Japanese",
	L"Portuguese",
	L"Russian",
	L"Chinese",
	L"Arabic",
	L"Hindi"
};

// 생성자
CSettings::CSettings() : m_hDlg(NULL) {
	// 기본값 초기화
	DefaultJson();
	m_hInst = GetModuleHandle(NULL);
}

// 소멸자
CSettings::~CSettings() {
	// 필요한 정리 작업
	if (m_hDlg != NULL) {
		DestroyWindow(m_hDlg);
		m_hDlg = NULL;
	}
}

// 싱글톤 인스턴스 접근자
CSettings* CSettings::GetInstance() {
	if (s_instance == nullptr) {
		s_instance = new CSettings();
	}
	return s_instance;
}

// 인스턴스 소멸
void CSettings::DestroyInstance() {
	if (s_instance != nullptr) {
		delete s_instance;
		s_instance = nullptr;
	}
}

// 다이얼로그 생성 메서드
BOOL CSettings::Create(HWND hWndParent) {
	// 이미 생성된 다이얼로그가 있으면 포커스를 주고 종료
	if (m_hDlg != NULL) {
		SetFocus(m_hDlg);
		return TRUE;
	}

	// 다이얼로그 생성시 this 포인터를 lParam으로 전달
	m_hDlg = CreateDialogParam(
		m_hInst,
		MAKEINTRESOURCE(IDD_DIALOG_SETUP),
		hWndParent,
		StaticDialogProc,
		(LPARAM)this
	);

	if (m_hDlg == NULL) {
		DWORD error = GetLastError();
		char buffer[256];
		sprintf_s(buffer, "CreateDialogParam failed with error %d", error);
		MessageBoxA(NULL, buffer, "Error", MB_OK | MB_ICONERROR);
		return FALSE;
	}

	// 다이얼로그 표시
	ShowWindow(m_hDlg, SW_SHOW);
	return TRUE;
}

// 옛 config.json 값 변환(TASK_12 결정 5): NLLB 언어 코드 → Cohere 코드(14개 밖이면 기본값 en/ko),
// proc → asr_device(옛 키는 변환 후 제거), model_size·asr_precision 은 지움(TASK_25: 음성인식 int4 고정), 새 키 기본값. 변환 결과는 로그(realtrans.log)
bool CSettings::MigrateSettings() {
	bool changed = false;
	changed |= MigrateLangKey("cb_voice_lang", DEFULAT_VOICE_LANG, true);
	changed |= MigrateLangKey("cb_pctrans_lang", DEFULAT_TARGET_LANG, false);
	changed |= MigrateLangKey("txt_trans_src", DEFULAT_VOICE_LANG, false);
	changed |= MigrateLangKey("txt_trans_tgt", DEFULAT_TARGET_LANG, false);

	if (settings.contains("proc")) {
		const std::string old = settings["proc"].is_string() ? settings["proc"].get<std::string>() : std::string();
		// nvidia·cuda → CUDA, amd(DirectML 제외, D2)·CPU → CPU
		std::string dev = DEFULAT_ASR_DEVICE;
		if (old.find("amd") != std::string::npos || old.find("CPU") != std::string::npos || old.find("cpu") != std::string::npos) dev = "cpu";
		if (!settings.contains("asr_device")) settings["asr_device"] = dev;
		settings.erase("proc");
		AppLog(L"설정 변환: proc '" + Utf8ToWide(old) + L"' → asr_device '" + Utf8ToWide(settings["asr_device"].get<std::string>()) + L"'");
		changed = true;
	}
	// 음성인식 정밀도는 int4만(TASK_25) — 옛 정밀도 키(model_size, asr_precision)는 값과 무관하게 지운다
	const char* const kOldPrecKeys[] = { "model_size", "asr_precision" };
	for (const char* key : kOldPrecKeys) {
		if (!settings.contains(key)) continue;
		const std::string old = settings[key].is_string() ? settings[key].get<std::string>() : settings[key].dump();
		settings.erase(key);
		AppLog(L"설정 변환: " + Utf8ToWide(key) + L" '" + Utf8ToWide(old) + L"' 무시(음성인식 int4 고정) — 키 삭제");
		changed = true;
	}
	if (!settings.contains("asr_device")) { settings["asr_device"] = DEFULAT_ASR_DEVICE; changed = true; }
	if (!settings.contains("hallu_filter")) { settings["hallu_filter"] = true; changed = true; }
	return changed;
}

// 설정파일 저장
void CSettings::SaveSimpleSettings() {
	std::string strFileName = RealTrans::GetInstance()->GetExecutePath() + "config.json";
	std::ofstream file(strFileName);
	if (file.is_open()) {
		file << settings.dump(4);
		file.close();
	}
}

// 현재 설정을 파일로 저장
void CSettings::SaveSettings(HWND hwnd, const std::string& filePath) {
	BOOL old_pctrans = settings["ck_pctrans"];
	LRESULT nSel = 0;
	LPARAM itemData;
	HWND hCbBox;
	WCHAR comboBoxItem[256];

	hCbBox = GetDlgItem(hwnd, IDC_COMBO_UI_LANG);
	settings["ui_lang"] = SendMessage(hCbBox, CB_GETCURSEL, 0, 0);

	// 음성 입력장치 설정
	hCbBox = GetDlgItem(hwnd, IDC_COMBO_INPUT_DEV);
	nSel = SendMessage(hCbBox, CB_GETCURSEL, 0, 0);
	SendMessage(hCbBox, CB_GETLBTEXT, nSel, (LPARAM)comboBoxItem);
	settings["input_dev"] = WCHARToString((WCHAR*)comboBoxItem);

	// 실행 장치(D2)
	std::string strValue = SelectedComboData(GetDlgItem(hwnd, IDC_COMBO_PROC));
	if (!strValue.empty()) settings["asr_device"] = strValue;

	// 언어 설정
	switch (settings["ui_lang"].get<int>())
	{
	case 0: 	SetUserLocale(L"en-US");
		break;
	case 1: SetUserLocale(L"ko-KR"); break; // 한국어 ( Korean )
	case 2: SetUserLocale(L"en-US"); break; // 영어 ( English )
	case 3: SetUserLocale(L"de-DE"); break; // 독일어 ( German )
	case 4: SetUserLocale(L"es-ES"); break; // 스페인어 ( Spanish )
	case 5: SetUserLocale(L"fr-FR"); break; // 프랑스어 ( French )
	case 6: SetUserLocale(L"it-IT"); break; // 이탈리아어 ( Italian )
	case 7: SetUserLocale(L"ja-JP"); break; // 일본어 ( Japanese )
	case 8: SetUserLocale(L"pt-BR"); break; // 포르투갈어 ( Portuguese )
	case 9: SetUserLocale(L"ru-RU"); break; // 러시아어 ( Russian )
	case 10: SetUserLocale(L"zh-CN"); break; // 중국어 ( Chinese )
	case 11: SetUserLocale(L"ar-SA"); break; // 아랍어 ( Arabic )
	case 12: SetUserLocale(L"hi-IN"); break; // 힌디어 ( Hindi )
	}

	// Checkbox 상태 읽기 (예시: 체크박스의 ID가 IDC_CHECKBOX1이라고 가정)
	bool checkBoxState = (IsDlgButtonChecked(hwnd, IDC_CHECK_VSUB) == BST_CHECKED);
	settings["ck_orgin_subtext"] = checkBoxState;
	checkBoxState = (IsDlgButtonChecked(hwnd, IDC_CHECK_PCTRANS) == BST_CHECKED);
	settings["ck_pctrans"] = checkBoxState;
	checkBoxState = (IsDlgButtonChecked(hwnd, IDC_CHECK_APITRANS) == BST_CHECKED);
	settings["ck_apitrans"] = checkBoxState;
	checkBoxState = (IsDlgButtonChecked(hwnd, IDC_CHECK_SUMMARY) == BST_CHECKED);
	settings["ck_summary"] = checkBoxState;
	checkBoxState = (IsDlgButtonChecked(hwnd, IDC_CHECK_HALLU) == BST_CHECKED);
	settings["hallu_filter"] = checkBoxState;

	hCbBox = GetDlgItem(hwnd, IDC_COMBO_VOICE_LANG);
	nSel = SendMessage(hCbBox, CB_GETCURSEL, 0, 0);
	itemData = SendMessage(hCbBox, CB_GETITEMDATA, nSel, 0);
	if (itemData != CB_ERR) {
		settings["cb_voice_lang"] = WCHARToString((WCHAR*)itemData);
	}

	hCbBox = GetDlgItem(hwnd, IDC_COMBO_PCTRANS_LANG);
	nSel = SendMessage(hCbBox, CB_GETCURSEL, 0, 0);
	itemData = SendMessage(hCbBox, CB_GETITEMDATA, nSel, 0);
	if (itemData != CB_ERR) {
		settings["cb_pctrans_lang"] = WCHARToString((WCHAR*)itemData);
	}

	hCbBox = GetDlgItem(hwnd, IDC_COMBO_APITRANS_LANG);
	nSel = SendMessage(hCbBox, CB_GETCURSEL, 0, 0);
	itemData = SendMessage(hCbBox, CB_GETITEMDATA, nSel, 0);
	if (itemData != CB_ERR) {
		settings["cb_apitrans_lang"] = WCHARToString((WCHAR*)itemData);
	}
	hCbBox = GetDlgItem(hwnd, IDC_COMBO_SUMMARY);
	settings["cb_summary_lang"] = SendMessage(hCbBox, CB_GETCURSEL, 0, 0);

	hCbBox = GetDlgItem(hwnd, IDC_COMBO_TRANS_API);
	settings["cb_trans_api"] = SendMessage(hCbBox, CB_GETCURSEL, 0, 0);

	GetDlgItemText(hwnd, IDC_EDIT_SUMMARY_MIN, comboBoxItem, 256);
	settings["cb_summary_min"] = wstringToInt(comboBoxItem);

	hCbBox = GetDlgItem(hwnd, IDC_COMBO_SUM_API);
	settings["cb_summary_api"] = SendMessage(hCbBox, CB_GETCURSEL, 0, 0);

	GetDlgItemText(hwnd, IDC_EDIT_FONT_COLOR, comboBoxItem, 256);
	settings["ed_font_color"] = WCHARToString(comboBoxItem);

	GetDlgItemText(hwnd, IDC_EDIT_OLDFONT_COLOR, comboBoxItem, 256);
	settings["ed_oldfont_color"] = WCHARToString(comboBoxItem);

	GetDlgItemText(hwnd, IDC_BG_COLOR, comboBoxItem, 256);
	settings["bg_color"] = WCHARToString(comboBoxItem);

	GetDlgItemText(hwnd, IDC_EDIT_SUMFONT_COLOR, comboBoxItem, 256);
	settings["ed_sumfont_color"] = WCHARToString(comboBoxItem);

	GetDlgItemText(hwnd, IDC_EDIT_FONT_SIZE, comboBoxItem, 256);
	settings["cb_font_size"] = wstringToInt(comboBoxItem);

	//GetDlgItemText(hwnd, IDC_EDIT_OLDFONT_SIZE, comboBoxItem, 256);
	//settings["cb_oldfont_size"] = wstringToInt(comboBoxItem);

	GetDlgItemText(hwnd, IDC_EDIT_SUMFONT_SIZE, comboBoxItem, 256);
	settings["cb_sumfont_size"] = wstringToInt(comboBoxItem);

	GetDlgItemText(hwnd, IDC_COMBO_TRANSPARENT, comboBoxItem, 256);
	settings["transparent"] = wstringToInt(comboBoxItem);

	// API Key
	GetDlgItemText(hwnd, IDC_EDIT_TRANS_API_KEY, comboBoxItem, 256);
	settings["ed_trans_api_key"] = WCHARToString(comboBoxItem);

	GetDlgItemText(hwnd, IDC_EDIT_SUMMARY_API_KEY, comboBoxItem, 256);
	settings["ed_summary_api_key"] = WCHARToString(comboBoxItem);

	// 요약 힌트
	WCHAR lpString[512];
	GetDlgItemText(hwnd, IDC_EDIT_SUMMARY_HINT, lpString, 512);
	settings["ed_summary_hint"] = WCHARToString(lpString);

	// 요약 갱신시간 초기화
	BgJob::GetInstance()->ResetSummaryTime();

	// 폰트 초기화
	RealTrans::GetInstance()->SetSummaryFont();

	// JSON 파일로 저장
	std::string strFileName = RealTrans::GetInstance()->GetExecutePath() + filePath;
	std::ofstream file(strFileName.c_str());
	if (file.is_open() == false) {
		std::cerr << "Error: Unable to open file for writing: " << strFileName << std::endl;
		return;
	}
	file << settings.dump(4); // 예쁘게 출력하기 위해 4를 들여쓰기로 사용
	file.close(); // 파일을 닫음
}

// JSON 객체에 기본값 설정 : 초기화 시에도 사용
void CSettings::DefaultJson() {
	// 언어 모델 크기 설정
	settings["ui_lang"] = 0; // 환경설정 언어 설정

	// 입력장치 및 실행 장치 설정
	settings["input_dev"] = DEFULAT_INPUT_DEV;
	settings["asr_device"] = DEFULAT_ASR_DEVICE; // 실행 장치(cuda/cpu)
	settings["hallu_filter"] = true; // 환각 필터(설계서 §2.4)

	settings["txt_trans_src"] = DEFULAT_VOICE_LANG; // 텍스트 번역 소스 언어
	settings["txt_trans_tgt"] = DEFULAT_TARGET_LANG; // 텍스트 번역 대상 언어	

	settings["ck_orgin_subtext"] = false; // 원문 자막 표시
	settings["ck_pctrans"] = true; // 자동 번역 PC
	settings["ck_apitrans"] = false; // 자동 번역 API
	settings["ck_summary"] = false; // 요약 API 사용

	settings["cb_voice_lang"] = DEFULAT_VOICE_LANG; // 음성 언어
	settings["cb_pctrans_lang"] = DEFULAT_TARGET_LANG; // 번역 결과 언어 ( PC )
	settings["cb_summary_lang"] = 0; // 요약 언어
	settings["cb_apitrans_lang"] = "KO"; // 번역 결과 언어 ( API )
	settings["cb_trans_api"] = 0; // 번역에 사용할 API
	settings["cb_summary_min"] = 1; // 요약 주기 : Minute
	settings["cb_summary_api"] = 0; // 요약에 사용할 API

	// 폰트 컬러
	settings["ed_font_color"] = "#C8C8FF";
	settings["ed_oldfont_color"] = "#8C8C8C";
	settings["cb_font_size"] = 18;
	settings["cb_oldfont_size"] = 18;
	// 요약창 폰트 컬러
	settings["ed_sumfont_color"] = "#C8C8FF";
	settings["cb_sumfont_size"] = 13;
	// 배경 컬러
	settings["bg_color"] = DEFULAT_BG_COLOR;
	// 투명도
	settings["transparent"] = DEFULAT_TRANSPARENT;

	settings["ed_trans_api_key"] = ""; // 번역에 사용할 API Key
	settings["ed_summary_api_key"] = ""; // 요약에 사용할 API Key
	settings["ed_summary_hint"] = "The following text is a conversation related to securities and economics. Please summarize the main topics, key data points, and conclusions in around 300 words. The summary should be arrange them in number list form to keep them short and concise."; // 요약 힌트
}

// 설정 화면 갱신
void CSettings::RefreshSettings(HWND hwnd, BOOL isStart)
{
	WCHAR tmp[256];
	int index;
	int itemCount;
	HWND hListBox;

	// 환경 설정 언어
	hListBox = GetDlgItem(hwnd, IDC_COMBO_UI_LANG); // ListBox의 핸들을 가져옵니다.
	if (hListBox != NULL) {
		if (isStart) {
			SendMessage(hListBox, CB_ADDSTRING, 0, (LPARAM)L"None");

			// languages 배열을 순회하며 각 언어를 hListBox에 추가합니다.
			int lenLang = sizeof(langEnv) / sizeof(langEnv[0]);
			for (int i = 0; i < lenLang; ++i) {
				SendMessage(hListBox, CB_ADDSTRING, 0, (LPARAM)langEnv[i]);
			}
		}

		SendMessage(hListBox, CB_SETCURSEL, settings["ui_lang"].get<int>(), 0); // 두번째 1,0
	}

	// 실행 장치(D2)
	hListBox = GetDlgItem(hwnd, IDC_COMBO_PROC);
	if (hListBox != NULL) {
		if (isStart) FillCombo(hListBox, kAsrDevices, (int)(sizeof(kAsrDevices) / sizeof(kAsrDevices[0])));
		SelectComboData(hListBox, settings.value("asr_device", DEFULAT_ASR_DEVICE));
	}

	// 입력장치
	hListBox = GetDlgItem(hwnd, IDC_COMBO_INPUT_DEV); // ListBox의 핸들을 가져옵니다.
	if (hListBox != NULL) {
		if (isStart) {
			SendMessage(hListBox, CB_ADDSTRING, 0, (LPARAM)L"speaker");
			SendMessage(hListBox, CB_ADDSTRING, 0, (LPARAM)L"mic");
		}
		if (settings.find("input_dev") == settings.end()) settings["input_dev"] = DEFULAT_INPUT_DEV;
		itemCount = static_cast<int>(SendMessage(hListBox, CB_GETCOUNT, 0, 0));
		for (int i = 0; i < itemCount; ++i) {
			SendMessage(hListBox, CB_GETLBTEXT, (WPARAM)i, (LPARAM)tmp);
			if (CompareStringWString(settings.value("input_dev", ""), (WCHAR*)tmp) == true) {
				SendMessage(hListBox, CB_SETCURSEL, (WPARAM)i, 0);
				break;
			}
		}
	}

	// 원문 자막 표시
	CheckDlgButton(hwnd, IDC_CHECK_VSUB, settings["ck_orgin_subtext"].get<bool>() ? BST_CHECKED : BST_UNCHECKED);
	// 자동 번역 PC
	CheckDlgButton(hwnd, IDC_CHECK_PCTRANS, settings["ck_pctrans"].get<bool>() ? BST_CHECKED : BST_UNCHECKED);
	// 자동 번역 API
	CheckDlgButton(hwnd, IDC_CHECK_APITRANS, settings["ck_apitrans"].get<bool>() ? BST_CHECKED : BST_UNCHECKED);
	// 요약 API
	CheckDlgButton(hwnd, IDC_CHECK_SUMMARY, settings["ck_summary"].get<bool>() ? BST_CHECKED : BST_UNCHECKED);
	// 환각 필터
	CheckDlgButton(hwnd, IDC_CHECK_HALLU, settings.value("hallu_filter", true) ? BST_CHECKED : BST_UNCHECKED);

	// 음성 언어: 자동 + Cohere 14개
	hListBox = GetDlgItem(hwnd, IDC_COMBO_VOICE_LANG);
	if (hListBox != NULL) {
		if (isStart) {
			FillCombo(hListBox, &kVoiceAuto, 1);
			FillCombo(hListBox, kCohereLangs, kCohereLangCount);
		}
		SelectComboData(hListBox, settings.value("cb_voice_lang", DEFULAT_VOICE_LANG));
	}

	// 번역 결과 언어 ( PC ): Cohere 14개
	hListBox = GetDlgItem(hwnd, IDC_COMBO_PCTRANS_LANG);
	if (hListBox != NULL) {
		if (isStart) FillCombo(hListBox, kCohereLangs, kCohereLangCount);
		SelectComboData(hListBox, settings.value("cb_pctrans_lang", DEFULAT_TARGET_LANG));
	}

	// 번역 결과 언어 ( API ) 
	hListBox = GetDlgItem(hwnd, IDC_COMBO_APITRANS_LANG); // ListBox의 핸들을 가져옵니다.
	if (hListBox != NULL) {
		if (isStart) {
			for (int i = 0; i < 32; i++) {
				index = static_cast<int>(SendMessage(hListBox, CB_ADDSTRING, 0, (LPARAM)langArr[i][0]));
				SendMessage(hListBox, CB_SETITEMDATA, (WPARAM)index, (LPARAM)langArr[i][1]);
			}
		}

		itemCount = static_cast<int>(SendMessage(hListBox, CB_GETCOUNT, 0, 0));
		for (int i = 0; i < itemCount; ++i) {
			LPARAM itemData = SendMessage(hListBox, CB_GETITEMDATA, (WPARAM)i, 0);
			if (CompareStringWString(settings.value("cb_apitrans_lang", ""), (WCHAR*)itemData) == true) {
				// 원하는 데이터를 가진 항목을 찾았으므로, 해당 항목을 선택합니다.
				SendMessage(hListBox, CB_SETCURSEL, (WPARAM)i, 0);
				break;
			}
		}
	}

	// 요약 언어
	hListBox = GetDlgItem(hwnd, IDC_COMBO_SUMMARY); // ListBox의 핸들을 가져옵니다.
	if (hListBox != NULL) {
		if (isStart) {
			int lenLang = sizeof(langEnv) / sizeof(langEnv[0]);
			for (int i = 0; i < lenLang; ++i) {
				SendMessage(hListBox, CB_ADDSTRING, 0, (LPARAM)langEnv[i]);
			}
		}

		// 첫 번째 아이템을 선택 상태로 설정
		SendMessage(hListBox, CB_SETCURSEL, settings["cb_summary_lang"].get<int>(), 0); // 두번째 1,0
	}

	// 번역에 사용할 API
	hListBox = GetDlgItem(hwnd, IDC_COMBO_TRANS_API); // ListBox의 핸들을 가져옵니다.
	if (hListBox != NULL) {
		if (isStart) {
			SendMessage(hListBox, CB_ADDSTRING, 0, (LPARAM)L"DeepL");
			SendMessage(hListBox, CB_ADDSTRING, 1, (LPARAM)L"DeepL Pro");
		}

		// 첫 번째 아이템을 선택 상태로 설정
		SendMessage(hListBox, CB_SETCURSEL, settings["cb_trans_api"].get<int>(), 0); // 두번째 1,0
	}

	// 요약에 사용할 API
	hListBox = GetDlgItem(hwnd, IDC_COMBO_SUM_API); // ListBox의 핸들을 가져옵니다.
	if (hListBox != NULL) {
		if (isStart) {
			SendMessage(hListBox, CB_ADDSTRING, 0, (LPARAM)L"OpenAI");
		}

		// 첫 번째 아이템을 선택 상태로 설정
		SendMessage(hListBox, CB_SETCURSEL, settings["cb_summary_api"].get<int>(), 0); // 두번째 1,0
	}

	// 요약 주기 : Minute
	wsprintf(tmp, L"%d", settings["cb_summary_min"].get<int>());
	SetDlgItemText(hwnd, IDC_EDIT_SUMMARY_MIN, tmp);

	// 폰트 사이즈 
	wsprintf(tmp, L"%d", settings["cb_font_size"].get<int>());
	SetDlgItemText(hwnd, IDC_EDIT_FONT_SIZE, tmp);

	// 지나간 폰트 사이즈 
	//wsprintf(tmp, L"%d", settings["cb_oldfont_size"].get<int>());
	//SetDlgItemText(hwnd, IDC_EDIT_OLDFONT_SIZE, tmp);

	// 요약 폰트 사이즈 
	wsprintf(tmp, L"%d", settings["cb_sumfont_size"].get<int>());
	SetDlgItemText(hwnd, IDC_EDIT_SUMFONT_SIZE, tmp);

	// 투명도
	hListBox = GetDlgItem(hwnd, IDC_COMBO_TRANSPARENT); // ListBox의 핸들을 가져옵니다.
	if (hListBox != NULL) {
		std::string transparentPercent = "";
		if (isStart) {
			// 0 ~ 100까지의 숫자를 추가합니다.
			for (int i = 0; i <= 100;) {
				wsprintf(tmp, L"%d", i);
				SendMessage(hListBox, CB_ADDSTRING, 0, (LPARAM)tmp);
				i += 10;
			}
		}

		if (settings.find("transparent") == settings.end()) settings["transparent"] = DEFULAT_TRANSPARENT;
		wsprintf(tmp, L"%d", settings["transparent"].get<int>());
		SetDlgItemText(hwnd, IDC_COMBO_TRANSPARENT, tmp);
	}

	// 폰트 컬러
	SetDlgItemText(hwnd, IDC_EDIT_FONT_COLOR, StringToWCHAR(settings.value("ed_font_color", "")).c_str());
	SetDlgItemText(hwnd, IDC_EDIT_OLDFONT_COLOR, StringToWCHAR(settings.value("ed_oldfont_color", "")).c_str());
	SetDlgItemText(hwnd, IDC_EDIT_SUMFONT_COLOR, StringToWCHAR(settings.value("ed_sumfont_color", "")).c_str());

	// 배경 컬러
	if (settings.find("bg_color") == settings.end()) settings["bg_color"] = DEFULAT_BG_COLOR;
	SetDlgItemText(hwnd, IDC_BG_COLOR, StringToWCHAR(settings.value("bg_color", "")).c_str());

	// API Key
	SetDlgItemText(hwnd, IDC_EDIT_TRANS_API_KEY, StringToWCHAR(settings.value("ed_trans_api_key", "")).c_str());
	SetDlgItemText(hwnd, IDC_EDIT_SUMMARY_API_KEY, StringToWCHAR(settings.value("ed_summary_api_key", "")).c_str());

	// 요약 힌트
	SetDlgItemText(hwnd, IDC_EDIT_SUMMARY_HINT, StringToWCHAR(settings.value("ed_summary_hint", "")).c_str());
}

// 초기화
void CSettings::InitSettings(HWND hwnd) {
	// settings에 Default 값 셋팅
	DefaultJson();
	RefreshSettings(hwnd, false);
}

// 설정 파일 읽기
void CSettings::ReadSettings(const std::string& filePath) {
	// 파일에서 JSON 데이터 읽기
	std::string strFileName = RealTrans::GetInstance()->GetExecutePath() + filePath;
	std::ifstream file(strFileName);
	if (file.is_open()) {
		file >> settings;
		file.close();

		// 추가 인자 확인
		if (settings.find("transparent") == settings.end()) settings["transparent"] = DEFULAT_TRANSPARENT;
		if (settings.find("bg_color") == settings.end()) settings["bg_color"] = DEFULAT_BG_COLOR;

		// 옛 값 변환(TASK_12 결정 5): 바뀌었으면 바로 저장
		if (MigrateSettings()) SaveSimpleSettings();
	}
	else {
		DefaultJson();
	}
}

// 설정 파일을 읽고 현재 설정에	적용
void CSettings::LoadSettings(HWND hwnd, const std::string& filePath)
{
	ReadSettings(filePath);

	RefreshSettings(hwnd, true);
}

void CSettings::DumpSettings() {
	// json 객체를 문자열로 변환 (들여쓰기 포함)
	std::string dump = settings.dump(4);

	// UTF-8 문자열을 UTF-16으로 변환
	std::wstring wdump = Utf8ToWideString(dump);

	// OutputDebugString으로 출력
	OutputDebugStringW(L"===== Settings Dump =====\n");
	OutputDebugStringW(wdump.c_str());
	OutputDebugStringW(L"\n========================\n");
}

void CSettings::SetFontSize(HWND hEdit) {
	HFONT hFont = CreateFont(20, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, ANSI_CHARSET,
		OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
		DEFAULT_PITCH | FF_SWISS, TEXT("Arial"));
	SendMessage(hEdit, WM_SETFONT, (WPARAM)hFont, TRUE);
}

// 정적 다이얼로그 프로시저 - 인스턴스와 연결된 실제 프로시저 호출
INT_PTR CALLBACK CSettings::StaticDialogProc(HWND hwndDlg, UINT uMsg, WPARAM wParam, LPARAM lParam) {
	// WM_INITDIALOG 메시지에서 인스턴스 포인터 설정
	if (uMsg == WM_INITDIALOG) {
		// lParam으로 전달된 this 포인터를 hwndDlg의 사용자 데이터로 저장
		SetWindowLongPtr(hwndDlg, GWLP_USERDATA, (LONG_PTR)lParam);
		CSettings* pThis = (CSettings*)lParam;
		// 다이얼로그 핸들 저장
		pThis->m_hDlg = hwndDlg;
	}

	// 인스턴스 포인터 가져오기
	CSettings* pThis = (CSettings*)GetWindowLongPtr(hwndDlg, GWLP_USERDATA);

	// 인스턴스가 있으면 해당 인스턴스의 DialogProc 호출
	if (pThis) {
		return pThis->DialogProc(hwndDlg, uMsg, wParam, lParam);
	}

	return FALSE;
}

// 인스턴스 다이얼로그 프로시저
INT_PTR CSettings::DialogProc(HWND hwndDlg, UINT uMsg, WPARAM wParam, LPARAM lParam) {
	switch (uMsg) {
	case WM_INITDIALOG:
	{
		// 다이얼로그 초기화 코드 시작
		LoadSettings(hwndDlg, "config.json");
		SetFontSize(GetDlgItem(hwndDlg, IDC_EDIT_SUMMARY_HINT));
		SetFontSize(GetDlgItem(hwndDlg, IDC_EDIT_TRANS_API_KEY));
		SetFontSize(GetDlgItem(hwndDlg, IDC_EDIT_SUMMARY_API_KEY));

		return (INT_PTR)TRUE;
	}

	case WM_COMMAND:
	{
		int wmId = LOWORD(wParam);
		int wmEvent = HIWORD(wParam);

		switch (wmId)
		{
		case IDCANCEL: // 취소
			DestroyWindow(hwndDlg);   // 모덜리스 창: EndDialog 는 숨기기만 해 열 때마다 창이 쌓임
			m_hDlg = NULL;
			RealTrans::GetInstance()->SetSettingStatus(false);
			return (INT_PTR)TRUE;
		case IDSUPPLY: // 저장 및 종료
			SaveSettings(hwndDlg, "config.json");
			RealTrans::GetInstance()->SetNemoViewerConfig();
			DestroyWindow(hwndDlg);   // 모덜리스 창: EndDialog 는 숨기기만 해 열 때마다 창이 쌓임
			m_hDlg = NULL;
			RealTrans::GetInstance()->SetSettingStatus(false);
			// 엔진에 반영(장치·정밀도는 재시작 없이 재로드, 필요한 모델이 없으면 받기 창)
			BgJob::GetInstance()->ApplySettings(RealTrans::GetInstance()->GetHwnd());
			return (INT_PTR)TRUE;
		case ID_INIT: // 초기화
			if (wmEvent == BN_CLICKED)
				InitSettings(hwndDlg);
			break;

		case IDC_CHECK_PCTRANS:
			if (wmEvent == BN_CLICKED) {
				// PC 번역 체크박스 처리 로직
				//bool checked = (IsDlgButtonChecked(hwndDlg, IDC_CHECK_PCTRANS) == BST_CHECKED);
				// 필요한 처리를 여기에 구현
			}
			break;
		case IDC_CHECK_APITRANS:
			if (wmEvent == BN_CLICKED) {
				// API 번역 체크박스 처리 로직
				//bool checked = (IsDlgButtonChecked(hwndDlg, IDC_CHECK_APITRANS) == BST_CHECKED);
				// 필요한 처리를 여기에 구현
			}
			break;
		// 실행 장치·음성인식 정밀도·입력 장치는 저장 때 재시작 없이 반영(TASK_12) — 재시작 안내 없음

		}
	}
	break;
	case WM_CLOSE:
		DestroyWindow(hwndDlg);   // 모덜리스 창: EndDialog 는 숨기기만 해 열 때마다 창이 쌓임
		m_hDlg = NULL;
		RealTrans::GetInstance()->SetSettingStatus(false);
		return (INT_PTR)TRUE;
	}
	return (INT_PTR)FALSE;
}

// 글로벌 다이얼로그 프로시저 함수 (외부에서 접근하기 위한 함수)
INT_PTR CALLBACK DialogProc(HWND hwndDlg, UINT uMsg, WPARAM wParam, LPARAM lParam) {
	return CSettings::StaticDialogProc(hwndDlg, uMsg, wParam, lParam);
}