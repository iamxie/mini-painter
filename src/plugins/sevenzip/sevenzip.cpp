// mpainter archive plugin: zip, 7z, rar and the tar family, through 7-Zip's 7z.dll.
//
// This is the archive reader that ships with mpainter, and the example to read if you want to add an
// archive format of your own. The interface is ../sdk/mpainter_plugin.h (part 2).
//
// What is specific to this plugin:
//   - It does not contain an unpacker. It loads the official 7z.dll that sits next to the program (the user
//     may replace that file with another official build). Opening, listing and testing go through bit7z.
//   - Extracting does not: bit7z stops a whole extraction at the first entry that fails, and the interface
//     asks plugins to keep going. extract() talks to 7z.dll's own interface (the one bit7z wraps) and gets
//     what 7-Zip itself gets out of a damaged archive. See "7z.dll's own interface" below.
//   - .tar.gz / .tar.bz2 / .tar.xz are a tar inside a compressed stream. open() unpacks the stream into the
//     scratch folder and then reads the tar from there, so mpainter sees one archive.

#include <windows.h>

#include <oleauto.h>

#include <algorithm>
#include <cstring>
#include <cwchar>
#include <exception>
#include <memory>
#include <mutex>
#include <new>
#include <ostream>
#include <streambuf>
#include <string>
#include <unordered_map>
#include <vector>

#include <bit7z/bit7zlibrary.hpp>
#include <bit7z/bitarchiveitem.hpp>
#include <bit7z/bitarchivereader.hpp>
#include <bit7z/biterror.hpp>
#include <bit7z/bitexception.hpp>
#include <bit7z/bitformat.hpp>

// 7-Zip's interface declarations (IInArchive and the callbacks). Only the declarations are used; the code
// behind them is in 7z.dll, loaded when the program runs.
#include <7zip/CPP/7zip/Archive/IArchive.h>
#include <7zip/CPP/7zip/IPassword.h>

#include "plugins/sdk/mpainter_plugin.h"

// An open archive (the SDK only declares the name; each plugin defines the struct).
struct MpArchive {
    std::shared_ptr<bit7z::Bit7zLibrary> lib;        // keeps 7z.dll loaded; declared first, destroyed last
    std::unique_ptr<bit7z::BitArchiveReader> outer;  // the file mpainter gave us
    std::unique_ptr<bit7z::BitArchiveReader> inner;  // the tar inside a compressed stream (a temp file), if any
    std::wstring path;                               // of the file mpainter gave us
    std::wstring innerPath;                          // of the temp tar, when there is one
    std::wstring password;
    // The archive that reader() reads, opened once more through 7z.dll's own interface on the first
    // extract() (see "7z.dll's own interface").
    HMODULE dll = nullptr;
    IInArchive* raw = nullptr;

    bit7z::BitArchiveReader& reader() { return inner ? *inner : *outer; }
    ~MpArchive() {
        if (raw) {
            raw->Close();
            raw->Release(); // lets go of the file, before the readers below and before mpainter deletes the scratch folder
        }
        if (dll) FreeLibrary(dll);
    }
};

namespace {

// bit7z strings are UTF-8 (std::string) unless it was built with BIT7Z_USE_NATIVE_STRING; accept both.
std::wstring toWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), &out[0], n);
    return out;
}
std::wstring toWide(const std::wstring& s) { return s; }

void setMessage(MpArchiveError* err, const char* text) {
    if (err) strncpy_s(err->message, text, _TRUNCATE);
}

bool endsWith(const std::wstring& s, const wchar_t* tail) {
    const size_t n = wcslen(tail);
    return s.size() >= n && _wcsicmp(s.c_str() + (s.size() - n), tail) == 0;
}

// ---- 7z.dll ----------------------------------------------------------------------------------------------

std::mutex g_libMutex;
std::shared_ptr<bit7z::Bit7zLibrary> g_lib;

// The folder of the program that loaded us (mpainter.exe, whatever it has been renamed to), with a
// trailing backslash.
std::wstring programDir() {
    std::vector<wchar_t> buf(32768);
    const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    std::wstring path(buf.data(), n);
    return path.substr(0, path.find_last_of(L"\\/") + 1);
}

// Loads 7z.dll on first use and keeps it. A failure is not remembered: the next call tries again.
std::shared_ptr<bit7z::Bit7zLibrary> library(MpArchiveError* err) {
    std::lock_guard<std::mutex> lock(g_libMutex);
    if (g_lib) return g_lib;
    const std::wstring dll = programDir() + L"7z.dll";
    if (GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES) {
        setMessage(err, "7z.dll was not found next to the program");
        return nullptr;
    }
    // A file that is not a loadable DLL makes Windows show its own "bad image" box; turn that off while
    // loading and report the failure ourselves.
    const UINT oldMode = SetErrorMode(SEM_FAILCRITICALERRORS);
    SetErrorMode(oldMode | SEM_FAILCRITICALERRORS);
    try {
        g_lib = std::make_shared<bit7z::Bit7zLibrary>(bit7z::to_tstring(dll));
    } catch (const bit7z::BitException& e) {
        if (err) {
            const HRESULT hr = e.hresultCode();
            const unsigned long code = HRESULT_FACILITY(hr) == FACILITY_WIN32 ? static_cast<unsigned long>(HRESULT_CODE(hr))
                                                                              : static_cast<unsigned long>(hr);
            sprintf_s(err->message, "7z.dll next to the program could not be loaded (error %lu)", code);
        }
    }
    SetErrorMode(oldMode);
    return g_lib;
}

// ---- errors ----------------------------------------------------------------------------------------------

// A bit7z exception as an interface result code. Fills *err where the code alone does not say enough.
int32_t codeOf(const bit7z::BitException& e, MpArchiveError* err) {
    const auto& c = e.code();
    if (c == bit7z::BitFailureSource::WrongPassword || c == bit7z::BitError::InvalidZipPassword) return MP_ARC_WRONG_PASSWORD;
    if (c == bit7z::BitFailureSource::CRCError) return MP_ARC_CRC_ERROR;
    if (c == bit7z::BitFailureSource::DataError) return MP_ARC_DATA_ERROR;
    if (c == bit7z::BitFailureSource::HeadersError) return MP_ARC_HEADERS_ERROR;
    if (c == bit7z::BitFailureSource::UnexpectedEnd) return MP_ARC_TRUNCATED;
    if (c == bit7z::BitFailureSource::OperationNotSupported) return MP_ARC_UNSUPPORTED;
    if (c == bit7z::BitFailureSource::InvalidArchive || c == bit7z::BitFailureSource::FormatDetectionError) return MP_ARC_NOT_ARCHIVE;
    const HRESULT hr = e.hresultCode();
    if (HRESULT_FACILITY(hr) == FACILITY_WIN32 && HRESULT_CODE(hr) != 0) {
        if (err) err->systemError = static_cast<uint32_t>(HRESULT_CODE(hr));
        return MP_ARC_SYSTEM;
    }
    setMessage(err, e.what());
    return MP_ARC_INTERNAL;
}

// Data damage on an encrypted entry is what a wrong password looks like.
bool looksLikeWrongPassword(int32_t code) {
    return code == MP_ARC_WRONG_PASSWORD || code == MP_ARC_DATA_ERROR || code == MP_ARC_CRC_ERROR;
}

// Runs fn and turns anything it throws into a result code: no exception may leave a plugin function.
template <class Fn>
int32_t guarded(MpArchiveError* err, Fn&& fn) {
    try {
        return fn();
    } catch (const bit7z::BitException& e) {
        return codeOf(e, err);
    } catch (const std::bad_alloc&) {
        return MP_ARC_OUT_OF_MEMORY;
    } catch (const std::exception& e) {
        setMessage(err, e.what());
        return MP_ARC_INTERNAL;
    } catch (...) {
        setMessage(err, "unknown exception");
        return MP_ARC_INTERNAL;
    }
}

// The reader's callbacks capture locals of the function that set them: take them off again on the way out.
struct CallbackReset {
    bit7z::BitArchiveReader& reader;
    ~CallbackReset() {
        reader.setTotalCallback(nullptr);
        reader.setProgressCallback(nullptr);
        reader.setFileCallback(nullptr);
    }
};

// ---- 7z.dll's own interface, for extract() -----------------------------------------------------------------
//
// bit7z ends an extraction at the first entry that fails. 7z.dll itself does not: it tells its caller the
// result of each entry and goes on, and in a solid archive it often gets the entries behind a damaged one
// out as well (data that does not compress, such as JPEG and PNG, is stored almost as it is). To get what
// 7-Zip gets, extract() opens the archive a second time through 7z.dll's own interface and answers the
// callbacks itself.

// 7-Zip's interface ids are {23170F69-40C1-278A-0000-00gg00ss0000} (group gg, number ss). They are spelled
// out here instead of taken from 7-Zip's IID_ constants, so that nothing has to be linked for them.
constexpr GUID interfaceId(unsigned char group, unsigned char number) {
    return {0x23170F69, 0x40C1, 0x278A, {0, 0, 0, group, 0, number, 0, 0}};
}
constexpr GUID kIidProgress = interfaceId(0, 0x05);
constexpr GUID kIidSequentialInStream = interfaceId(3, 0x01);
constexpr GUID kIidSequentialOutStream = interfaceId(3, 0x02);
constexpr GUID kIidInStream = interfaceId(3, 0x03);
constexpr GUID kIidCryptoGetTextPassword = interfaceId(5, 0x10);
constexpr GUID kIidArchiveOpenCallback = interfaceId(6, 0x10);
constexpr GUID kIidArchiveExtractCallback = interfaceId(6, 0x20);
constexpr GUID kIidArchiveOpenVolumeCallback = interfaceId(6, 0x30);
constexpr GUID kIidInArchive = interfaceId(6, 0x60);
// The class id of a format's reader is {23170F69-40C1-278A-1000-000110ff0000}; ff is the format number
// (bit7z knows it: BitInFormat::value()).
constexpr GUID formatClassId(unsigned char format) { return {0x23170F69, 0x40C1, 0x278A, {0x10, 0, 0, 0x01, 0x10, format, 0, 0}}; }

// Reference counting shared by our callback objects. They start with one reference, held by their creator.
class RefCount {
public:
    ULONG add() { return ++refs_; }
    ULONG drop() { return --refs_; }

private:
    ULONG refs_ = 1;
};

// Releases a COM object when it goes out of scope.
template <class T>
struct Held {
    T* p = nullptr;
    Held() = default;
    explicit Held(T* object) : p(object) {}
    Held(const Held&) = delete;
    Held& operator=(const Held&) = delete;
    ~Held() {
        if (p) p->Release();
    }
    T* operator->() const { return p; }
};

BSTR toBstr(const std::wstring& s) { return SysAllocStringLen(s.data(), static_cast<UINT>(s.size())); }

// A file 7z.dll reads the archive from.
class FileIn final : public IInStream {
public:
    // nullptr and *error when the file cannot be opened.
    static FileIn* open(const std::wstring& path, DWORD* error) {
        const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                     FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            *error = GetLastError();
            return nullptr;
        }
        FileIn* in = new (std::nothrow) FileIn(h);
        if (!in) {
            CloseHandle(h);
            *error = ERROR_NOT_ENOUGH_MEMORY;
        }
        return in;
    }

    STDMETHODIMP QueryInterface(REFIID iid, void** out) noexcept override {
        if (iid != IID_IUnknown && iid != kIidSequentialInStream && iid != kIidInStream) {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        *out = static_cast<IInStream*>(this);
        refs_.add();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() noexcept override { return refs_.add(); }
    STDMETHODIMP_(ULONG) Release() noexcept override {
        const ULONG left = refs_.drop();
        if (left == 0) delete this;
        return left;
    }

    Z7_COM7F_IMF(Read(void* data, UInt32 size, UInt32* processedSize)) override {
        DWORD got = 0;
        const BOOL ok = ReadFile(file_, data, size, &got, nullptr);
        if (processedSize) *processedSize = got;
        return ok ? S_OK : HRESULT_FROM_WIN32(GetLastError());
    }
    Z7_COM7F_IMF(Seek(Int64 offset, UInt32 seekOrigin, UInt64* newPosition)) override {
        if (seekOrigin > FILE_END) return STG_E_INVALIDFUNCTION;
        LARGE_INTEGER move{}, now{};
        move.QuadPart = offset;
        if (!SetFilePointerEx(file_, move, &now, seekOrigin)) return HRESULT_FROM_WIN32(GetLastError()); // 0, 1, 2 = begin, current, end
        if (newPosition) *newPosition = static_cast<UInt64>(now.QuadPart);
        return S_OK;
    }

private:
    explicit FileIn(HANDLE file) : file_(file) {}
    ~FileIn() { CloseHandle(file_); }

    RefCount refs_;
    HANDLE file_;
};

// A file 7z.dll writes one entry to. A failed write is kept for the caller and what follows is dropped:
// telling 7z.dll would end the extraction, and the other entries are still wanted.
class FileOut final : public ISequentialOutStream {
public:
    explicit FileOut(HANDLE file) : file_(file) {}

    // Closes the file; the first write error, or 0.
    DWORD close() {
        if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
        file_ = INVALID_HANDLE_VALUE;
        return error_;
    }

    STDMETHODIMP QueryInterface(REFIID iid, void** out) noexcept override {
        if (iid != IID_IUnknown && iid != kIidSequentialOutStream) {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        *out = static_cast<ISequentialOutStream*>(this);
        refs_.add();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() noexcept override { return refs_.add(); }
    STDMETHODIMP_(ULONG) Release() noexcept override {
        const ULONG left = refs_.drop();
        if (left == 0) delete this;
        return left;
    }

    Z7_COM7F_IMF(Write(const void* data, UInt32 size, UInt32* processedSize)) override {
        if (error_ == 0 && file_ != INVALID_HANDLE_VALUE && size != 0) {
            DWORD wrote = 0;
            if (!WriteFile(file_, data, size, &wrote, nullptr) || wrote != size) {
                error_ = GetLastError();
                if (error_ == 0) error_ = ERROR_WRITE_FAULT;
            }
        }
        if (processedSize) *processedSize = size;
        return S_OK;
    }

private:
    ~FileOut() { close(); }

    RefCount refs_;
    HANDLE file_;
    DWORD error_ = 0;
};

// What 7z.dll asks while it opens an archive: the password (a 7z or rar with an encrypted directory), and the
// other volumes of a multi-volume archive, which sit next to the first one.
class OpenCallback final : public IArchiveOpenCallback, public IArchiveOpenVolumeCallback, public ICryptoGetTextPassword {
public:
    OpenCallback(const std::wstring& path, const std::wstring& password) : password_(password) {
        const size_t slash = path.find_last_of(L"\\/");
        dir_ = path.substr(0, slash == std::wstring::npos ? 0 : slash + 1);
        name_ = path.substr(slash == std::wstring::npos ? 0 : slash + 1);
    }

    STDMETHODIMP QueryInterface(REFIID iid, void** out) noexcept override {
        if (iid == IID_IUnknown || iid == kIidArchiveOpenCallback) *out = static_cast<IArchiveOpenCallback*>(this);
        else if (iid == kIidArchiveOpenVolumeCallback) *out = static_cast<IArchiveOpenVolumeCallback*>(this);
        else if (iid == kIidCryptoGetTextPassword) *out = static_cast<ICryptoGetTextPassword*>(this);
        else {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        refs_.add();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() noexcept override { return refs_.add(); }
    STDMETHODIMP_(ULONG) Release() noexcept override {
        const ULONG left = refs_.drop();
        if (left == 0) delete this;
        return left;
    }

    Z7_COM7F_IMF(SetTotal(const UInt64*, const UInt64*)) override { return S_OK; }
    Z7_COM7F_IMF(SetCompleted(const UInt64*, const UInt64*)) override { return S_OK; }

    // 7z.dll works out the names of the other volumes from the name of the file it was given.
    Z7_COM7F_IMF(GetProperty(PROPID propID, PROPVARIANT* value)) override {
        if (propID == kpidName) {
            value->bstrVal = toBstr(name_);
            if (!value->bstrVal) return E_OUTOFMEMORY;
            value->vt = VT_BSTR;
        }
        return S_OK;
    }
    Z7_COM7F_IMF(GetStream(const wchar_t* name, IInStream** inStream)) override {
        *inStream = nullptr;
        try {
            DWORD error = 0;
            *inStream = FileIn::open(dir_ + name, &error);
            if (*inStream) return S_OK;
            // S_FALSE: there is no such volume (7z.dll then reports the entries in it as unavailable).
            return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? S_FALSE : HRESULT_FROM_WIN32(error);
        } catch (...) {
            return E_OUTOFMEMORY;
        }
    }

    Z7_COM7F_IMF(CryptoGetTextPassword(BSTR* password)) override {
        *password = toBstr(password_);
        return *password ? S_OK : E_OUTOFMEMORY;
    }

private:
    ~OpenCallback() = default;

    RefCount refs_;
    std::wstring dir_, name_, password_;
};

// The result 7z.dll gives for one entry, as an interface result code.
int32_t codeOfResult(Int32 result) {
    using namespace NArchive::NExtract;
    switch (result) {
    case NOperationResult::kOK: return MP_ARC_OK;
    case NOperationResult::kUnsupportedMethod: return MP_ARC_UNSUPPORTED;
    case NOperationResult::kCRCError: return MP_ARC_CRC_ERROR;
    case NOperationResult::kUnexpectedEnd: return MP_ARC_TRUNCATED;
    case NOperationResult::kUnavailable: return MP_ARC_TRUNCATED; // the data is in a volume that is not there
    case NOperationResult::kIsNotArc: return MP_ARC_NOT_ARCHIVE;
    case NOperationResult::kHeadersError: return MP_ARC_HEADERS_ERROR;
    case NOperationResult::kWrongPassword: return MP_ARC_WRONG_PASSWORD;
    default: return MP_ARC_DATA_ERROR; // kDataError, kDataAfterEnd, and whatever a later 7-Zip adds
    }
}

// A failed call into 7z.dll as an interface result code. Fills *err where the code alone does not say enough.
int32_t codeOfHresult(HRESULT hr, const char* what, MpArchiveError* err) {
    if (hr == E_ABORT) return MP_ARC_CANCELLED;
    if (hr == E_OUTOFMEMORY) return MP_ARC_OUT_OF_MEMORY;
    if (hr == E_NOTIMPL) return MP_ARC_UNSUPPORTED;
    if (hr == S_FALSE) return MP_ARC_DATA_ERROR; // 7-Zip's way of saying "the data is wrong"
    if (HRESULT_FACILITY(hr) == FACILITY_WIN32 && HRESULT_CODE(hr) != 0) {
        err->systemError = static_cast<uint32_t>(HRESULT_CODE(hr));
        return MP_ARC_SYSTEM;
    }
    sprintf_s(err->message, "%s (HRESULT 0x%08lX)", what, static_cast<unsigned long>(hr));
    return MP_ARC_INTERNAL;
}

// What 7z.dll asks and tells while it extracts: where each entry goes, how far it is, the password, and the
// result of each entry. Every wanted entry is reported to mpainter as soon as 7z.dll is done with it.
class ExtractCallback final : public IArchiveExtractCallback, public ICryptoGetTextPassword {
public:
    struct Want {
        std::wstring name;      // the file name mpainter chose
        bool encrypted = false;
    };

    ExtractCallback(const std::wstring& dir, std::unordered_map<uint32_t, Want> wants, const std::wstring& password,
                    const MpArchiveHost* host)
        : dir_(dir), wants_(std::move(wants)), password_(password), host_(host) {}

    bool cancelled() const { return cancelled_; }
    bool stoppedForPassword() const { return stoppedForPassword_; }

    // After Extract() has returned: an entry that was cut off (cancelled, or 7z.dll gave up) leaves no file.
    void finish() {
        if (!out_) return;
        out_->close();
        out_->Release();
        out_ = nullptr;
        DeleteFileW(path_.c_str());
    }

    STDMETHODIMP QueryInterface(REFIID iid, void** out) noexcept override {
        if (iid == IID_IUnknown || iid == kIidArchiveExtractCallback || iid == kIidProgress) *out = static_cast<IArchiveExtractCallback*>(this);
        else if (iid == kIidCryptoGetTextPassword) *out = static_cast<ICryptoGetTextPassword*>(this);
        else {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        refs_.add();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() noexcept override { return refs_.add(); }
    STDMETHODIMP_(ULONG) Release() noexcept override {
        const ULONG left = refs_.drop();
        if (left == 0) delete this;
        return left;
    }

    Z7_COM7F_IMF(SetTotal(UInt64 total)) override {
        total_ = total;
        return S_OK;
    }
    Z7_COM7F_IMF(SetCompleted(const UInt64* completeValue)) override {
        if (!host_->progress(host_->context, completeValue ? *completeValue : 0, total_)) cancelled_ = true;
        return cancelled_ ? E_ABORT : S_OK;
    }

    // 7z.dll is about to produce an entry. In a solid archive it also comes here, in skip mode, for the
    // entries it has to unpack on the way to a wanted one. No stream = it drops the data.
    Z7_COM7F_IMF(GetStream(UInt32 index, ISequentialOutStream** outStream, Int32 askExtractMode)) override {
        *outStream = nullptr;
        finish(); // nothing to do unless 7z.dll skipped the result of the entry before
        current_ = nullptr;
        if (askExtractMode != NArchive::NExtract::NAskMode::kExtract) return S_OK;
        const auto it = wants_.find(index);
        if (it == wants_.end()) return S_OK;
        current_ = &it->second;
        index_ = index;
        try {
            path_ = dir_ + L"\\" + it->second.name;
        } catch (...) {
            return E_OUTOFMEMORY;
        }
        // A file that cannot be created is this entry's failure, not the end of the extraction. Without a
        // stream 7z.dll passes over the entry and does not come back with a result, so it is reported here.
        const HANDLE h = CreateFileW(path_.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            current_ = nullptr;
            host_->done(host_->context, index, MP_ARC_SYSTEM, error);
            return S_OK;
        }
        out_ = new (std::nothrow) FileOut(h);
        if (!out_) {
            CloseHandle(h);
            DeleteFileW(path_.c_str());
            return E_OUTOFMEMORY;
        }
        out_->AddRef(); // one reference for 7z.dll, one stays with us until the result comes
        *outStream = out_;
        return S_OK;
    }
    Z7_COM7F_IMF(PrepareOperation(Int32)) override { return S_OK; }

    // 7z.dll is done with the entry of the last GetStream(). Always S_OK, so that it goes on with the next
    // one, except when the failure looks like a wrong password: then every other entry would fail the same
    // way, and mpainter is going to ask for the password anyway.
    Z7_COM7F_IMF(SetOperationResult(Int32 opRes)) override {
        if (!current_) return S_OK; // an entry we did not ask for
        const Want& want = *current_;
        current_ = nullptr;
        DWORD writeError = 0;
        if (out_) {
            writeError = out_->close();
            out_->Release();
            out_ = nullptr;
        }
        const int32_t code = writeError != 0 ? MP_ARC_SYSTEM : codeOfResult(opRes);
        if (code != MP_ARC_OK) DeleteFileW(path_.c_str()); // cut short or damaged
        host_->done(host_->context, index_, code, writeError);
        if (code == MP_ARC_OK) {
            if (want.encrypted) encryptedLanded_ = true;
        } else if (want.encrypted && !encryptedLanded_ && looksLikeWrongPassword(code)) {
            stoppedForPassword_ = true;
            return E_ABORT;
        }
        return S_OK;
    }

    Z7_COM7F_IMF(CryptoGetTextPassword(BSTR* password)) override {
        *password = toBstr(password_);
        return *password ? S_OK : E_OUTOFMEMORY;
    }

private:
    ~ExtractCallback() { finish(); }

    RefCount refs_;
    const std::wstring dir_;
    std::unordered_map<uint32_t, Want> wants_;
    const std::wstring password_;
    const MpArchiveHost* const host_;
    UInt64 total_ = 0;
    bool cancelled_ = false;
    bool stoppedForPassword_ = false;
    bool encryptedLanded_ = false; // an encrypted entry came out right: the password is good
    // the entry 7z.dll is working on, when it is one we want
    const Want* current_ = nullptr;
    uint32_t index_ = 0;
    std::wstring path_;
    FileOut* out_ = nullptr;
};

// Opens the archive a second time, through 7z.dll's own interface, and keeps it in a->raw until close().
int32_t openRaw(MpArchive* a, MpArchiveError* err) {
    if (a->raw) return MP_ARC_OK;
    if (!a->dll) a->dll = LoadLibraryW((programDir() + L"7z.dll").c_str()); // loaded already: this only counts a reference
    using CreateObject = HRESULT(WINAPI*)(const GUID* classId, const GUID* interfaceId, void** object);
    const auto create = a->dll ? reinterpret_cast<CreateObject>(reinterpret_cast<void*>(GetProcAddress(a->dll, "CreateObject"))) : nullptr;
    if (!create) {
        setMessage(err, "7z.dll has no CreateObject function");
        return MP_ARC_MISSING_FILE;
    }
    const std::wstring& path = a->inner ? a->innerPath : a->path;
    const GUID classId = formatClassId(a->reader().detectedFormat().value());
    IInArchive* archive = nullptr;
    HRESULT hr = create(&classId, &kIidInArchive, reinterpret_cast<void**>(&archive));
    if (hr != S_OK || !archive) return codeOfHresult(hr, "7z.dll: no reader for this format", err);
    Held<IInArchive> held(archive);
    DWORD error = 0;
    Held<FileIn> file(FileIn::open(path, &error));
    if (!file.p) {
        err->systemError = error;
        return MP_ARC_SYSTEM;
    }
    Held<OpenCallback> callback(new OpenCallback(path, a->password));
    hr = archive->Open(file.p, nullptr, callback.p); // nullptr: look for the start of the archive anywhere, as bit7z does
    if (hr != S_OK) return hr == S_FALSE ? MP_ARC_NOT_ARCHIVE : codeOfHresult(hr, "7z.dll: the archive could not be opened", err);
    a->raw = held.p;
    held.p = nullptr;
    return MP_ARC_OK;
}

// ---- the tar inside a compressed stream --------------------------------------------------------------------

// Writes to a file and stops growing at a limit (a few kilobytes of .gz can unpack to gigabytes).
class LimitedFile : public std::streambuf {
public:
    LimitedFile(const std::wstring& path, uint64_t limit) : limit_(limit) {
        file_ = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file_ == INVALID_HANDLE_VALUE) error_ = GetLastError();
    }
    ~LimitedFile() override { close(); }
    void close() {
        if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
        file_ = INVALID_HANDLE_VALUE;
    }
    bool tooLarge() const { return tooLarge_; }
    DWORD error() const { return error_; }
    // The limit was hit or a write failed: what comes after is dropped, and the caller should stop.
    bool stopped() const { return tooLarge_ || error_ != 0; }
    uint64_t position() const { return pos_; } // bytes taken so far

protected:
    // Never reports a short or failed write. bit7z derives "bytes taken" from the stream position and hands
    // that to 7z.dll even when the write failed; a wrong count there corrupts 7z.dll's output buffer. So the
    // position always advances by the full size, the data is dropped once we are stopped, and the reason is
    // kept in tooLarge() / error() for the caller.
    std::streamsize xsputn(const char* data, std::streamsize size) override {
        if (size <= 0) return 0;
        if (!stopped()) {
            if (pos_ + static_cast<uint64_t>(size) > limit_) tooLarge_ = true;
            else write(data, size);
        }
        pos_ += static_cast<uint64_t>(size);
        return size;
    }
    int_type overflow(int_type ch) override {
        if (traits_type::eq_int_type(ch, traits_type::eof())) return traits_type::not_eof(ch);
        const char c = traits_type::to_char_type(ch);
        xsputn(&c, 1);
        return ch;
    }
    pos_type seekoff(off_type offset, std::ios_base::seekdir from, std::ios_base::openmode) override {
        int64_t base = 0;
        if (from == std::ios_base::cur) base = static_cast<int64_t>(pos_);
        else if (from == std::ios_base::end) {
            LARGE_INTEGER size{};
            if (!GetFileSizeEx(file_, &size)) return pos_type(off_type(-1));
            base = size.QuadPart;
        }
        const int64_t target = base + offset;
        if (target < 0) return pos_type(off_type(-1));
        if (static_cast<uint64_t>(target) != pos_ && !stopped()) {
            LARGE_INTEGER move{};
            move.QuadPart = target;
            if (!SetFilePointerEx(file_, move, nullptr, FILE_BEGIN)) error_ = GetLastError();
        }
        pos_ = static_cast<uint64_t>(target);
        return pos_type(static_cast<off_type>(target));
    }
    pos_type seekpos(pos_type pos, std::ios_base::openmode mode) override { return seekoff(off_type(pos), std::ios_base::beg, mode); }

private:
    void write(const char* data, std::streamsize size) {
        std::streamsize done = 0;
        while (done < size) {
            const DWORD chunk = static_cast<DWORD>(std::min<std::streamsize>(size - done, 1 << 20));
            DWORD wrote = 0;
            if (!WriteFile(file_, data + done, chunk, &wrote, nullptr) || wrote != chunk) {
                error_ = GetLastError();
                if (error_ == 0) error_ = ERROR_WRITE_FAULT;
                return;
            }
            done += chunk;
        }
    }

    HANDLE file_ = INVALID_HANDLE_VALUE;
    uint64_t limit_;
    uint64_t pos_ = 0; // where the next write goes, as the stream sees it
    bool tooLarge_ = false;
    DWORD error_ = 0;
};

// Is the file a compressed stream (gzip, bzip2, xz) whose single content is a tar?
bool holdsTar(const bit7z::BitArchiveReader& outer, const std::wstring& path) {
    const bit7z::BitInFormat& format = outer.detectedFormat();
    if (!(format == bit7z::BitFormat::GZip || format == bit7z::BitFormat::BZip2 || format == bit7z::BitFormat::Xz)) return false;
    if (outer.itemsCount() != 1) return false;
    for (const wchar_t* tail : {L".tar.gz", L".tgz", L".tar.bz2", L".tbz2", L".tbz", L".tar.xz", L".txz"})
        if (endsWith(path, tail)) return true;
    return endsWith(toWide(outer.itemAt(0).path()), L".tar"); // any other name: go by what the stream calls its content
}

// Unpacks the stream to <scratchDir>\inner.tar and opens that. MP_ARC_OK also when the content turns out
// not to be a tar: then the archive stays what it is, one compressed file.
int32_t openInner(MpArchive& a, const MpArchiveOpen& args, const MpArchiveHost* host, MpArchiveError* err) {
    const std::wstring dir = args.scratchDir;
    if (!CreateDirectoryW(dir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
        err->systemError = GetLastError();
        return MP_ARC_SYSTEM;
    }
    const std::wstring tarPath = dir + L"\\inner.tar";
    LimitedFile file(tarPath, args.scratchLimit);
    if (file.error() != 0) {
        err->systemError = file.error();
        return MP_ARC_SYSTEM;
    }
    // How large the tar will be, when the stream says so (gzip and xz usually do; bzip2 does not, and gzip only
    // keeps the low 32 bits). With it the bar can follow the bytes written; without it mpainter gets what 7-Zip
    // reports, which for these formats has no total (an empty bar that still lets the user cancel).
    uint64_t expected = 0;
    try {
        expected = a.outer->itemAt(0).size();
    } catch (const bit7z::BitException&) {
    }
    bool cancelled = false;
    uint64_t total = 0;
    int32_t rc = MP_ARC_OK;
    {
        CallbackReset reset{*a.outer};
        a.outer->setTotalCallback([&](uint64_t t) { total = t; });
        a.outer->setProgressCallback([&](uint64_t done) {
            if (file.stopped()) return false; // over the limit or the disk is full: no point in going on
            const bool go = expected != 0 ? host->progress(host->context, std::min(file.position(), expected), expected) != 0
                                          : host->progress(host->context, done, total) != 0;
            if (!go) cancelled = true;
            return !cancelled;
        });
        try {
            std::ostream out(&file);
            a.outer->extractTo(out, 0);
        } catch (const bit7z::BitException& e) {
            rc = codeOf(e, err);
        }
    }
    file.close();
    // Why it stopped matters more than what bit7z made of it.
    if (cancelled) rc = MP_ARC_CANCELLED;
    else if (file.tooLarge()) rc = MP_ARC_TOO_LARGE;
    else if (file.error() != 0) {
        err->systemError = file.error();
        rc = MP_ARC_SYSTEM;
    }
    if (rc != MP_ARC_OK) {
        DeleteFileW(tarPath.c_str());
        return rc;
    }
    std::memset(err, 0, sizeof(*err));
    try {
        a.inner = std::make_unique<bit7z::BitArchiveReader>(*a.lib, bit7z::to_tstring(tarPath), bit7z::BitFormat::Tar);
        a.innerPath = tarPath;
    } catch (const bit7z::BitException&) {
        DeleteFileW(tarPath.c_str()); // not a tar after all
    }
    return MP_ARC_OK;
}

// ---- the interface functions -------------------------------------------------------------------------------

// zip, 7z and rar start with a fixed signature. The tar family is recognised by extension only: a tar has
// its signature at offset 257, and a .gz can hold anything.
int32_t arcProbe(const wchar_t*, const uint8_t* b, size_t size) {
    if (size < 6) return 0;
    // zip: PK\3\4 (normal), PK\5\6 (empty), PK\7\8 (spanned)
    if (b[0] == 'P' && b[1] == 'K' && ((b[2] == 3 && b[3] == 4) || (b[2] == 5 && b[3] == 6) || (b[2] == 7 && b[3] == 8))) return 1;
    // 7z: '7z' BC AF 27 1C
    if (b[0] == '7' && b[1] == 'z' && b[2] == 0xBC && b[3] == 0xAF && b[4] == 0x27 && b[5] == 0x1C) return 1;
    // rar: Rar! 1A 07 00 (v4) / Rar! 1A 07 01 00 (v5)
    if (b[0] == 'R' && b[1] == 'a' && b[2] == 'r' && b[3] == '!' && b[4] == 0x1A && b[5] == 0x07) return 1;
    return 0;
}

int32_t arcOpen(const MpArchiveOpen* args, const MpArchiveHost* host, MpArchive** archive, MpArchiveInfo* info, MpArchiveError* err) {
    return guarded(err, [&]() -> int32_t {
        auto a = std::make_unique<MpArchive>();
        a->lib = library(err);
        if (!a->lib) return MP_ARC_MISSING_FILE;
        const std::wstring path = args->path;
        a->path = path;
        a->password = args->password ? args->password : L"";
        const bit7z::tstring tpath = bit7z::to_tstring(path);
        const bit7z::tstring password = bit7z::to_tstring(a->password);
        try {
            a->outer = std::make_unique<bit7z::BitArchiveReader>(*a->lib, tpath, bit7z::BitFormat::Auto, password);
        } catch (const bit7z::BitException& e) {
            // A 7z or rar with an encrypted directory cannot even be listed without the password.
            if (bit7z::BitArchiveReader::isHeaderEncrypted(*a->lib, tpath))
                return password.empty() ? MP_ARC_NEED_PASSWORD : MP_ARC_WRONG_PASSWORD;
            // bit7z goes by the extension first; it does not know .cbt (a tar under a comic-book name).
            if (!endsWith(path, L".cbt")) return codeOf(e, err);
            a->outer = std::make_unique<bit7z::BitArchiveReader>(*a->lib, tpath, bit7z::BitFormat::Tar, password);
        }
        // Without a scratch folder mpainter only wants a quick look: show the stream as it is.
        if (args->scratchDir && holdsTar(*a->outer, path)) {
            const int32_t rc = openInner(*a, *args, host, err);
            if (rc != MP_ARC_OK) return rc;
        }
        info->flags = a->reader().isSolid() ? MP_ARC_SOLID : 0;
        *archive = a.release();
        return MP_ARC_OK;
    });
}

int32_t arcList(MpArchive* a, const MpArchiveHost* host, MpArchiveError* err) {
    return guarded(err, [&]() -> int32_t {
        for (const auto& item : a->reader().items()) {
            if (item.isDir() || item.isSymLink()) continue;
            const std::wstring path = item.nativePath();
            const MpArchiveEntry entry{path.c_str(), item.size(), item.isEncrypted() ? MP_ARC_ENTRY_ENCRYPTED : 0u};
            host->entry(host->context, item.index(), &entry);
        }
        return MP_ARC_OK;
    });
}

// One pass over the archive writes every wanted entry (a solid archive is unpacked only once). 7z.dll goes on
// after an entry that fails, and each entry is reported to mpainter when 7z.dll is done with it: see
// ExtractCallback. In a solid archive the entries behind a damaged one come out when 7z.dll can still make
// sense of the stream, and fail one after the other, quickly, when it cannot.
int32_t arcExtract(MpArchive* a, const wchar_t* destDir, const MpArchiveWant* wants, size_t count, const MpArchiveHost* host,
                   MpArchiveError* err) {
    return guarded(err, [&]() -> int32_t {
        const int32_t opened = openRaw(a, err);
        if (opened != MP_ARC_OK) return opened;
        bit7z::BitArchiveReader& reader = a->reader();
        std::unordered_map<uint32_t, ExtractCallback::Want> byIndex;
        std::vector<UInt32> indices;
        for (size_t i = 0; i < count; ++i) {
            const uint32_t index = wants[i].index;
            if (byIndex.emplace(index, ExtractCallback::Want{wants[i].fileName, reader.itemAt(index).isEncrypted()}).second)
                indices.push_back(index);
        }
        if (indices.empty()) return MP_ARC_OK;
        std::sort(indices.begin(), indices.end()); // 7z.dll wants them in ascending order
        Held<ExtractCallback> callback(new ExtractCallback(destDir, std::move(byIndex), a->password, host));
        const HRESULT hr = a->raw->Extract(indices.data(), static_cast<UInt32>(indices.size()), 0, callback.p);
        callback->finish();
        if (callback->cancelled()) return MP_ARC_CANCELLED;
        if (callback->stoppedForPassword() || hr == S_OK) return MP_ARC_OK;
        // 7z.dll gave up on the archive as a whole. The entries it did not report count as failed.
        return codeOfHresult(hr, "7z.dll: the extraction failed", err);
    });
}

// Unpacks the entry into memory and drops it. With a wrong password the data comes out as garbage and the
// checksum fails.
int32_t arcTest(MpArchive* a, uint32_t index, const MpArchiveHost*, MpArchiveError* err) {
    return guarded(err, [&]() -> int32_t {
        std::vector<bit7z::byte_t> buf;
        a->reader().extractTo(buf, index);
        return MP_ARC_OK;
    });
}

void arcClose(MpArchive* a) {
    try {
        delete a; // closes the temp tar first (inner is destroyed before outer); mpainter deletes the scratch folder
    } catch (...) {
    }
}

const MpArchiveFuncs kFuncs = {MP_PLUGIN_API_VERSION, arcProbe, arcOpen, arcList, arcExtract, arcTest, arcClose};

} // namespace

MP_PLUGIN_EXPORT const MpArchiveFuncs* mpArchiveGetFuncs(uint32_t hostApiVersion) {
    return hostApiVersion == MP_PLUGIN_API_VERSION ? &kFuncs : nullptr;
}
