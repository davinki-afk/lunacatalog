#pragma once

#include "transport.h"

namespace luna {

std::wstring ExtractDistribution(const std::wstring& archive, const std::wstring& entry, HANDLE stop);

}
