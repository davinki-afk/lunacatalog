#pragma once

#include <windows.h>
#include "server_config.h"
#include <string>
#include <vector>

namespace luna {

std::wstring FromUtf8(const std::string& value);
std::string ToUtf8(const std::wstring& value);

class Handle {
public:
    explicit Handle(HANDLE value = nullptr) : value_(value) {}
    ~Handle() { reset(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;

    HANDLE get() const { return value_; }
    explicit operator bool() const { return value_ && value_ != INVALID_HANDLE_VALUE; }
    void reset(HANDLE value = nullptr) {
        if (*this) CloseHandle(value_);
        value_ = value;
    }

private:
    HANDLE value_;
};

struct Transfer {
    HANDLE stop;
    volatile LONG* downloadedKiB = nullptr;
    volatile LONG* downloadPercent = nullptr;
    HANDLE downloadRunning = nullptr;
};

enum class AccountMethod { Get, Post, Put, Delete };

struct JsonReply {
    long status = 0;
    std::string body;
};

class Http {
public:
    explicit Http(const std::wstring& language = {}, const ServerConfig& server = ActiveServer());
    std::wstring ResponseLanguage(const std::wstring& url, const Transfer& transfer) const;
    std::string Get(const std::wstring& url, DWORD limit, const Transfer& transfer) const;
    std::vector<std::string> GetImages(const std::vector<std::wstring>& urls, DWORD limit,
                                       const Transfer& transfer) const;
    std::string PostJson(const std::wstring& url, const std::string& body, DWORD limit,
                         const Transfer& transfer) const;
    JsonReply AccountJson(AccountMethod method, const std::wstring& url, const std::string& body,
                          const Transfer& transfer, const std::string& access = {}, DWORD limit = 64 * 1024) const;
    std::wstring Download(const std::wstring& url, const std::wstring& folder,
                          const std::wstring& fallback, const Transfer& transfer) const;

private:
    struct Response;
    Response Fetch(const std::wstring& url, DWORD limit, HANDLE output,
                   const Transfer& transfer, const std::string& json = {}, LONGLONG offset = 0,
                   const std::string& validator = {}, bool acceptAnySuccess = false,
                   JsonReply* accountReply = nullptr, AccountMethod method = AccountMethod::Get,
                   const std::string& access = {}) const;
    std::wstring directory_, language_;
    ServerConfig server_;
};

}
