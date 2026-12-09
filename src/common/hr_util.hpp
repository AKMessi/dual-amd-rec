#pragma once

#include <Windows.h>
#include <comdef.h>
#include <avrt.h>
#include <timeapi.h>

#include <core/Result.h>

#include <cstdio>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>

namespace dualamd {

inline std::string WideToUtf8(std::wstring_view wide) {
    if (wide.empty()) {
        return {};
    }
    int needed = WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string result(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), result.data(), needed, nullptr, nullptr);
    return result;
}

inline std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    int needed = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring result(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), result.data(), needed);
    return result;
}

inline std::string FormatHResult(HRESULT hr) {
    wchar_t* msgBuf = nullptr;
    DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                  FORMAT_MESSAGE_IGNORE_INSERTS;
    DWORD len = FormatMessageW(
        flags, nullptr, static_cast<DWORD>(hr), MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&msgBuf), 0, nullptr);

    std::string msg;
    if (len > 0 && msgBuf != nullptr) {
        msg = WideToUtf8(std::wstring_view(msgBuf, len));
        LocalFree(msgBuf);
        while (!msg.empty() && (msg.back() == '\r' || msg.back() == '\n' || msg.back() == ' ')) {
            msg.pop_back();
        }
    } else {
        msg = "Unknown HRESULT";
    }

    std::ostringstream oss;
    oss << "0x" << std::hex << std::uppercase << std::setw(8) << std::setfill('0')
        << static_cast<unsigned long>(hr) << " (" << msg << ")";
    return oss.str();
}

inline const char* AmfResultName(AMF_RESULT res) {
    switch (res) {
        case AMF_OK: return "AMF_OK";
        case AMF_FAIL: return "AMF_FAIL";
        case AMF_UNEXPECTED: return "AMF_UNEXPECTED";
        case AMF_ACCESS_DENIED: return "AMF_ACCESS_DENIED";
        case AMF_INVALID_ARG: return "AMF_INVALID_ARG";
        case AMF_OUT_OF_RANGE: return "AMF_OUT_OF_RANGE";
        case AMF_OUT_OF_MEMORY: return "AMF_OUT_OF_MEMORY";
        case AMF_INVALID_POINTER: return "AMF_INVALID_POINTER";
        case AMF_NO_INTERFACE: return "AMF_NO_INTERFACE";
        case AMF_NOT_IMPLEMENTED: return "AMF_NOT_IMPLEMENTED";
        case AMF_NOT_SUPPORTED: return "AMF_NOT_SUPPORTED";
        case AMF_NOT_FOUND: return "AMF_NOT_FOUND";
        case AMF_ALREADY_INITIALIZED: return "AMF_ALREADY_INITIALIZED";
        case AMF_NOT_INITIALIZED: return "AMF_NOT_INITIALIZED";
        case AMF_INVALID_FORMAT: return "AMF_INVALID_FORMAT";
        case AMF_WRONG_STATE: return "AMF_WRONG_STATE";
        case AMF_FILE_NOT_OPEN: return "AMF_FILE_NOT_OPEN";
        case AMF_NO_DEVICE: return "AMF_NO_DEVICE";
        case AMF_DIRECTX_FAILED: return "AMF_DIRECTX_FAILED";
        case AMF_OPENCL_FAILED: return "AMF_OPENCL_FAILED";
        case AMF_EOF: return "AMF_EOF";
        case AMF_REPEAT: return "AMF_REPEAT";
        case AMF_INPUT_FULL: return "AMF_INPUT_FULL";
        case AMF_RESOLUTION_CHANGED: return "AMF_RESOLUTION_CHANGED";
        case AMF_RESOLUTION_UPDATED: return "AMF_RESOLUTION_UPDATED";
        case AMF_INVALID_DATA_TYPE: return "AMF_INVALID_DATA_TYPE";
        case AMF_INVALID_RESOLUTION: return "AMF_INVALID_RESOLUTION";
        case AMF_CODEC_NOT_SUPPORTED: return "AMF_CODEC_NOT_SUPPORTED";
        case AMF_SURFACE_FORMAT_NOT_SUPPORTED: return "AMF_SURFACE_FORMAT_NOT_SUPPORTED";
        case AMF_SURFACE_MUST_BE_SHARED: return "AMF_SURFACE_MUST_BE_SHARED";
        case AMF_ENCODER_NOT_PRESENT: return "AMF_ENCODER_NOT_PRESENT";
        case AMF_NEED_MORE_INPUT: return "AMF_NEED_MORE_INPUT";
        case AMF_VULKAN_FAILED: return "AMF_VULKAN_FAILED";
        default: return "AMF_RESULT_UNKNOWN";
    }
}

inline std::string FormatAmfResult(AMF_RESULT res) {
    std::ostringstream oss;
    oss << AmfResultName(res) << " (" << static_cast<int>(res) << ")";
    return oss.str();
}

inline void LogInfo(const std::string& msg) {
    std::cout << "[INFO] " << msg << "\n";
}

inline void LogWarn(const std::string& msg) {
    std::cerr << "[WARN] " << msg << "\n";
}

inline void LogError(const std::string& msg) {
    std::cerr << "[ERROR] " << msg << "\n";
}

class ScopedHandle {
public:
    ScopedHandle() = default;
    explicit ScopedHandle(HANDLE h) : handle_(h) {}
    ~ScopedHandle() { Reset(); }

    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;

    ScopedHandle(ScopedHandle&& other) noexcept : handle_(other.handle_) {
        other.handle_ = nullptr;
    }
    ScopedHandle& operator=(ScopedHandle&& other) noexcept {
        if (this != &other) {
            Reset();
            handle_ = other.handle_;
            other.handle_ = nullptr;
        }
        return *this;
    }

    void Reset(HANDLE h = nullptr) {
        if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
        }
        handle_ = h;
    }

    HANDLE Get() const { return handle_; }
    explicit operator bool() const { return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE handle_ = nullptr;
};

class ScopedLibrary {
public:
    ScopedLibrary() = default;
    explicit ScopedLibrary(HMODULE mod) : module_(mod) {}
    ~ScopedLibrary() { Reset(); }

    ScopedLibrary(const ScopedLibrary&) = delete;
    ScopedLibrary& operator=(const ScopedLibrary&) = delete;

    ScopedLibrary(ScopedLibrary&& other) noexcept : module_(other.module_) {
        other.module_ = nullptr;
    }
    ScopedLibrary& operator=(ScopedLibrary&& other) noexcept {
        if (this != &other) {
            Reset();
            module_ = other.module_;
            other.module_ = nullptr;
        }
        return *this;
    }

    void Reset(HMODULE mod = nullptr) {
        if (module_ != nullptr) {
            FreeLibrary(module_);
        }
        module_ = mod;
    }

    HMODULE Get() const { return module_; }
    explicit operator bool() const { return module_ != nullptr; }

private:
    HMODULE module_ = nullptr;
};

class ScopedComInit {
public:
    explicit ScopedComInit(DWORD coInit = COINIT_MULTITHREADED) {
        hr_ = CoInitializeEx(nullptr, coInit);
        shouldUninit_ = SUCCEEDED(hr_);
    }
    ~ScopedComInit() {
        if (shouldUninit_) {
            CoUninitialize();
        }
    }

    ScopedComInit(const ScopedComInit&) = delete;
    ScopedComInit& operator=(const ScopedComInit&) = delete;

    HRESULT Result() const { return hr_; }
    bool Ok() const { return SUCCEEDED(hr_) || hr_ == RPC_E_CHANGED_MODE; }

private:
    HRESULT hr_ = E_FAIL;
    bool shouldUninit_ = false;
};

class ScopedTimerPeriod {
public:
    explicit ScopedTimerPeriod(UINT periodMs = 1) : periodMs_(periodMs) {
        active_ = (timeBeginPeriod(periodMs_) == TIMERR_NOERROR);
    }
    ~ScopedTimerPeriod() {
        if (active_) {
            timeEndPeriod(periodMs_);
        }
    }

    ScopedTimerPeriod(const ScopedTimerPeriod&) = delete;
    ScopedTimerPeriod& operator=(const ScopedTimerPeriod&) = delete;

private:
    UINT periodMs_ = 1;
    bool active_ = false;
};

class ScopedMmcss {
public:
    explicit ScopedMmcss(const wchar_t* taskName) {
        DWORD taskIndex = 0;
        handle_ = AvSetMmThreadCharacteristicsW(taskName, &taskIndex);
    }
    ~ScopedMmcss() {
        if (handle_ != nullptr) {
            AvRevertMmThreadCharacteristics(handle_);
        }
    }

    ScopedMmcss(const ScopedMmcss&) = delete;
    ScopedMmcss& operator=(const ScopedMmcss&) = delete;

private:
    HANDLE handle_ = nullptr;
};

} // namespace dualamd
