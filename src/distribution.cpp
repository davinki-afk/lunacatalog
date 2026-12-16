#include "distribution.h"
#include "localization.h"

#include "miniz/miniz.h"

#include <algorithm>
#include <cstdio>
#include <memory>
#include <vector>

namespace luna {
namespace {

bool DeviceName(const std::wstring& part) {
    auto base = part.substr(0, part.find(L'.'));
    const auto last = base.find_last_not_of(L' ');
    if (last == std::wstring::npos) return false;
    base.resize(last + 1);
    std::transform(base.begin(), base.end(), base.begin(), [](wchar_t ch) {
        return ch >= L'a' && ch <= L'z' ? ch - L'a' + L'A' : ch;
    });
    if (base == L"CON" || base == L"PRN" || base == L"AUX" || base == L"NUL" ||
        base == L"CONIN$" || base == L"CONOUT$") return true;
    return base.size() == 4 && (base.compare(0, 3, L"COM") == 0 || base.compare(0, 3, L"LPT") == 0) &&
           std::wstring(L"0123456789¹²³").find(base.back()) != std::wstring::npos;
}

std::wstring ZipPath(std::wstring path) {
    std::replace(path.begin(), path.end(), L'/', L'\\');
    for (size_t start = 0;;) {
        const auto end = path.find(L'\\', start);
        const auto part = path.substr(start, end == std::wstring::npos ? end : end - start);
        if (part.empty() || part.back() == L'.' || part.back() == L' ' ||
            part.find_first_of(L":<>\"|?*") != std::wstring::npos || DeviceName(part) ||
            std::any_of(part.begin(), part.end(), [](wchar_t ch) { return ch < 32; }))
            throw std::wstring(Tr(L"В ZIP указан недопустимый путь.", L"The ZIP archive contains an invalid path."));
        if (end == std::wstring::npos) return path;
        start = end + 1;
    }
}

std::wstring EntryName(mz_zip_archive& zip, mz_uint index, bool utf8) {
    const auto size = mz_zip_reader_get_filename(&zip, index, nullptr, 0);
    if (size <= 1) throw std::wstring(Tr(L"В ZIP отсутствует имя файла.", L"A file in the ZIP archive has no name."));
    std::string bytes(size, '\0');
    mz_zip_reader_get_filename(&zip, index, &bytes[0], size);
    bytes.pop_back();
    if (bytes.find('\0') != std::string::npos) throw std::wstring(Tr(L"В ZIP указан недопустимый путь.", L"The ZIP archive contains an invalid path."));
    const UINT encoding = utf8 ? CP_UTF8 : 437;
    const DWORD flags = utf8 ? MB_ERR_INVALID_CHARS : 0;
    const auto count = MultiByteToWideChar(encoding, flags, bytes.data(), bytes.size(), nullptr, 0);
    if (!count) throw std::wstring(Tr(L"Не удалось прочитать имя файла в ZIP.", L"Could not read a file name in the ZIP archive."));
    std::wstring name(count, L'\0');
    MultiByteToWideChar(encoding, flags, bytes.data(), bytes.size(), &name[0], count);
    return name;
}

struct ExtractedFiles {
    std::vector<std::wstring> directories, files;
    bool complete = false;

    ~ExtractedFiles() {
        if (complete) return;
        for (const auto& file : files) DeleteFileW(file.c_str());
        for (auto it = directories.rbegin(); it != directories.rend(); ++it)
            RemoveDirectoryW(it->c_str());
    }

    bool CreateFolder(const std::wstring& path) {
        if (!CreateDirectoryW(path.c_str(), nullptr)) return false;
        directories.push_back(path);
        return true;
    }

    void EnsureFolder(const std::wstring& path) {
        if (!CreateFolder(path)) {
            const auto attributes = GetFileAttributesW(path.c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY) ||
                (attributes & FILE_ATTRIBUTE_REPARSE_POINT))
                throw std::wstring(Tr(L"Не удалось создать папку для распаковки ZIP.", L"Could not create the extraction folder."));
        }
    }
};

struct ZipReader {
    mz_zip_archive archive = {};
    ~ZipReader() { mz_zip_reader_end(&archive); }
};

struct ZipOutput {
    HANDLE file, stop;
};

size_t WriteEntry(void* context, mz_uint64, const void* data, size_t size) {
    const auto& output = *static_cast<const ZipOutput*>(context);
    if (WaitForSingleObject(output.stop, 0) == WAIT_OBJECT_0) return 0;
    DWORD written = 0;
    return WriteFile(output.file, data, static_cast<DWORD>(size), &written, nullptr) ? written : 0;
}

}

std::wstring ExtractDistribution(const std::wstring& archive, const std::wstring& entry, HANDLE stop) {
    const auto executable = ZipPath(entry);
    std::unique_ptr<FILE, decltype(&fclose)> input(_wfopen(archive.c_str(), L"rb"), fclose);
    ZipReader zip;
    if (!input || !mz_zip_reader_init_cfile(&zip.archive, input.get(), 0, 0))
        throw std::wstring(Tr(L"Не удалось открыть ZIP дистрибуции.", L"Could not open the distribution ZIP archive."));

    ExtractedFiles extracted;
    std::wstring folder = archive + L".unpacked";
    for (unsigned suffix = 2; !extracted.CreateFolder(folder); ++suffix) {
        if (GetLastError() != ERROR_ALREADY_EXISTS)
            throw std::wstring(Tr(L"Не удалось создать папку для распаковки ZIP.", L"Could not create the extraction folder."));
        folder = archive + L".unpacked-" + std::to_wstring(suffix);
    }

    std::wstring target;
    for (mz_uint index = 0; index < mz_zip_reader_get_num_files(&zip.archive); ++index) {
        if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) throw std::wstring(Tr(L"Распаковка отменена.", L"Extraction cancelled."));
        mz_zip_archive_file_stat stat = {};
        if (!mz_zip_reader_file_stat(&zip.archive, index, &stat))
            throw std::wstring(Tr(L"Не удалось прочитать содержимое ZIP.", L"Could not read the ZIP archive contents."));
        auto name = EntryName(zip.archive, index, (stat.m_bit_flag & (1 << 11)) != 0);
        if (stat.m_is_directory && (name.back() == L'/' || name.back() == L'\\')) name.pop_back();
        name = ZipPath(std::move(name));
        const auto path = folder + L"\\" + name;
        for (size_t separator = name.find(L'\\'); separator != std::wstring::npos;
             separator = name.find(L'\\', separator + 1))
            extracted.EnsureFolder(path.substr(0, folder.size() + 1 + separator));
        if (stat.m_is_directory) {
            extracted.EnsureFolder(path);
            continue;
        }
        // Open a new regular file, even when the archive entry describes a link.
        Handle file(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!file) throw std::wstring(Tr(L"Не удалось создать файл из ZIP.", L"Could not create a file from the ZIP archive."));
        extracted.files.push_back(path);
        ZipOutput output{file.get(), stop};
        if (!mz_zip_reader_extract_to_callback(&zip.archive, index, WriteEntry, &output, 0))
            throw std::wstring(Tr(L"Не удалось распаковать или проверить содержимое ZIP.", L"Could not extract or verify the ZIP archive contents."));
        if (name == executable) target = path;
    }
    if (target.empty()) throw std::wstring(Tr(L"Указанный в LunaStore файл отсутствует в ZIP.", L"The file specified by LunaStore is missing from the ZIP archive."));
    extracted.complete = true;
    return target;
}

}
