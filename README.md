<h1 align="center">RealTrans ( English )</h1>
<p align="center">
    <a href="https://github.com/Daniel-Heo/realtrans/issues"><img alt="GitHub issues" src="https://img.shields.io/github/issues/Daniel-Heo/realtrans"></a>
    <a href="https://github.com/Daniel-Heo/realtrans/pulls"><img alt="GitHub pull requests" src="https://img.shields.io/github/issues-pr/Daniel-Heo/realtrans"></a>
    <a href="https://github.com/Daniel-Heo/realtrans/releases/latest"><img alt="GitHub downloads" src="https://img.shields.io/github/downloads/Daniel-Heo/realtrans/total?label=downloads(github)"></a>
    <a href="https://github.com/Daniel-Heo/realtrans/releases/latest"><img alt="GitHub release (latest SemVer)" src="https://img.shields.io/github/v/release/Daniel-Heo/realtrans"></a>
    <a href="https://github.com/Daniel-Heo/realtrans/commits/master"><img alt="GitHub commits since latest release (by date)" src="https://img.shields.io/github/commits-since/Daniel-Heo/realtrans/latest"></a><br>
    <a href="https://github.com/Daniel-Heo/realtrans/stargazers"><img alt="GitHub Repo stars" src="https://img.shields.io/github/stars/Daniel-Heo/realtrans?style=social"></a>
    <a href="https://github.com/Daniel-Heo/realtrans/network/members"><img alt="GitHub forks" src="https://img.shields.io/github/forks/Daniel-Heo/realtrans?style=social"></a>
	<a href="https://deepwiki.com/Daniel-Heo/realtrans"><img alt="Ask DeepWiki" src="https://img.shields.io/badge/DeepWiki-Ask-blue"></a>
</p>

![](thumbnail.png?raw=true)

![](setting.png?raw=true)

![](summary.png?raw=true)

![](text_trans.png?raw=true)

Real-time speech translation for Windows. RealTrans listens to the current sound output device (or a microphone), turns speech into sentences with **Cohere Transcribe 2.0** and translates them with **Tencent Hy-MT3-1.8B**. Since version 3.0 everything runs in a native C++ program (MFC + ONNX Runtime) — **Python is no longer needed**.

- Speech recognition: Cohere Transcribe 2.0 (ONNX, int4)
- Translation: Hy-MT3-1.8B (ONNX Runtime GenAI, int4)
- Voice activity detection: NemoVAD (WebRTC VAD), tokenizer: NemoTokenizer (C++)
- Optional APIs: OpenAI (summary), DeepL (translation)
- Text / file translation, hallucination filter
- OS: Windows 10, 11 (64-bit)

### What changed in 3.0

| | 2.x | 3.0 |
|---|---|---|
| Runtime | Python + PyTorch | C++ only (no Python) |
| Speech recognition | Faster Whisper | Cohere Transcribe 2.0 |
| Translation | NLLB-200 (CTranslate2) | Hy-MT3-1.8B |
| Install | Python, install.bat, cuDNN | unzip and run (GPU: CUDA 13 + cuDNN 9) |
| Languages | many | 14 (see below) |

Settings from 2.x (`config.json`) are converted automatically on first start.

### Install

1. Update the NVIDIA graphics driver to the latest version. Without an NVIDIA GPU the program runs on the CPU (skip step 2).
2. For GPU use (NVIDIA driver 580 or newer), install CUDA Toolkit 13.0+ and cuDNN 9.x for CUDA 13 yourself. The CUDA/cuDNN DLLs are not included in the release.
   - Copy these 3 files from the CUDA Toolkit `bin` folder into the RealTrans folder (next to `RealTrans.exe`): `cublas64_13.dll`, `cublasLt64_13.dll`, `cudart64_13.dll`
   - cuDNN is also required: copy `cudnn64_9.dll` and the other `cudnn_*64_9.dll` files (10 files) from the cuDNN `bin\13.x` folder into the same folder, or add that folder to `PATH`.
   - Tested with CUDA 13.0 and cuDNN 9.24.
3. Unzip the release into a folder and run `RealTrans.exe`.
4. On first start the models are downloaded into the `models\` folder next to the program. This can take a while depending on the network.

### Usage

- Click the gear icon (top left) to open the settings.
- Voice input: speaker (what the PC is playing) or microphone.
- Voice language: one of 14 languages or Auto. Target language: the language to translate into.
- Device: CUDA (NVIDIA GPU) or CPU.
- Hallucination filter: on by default (removes typical non-speech results and collapses runaway word repetition).
- Translation by API (DeepL) and summary by API (OpenAI) need your own API key.

### Supported languages (speech recognition and translation)

Arabic, Chinese (Simplified), Dutch, English, French, German, Greek, Italian, Japanese, Korean, Polish, Portuguese, Spanish, Vietnamese

UI: Korean, English, German, Spanish, French, Italian, Japanese, Portuguese, Russian, Chinese, Arabic, Hindi

### Requirements (measured on RTX 3080)

| Speech recognition + translation | VRAM (peak) |
|---|---|
| int4 + int4 | about 4.1 GB |

- A 6 GB GPU is enough. Without an NVIDIA GPU use the CPU.
- CPU mode works without a GPU and keeps up with real time (about 2.5 s of processing per 10 s of speech on an i5-12600KF), but subtitles appear about 2–3 seconds after each sentence ends. With CUDA the delay is much shorter.

### Hallucination filter

File: `hallucination_filter_cohere.json` (14 languages)

    "en": [
        "you",            -> filters sentences that match exactly
        "*Thank*",        -> filters sentences containing Thank
        "(Oh)",           -> filtered when the sentence contains Oh with 5 or fewer other characters,
                             or Oh appears 2 times or more and takes up 50% or more of the sentence
        "[www.rrr.org]"   -> filtered when the sentence contains it with 2 or fewer other characters
    ]

In addition, when the filter is on, words that appear 5 times or more in one recognized sentence are kept only once (first occurrence) — but only when such words make up 50% or more of all words in the sentence, so normal sentences are not touched.

### Build from source

- Visual Studio 2022, x64, `src\RealTrans.sln`
- Not included in the repository (too large): ONNX Runtime 1.32.0 GPU (CUDA 13) and ONNX Runtime GenAI DLLs in `src\third_party\onnxruntime\lib`, `src\third_party\onnxruntime_genai\lib`, CUDA 13 / cuDNN 9 DLLs, and the models.
- `release.bat` copies the program, DLLs and setting files into the release folder (`src\pipeline\scripts\copy_runtime.bat`, `RT_CUDA_DLL_DIR` sets the CUDA DLL folder).

## Terms of Use

The use of the source for the following purposes is prohibited.

* Any act that violates the MITNC(MIT+No Claude) License and the laws of your country.

## Disclaimer

I am not liable for any direct, indirect, consequential, incidental, or special damages arising out of or in any way connected with the use/misuse or inability to use this software.

[!["Buy Me A Coffee"](https://www.buymeacoffee.com/assets/img/custom_images/orange_img.png)](https://www.buymeacoffee.com/realtrans)

## Troubleshooting

- The PC plays sound but RealTrans detects nothing: Start > Settings > System > Sound, select the device the sound finally comes out of.
- The model download stops or fails: check the network and restart. Partly downloaded files are resumed.
- CUDA cannot be used: check that CUDA 13 and cuDNN 9 are installed and in `PATH`, update the NVIDIA driver, or select CPU in the settings.

--------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
# RealTrans ( 한국어 )

윈도우용 실시간 음성 번역 프로그램입니다. 현재 소리 출력 장치(또는 마이크)의 음성을 **Cohere Transcribe 2.0**으로 문장으로 만들고 **Tencent Hy-MT3-1.8B**로 번역합니다. 3.0부터는 C++ 프로그램(MFC + ONNX Runtime) 하나로 동작하며 **파이선이 더 이상 필요 없습니다.**

- 음성인식: Cohere Transcribe 2.0 (ONNX, int4)
- 번역: Hy-MT3-1.8B (ONNX Runtime GenAI, int4)
- 음성 구간 검출: NemoVAD (WebRTC VAD), 토크나이저: NemoTokenizer (C++)
- 선택 API: OpenAI (요약), DeepL (번역)
- 텍스트·파일 번역, 할루시네이션 필터
- 지원 OS: Windows 10, 11 (64비트)

### 3.0에서 바뀐 점

| | 2.x | 3.0 |
|---|---|---|
| 실행 환경 | 파이선 + PyTorch | C++만 (파이선 없음) |
| 음성인식 | Faster Whisper | Cohere Transcribe 2.0 |
| 번역 | NLLB-200 (CTranslate2) | Hy-MT3-1.8B |
| 설치 | 파이선, install.bat, cuDNN | 압축 풀고 실행 (GPU: CUDA 13 + cuDNN 9) |
| 언어 | 다수 | 14개 (아래 참고) |

2.x의 설정 파일(`config.json`)은 처음 실행할 때 자동으로 변환됩니다.

### 설치

1. NVIDIA 그래픽 드라이버를 최신으로 업데이트합니다. NVIDIA GPU가 없으면 CPU로 동작합니다(2번은 건너뜀).
2. GPU로 쓰려면(NVIDIA 드라이버 580 이상) CUDA Toolkit 13.0 이상과 CUDA 13용 cuDNN 9.x를 직접 설치합니다. 배포본에는 CUDA·cuDNN DLL이 들어 있지 않습니다.
   - CUDA Toolkit의 `bin` 폴더에서 다음 3개 파일을 RealTrans 폴더(`RealTrans.exe`가 있는 곳)로 복사합니다: `cublas64_13.dll`, `cublasLt64_13.dll`, `cudart64_13.dll`
   - cuDNN도 필요합니다: cuDNN의 `bin\13.x` 폴더에서 `cudnn64_9.dll`과 나머지 `cudnn_*64_9.dll`(모두 10개)을 같은 폴더로 복사하거나, 그 폴더를 `PATH`에 넣습니다.
   - 시험 환경: CUDA 13.0, cuDNN 9.24.
3. 배포 파일을 폴더에 풀고 `RealTrans.exe`를 실행합니다.
4. 처음 실행하면 프로그램 옆 `models\` 폴더로 모델을 내려받습니다. 네트워크 상태에 따라 시간이 걸릴 수 있습니다.

### 사용법

- 왼쪽 위 톱니바퀴를 눌러 설정을 엽니다.
- 음성 입력: 스피커(PC에서 나오는 소리) 또는 마이크.
- 음성 언어: 14개 언어 중 하나 또는 자동. 번역 언어: 번역할 언어.
- 처리 장치: CUDA(NVIDIA GPU) 또는 CPU.
- 할루시네이션 필터: 기본 켜짐(음성이 아닌 전형적인 결과를 거르고, 같은 단어가 비정상적으로 반복되면 정리).
- API 번역(DeepL)과 API 요약(OpenAI)은 본인의 API 키가 필요합니다.

### 지원 언어 (음성인식·번역)

아랍어, 중국어(간체), 네덜란드어, 영어, 프랑스어, 독일어, 그리스어, 이탈리아어, 일본어, 한국어, 폴란드어, 포르투갈어, 스페인어, 베트남어

UI: 한국어, 영어, 독일어, 스페인어, 프랑스어, 이탈리아어, 일본어, 포르투갈어, 러시아어, 중국어, 아랍어, 힌디어

### 요구 사양 (RTX 3080 측정)

| 음성인식 / 번역 | VRAM (최대) |
|---|---|
| int4 / int4 | 약 4.1 GB |

- 6 GB GPU면 충분합니다. NVIDIA GPU가 없으면 CPU를 쓰세요.
- CPU 모드는 GPU 없이도 실시간을 따라갑니다(i5-12600KF 기준 음성 10초에 처리 약 2.5초). 다만 문장이 끝나고 자막이 뜨기까지 2~3초 지연이 있습니다. CUDA를 쓰면 지연이 훨씬 짧습니다.

### 할루시네이션 필터

파일: `hallucination_filter_cohere.json` (14개 언어)

    "en": [
        "you",            -> 정확히 같은 문장을 필터
        "*Thank*",        -> Thank가 들어간 문장을 필터
        "(Oh)",           -> Oh가 들어가고 남는 글자가 5자 이하이거나,
                             Oh가 2번 이상 나와 문장의 50% 이상을 차지하면 필터
        "[www.rrr.org]"   -> 이 문자열이 들어가고 남는 글자가 2자 이하이면 필터
    ]

또한 필터가 켜져 있으면, 인식된 한 문장에서 5번 이상 나온 단어는 첫 번째 하나만 남깁니다. 단, 그런 단어가 문장 전체 단어의 50% 이상일 때만 정리하므로 정상 문장은 바뀌지 않습니다.

### 소스로 빌드

- Visual Studio 2022, x64, `src\RealTrans.sln`
- 저장소에 들어 있지 않은 것(용량이 큼): `src\third_party\onnxruntime\lib`, `src\third_party\onnxruntime_genai\lib`의 ONNX Runtime 1.32.0 GPU(CUDA 13)·ONNX Runtime GenAI DLL, CUDA 13·cuDNN 9 DLL, 모델.
- `release.bat`이 실행 파일·DLL·설정 파일을 배포 폴더로 복사합니다(`src\pipeline\scripts\copy_runtime.bat`, CUDA DLL 폴더는 `RT_CUDA_DLL_DIR`로 지정).

## 이용 약관

다음과 같은 목적으로 소스를 사용하는 것을 금지합니다.

* MITNC(MIT+No Claude) License와 해당 국가의 법률에 위배되는 행위

## 부연 설명

이 소프트웨어의 사용으로 발생하는 직접적, 간접적, 결과적, 우발적 또는 특별한 손해에 대해 책임을 지지 않습니다.

[!["Buy Me A Coffee"](https://www.buymeacoffee.com/assets/img/custom_images/orange_img.png)](https://www.buymeacoffee.com/realtrans)

## 문제 해결

- 컴퓨터에서 소리는 나는데 RealTrans가 음성을 감지하지 못하는 경우: 시작 > 설정 > 시스템 > 소리에서 소리가 최종적으로 나오는 출력 장치를 선택하세요.
- 모델 다운로드가 멈추거나 실패하는 경우: 네트워크를 확인하고 다시 실행하세요. 받다 만 파일은 이어서 받습니다.
- CUDA를 쓸 수 없는 경우: CUDA 13·cuDNN 9가 설치되어 `PATH`에 있는지 확인하고, NVIDIA 드라이버를 업데이트하거나 설정에서 CPU를 선택하세요.
