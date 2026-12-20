#include "HalluFilter.h"

#include <fstream>
#include <iterator>
#include <unordered_set>

#include "../tokenizer/json.hpp"

namespace {
// runTransWin.py halu_filter()의 길이 기준
constexpr size_t kParenMaxExtra = 5;    // "(..)" 포함 규칙: 남은 글자 수 한도
constexpr size_t kBracketMaxExtra = 2;  // "[..]" 규칙: 남은 글자 수 한도
constexpr size_t kParenMinRepeat = 2;   // "(..)" 반복 규칙: 최소 반복 횟수
constexpr size_t kParenRatioShift = 1;  // (패턴 길이*반복)<<1 >= 문장 길이 → 비중 50% 이상

inline bool IsContinuationByte(unsigned char c) { return (c & 0xC0) == 0x80; }

// 마지막 코드포인트의 시작 바이트 위치(빈 문자열이면 0)
size_t LastCodepointStart(const std::string& s) {
    size_t i = s.size();
    while (i > 0) {
        --i;
        if (!IsContinuationByte(static_cast<unsigned char>(s[i]))) return i;
    }
    return 0;
}

// Python s[1:-1]과 같은 자르기(첫 글자는 '(' '[' '*' 같은 ASCII)
std::string SliceInner(const std::string& item) {
    if (HalluFilter::CodepointCount(item) <= 2) return std::string();
    const size_t last = LastCodepointStart(item);
    return item.substr(1, last - 1);
}

// 반복 단어 정리용 구분자: 공백 + 문장부호(UTF-8 한 코드포인트)
constexpr const char* kWordSeps[] = {
    " ", "\t", "\r", "\n", ",", ".", "!", "?", ";", ":",
    "\xE3\x80\x80",  // U+3000 전각 공백
    "\xE3\x80\x81",  // 、
    "\xE3\x80\x82",  // 。
    "\xEF\xBC\x8C",  // ，
    "\xEF\xBC\x8E",  // ．
    "\xEF\xBC\x81",  // ！
    "\xEF\xBC\x9F",  // ？
    "\xEF\xBC\x9B",  // ；
    "\xEF\xBC\x9A",  // ：
    "\xE2\x80\xA6",  // …
};

// s[i]에서 시작하는 코드포인트의 바이트 수
size_t CodepointBytes(const std::string& s, size_t i) {
    size_t n = 1;
    while (i + n < s.size() && IsContinuationByte(static_cast<unsigned char>(s[i + n]))) ++n;
    return n;
}

bool IsWordSep(const std::string& s, size_t i, size_t n) {
    for (const char* sep : kWordSeps) {
        if (s.compare(i, n, sep) == 0) return true;
    }
    return false;
}

struct WordPiece {
    std::string word;   // 단어(구분자 제외)
    std::string sep;    // 단어 뒤에 붙은 구분자들
};
}  // namespace

size_t HalluFilter::CodepointCount(const std::string& s) {
    size_t n = 0;
    for (const char ch : s) {
        if (!IsContinuationByte(static_cast<unsigned char>(ch))) ++n;
    }
    return n;
}

bool HalluFilter::CollapseRepeatedWords(std::string& text_utf8) {
    // 단어 + 뒤 구분자 조각으로 나눈다(맨 앞 구분자는 head)
    std::string head;
    std::vector<WordPiece> pieces;
    for (size_t i = 0; i < text_utf8.size();) {
        const size_t n = CodepointBytes(text_utf8, i);
        if (IsWordSep(text_utf8, i, n)) {
            if (pieces.empty()) head.append(text_utf8, i, n);
            else pieces.back().sep.append(text_utf8, i, n);
        } else {
            if (pieces.empty() || !pieces.back().sep.empty()) pieces.emplace_back();
            pieces.back().word.append(text_utf8, i, n);
        }
        i += n;
    }
    std::unordered_map<std::string, size_t> counts;
    for (const WordPiece& p : pieces) ++counts[p.word];
    // 5번 이상 나온 단어들이 전체 단어의 kRepeatPercent% 이상일 때만 환각으로 본다
    size_t repeated = 0;
    for (const auto& kv : counts) {
        if (kv.second >= kRepeatMin) repeated += kv.second;
    }
    if (repeated == 0 || repeated * 100 < pieces.size() * kRepeatPercent) return false;
    // 5번 이상 나온 단어는 첫 번째만 남기고 뒤의 것을 지운다
    std::unordered_set<std::string> kept;
    std::string out = head;
    for (const WordPiece& p : pieces) {
        if (counts[p.word] >= kRepeatMin) {
            if (kept.count(p.word) != 0) continue;
            kept.insert(p.word);
        }
        out += p.word;
        out += p.sep;
    }
    text_utf8.swap(out);
    return true;
}

HalluFilter::Entry HalluFilter::MakeEntry(const std::string& item) {
    Entry e;
    const char head = item.empty() ? '\0' : item[0];
    if (head == '(' && item.back() == ')') {
        e.rule = Rule::Paren;
        e.pattern = SliceInner(item);
    } else if (head == '[') {
        e.rule = Rule::Bracket;
        e.pattern = SliceInner(item);
    } else if (head == '*') {
        e.rule = Rule::Star;
        e.pattern = SliceInner(item);
    } else {
        // 일반 일치 항목 + '('로 시작하나 ')'로 안 끝나는 항목(원본 결함 수정)
        e.rule = Rule::Exact;
        e.pattern = item;
    }
    e.patternLen = CodepointCount(e.pattern);
    return e;
}

bool HalluFilter::Load(const std::wstring& path) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_path = path;
    m_loaded = false;
    m_attempted = false;   // 경로를 새로 정함 = 명시적 재시도
    m_table.clear();
    m_error.clear();
    if (!m_enabled.load()) return true;  // 꺼져 있으면 읽지 않음(D9)
    return LoadLocked();
}

bool HalluFilter::LoadLocked() {
    m_attempted = true;
    m_loaded = false;
    m_table.clear();
    if (m_path.empty()) {
        m_error = L"필터 파일 경로가 없음";
        return false;
    }
    std::ifstream in(m_path, std::ios::binary);
    if (!in) {
        m_error = L"필터 파일을 열 수 없음";
        return false;
    }
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    nlohmann::json root = nlohmann::json::parse(text, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        m_error = L"필터 파일 json 형식 오류";
        return false;
    }
    Table table;
    for (auto it = root.begin(); it != root.end(); ++it) {
        if (!it.value().is_array()) continue;
        std::vector<Entry>& list = table[it.key()];
        for (const auto& v : it.value()) {
            if (v.is_string()) list.push_back(MakeEntry(v.get<std::string>()));
        }
    }
    m_table.swap(table);
    m_loaded = true;
    m_error.clear();
    return true;
}

void HalluFilter::SetEnabled(bool enabled) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_enabled.store(enabled);
    // 아직 읽으려 한 적이 없을 때만 읽는다(실패 후 매번 다시 열지 않음 — 재시도는 Load 로)
    if (enabled && !m_loaded && !m_attempted && !m_path.empty()) LoadLocked();
}

bool HalluFilter::IsLoaded() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_loaded;
}

std::wstring HalluFilter::GetError() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_error;
}

// re.findall(리터럴 패턴)과 같은 겹치지 않는 왼쪽부터 개수. 빈 패턴은 Python처럼 글자 수+1.
size_t HalluFilter::CountNonOverlapping(const std::string& text, const std::string& pattern, size_t textLen) {
    if (pattern.empty()) return textLen + 1;
    size_t count = 0;
    size_t pos = text.find(pattern);
    while (pos != std::string::npos) {
        ++count;
        pos = text.find(pattern, pos + pattern.size());
    }
    return count;
}

bool HalluFilter::Match(const Entry& e, const std::string& text, size_t textLen) {
    switch (e.rule) {
    case Rule::Exact:
        return text == e.pattern;
    case Rule::Star:
        return text.find(e.pattern) != std::string::npos;
    case Rule::Bracket:
        return text.find(e.pattern) != std::string::npos && textLen <= e.patternLen + kBracketMaxExtra;
    case Rule::Paren: {
        if (text.find(e.pattern) != std::string::npos && textLen <= e.patternLen + kParenMaxExtra) return true;
        const size_t n = CountNonOverlapping(text, e.pattern, textLen);
        return n >= kParenMinRepeat && ((e.patternLen * n) << kParenRatioShift) >= textLen;
    }
    }
    return false;
}

bool HalluFilter::IsSingleHangulSyllable(const std::string& text_utf8) {
    size_t n = text_utf8.size();
    if (n == 4 && text_utf8[3] == '.') n = 3;
    if (n != 3) return false;
    const unsigned b0 = static_cast<unsigned char>(text_utf8[0]);
    const unsigned b1 = static_cast<unsigned char>(text_utf8[1]);
    const unsigned b2 = static_cast<unsigned char>(text_utf8[2]);
    if ((b0 & 0xF0u) != 0xE0u || (b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) return false;
    const unsigned cp = ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
    return cp >= 0xAC00u && cp <= 0xD7A3u;   // 한글 완성형 음절
}

bool HalluFilter::IsHallucination(const std::string& text_utf8, const std::string& lang) const {
    if (!m_enabled.load()) return false;
    // [추가 2026-12-20] 한글 한 글자 결과는 건너뛴다(필터 표·언어와 상관없이)
    if (IsSingleHangulSyllable(text_utf8)) return true;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_loaded) return false;
    const auto it = m_table.find(lang);
    if (it == m_table.end()) return false;
    const size_t textLen = CodepointCount(text_utf8);
    for (const Entry& e : it->second) {
        if (Match(e, text_utf8, textLen)) return true;
    }
    return false;
}
