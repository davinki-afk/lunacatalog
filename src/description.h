#pragma once

#include <string>
#include <vector>

namespace luna {

struct DescriptionLink {
    long start;
    long end;
    std::wstring url;
};

struct RichDescription {
    std::string rtf;
    std::vector<DescriptionLink> links;
};

enum class DescriptionAlert { None, Note, Tip, Important, Warning, Caution };

struct DescriptionBlock {
    DescriptionAlert alert;
    std::wstring text;
};

std::vector<DescriptionBlock> SplitDescription(const std::wstring& text);
RichDescription FormatDescription(const std::wstring& text);
std::wstring SummarizeDescription(const std::wstring& text);
bool IsWebUrl(const std::wstring& url);

}
