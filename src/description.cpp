#include "description.h"

#define MD4C_USE_UTF16
#include "md4c.h"

#include <algorithm>
#include <cstdint>
#include <utility>

namespace luna {
namespace {

struct List {
    bool ordered;
    unsigned next;
};

struct Rtf {
    RichDescription result;
    std::vector<List> lists;
    std::vector<size_t> trailingBreaks;
    long position = 0;
    bool lineOpen = false;
    bool prefixed = false;

    void Break() {
        trailingBreaks.push_back(result.rtf.size());
        result.rtf += "\\par\n";
        ++position;
        lineOpen = false;
    }

    void Write(const wchar_t* text, size_t count) {
        for (size_t i = 0; i < count; ++i) {
            const wchar_t value = text[i];
            if (value == L'\r' || value == L'\n') {
                if (value == L'\r' && i + 1 < count && text[i + 1] == L'\n') ++i;
                Break();
                continue;
            }
            if (value == L'\\' || value == L'{' || value == L'}') result.rtf.push_back('\\');
            if (value != L' ' && value != L'\t') trailingBreaks.clear();
            if (value == L'\t') result.rtf += "\\tab ";
            else if (value >= 32 && value < 127) result.rtf.push_back(static_cast<char>(value));
            else result.rtf += "\\u" + std::to_string(static_cast<int16_t>(value ? value : 0xFFFD)) + "?";
            ++position;
            lineOpen = true;
        }
    }

    void Write(const std::wstring& text) { Write(text.data(), text.size()); }
    void FinishLine() { if (lineOpen) Break(); }
};

std::wstring Entity(const wchar_t* text, size_t count) {
    std::wstring entity(text, count);
    if (entity == L"&amp;") return L"&";
    if (entity == L"&lt;") return L"<";
    if (entity == L"&gt;") return L">";
    if (entity == L"&quot;") return L"\"";
    if (entity == L"&apos;" || entity == L"&#39;") return L"'";
    if (entity == L"&nbsp;") return L"\u00a0";
    if (count < 4 || text[1] != L'#') return entity;
    const bool hex = text[2] == L'x' || text[2] == L'X';
    unsigned value = 0;
    for (size_t i = hex ? 3 : 2; i + 1 < count; ++i) {
        const wchar_t ch = text[i];
        const unsigned digit = ch >= L'0' && ch <= L'9' ? ch - L'0' :
            ch >= L'a' && ch <= L'f' ? ch - L'a' + 10 :
            ch >= L'A' && ch <= L'F' ? ch - L'A' + 10 : 16;
        if (digit >= (hex ? 16u : 10u) || value > 0x10ffffu) return entity;
        value = value * (hex ? 16u : 10u) + digit;
    }
    if (!value || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff)) return L"\ufffd";
    if (value <= 0xffff) return std::wstring(1, static_cast<wchar_t>(value));
    value -= 0x10000;
    return {static_cast<wchar_t>(0xd800 + (value >> 10)), static_cast<wchar_t>(0xdc00 + (value & 0x3ff))};
}

std::wstring Attribute(const MD_ATTRIBUTE& attribute) {
    std::wstring value;
    if (!attribute.size) return value;
    for (size_t i = 0; attribute.substr_offsets[i] < attribute.size; ++i) {
        const auto start = attribute.substr_offsets[i];
        const auto size = attribute.substr_offsets[i + 1] - start;
        if (attribute.substr_types[i] == MD_TEXT_ENTITY) value += Entity(attribute.text + start, size);
        else value.append(attribute.text + start, size);
    }
    return value;
}

int BeginBlock(MD_BLOCKTYPE type, void* detail, void* data) {
    auto& out = *static_cast<Rtf*>(data);
    switch (type) {
    case MD_BLOCK_UL:
        out.lists.push_back({false, 0});
        break;
    case MD_BLOCK_OL:
        out.lists.push_back({true, static_cast<MD_BLOCK_OL_DETAIL*>(detail)->start});
        break;
    case MD_BLOCK_LI: {
        out.FinishLine();
        out.prefixed = true;
        out.result.rtf += "{\\li" + std::to_string(out.lists.size() * 240) + " ";
        auto& list = out.lists.back();
        out.Write(list.ordered ? std::to_wstring(list.next++) + L". " : L"\u2022 ");
        break;
    }
    case MD_BLOCK_H:
        out.FinishLine();
        out.result.rtf += "{\\b\\fs" + std::to_string(
            32 - (std::min)(5u, static_cast<MD_BLOCK_H_DETAIL*>(detail)->level) * 2) + " ";
        break;
    case MD_BLOCK_CODE:
        out.FinishLine();
        out.result.rtf += "{\\f1\\li200 ";
        break;
    case MD_BLOCK_QUOTE:
        out.FinishLine();
        out.result.rtf += "{\\i\\li240 ";
        break;
    case MD_BLOCK_HR:
        out.FinishLine();
        out.Write(L"\u2500\u2500\u2500\u2500\u2500");
        out.Break();
        break;
    case MD_BLOCK_P:
        if (!out.prefixed) out.FinishLine();
        out.prefixed = false;
        break;
    default: break;
    }
    return 0;
}

int EndBlock(MD_BLOCKTYPE type, void*, void* data) {
    auto& out = *static_cast<Rtf*>(data);
    switch (type) {
    case MD_BLOCK_UL:
    case MD_BLOCK_OL: out.lists.pop_back(); break;
    case MD_BLOCK_LI:
        out.FinishLine();
        out.prefixed = false;
        out.result.rtf += "}";
        break;
    case MD_BLOCK_H:
    case MD_BLOCK_CODE:
    case MD_BLOCK_QUOTE:
        out.FinishLine();
        out.result.rtf += "}";
        break;
    case MD_BLOCK_P:
        out.FinishLine();
        if (out.lists.empty()) out.Break();
        break;
    default: break;
    }
    return 0;
}

int BeginSpan(MD_SPANTYPE type, void* detail, void* data) {
    auto& out = *static_cast<Rtf*>(data);
    switch (type) {
    case MD_SPAN_EM: out.result.rtf += "{\\i "; break;
    case MD_SPAN_STRONG: out.result.rtf += "{\\b "; break;
    case MD_SPAN_CODE: out.result.rtf += "{\\f1 "; break;
    case MD_SPAN_DEL: out.result.rtf += "{\\strike "; break;
    case MD_SPAN_A: {
        auto url = Attribute(static_cast<MD_SPAN_A_DETAIL*>(detail)->href);
        out.result.links.push_back({out.position, out.position, std::move(url)});
        out.result.rtf += "{\\ul\\cf1 ";
        break;
    }
    default: break;
    }
    return 0;
}

int EndSpan(MD_SPANTYPE type, void*, void* data) {
    auto& out = *static_cast<Rtf*>(data);
    switch (type) {
    case MD_SPAN_A:
        out.result.links.back().end = out.position;
        // fall through
    case MD_SPAN_EM:
    case MD_SPAN_STRONG:
    case MD_SPAN_CODE:
    case MD_SPAN_DEL:
        out.result.rtf += "}";
        break;
    default: break;
    }
    return 0;
}

int Text(MD_TEXTTYPE type, const MD_CHAR* text, MD_SIZE size, void* data) {
    auto& out = *static_cast<Rtf*>(data);
    switch (type) {
    case MD_TEXT_SOFTBR: out.Write(L" "); break;
    case MD_TEXT_BR: out.Break(); break;
    case MD_TEXT_ENTITY: out.Write(Entity(text, size)); break;
    default: out.Write(text, size); break;
    }
    return 0;
}

struct DescriptionSummary {
    std::wstring text;
    bool separator = false;
    bool truncated = false;

    int Append(const wchar_t* value, size_t count) {
        constexpr size_t limit = 259;
        for (size_t i = 0; i < count; ++i) {
            const auto ch = value[i];
            if (ch <= L' ' || ch == L'\u00a0') {
                separator = !text.empty();
                continue;
            }
            if (text.size() + (separator ? 1 : 0) >= limit) {
                truncated = true;
                return 1;
            }
            if (separator) text += L' ';
            separator = false;
            text += ch;
        }
        return 0;
    }
};

int SummaryBlock(MD_BLOCKTYPE, void*, void* data) {
    auto& out = *static_cast<DescriptionSummary*>(data);
    out.separator = !out.text.empty();
    return 0;
}

int SummarySpan(MD_SPANTYPE, void*, void*) { return 0; }

int SummaryText(MD_TEXTTYPE type, const MD_CHAR* text, MD_SIZE size, void* data) {
    auto& out = *static_cast<DescriptionSummary*>(data);
    if (type == MD_TEXT_BR || type == MD_TEXT_SOFTBR) return out.Append(L" ", 1);
    if (type == MD_TEXT_ENTITY) {
        const auto value = Entity(text, size);
        return out.Append(value.data(), value.size());
    }
    return out.Append(text, size);
}

size_t QuoteStart(const std::wstring& line) {
    const auto first = line.find_first_not_of(L' ');
    if (first > 3 || line[first] != L'>') return std::wstring::npos;
    const size_t body = first + 1;
    return body < line.size() && line[body] == L' ' ? body + 1 : body;
}

DescriptionAlert ReadAlert(const std::wstring& line, size_t quote) {
    const auto first = line.find_first_not_of(L" \t", quote == std::wstring::npos ? 0 : quote);
    if (first == std::wstring::npos) return DescriptionAlert::None;
    const auto last = line.find_last_not_of(L" \t");
    auto marker = line.substr(first, last - first + 1);
    if (quote == std::wstring::npos) {
        if (first > 3 || marker.back() != L'>') return DescriptionAlert::None;
        marker.pop_back();
        const auto end = marker.find_last_not_of(L" \t");
        if (end == std::wstring::npos) return DescriptionAlert::None;
        marker.resize(end + 1);
    }
    if (marker == L"[!NOTE]") return DescriptionAlert::Note;
    if (marker == L"[!TIP]") return DescriptionAlert::Tip;
    if (marker == L"[!IMPORTANT]") return DescriptionAlert::Important;
    if (marker == L"[!WARNING]") return DescriptionAlert::Warning;
    if (marker == L"[!CAUTION]") return DescriptionAlert::Caution;
    return DescriptionAlert::None;
}

struct CodeFence {
    wchar_t marker = 0;
    size_t length = 0;

    void Read(const std::wstring& line) {
        const auto first = line.find_first_not_of(L' ');
        if (first > 3) return;
        const wchar_t candidate = line[first];
        if (candidate != L'`' && candidate != L'~') return;
        const auto end = line.find_first_not_of(candidate, first);
        const auto count = (end == std::wstring::npos ? line.size() : end) - first;
        if (count < 3) return;
        if (marker == candidate && count >= length &&
            (end == std::wstring::npos || line.find_first_not_of(L" \t", end) == std::wstring::npos)) {
            marker = 0;
        } else if (!marker && (candidate != L'`' || end == std::wstring::npos ||
                               line.find(L'`', end) == std::wstring::npos)) {
            marker = candidate;
            length = count;
        }
    }
};

}

std::vector<DescriptionBlock> SplitDescription(const std::wstring& text) {
    std::vector<DescriptionBlock> blocks;
    DescriptionBlock block = {DescriptionAlert::None, {}};
    CodeFence fence;
    const auto finish = [&] {
        if (block.alert != DescriptionAlert::None || block.text.find_first_not_of(L" \t\r\n") != std::wstring::npos)
            blocks.push_back(std::move(block));
        block = {DescriptionAlert::None, {}};
        fence = {};
    };
    for (size_t start = 0; start < text.size();) {
        const auto end = text.find_first_of(L"\r\n", start);
        const auto line = text.substr(start, end - start);
        const auto quote = QuoteStart(line);
        if (block.alert != DescriptionAlert::None && quote == std::wstring::npos) finish();
        const auto alert = fence.marker ? DescriptionAlert::None : ReadAlert(line, quote);
        if (alert != DescriptionAlert::None) {
            finish();
            block.alert = alert;
        } else {
            const auto body = block.alert != DescriptionAlert::None ? line.substr(quote) : line;
            fence.Read(body);
            block.text += body;
            if (end != std::wstring::npos) block.text += L'\n';
        }
        if (end == std::wstring::npos) break;
        start = end + 1;
        if (text[end] == L'\r' && start < text.size() && text[start] == L'\n') ++start;
    }
    finish();
    return blocks;
}

bool IsWebUrl(const std::wstring& url) {
    const auto scheme = url.compare(0, 8, L"https://") == 0 ? 8u :
        url.compare(0, 7, L"http://") == 0 ? 7u : 0u;
    return scheme && url.size() > scheme && std::none_of(url.begin(), url.end(),
        [](wchar_t ch) { return ch <= L' ' || ch == 127 || ch == L'"' || ch == L'\\'; });
}

RichDescription FormatDescription(const std::wstring& text) {
    Rtf out;
    out.result.rtf = "{\\rtf1\\ansi\\deff0{\\fonttbl{\\f0 Tahoma;}{\\f1 Courier New;}}"
                     "{\\colortbl;\\red36\\green82\\blue150;}\\uc1\\f0\\fs18 ";
    const MD_PARSER parser = {0, MD_FLAG_NOHTML | MD_FLAG_STRIKETHROUGH | MD_FLAG_PERMISSIVEAUTOLINKS |
                                  MD_FLAG_HARD_SOFT_BREAKS,
                              BeginBlock, EndBlock, BeginSpan, EndSpan, Text, nullptr, nullptr};
    if (md_parse(text.data(), static_cast<MD_SIZE>(text.size()), &parser, &out) != 0) return {};
    for (auto it = out.trailingBreaks.rbegin(); it != out.trailingBreaks.rend(); ++it)
        out.result.rtf.erase(*it, sizeof("\\par\n") - 1);
    out.result.rtf += "}";
    return std::move(out.result);
}

std::wstring SummarizeDescription(const std::wstring& text) {
    DescriptionSummary out;
    const MD_PARSER parser = {0, MD_FLAG_NOHTML | MD_FLAG_STRIKETHROUGH | MD_FLAG_PERMISSIVEAUTOLINKS,
                              SummaryBlock, SummaryBlock, SummarySpan, SummarySpan, SummaryText, nullptr, nullptr};
    if (md_parse(text.data(), static_cast<MD_SIZE>(text.size()), &parser, &out) < 0 && !out.truncated) return {};
    if (out.truncated) {
        if (!out.text.empty() && out.text.back() >= 0xd800 && out.text.back() <= 0xdbff) out.text.pop_back();
        out.text += L'…';
    }
    return std::move(out.text);
}

}
