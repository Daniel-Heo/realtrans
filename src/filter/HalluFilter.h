#pragma once
// 환각 필터(설계서 §2.4, D9): Cohere 14개 언어 필터 표로 ASR 결과 문장이 환각인지 판정.
// 판정 규칙은 runTransWin.py halu_filter()와 같다(길이는 코드포인트 수).
//   "(패턴)" : 패턴 포함 + 남은 글자 5 이하, 또는 패턴이 2회 이상(겹치지 않게) 나오고 패턴 글자 비중이 50% 이상
//   "[패턴]" : 패턴 포함 + 남은 글자 2 이하
//   "*패턴*" : 패턴 포함
//   그 외    : 문장 전체 일치
// 예외: '('로 시작하지만 ')'로 끝나지 않는 항목(nl "(C) TV GELDERLAND 2021")은 일치 규칙으로 처리(원본 결함 수정).
// 꺼져 있으면 파일을 읽지 않고 항상 false. 켜기/끄기·판정은 여러 스레드에서 불러도 된다.
#include <atomic>
#include <cstddef>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

class HalluFilter {
public:
    HalluFilter() = default;
    HalluFilter(const HalluFilter&) = delete;
    HalluFilter& operator=(const HalluFilter&) = delete;

    // 필터 파일 경로를 정한다. 켜져 있으면 바로 읽고, 꺼져 있으면 경로만 기억(켤 때 읽음).
    // 반환: 켜져 있을 때 읽기 성공 여부, 꺼져 있으면 true.
    bool Load(const std::wstring& path);
    // 켜기/끄기. 켤 때 아직 읽으려 한 적이 없으면 그때 읽는다(실패 시 판정은 false, GetError로 확인).
    // 읽기에 실패한 뒤에는 다시 시도하지 않는다 — 다시 읽으려면 Load 를 부른다.
    void SetEnabled(bool enabled);
    bool IsEnabled() const { return m_enabled.load(); }
    bool IsLoaded() const;
    std::wstring GetError() const;

    // text_utf8: ASR 결과(UTF-8), lang: 2자 언어 코드(ko, en …). 표에 없는 언어는 false.
    bool IsHallucination(const std::string& text_utf8, const std::string& lang) const;

    // UTF-8 코드포인트 수(Python len과 같음).
    static size_t CodepointCount(const std::string& s);

    // 한글 완성형 한 글자 결과인지(끝 '.' 하나는 떼고 봄, 예: "네."). ?·!는 떼지 않는다.
    static bool IsSingleHangulSyllable(const std::string& text_utf8);

    // 반복 단어 정리: 공백·문장부호로 단어를 나눠 문장 전체에서 세고, kRepeatMin 번 이상 나온 단어는
    // 첫 번째만 남기고 나머지(뒤에 붙은 구분자 포함)를 지운다. 단, 그런 단어들이 전체 단어의
    // kRepeatPercent% 이상일 때만 정리한다(정상 문장의 the·것 보호). 바뀌었으면 true.
    static constexpr size_t kRepeatMin = 5;
    static constexpr size_t kRepeatPercent = 50;
    static bool CollapseRepeatedWords(std::string& text_utf8);

private:
    enum class Rule { Exact, Paren, Bracket, Star };
    struct Entry {
        Rule rule;
        std::string pattern;   // 규칙 판정에 쓰는 문자열(Exact는 항목 전체)
        size_t patternLen;     // pattern 코드포인트 수
    };
    using Table = std::unordered_map<std::string, std::vector<Entry>>;

    bool LoadLocked();  // m_mutex 잡은 상태에서 호출
    static Entry MakeEntry(const std::string& item);
    static bool Match(const Entry& e, const std::string& text, size_t textLen);
    static size_t CountNonOverlapping(const std::string& text, const std::string& pattern, size_t textLen);

    mutable std::mutex m_mutex;
    std::atomic<bool> m_enabled{ true };
    bool m_loaded = false;
    bool m_attempted = false;   // 현재 경로로 읽기를 시도했는지
    std::wstring m_path;
    std::wstring m_error;
    Table m_table;
};
